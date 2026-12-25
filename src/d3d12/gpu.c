/*
 * This file is part of libplacebo.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "gpu.h"

// Timer implementation using D3D12 query heaps for GPU timing.
// This provides accurate GPU execution times without CPU stalls.
//
// Design notes:
// - Uses a ring buffer of timer slots to track in-flight queries
// - Each slot stores the fence value for completion tracking
// - The timer is non-blocking: queries are submitted and read back later
// - This avoids GPU stalls while providing accurate timing data
#define D3D12_TIMER_SLOTS 16

struct d3d12_timer_slot {
    uint64_t fence_value;
    bool active;
    bool pending;
};

struct pl_timer_t {
    ID3D12QueryHeap *heap;
    ID3D12Resource *readback;
    uint64_t *map;
    uint64_t frequency;
    int current;
    int pending;
    struct d3d12_timer_slot slots[D3D12_TIMER_SLOTS];
};

static uint64_t completed_fence(struct pl_gpu_d3d12 *p)
{
    uint64_t value = ID3D12Fence_GetCompletedValue(p->fence);
    if (value == UINT64_MAX) {
        pl_d3d12_after_error(p->ctx, DXGI_ERROR_DEVICE_REMOVED);
        return 0;
    }
    return value;
}

// Poll for completed fence operations and execute callbacks.
// This should be called periodically to:
// 1. Release deferred COM objects (prevents memory leaks)
// 2. Execute completion callbacks (allows async operations to finish)
// 3. Recycle upload buffers (see pl_d3d12_stream_upload)
//
// Callbacks may destroy or create libplacebo objects, and thereby re-enter
// this function and append to the arrays below. Entries are therefore removed
// before they are run, and nested calls leave the callbacks to the outer one.
//
// The poll is non-blocking and only processes completed work.
// It's safe to call from any thread, but typically called from the
// render thread to avoid cross-thread synchronization overhead.
void pl_d3d12_poll(pl_gpu gpu)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    uint64_t done = completed_fence(p);

    for (int i = 0; i < p->deferred.num;) {
        struct d3d12_deferred *item = &p->deferred.elem[i];
        if (item->fence_value > done) {
            i++;
            continue;
        }
        IUnknown *object = item->object;
        PL_ARRAY_REMOVE_AT(p->deferred, i);
        IUnknown_Release(object);
    }

    if (p->in_callback)
        return;
    p->in_callback = true;
    for (int i = 0; i < p->callbacks.num;) {
        struct d3d12_callback item = p->callbacks.elem[i];
        if (item.fence_value > done) {
            i++;
            continue;
        }
        PL_ARRAY_REMOVE_AT(p->callbacks, i);
        item.callback(item.priv);
    }
    p->in_callback = false;
}

// Wait for a specific fence value to complete.
// This is a blocking wait that:
// 1. Checks if the fence is already completed (fast path)
// 2. If not, sets up an event and waits for completion
// 3. Uses a 1-second timeout loop to detect device removal
// 4. Drains completion callbacks and deferred releases
//
// The wait loops with 1-second timeouts to:
// - Detect device removal (DXGI_ERROR_DEVICE_REMOVED)
// - Handle spurious event signals from shared fence_event
// - Allow periodic device health checks
void pl_d3d12_wait_fence(pl_gpu gpu, uint64_t value)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    if (!value) {
        pl_d3d12_poll(gpu);
        return;
    }
    if (ctx->is_failed) {
        pl_d3d12_poll(gpu);
        return;
    }
    // A caller may wait on work recorded on the currently open command list
    // (for example before rewriting a host-mapped buffer). Submit it so the
    // fence can actually advance instead of deadlocking forever.
    if (value > p->last_submit) {
        pl_d3d12_cmd_submit(gpu);
        if (ctx->is_failed) {
            pl_d3d12_poll(gpu);
            return;
        }
        if (value > p->last_submit) {
            PL_ERR(gpu, "Cannot wait for unsubmitted D3D12 fence %" PRIu64
                   " (last submitted %" PRIu64 ")", value, p->last_submit);
            return;
        }
    }
    if (completed_fence(p) >= value || ctx->is_failed) {
        // Completion callbacks and deferred releases still need draining
        // when the GPU won the race before the caller entered this function.
        pl_d3d12_poll(gpu);
        return;
    }
    HRESULT hr = ID3D12Fence_SetEventOnCompletion(p->fence, value, p->fence_event);
    if (FAILED(hr)) {
        pl_d3d12_after_error(ctx, hr);
        return;
    }
    for (;;) {
        DWORD wait = WaitForSingleObject(p->fence_event, 1000);
        // The fence value is the authority, not the event. `p->fence_event` is
        // shared with the timed `*_poll` paths, which abandon their
        // registration on timeout; a later completion then signals the event
        // with nobody waiting, and this wait would return immediately for a
        // value the GPU has not reached yet.
        if (wait == WAIT_OBJECT_0) {
            if (completed_fence(p) >= value)
                break;
            // On device removal D3D12 signals all fence events immediately
            // while GetCompletedValue() returns UINT64_MAX (which
            // completed_fence() converts to 0 and flags ctx->is_failed).
            if (ctx->is_failed)
                return;
            hr = ID3D12Fence_SetEventOnCompletion(p->fence, value,
                                                  p->fence_event);
            if (FAILED(hr)) {
                pl_d3d12_after_error(ctx, hr);
                return;
            }
            continue;
        }
        if (wait == WAIT_FAILED) {
            pl_d3d12_after_error(ctx, HRESULT_FROM_WIN32(GetLastError()));
            return;
        }

        HRESULT removed = ID3D12Device_GetDeviceRemovedReason(p->dev);
        if (FAILED(removed)) {
            pl_d3d12_after_error(ctx, removed);
            return;
        }
    }
    pl_d3d12_poll(gpu);
}

bool pl_d3d12_poll_fence(pl_gpu gpu, uint64_t value, uint64_t timeout)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    uint64_t done = ID3D12Fence_GetCompletedValue(p->fence);
    if (done == UINT64_MAX) {
        pl_d3d12_after_error(p->ctx, DXGI_ERROR_DEVICE_REMOVED);
        return true;
    }
    if (!value || done >= value || p->ctx->is_failed)
        return true;
    if (!timeout)
        return false;
    if (timeout == UINT64_MAX) {
        pl_d3d12_wait_fence(gpu, value);
        return true;
    }

    // `p->fence_event` is shared, so a wait may consume the signal of an
    // abandoned registration. The fence value decides, and the wait goes on
    // for as long as there is time left.
    const pl_clock_t start = pl_clock_now();
    for (;;) {
        double left = timeout * 1e-9 - pl_clock_diff(pl_clock_now(), start);
        if (left <= 0)
            return false;
        if (FAILED(ID3D12Fence_SetEventOnCompletion(p->fence, value,
                                                    p->fence_event)))
            return false;
        // Rounded up, or the last fraction of a millisecond would be polled.
        DWORD wait = WaitForSingleObject(p->fence_event,
                                         PL_MIN(left * 1e3, 1e9) + 1);
        done = ID3D12Fence_GetCompletedValue(p->fence);
        if (done == UINT64_MAX) {
            pl_d3d12_after_error(p->ctx, DXGI_ERROR_DEVICE_REMOVED);
            return true;
        }
        if (done >= value || p->ctx->is_failed)
            return true;
        if (wait != WAIT_OBJECT_0)
            return false;
    }
}

bool pl_d3d12_idle(pl_d3d12 d3d12)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(d3d12->gpu);
    uint64_t done = ID3D12Fence_GetCompletedValue(p->fence);
    if (done == UINT64_MAX) {
        pl_d3d12_after_error(p->ctx, DXGI_ERROR_DEVICE_REMOVED);
        return true;
    }
    return done >= p->last_submit || p->ctx->is_failed;
}

static struct d3d12_cmd *new_cmd(pl_gpu gpu)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    struct d3d12_cmd cmd = {0};

    D3D12(ID3D12Device_CreateCommandAllocator(p->dev,
        D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator,
        (void **) &cmd.alloc));
    D3D12(ID3D12Device_CreateCommandList(p->dev, 0,
        D3D12_COMMAND_LIST_TYPE_DIRECT, cmd.alloc, NULL,
        &IID_ID3D12GraphicsCommandList, (void **) &cmd.list));
    cmd.open = true;
    PL_ARRAY_APPEND(gpu, p->cmds, cmd);
    return &p->cmds.elem[p->cmds.num - 1];

error:
    SAFE_RELEASE(cmd.list);
    SAFE_RELEASE(cmd.alloc);
    return NULL;
}

ID3D12GraphicsCommandList *pl_d3d12_cmd_begin(pl_gpu gpu)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    pl_d3d12_poll(gpu);

    if (p->current_cmd >= 0) {
        struct d3d12_cmd *cmd = &p->cmds.elem[p->current_cmd];
        if (cmd->open)
            return cmd->list;
    }

    uint64_t done = completed_fence(p);
    for (int i = 0; i < p->cmds.num; i++) {
        struct d3d12_cmd *cmd = &p->cmds.elem[i];
        if (cmd->open || cmd->fence_value > done)
            continue;
        D3D12(ID3D12CommandAllocator_Reset(cmd->alloc));
        D3D12(ID3D12GraphicsCommandList_Reset(cmd->list, cmd->alloc, NULL));
        cmd->open = true;
        p->current_cmd = i;
        return cmd->list;
    }

    struct d3d12_cmd *cmd = new_cmd(gpu);
    if (!cmd)
        return NULL;
    p->current_cmd = p->cmds.num - 1;
    return cmd->list;

error:
    return NULL;
}

uint64_t pl_d3d12_cmd_submit(pl_gpu gpu)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    if (p->current_cmd < 0)
        return p->last_submit;

    struct d3d12_cmd *cmd = &p->cmds.elem[p->current_cmd];
    if (!cmd->open)
        return p->last_submit;

    D3D12(ID3D12GraphicsCommandList_Close(cmd->list));
    ID3D12CommandList *lists[] = {(ID3D12CommandList *) cmd->list};
    ID3D12CommandQueue_ExecuteCommandLists(p->queue, 1, lists);
    uint64_t value = ++p->next_fence;
    D3D12(ID3D12CommandQueue_Signal(p->queue, p->fence, value));
    cmd->fence_value = value;
    cmd->open = false;
    p->last_submit = value;
    if (p->upload.resource && p->upload.used)
        p->upload.fence_value = value;
    p->current_cmd = -1;
    pl_d3d12_flush_message_queue(ctx, "After D3D12 command submission");
    return value;

error:
    cmd->open = false;
    p->current_cmd = -1;
    return p->last_submit;
}

uint64_t pl_d3d12_pending_fence(pl_gpu gpu)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    return p->current_cmd >= 0 ? p->next_fence + 1 : p->last_submit;
}

// Release an object once the GPU has finished everything recorded so far. This
// never submits: objects are commonly destroyed while a pass is being recorded
// (or from a completion callback that runs in the middle of it), and closing
// the open command list there would pull it out from underneath the recorder.
void pl_d3d12_defer_release(pl_gpu gpu, IUnknown *object)
{
    if (!object)
        return;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    uint64_t value = pl_d3d12_pending_fence(gpu);
    if (value <= completed_fence(p)) {
        IUnknown_Release(object);
        return;
    }
    PL_ARRAY_APPEND(gpu, p->deferred, ((struct d3d12_deferred) {
        .object = object,
        .fence_value = value,
    }));
}

void pl_d3d12_schedule_callback(pl_gpu gpu, void (*callback)(void *), void *priv)
{
    if (!callback)
        return;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    uint64_t value = pl_d3d12_cmd_submit(gpu);
    if (value <= completed_fence(p)) {
        callback(priv);
        return;
    }
    PL_ARRAY_APPEND(gpu, p->callbacks, ((struct d3d12_callback) {
        .callback = callback,
        .priv = priv,
        .fence_value = value,
    }));
}

void pl_d3d12_schedule_callback_pending(pl_gpu gpu, void (*callback)(void *), void *priv)
{
    if (!callback)
        return;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    uint64_t value;
    if (p->current_cmd >= 0 && p->cmds.elem[p->current_cmd].open) {
        // Defer to the fence of the currently open command list instead of
        // submitting it eagerly. This allows uploads to be batched together
        // with the rest of the frame's work in a single submission.
        value = pl_d3d12_pending_fence(gpu);
    } else {
        value = pl_d3d12_cmd_submit(gpu);
    }
    if (value <= completed_fence(p)) {
        callback(priv);
        return;
    }
    PL_ARRAY_APPEND(gpu, p->callbacks, ((struct d3d12_callback) {
        .callback = callback,
        .priv = priv,
        .fence_value = value,
    }));
}

void pl_d3d12_timer_start(pl_gpu gpu, pl_timer timer)
{
    if (!timer)
        return;

    struct d3d12_timer_slot *slot = &timer->slots[timer->current];
    if (slot->pending) {
        slot->pending = false;
        timer->pending--;
    }

    ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(gpu);
    if (!cmd)
        return;
    ID3D12GraphicsCommandList_EndQuery(cmd, timer->heap,
        D3D12_QUERY_TYPE_TIMESTAMP, timer->current * 2);
    slot->active = true;
}

void pl_d3d12_timer_end(pl_gpu gpu, pl_timer timer)
{
    if (!timer)
        return;

    struct d3d12_timer_slot *slot = &timer->slots[timer->current];
    if (!slot->active)
        return;
    ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(gpu);
    if (!cmd) {
        slot->active = false;
        return;
    }

    UINT first = timer->current * 2;
    ID3D12GraphicsCommandList_EndQuery(cmd, timer->heap,
        D3D12_QUERY_TYPE_TIMESTAMP, first + 1);
    ID3D12GraphicsCommandList_ResolveQueryData(cmd, timer->heap,
        D3D12_QUERY_TYPE_TIMESTAMP, first, 2, timer->readback,
        (UINT64) timer->current * 2 * sizeof(uint64_t));
    slot->active = false;
    slot->pending = true;
    slot->fence_value = pl_d3d12_pending_fence(gpu);
    if (timer->pending < D3D12_TIMER_SLOTS)
        timer->pending++;
    timer->current = (timer->current + 1) % D3D12_TIMER_SLOTS;
}

static pl_timer d3d12_timer_create(pl_gpu gpu)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    struct pl_timer_t *timer = pl_zalloc_ptr(NULL, timer);

    HRESULT hr = ID3D12CommandQueue_GetTimestampFrequency(p->queue,
                                                           &timer->frequency);
    if (FAILED(hr) || !timer->frequency)
        goto error;

    D3D12_QUERY_HEAP_DESC query_desc = {
        .Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP,
        .Count = D3D12_TIMER_SLOTS * 2,
    };
    D3D12(ID3D12Device_CreateQueryHeap(p->dev, &query_desc,
        &IID_ID3D12QueryHeap, (void **) &timer->heap));

    D3D12_HEAP_PROPERTIES heap = { .Type = D3D12_HEAP_TYPE_READBACK };
    D3D12_RESOURCE_DESC desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
        .Width = D3D12_TIMER_SLOTS * 2 * sizeof(uint64_t),
        .Height = 1,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
    };
    D3D12(ID3D12Device_CreateCommittedResource(p->dev, &heap,
        D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
        &IID_ID3D12Resource, (void **) &timer->readback));
    D3D12(ID3D12Resource_Map(timer->readback, 0, NULL,
                             (void **) &timer->map));
    return timer;

error:
    SAFE_RELEASE(timer->readback);
    SAFE_RELEASE(timer->heap);
    pl_free(timer);
    return NULL;
}

static uint64_t d3d12_timer_query(pl_gpu gpu, pl_timer timer)
{
    if (!timer || !timer->pending)
        return 0;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);

    // Never submit from here. `pl_dispatch` queries the timer after every
    // single pass, so flushing an outstanding ResolveQueryData would turn each
    // pass into its own ExecuteCommandLists. The result simply becomes
    // available after whichever submission the caller makes anyway.
    int index = timer->current - timer->pending;
    if (index < 0)
        index += D3D12_TIMER_SLOTS;
    struct d3d12_timer_slot *slot = &timer->slots[index];
    if (!slot->pending || completed_fence(p) < slot->fence_value)
        return 0;

    uint64_t start = timer->map[index * 2 + 0];
    uint64_t end = timer->map[index * 2 + 1];
    slot->pending = false;
    timer->pending--;
    if (end < start || !timer->frequency)
        return 0;

    uint64_t ticks = end - start;
    uint64_t ns = ticks / timer->frequency * UINT64_C(1000000000) +
                  ticks % timer->frequency * UINT64_C(1000000000) /
                  timer->frequency;
    return PL_MAX(ns, 1);
}

static void d3d12_timer_destroy(pl_gpu gpu, pl_timer timer)
{
    if (timer->readback && timer->map) {
        D3D12_RANGE empty = {0};
        ID3D12Resource_Unmap(timer->readback, 0, &empty);
    }
    pl_d3d12_defer_release(gpu, (IUnknown *) timer->readback);
    pl_d3d12_defer_release(gpu, (IUnknown *) timer->heap);
    pl_free(timer);
}

// Bounds on the full upload pages kept around for reuse. Large uploads (e.g.
// software decoded frames) fill a page each, so without this every frame would
// allocate a new one while the previous pages are still in flight.
#define D3D12_MAX_RETIRED_UPLOADS 4
#define D3D12_MAX_RETIRED_UPLOAD_SIZE ((size_t) 256 << 20)

static void retire_upload_page(pl_gpu gpu)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_stream *s = &p->upload;
    // The page may be referenced by the still open command list
    s->fence_value = pl_d3d12_pending_fence(gpu);
    PL_ARRAY_APPEND(gpu, p->upload_retired, *s);
    *s = (struct d3d12_stream) {0};

    size_t total = 0;
    for (int i = 0; i < p->upload_retired.num; i++)
        total += p->upload_retired.elem[i].size;
    while (p->upload_retired.num > D3D12_MAX_RETIRED_UPLOADS ||
           (p->upload_retired.num > 1 && total > D3D12_MAX_RETIRED_UPLOAD_SIZE))
    {
        struct d3d12_stream old = p->upload_retired.elem[0];
        PL_ARRAY_REMOVE_AT(p->upload_retired, 0);
        total -= old.size;
        ID3D12Resource_Unmap(old.resource, 0, NULL);
        pl_d3d12_defer_release(gpu, (IUnknown *) old.resource);
    }
}

static bool reuse_upload_page(pl_gpu gpu, size_t size)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    uint64_t done = completed_fence(p);
    for (int i = 0; i < p->upload_retired.num; i++) {
        struct d3d12_stream *page = &p->upload_retired.elem[i];
        if (page->fence_value > done || page->size < size)
            continue;
        p->upload = *page;
        p->upload.used = 0;
        p->upload.fence_value = 0;
        PL_ARRAY_REMOVE_AT(p->upload_retired, i);
        return true;
    }
    return false;
}

bool pl_d3d12_stream_alloc(pl_gpu gpu, size_t size, size_t align,
                           uint8_t **map, ID3D12Resource **resource,
                           size_t *offset)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    struct d3d12_stream *s = &p->upload;

    // Recycle the current page once the GPU has consumed everything written
    // into it. Without this, `used` only ever grows and a long-running session
    // discards and reallocates the whole page every time it fills up, even
    // though the data in it was retired long ago.
    //
    // The condition `p->current_cmd < 0` ensures we only recycle when no
    // command list is active. This prevents corruption if the caller is in
    // the middle of recording commands that reference this upload buffer.
    // While conservative, this is safe and avoids complex tracking of which
    // commands reference which upload pages.
    if (s->resource && s->used && s->fence_value &&
        s->fence_value <= completed_fence(p) && p->current_cmd < 0)
    {
        s->used = 0;
        s->fence_value = 0;
    }

    size_t start = PL_ALIGN2(s->used, PL_MAX(align, 1));

    if (!s->resource || start + size > s->size) {
        if (s->resource) {
            // Uploads may be requested after a render pass has cached the
            // active command-list pointer. Submitting here would close that
            // list underneath the caller and also turn an otherwise
            // asynchronous allocator rollover into a CPU/GPU stall. Keep the
            // old page alive through the fence of all pending references and
            // continue recording on the same command list instead.
            retire_upload_page(gpu);
        }
        start = 0;
    }

    if (!s->resource && !reuse_upload_page(gpu, size)) {
        size_t alloc_size = 8u << 20;
        while (alloc_size < size)
            alloc_size *= 2;
        D3D12_HEAP_PROPERTIES heap = { .Type = D3D12_HEAP_TYPE_UPLOAD };
        D3D12_RESOURCE_DESC desc = {
            .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
            .Width = alloc_size,
            .Height = 1,
            .DepthOrArraySize = 1,
            .MipLevels = 1,
            .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        };
        D3D12(ID3D12Device_CreateCommittedResource(p->dev, &heap,
            D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
            NULL, &IID_ID3D12Resource, (void **) &s->resource));
        D3D12(ID3D12Resource_Map(s->resource, 0, NULL, (void **) &s->map));
        s->size = alloc_size;
        s->used = 0;
    }

    s->used = start + size;
    *map = s->map + start;
    *resource = s->resource;
    *offset = start;
    return true;

error:
    SAFE_RELEASE(s->resource);
    return false;
}

bool pl_d3d12_stream_upload(pl_gpu gpu, const void *data, size_t size,
                            size_t align, ID3D12Resource **resource,
                            size_t *offset)
{
    uint8_t *map;
    if (!pl_d3d12_stream_alloc(gpu, size, align, &map, resource, offset))
        return false;
    memcpy(map, data, size);
    return true;
}

static int d3d12_desc_namespace(pl_gpu gpu, enum pl_desc_type type)
{
    return 0;
}

static void d3d12_gpu_flush(pl_gpu gpu)
{
    pl_d3d12_cmd_submit(gpu);
    pl_d3d12_poll(gpu);
}

static void d3d12_gpu_finish(pl_gpu gpu)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    if (ctx->is_failed)
        return;
    pl_d3d12_cmd_submit(gpu);
    if (ctx->is_failed)
        return;

    // Always append a fresh queue signal. Besides waiting for libplacebo's
    // own command lists this also orders the wait after queue work submitted
    // by an external consumer, notably DXGI Present on the shared DIRECT
    // queue.
    uint64_t value = ++p->next_fence;
    HRESULT hr = ID3D12CommandQueue_Signal(p->queue, p->fence, value);
    if (FAILED(hr)) {
        pl_d3d12_after_error(ctx, hr);
        return;
    }
    p->last_submit = value;
    pl_d3d12_wait_fence(gpu, value);
    if (ctx->is_failed)
        return;

    // A closed D3D12 command list retains enough debug-layer state for DXGI
    // to consider swapchain backbuffers referenced. Clear all retired lists
    // after an explicit idle wait so ResizeBuffers can legally replace them.
    for (int i = 0; i < p->cmds.num; i++) {
        struct d3d12_cmd *cmd = &p->cmds.elem[i];
        if (cmd->open || cmd->fence_value > value)
            continue;
        hr = ID3D12CommandAllocator_Reset(cmd->alloc);
        if (FAILED(hr)) {
            pl_d3d12_after_error(ctx, hr);
            continue;
        }
        hr = ID3D12GraphicsCommandList_Reset(cmd->list, cmd->alloc, NULL);
        if (FAILED(hr)) {
            pl_d3d12_after_error(ctx, hr);
            continue;
        }
        hr = ID3D12GraphicsCommandList_Close(cmd->list);
        if (FAILED(hr)) {
            pl_d3d12_after_error(ctx, hr);
            continue;
        }
        cmd->fence_value = 0;
    }
}

static bool d3d12_gpu_is_failed(pl_gpu gpu)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    if (ctx->is_failed)
        return true;
    HRESULT hr = ID3D12Device_GetDeviceRemovedReason(p->dev);
    if (FAILED(hr))
        pl_d3d12_after_error(ctx, hr);
    return ctx->is_failed;
}

static void d3d12_gpu_destroy(pl_gpu gpu)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    if (p->fence)
        d3d12_gpu_finish(gpu);

    for (int i = 0; i < p->callbacks.num; i++)
        p->callbacks.elem[i].callback(p->callbacks.elem[i].priv);
    for (int i = 0; i < p->deferred.num; i++)
        IUnknown_Release(p->deferred.elem[i].object);

    if (p->upload.resource) {
        ID3D12Resource_Unmap(p->upload.resource, 0, NULL);
        SAFE_RELEASE(p->upload.resource);
    }
    for (int i = 0; i < p->upload_retired.num; i++) {
        ID3D12Resource_Unmap(p->upload_retired.elem[i].resource, 0, NULL);
        IUnknown_Release((IUnknown *) p->upload_retired.elem[i].resource);
    }
    for (int i = 0; i < p->cmds.num; i++) {
        SAFE_RELEASE(p->cmds.elem[i].list);
        SAFE_RELEASE(p->cmds.elem[i].alloc);
    }
    for (int i = 0; i < p->desc_pages.num; i++)
        SAFE_RELEASE(p->desc_pages.elem[i].heap);
    for (int i = 0; i < p->view_heaps.num; i++)
        SAFE_RELEASE(p->view_heaps.elem[i]);
    SAFE_RELEASE(p->fence);
    if (p->fence_event)
        CloseHandle(p->fence_event);
    pl_spirv_destroy(&p->spirv);
    if (p->d3d12_module)
        FreeLibrary(p->d3d12_module);
    if (p->d3dcompiler_module)
        FreeLibrary(p->d3dcompiler_module);
    pl_free((void *) gpu);
}

pl_d3d12 pl_d3d12_get(pl_gpu gpu)
{
    const struct pl_gpu_fns *impl = PL_PRIV(gpu);
    if (impl->destroy != d3d12_gpu_destroy)
        return NULL;
    struct pl_gpu_d3d12 *p = (struct pl_gpu_d3d12 *) impl;
    return p->ctx->d3d12;
}

static bool load_compilers(struct pl_gpu_d3d12 *p)
{
    static const wchar_t *compiler_names[] = {
        L"d3dcompiler_47.dll", L"d3dcompiler_46.dll", L"d3dcompiler_43.dll",
    };
    for (int i = 0; i < PL_ARRAY_SIZE(compiler_names); i++) {
        HMODULE module = LoadLibraryW(compiler_names[i]);
        if (!module)
            continue;
        p->D3DCompile = (void *) GetProcAddress(module, "D3DCompile");
        if (p->D3DCompile) {
            p->d3dcompiler_module = module;
            p->compiler_version = pl_d3d12_get_dll_version(compiler_names[i]);
            break;
        }
        FreeLibrary(module);
    }

    p->d3d12_module = LoadLibraryW(L"d3d12.dll");
    if (p->d3d12_module) {
        p->D3D12SerializeRootSignature = (void *) GetProcAddress(
            p->d3d12_module, "D3D12SerializeRootSignature");
    }
    return p->D3DCompile && p->D3D12SerializeRootSignature;
}

static struct pl_gpu_fns d3d12_fns = {
    .tex_create       = pl_d3d12_tex_create,
    .tex_destroy      = pl_d3d12_tex_destroy,
    .tex_invalidate   = pl_d3d12_tex_invalidate,
    .tex_clear_ex     = pl_d3d12_tex_clear_ex,
    .tex_blit         = pl_d3d12_tex_blit,
    .tex_upload       = pl_d3d12_tex_upload,
    .tex_download     = pl_d3d12_tex_download,
    .tex_poll         = pl_d3d12_tex_poll,
    .buf_create       = pl_d3d12_buf_create,
    .buf_destroy      = pl_d3d12_buf_destroy,
    .buf_write        = pl_d3d12_buf_write,
    .buf_read         = pl_d3d12_buf_read,
    .buf_copy         = pl_d3d12_buf_copy,
    .buf_poll         = pl_d3d12_buf_poll,
    .desc_namespace   = d3d12_desc_namespace,
    .pass_create      = pl_d3d12_pass_create,
    .pass_destroy     = pl_d3d12_pass_destroy,
    .pass_run         = pl_d3d12_pass_run,
    .timer_create     = d3d12_timer_create,
    .timer_destroy    = d3d12_timer_destroy,
    .timer_query      = d3d12_timer_query,
    .gpu_flush        = d3d12_gpu_flush,
    .gpu_finish       = d3d12_gpu_finish,
    .gpu_is_failed    = d3d12_gpu_is_failed,
    .destroy          = d3d12_gpu_destroy,
};

pl_gpu pl_gpu_create_d3d12(struct d3d12_ctx *ctx,
                           const struct pl_d3d12_params *params)
{
    bool success = false;
    struct pl_gpu_t *gpu = pl_zalloc_obj(NULL, gpu, struct pl_gpu_d3d12);
    gpu->log = ctx->log;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);

    uint32_t spirv_ver = PL_MIN(SPV_VERSION, PL_MAX_SPIRV_VER);
    *p = (struct pl_gpu_d3d12) {
        .impl = d3d12_fns,
        .ctx = ctx,
        .dev = ctx->dev,
        .queue = ctx->queue,
        .current_cmd = -1,
        .no_compute = params->no_compute,
        .use_dxil = params->use_dxil,
        .spirv = pl_spirv_create(ctx->log, (struct pl_spirv_version) {
            .env_version = pl_spirv_version_to_vulkan(spirv_ver),
            .spv_version = spirv_ver,
        }),
    };
    if (!p->spirv || !load_compilers(p)) {
        PL_FATAL(gpu, "D3DCompiler or D3D12 root-signature serializer unavailable");
        goto error;
    }

    struct d3d12_dll_version runtime = pl_d3d12_get_dll_version(L"d3d12.dll");
    PL_INFO(gpu, "D3D12 runtime version: %u.%u.%u.%u", runtime.major,
            runtime.minor, runtime.build, runtime.revision);
    PL_INFO(gpu, "D3DCompiler version: %u.%u.%u.%u",
            p->compiler_version.major, p->compiler_version.minor,
            p->compiler_version.build, p->compiler_version.revision);

    D3D_FEATURE_LEVEL requested[] = {
#ifdef D3D_FEATURE_LEVEL_12_2
        D3D_FEATURE_LEVEL_12_2,
#endif
        D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
    };
    D3D12_FEATURE_DATA_FEATURE_LEVELS levels = {
        .NumFeatureLevels = PL_ARRAY_SIZE(requested),
        .pFeatureLevelsRequested = requested,
    };
    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(p->dev,
            D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels))))
        p->feature_level = levels.MaxSupportedFeatureLevel;
    else
        p->feature_level = params->min_feature_level;

    D3D12_FEATURE_DATA_D3D12_OPTIONS opts = {0};
    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(p->dev,
            D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts))))
        p->binding_tier = opts.ResourceBindingTier;
    else
        p->binding_tier = D3D12_RESOURCE_BINDING_TIER_1;

    PL_INFO(gpu, "Feature level %u_%u, resource binding tier %u",
            ((unsigned) p->feature_level) >> 12,
            (((unsigned) p->feature_level) >> 8) & 0xf,
            (unsigned) p->binding_tier);

    D3D12(ID3D12Device_CreateFence(p->dev, 0, D3D12_FENCE_FLAG_NONE,
                                    &IID_ID3D12Fence, (void **) &p->fence));
    p->fence_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!p->fence_event) {
        PL_FATAL(gpu, "Failed creating D3D12 fence event");
        goto error;
    }

    gpu->glsl = (struct pl_glsl_version) {
        .version = 450,
        .vulkan = true,
        .compute = !p->no_compute,
        .max_shmem_size = D3D12_CS_TGSM_REGISTER_COUNT * sizeof(float),
        // Keep the native D3D12 limit here. libplacebo uses this value to
        // choose polar-scaler workgroup dimensions; reducing it to 512 makes
        // the full-resolution EWA path slower on high-end NVIDIA hardware.
        .max_group_threads = D3D12_CS_THREAD_GROUP_MAX_THREADS_PER_GROUP,
        .max_group_size = {
            D3D12_CS_THREAD_GROUP_MAX_X,
            D3D12_CS_THREAD_GROUP_MAX_Y,
            D3D12_CS_THREAD_GROUP_MAX_Z,
        },
        .min_gather_offset = -32,
        .max_gather_offset = 31,
    };
    gpu->limits = (struct pl_gpu_limits) {
        .callbacks = true,
        .max_buf_size = UINT32_MAX,
        .max_ubo_size = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * sizeof(float[4]),
        .max_ssbo_size = UINT32_MAX,
        .max_vbo_size = UINT32_MAX,
        .max_mapped_size = UINT32_MAX,
        .max_buffer_texels = 1u << D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP,
        .host_cached = false,
        .max_tex_1d_dim = D3D12_REQ_TEXTURE1D_U_DIMENSION,
        .max_tex_2d_dim = D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION,
        .max_tex_3d_dim = D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION,
        .blittable_1d_3d = true,
        .buf_transfer = true,
        .align_tex_xfer_pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT,
        .align_tex_xfer_offset = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT,
        // SM5.1/DXBC has no native loose-uniform or push-constant path.
        // Advertising zero makes libplacebo select ordinary UBOs instead.
        .max_variable_comps = 0,
        .max_constants = 0,
        .max_pushc_size = 0,
        .align_vertex_stride = 1,
        .max_dispatch = {
            D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION,
            D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION,
            D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION,
        },
        .fragment_queues = 1,
        .compute_queues = p->no_compute ? 0 : 1,
    };

    pl_d3d12_setup_formats(gpu);
    if (!gpu->num_formats) {
        PL_FATAL(gpu, "D3D12 device exposed no usable texture formats");
        goto error;
    }

    success = true;
error:
    if (success)
        return pl_gpu_finalize(gpu);
    d3d12_gpu_destroy(gpu);
    return NULL;
}
