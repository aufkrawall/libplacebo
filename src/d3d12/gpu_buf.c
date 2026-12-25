/*
 * This file is part of libplacebo.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "gpu.h"

void pl_d3d12_transition_buf(pl_gpu gpu, pl_buf buf,
                             D3D12_RESOURCE_STATES state)
{
    struct pl_buf_d3d12 *buf_p = PL_PRIV(buf);
    if (state & (D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                 D3D12_RESOURCE_STATE_COPY_DEST))
        buf_p->readback_valid = false; // about to be written
    if (buf_p->state == state)
        return;

    // UPLOAD resources are permanently in GENERIC_READ.
    if (buf_p->map)
        return;

    ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(gpu);
    if (!cmd)
        return;
    D3D12_RESOURCE_BARRIER barrier = {
        .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = {
            .pResource = buf_p->resource,
            .Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            .StateBefore = buf_p->state,
            .StateAfter = state,
        },
    };
    ID3D12GraphicsCommandList_ResourceBarrier(cmd, 1, &barrier);
    buf_p->state = state;
    buf_p->last_use = pl_d3d12_pending_fence(gpu);
}

bool pl_d3d12_record_bufs(pl_gpu gpu,
                          const struct pl_d3d12_record_params *params)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    if (!params || !params->callback || params->num_buffers < 0 ||
        (params->num_buffers && !params->buffers))
        return false;

    // Transition the buffers on the currently open command list so the
    // barriers precede whatever the callback records. Emit a UAV barrier
    // when a buffer is already in UNORDERED_ACCESS so consecutive UAV passes
    // on the same buffer are properly ordered.
    for (int i = 0; i < params->num_buffers; i++) {
        pl_buf buf = params->buffers[i].buf;
        D3D12_RESOURCE_STATES state = params->buffers[i].state;
        struct pl_buf_d3d12 *buf_p = PL_PRIV(buf);
        if (buf_p->state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
            state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        {
            ID3D12GraphicsCommandList *uav_cmd = pl_d3d12_cmd_begin(gpu);
            if (!uav_cmd)
                return false;
            D3D12_RESOURCE_BARRIER barrier = {
                .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV,
                .UAV = { .pResource = buf_p->resource },
            };
            ID3D12GraphicsCommandList_ResourceBarrier(uav_cmd, 1, &barrier);
            buf_p->readback_valid = false;
            buf_p->last_use = pl_d3d12_pending_fence(gpu);
        } else {
            pl_d3d12_transition_buf(gpu, buf, state);
        }
    }

    struct d3d12_desc_range range = {0};
    if (params->descriptor_count > 0 &&
        !pl_d3d12_desc_acquire(gpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                               params->descriptor_count, &range))
        return false;

    ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(gpu);
    if (!cmd)
        return false;
    if (range.heap) {
        ID3D12DescriptorHeap *heaps[] = { range.heap };
        ID3D12GraphicsCommandList_SetDescriptorHeaps(cmd, 1, heaps);
    }

    ID3D12Resource **resources = NULL;
    if (params->num_buffers) {
        resources = pl_alloc(p, params->num_buffers * sizeof(*resources));
        for (int i = 0; i < params->num_buffers; i++) {
            struct pl_buf_d3d12 *buf_p = PL_PRIV(params->buffers[i].buf);
            resources[i] = buf_p->resource;
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE cpu = {0};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle = {0};
    if (range.heap) {
        UINT increment = ID3D12Device_GetDescriptorHandleIncrementSize(
            p->dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        cpu = pl_d3d12_cpu_heap_start(range.heap);
        cpu.ptr += (SIZE_T) range.start * increment;
        gpu_handle = pl_d3d12_gpu_heap_start(range.heap);
        gpu_handle.ptr += (UINT64) range.start * increment;
    }

    if (params->timer)
        pl_d3d12_timer_start(gpu, params->timer);
    bool ok = params->callback(params->priv, cmd, resources, range.heap,
                               cpu, gpu_handle);
    if (params->timer)
        pl_d3d12_timer_end(gpu, params->timer);
    // The transitions only cover buffers that were in a different state
    for (int i = 0; i < params->num_buffers; i++) {
        struct pl_buf_d3d12 *buf_p = PL_PRIV(params->buffers[i].buf);
        buf_p->last_use = pl_d3d12_pending_fence(gpu);
    }
    pl_free(resources);
    return ok && !ctx->is_failed;
}

static bool init_views(pl_gpu gpu, pl_buf buf)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct pl_buf_d3d12 *buf_p = PL_PRIV(buf);
    bool need_srv = (buf->params.uniform && buf->params.format) ||
                    buf->params.storable;
    bool need_uav = buf->params.storable;
    if (!need_srv && !need_uav)
        return true;

    if (!pl_d3d12_view_heap_acquire(gpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                    need_srv + need_uav, &buf_p->view_heap))
        return false;

    UINT inc = ID3D12Device_GetDescriptorHandleIncrementSize(
        p->dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE handle =
        pl_d3d12_cpu_heap_start(buf_p->view_heap);

    if (need_srv) {
        buf_p->srv = handle;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv = {
            .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            .ViewDimension = D3D12_SRV_DIMENSION_BUFFER,
            .Format = buf->params.format ? pl_fmt_to_d3d12(buf->params.format)
                                         : DXGI_FORMAT_R32_TYPELESS,
            .Buffer = {
                .FirstElement = 0,
                .NumElements = buf->params.format
                    ? (UINT) (buf_p->alloc_size / buf->params.format->texel_size)
                    : (UINT) (buf_p->alloc_size / 4),
                .Flags = buf->params.format ? D3D12_BUFFER_SRV_FLAG_NONE
                                            : D3D12_BUFFER_SRV_FLAG_RAW,
            },
        };
        ID3D12Device_CreateShaderResourceView(p->dev, buf_p->resource, &srv,
                                               buf_p->srv);
        buf_p->has_srv = true;
        handle.ptr += inc;
    }

    if (need_uav) {
        buf_p->uav = handle;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {
            .ViewDimension = D3D12_UAV_DIMENSION_BUFFER,
            .Format = buf->params.format ? pl_fmt_to_d3d12(buf->params.format)
                                         : DXGI_FORMAT_R32_TYPELESS,
            .Buffer = {
                .FirstElement = 0,
                .NumElements = buf->params.format
                    ? (UINT) (buf_p->alloc_size / buf->params.format->texel_size)
                    : (UINT) (buf_p->alloc_size / 4),
                .Flags = buf->params.format ? D3D12_BUFFER_UAV_FLAG_NONE
                                            : D3D12_BUFFER_UAV_FLAG_RAW,
            },
        };
        ID3D12Device_CreateUnorderedAccessView(p->dev, buf_p->resource, NULL,
                                               &uav, buf_p->uav);
        buf_p->has_uav = true;
    }

    return true;
}

void pl_d3d12_buf_destroy(pl_gpu gpu, pl_buf buf)
{
    if (!buf)
        return;
    struct pl_buf_d3d12 *buf_p = PL_PRIV(buf);
    if (buf_p->map && buf_p->resource)
        ID3D12Resource_Unmap(buf_p->resource, 0, NULL);
    pl_d3d12_view_heap_release(gpu, buf_p->view_heap);
    pl_d3d12_defer_release(gpu, (IUnknown *) buf_p->readback);
    pl_d3d12_defer_release(gpu, (IUnknown *) buf_p->resource);
    pl_free((void *) buf);
}

pl_buf pl_d3d12_buf_create(pl_gpu gpu, const struct pl_buf_params *params)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    struct pl_buf_t *buf = pl_zalloc_obj(NULL, buf, struct pl_buf_d3d12);
    buf->params = *params;
    buf->params.initial_data = NULL;
    struct pl_buf_d3d12 *buf_p = PL_PRIV(buf);

    // Storable buffers live in a DEFAULT heap and cannot be persistently
    // mapped. Clear the advertised flag in that case, so `buf->params
    // .host_mapped` stays consistent with `buf->data` instead of promising a
    // mapping that was never made.
    bool mapped = params->host_mapped && !params->storable;
    if (params->host_mapped && !mapped) {
        PL_DEBUG(gpu, "Ignoring host_mapped on a storable D3D12 buffer");
        buf->params.host_mapped = false;
    }
    size_t alignment = params->uniform && !params->format
                     ? D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT : 4;
    buf_p->alloc_size = PL_ALIGN2(params->size, alignment);

    D3D12_HEAP_PROPERTIES heap = {
        .Type = mapped ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT,
    };
    D3D12_RESOURCE_DESC desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
        .Width = buf_p->alloc_size,
        .Height = 1,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        .Flags = params->storable ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                                  : D3D12_RESOURCE_FLAG_NONE,
    };
    buf_p->state = mapped ? D3D12_RESOURCE_STATE_GENERIC_READ
                          : D3D12_RESOURCE_STATE_COMMON;
    D3D12(ID3D12Device_CreateCommittedResource(p->dev, &heap,
        D3D12_HEAP_FLAG_NONE, &desc, buf_p->state, NULL,
        &IID_ID3D12Resource, (void **) &buf_p->resource));
    buf_p->gpu_address = ID3D12Resource_GetGPUVirtualAddress(buf_p->resource);

    if (mapped) {
        D3D12_RANGE empty = {0};
        D3D12(ID3D12Resource_Map(buf_p->resource, 0, &empty,
                                 (void **) &buf_p->map));
        buf->data = buf_p->map;
    }

    if (!init_views(gpu, buf))
        goto error;

    if (params->initial_data) {
        if (buf_p->map) {
            memcpy(buf_p->map, params->initial_data, params->size);
        } else {
            pl_d3d12_buf_write(gpu, buf, 0, params->initial_data, params->size);
        }
    }

    return buf;

error:
    pl_d3d12_buf_destroy(gpu, buf);
    return NULL;
}

void pl_d3d12_buf_write(pl_gpu gpu, pl_buf buf, size_t offset,
                        const void *data, size_t size)
{
    struct pl_buf_d3d12 *buf_p = PL_PRIV(buf);
    if (buf_p->map) {
        if (buf_p->last_use)
            pl_d3d12_wait_fence(gpu, buf_p->last_use);
        memcpy(buf_p->map + offset, data, size);
        return;
    }

    ID3D12Resource *upload;
    size_t upload_offset;
    if (!pl_d3d12_stream_upload(gpu, data, size, 4, &upload, &upload_offset))
        return;
    pl_d3d12_transition_buf(gpu, buf, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(gpu);
    if (!cmd)
        return;
    ID3D12GraphicsCommandList_CopyBufferRegion(cmd, buf_p->resource, offset,
                                               upload, upload_offset, size);
    buf_p->last_use = pl_d3d12_pending_fence(gpu);
}

static bool ensure_readback(pl_gpu gpu, pl_buf buf)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    struct pl_buf_d3d12 *buf_p = PL_PRIV(buf);
    if (buf_p->readback)
        return true;

    D3D12_HEAP_PROPERTIES heap = { .Type = D3D12_HEAP_TYPE_READBACK };
    D3D12_RESOURCE_DESC desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
        .Width = buf_p->alloc_size,
        .Height = 1,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
    };
    D3D12(ID3D12Device_CreateCommittedResource(p->dev, &heap,
        D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
        &IID_ID3D12Resource, (void **) &buf_p->readback));
    return true;

error:
    return false;
}

// Record a copy of the given range into the CPU-visible readback resource
static bool stage_readback(pl_gpu gpu, pl_buf buf, size_t offset, size_t size)
{
    struct pl_buf_d3d12 *buf_p = PL_PRIV(buf);
    if (!ensure_readback(gpu, buf))
        return false;

    pl_d3d12_transition_buf(gpu, buf, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(gpu);
    if (!cmd)
        return false;
    ID3D12GraphicsCommandList_CopyBufferRegion(cmd, buf_p->readback, offset,
                                               buf_p->resource, offset, size);
    buf_p->last_use = buf_p->readback_fence = pl_d3d12_pending_fence(gpu);
    buf_p->readback_valid = offset == 0 && size >= buf->params.size;
    return true;
}

bool pl_d3d12_buf_read(pl_gpu gpu, pl_buf buf, size_t offset, void *dest,
                       size_t size)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct pl_buf_d3d12 *buf_p = PL_PRIV(buf);
    if (buf_p->map) {
        if (buf_p->last_use)
            pl_d3d12_wait_fence(gpu, buf_p->last_use);
        memcpy(dest, buf_p->map + offset, size);
        return true;
    }

    // A preceding `pl_buf_poll` already staged the contents. Waiting for that
    // copy is free once the poll reported the buffer as idle, whereas a new
    // copy would queue up behind everything submitted in the meantime.
    if (!buf_p->readback_valid && !stage_readback(gpu, buf, offset, size))
        return false;
    // Leave an unrelated command list that is being recorded alone
    if (buf_p->readback_fence > p->last_submit)
        pl_d3d12_cmd_submit(gpu);
    pl_d3d12_wait_fence(gpu, buf_p->readback_fence);

    void *map = NULL;
    D3D12_RANGE range = { offset, offset + size };
    HRESULT hr = ID3D12Resource_Map(buf_p->readback, 0, &range, &map);
    if (FAILED(hr))
        return false;
    memcpy(dest, (uint8_t *) map + offset, size);
    D3D12_RANGE empty = {0};
    ID3D12Resource_Unmap(buf_p->readback, 0, &empty);
    return true;
}

void pl_d3d12_buf_copy(pl_gpu gpu, pl_buf dst, size_t dst_offset, pl_buf src,
                       size_t src_offset, size_t size)
{
    struct pl_buf_d3d12 *src_p = PL_PRIV(src);
    struct pl_buf_d3d12 *dst_p = PL_PRIV(dst);
    if (dst_p->map) {
        if (dst_p->last_use)
            pl_d3d12_wait_fence(gpu, dst_p->last_use);
        if (src_p->map) {
            if (src_p->last_use)
                pl_d3d12_wait_fence(gpu, src_p->last_use);
            memcpy(dst_p->map + dst_offset, src_p->map + src_offset, size);
        } else {
            pl_d3d12_buf_read(gpu, src, src_offset,
                              dst_p->map + dst_offset, size);
        }
        return;
    }
    if (src_p->map) {
        if (src_p->last_use)
            pl_d3d12_wait_fence(gpu, src_p->last_use);
        pl_d3d12_buf_write(gpu, dst, dst_offset,
                           src_p->map + src_offset, size);
        return;
    }

    pl_d3d12_transition_buf(gpu, src, D3D12_RESOURCE_STATE_COPY_SOURCE);
    pl_d3d12_transition_buf(gpu, dst, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(gpu);
    if (!cmd)
        return;
    ID3D12GraphicsCommandList_CopyBufferRegion(cmd, dst_p->resource, dst_offset,
                                               src_p->resource, src_offset, size);
    src_p->last_use = dst_p->last_use = pl_d3d12_pending_fence(gpu);
}

bool pl_d3d12_buf_poll(pl_gpu gpu, pl_buf buf, uint64_t timeout)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct pl_buf_d3d12 *buf_p = PL_PRIV(buf);
    if (!buf_p->last_use)
        return false;

    // Reading back a buffer that lives in a DEFAULT heap requires a GPU copy.
    // Make it part of what is being polled for: otherwise the poll reports the
    // buffer as idle, and the following `pl_buf_read` then blocks on its copy
    // getting through all of the work submitted since. If staging fails, still
    // poll the buffer's existing fence so we never claim an in-flight buffer is
    // idle.
    if (buf->params.host_readable && !buf_p->map && !buf_p->readback_valid)
        stage_readback(gpu, buf, 0, buf->params.size);

    // Only submit if this buffer actually has work in the open command list;
    // avoid splitting unrelated command lists on already-submitted buffers.
    if (buf_p->last_use > p->last_submit)
        pl_d3d12_cmd_submit(gpu);
    return !pl_d3d12_poll_fence(gpu, buf_p->last_use, timeout);
}
