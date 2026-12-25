#include "gpu_tests.h"
#include "d3d12/gpu.h"

#include <libplacebo/d3d12.h>

static LRESULT CALLBACK test_window_proc(HWND window, UINT message,
                                         WPARAM wparam, LPARAM lparam)
{
    return DefWindowProcW(window, message, wparam, lparam);
}

static void present_and_check_color_space(pl_swapchain sw,
                                          const struct pl_color_space *hint,
                                          DXGI_FORMAT expected_format,
                                          DXGI_COLOR_SPACE_TYPE expected_csp,
                                          bool allow_sdr_fallback)
{
    pl_swapchain_colorspace_hint(sw, hint);
    struct pl_swapchain_frame frame;
    REQUIRE(pl_swapchain_start_frame(sw, &frame));
    pl_tex_clear(sw->gpu, frame.fbo, (float[4]) { 0.1f, 0.2f, 0.3f, 1.0f });

    IDXGISwapChain3 *dxgi = pl_d3d12_swapchain_unwrap(sw);
    REQUIRE(dxgi);
    DXGI_SWAP_CHAIN_DESC1 desc;
    REQUIRE(SUCCEEDED(IDXGISwapChain3_GetDesc1(dxgi, &desc)));
    bool expected_output =
        (expected_csp == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 &&
         frame.color_space.transfer == PL_COLOR_TRC_PQ) ||
        (expected_csp == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 &&
         frame.color_space.transfer == PL_COLOR_TRC_SCRGB) ||
        (expected_csp == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 &&
         frame.color_space.transfer == PL_COLOR_TRC_SRGB);
    if (expected_output) {
        REQUIRE(desc.Format == expected_format);
    } else {
        REQUIRE(allow_sdr_fallback);
        REQUIRE(frame.color_space.transfer == PL_COLOR_TRC_SRGB);
    }
    IDXGISwapChain3_Release(dxgi);

    REQUIRE(pl_swapchain_submit_frame(sw));
    pl_swapchain_swap_buffers(sw);
}

// Hold back the queue with a fence that only the test signals, so that whether
// a frame is finished does not depend on timing.
static void frame_done_test(pl_d3d12 d3d12, pl_swapchain sw)
{
    REQUIRE(pl_d3d12_swapchain_frame_done(sw, 0, UINT64_MAX));
    REQUIRE(pl_d3d12_swapchain_frame_done(sw, 1000, 0)); // not tracked
    REQUIRE(pl_d3d12_swapchain_frame_done(sw, -1, 0));
    pl_gpu_finish(sw->gpu);
    REQUIRE(pl_d3d12_idle(d3d12));

    ID3D12Fence *gate = NULL;
    REQUIRE(SUCCEEDED(ID3D12Device_CreateFence(d3d12->device, 0,
        D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **) &gate)));
    REQUIRE(SUCCEEDED(ID3D12CommandQueue_Wait(d3d12->queue, gate, 1)));

    struct pl_swapchain_frame frame;
    REQUIRE(pl_swapchain_start_frame(sw, &frame));
    pl_tex_clear(sw->gpu, frame.fbo, (float[4]) { 0.1f, 0.2f, 0.3f, 1.0f });
    REQUIRE(pl_swapchain_submit_frame(sw));
    REQUIRE(!pl_d3d12_swapchain_frame_done(sw, 0, 0));
    REQUIRE(!pl_d3d12_swapchain_frame_done(sw, 0, 2000000));
    REQUIRE(!pl_d3d12_idle(d3d12));
    REQUIRE(pl_d3d12_swapchain_frame_done(sw, 1, 0));

    REQUIRE(SUCCEEDED(ID3D12Fence_Signal(gate, 1)));
    REQUIRE(pl_d3d12_swapchain_frame_done(sw, 0, UINT64_MAX));
    REQUIRE(pl_d3d12_swapchain_frame_done(sw, 0, 0));
    pl_swapchain_swap_buffers(sw);
    ID3D12Fence_Release(gate);
}

static void swapchain_test(pl_d3d12 d3d12)
{
    HINSTANCE instance = GetModuleHandleW(NULL);
    const wchar_t *class_name = L"libplacebo-d3d12-test";
    WNDCLASSW window_class = {
        .lpfnWndProc = test_window_proc,
        .hInstance = instance,
        .lpszClassName = class_name,
    };
    RegisterClassW(&window_class);
    HWND window = CreateWindowExW(0, class_name, L"libplacebo D3D12 test",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 96, 96,
        NULL, NULL, instance, NULL);
    REQUIRE(window);

    pl_swapchain sw = pl_d3d12_create_swapchain(d3d12,
        pl_d3d12_swapchain_params(
            .window = window,
            .width = 64,
            .height = 64,
            .sync_interval = 0,
            .allow_tearing = true));
    REQUIRE(sw);
    REQUIRE(pl_swapchain_latency(sw) >= 1);

    IDXGISwapChain3 *dxgi = pl_d3d12_swapchain_unwrap(sw);
    REQUIRE(dxgi);
    DXGI_SWAP_CHAIN_DESC1 desc;
    REQUIRE(SUCCEEDED(IDXGISwapChain3_GetDesc1(dxgi, &desc)));
    REQUIRE(desc.Width == 64 && desc.Height == 64);
    REQUIRE(desc.Scaling == DXGI_SCALING_NONE);
    IDXGISwapChain3_Release(dxgi);

    int width = 64, height = 64;
    REQUIRE(pl_swapchain_resize(sw, &width, &height));
    REQUIRE(width == 64 && height == 64);
    for (int i = 0; i < 4; i++) {
        struct pl_swapchain_frame frame;
        REQUIRE(pl_swapchain_start_frame(sw, &frame));
        pl_tex_clear(sw->gpu, frame.fbo,
                     (float[4]) { i / 4.0f, 0.25f, 0.5f, 1.0f });
        REQUIRE(pl_swapchain_submit_frame(sw));
        pl_swapchain_swap_buffers(sw);
    }
    // Dynamic HDR10+/DV fields must not be mirrored into the swapchain's
    // static output_csp (which would force per-frame DXGI reconfiguration),
    // and HDR metadata must not leak onto SDR BT.2020 outputs.
    struct pl_color_space hdr_dyn = pl_color_space_hdr10;
    hdr_dyn.hdr.max_luma = 1000.0f;
    hdr_dyn.hdr.min_luma = 0.005f;
    hdr_dyn.hdr.max_cll = 800.0f;
    hdr_dyn.hdr.max_fall = 200.0f;
    hdr_dyn.hdr.scene_avg = 123.0f;
    hdr_dyn.hdr.scene_max[0] = 456.0f;
    pl_swapchain_colorspace_hint(sw, &hdr_dyn);
    {
        struct pl_swapchain_frame frame;
        REQUIRE(pl_swapchain_start_frame(sw, &frame));
        REQUIRE(frame.color_space.hdr.scene_avg == 0.0f);
        REQUIRE(frame.color_space.hdr.scene_max[0] == 0.0f);
        pl_tex_clear(sw->gpu, frame.fbo, (float[4]) { 0.1f, 0.2f, 0.3f, 1.0f });
        REQUIRE(pl_swapchain_submit_frame(sw));
        pl_swapchain_swap_buffers(sw);
    }

    struct pl_color_space sdr_wide = {
        .primaries = PL_COLOR_PRIM_BT_2020,
        .transfer = PL_COLOR_TRC_GAMMA22,
        .hdr = { .max_cll = 1000.0f, .max_fall = 400.0f },
    };
    pl_swapchain_colorspace_hint(sw, &sdr_wide);
    {
        struct pl_swapchain_frame frame;
        REQUIRE(pl_swapchain_start_frame(sw, &frame));
        REQUIRE(!pl_color_transfer_is_hdr(frame.color_space.transfer));
        REQUIRE(frame.color_space.hdr.max_cll == 0.0f);
        REQUIRE(frame.color_space.hdr.max_fall == 0.0f);
        pl_tex_clear(sw->gpu, frame.fbo, (float[4]) { 0.1f, 0.2f, 0.3f, 1.0f });
        REQUIRE(pl_swapchain_submit_frame(sw));
        pl_swapchain_swap_buffers(sw);
    }

    frame_done_test(d3d12, sw);

    width = 80;
    height = 48;
    REQUIRE(pl_swapchain_resize(sw, &width, &height));
    REQUIRE(width == 80 && height == 48);
    dxgi = pl_d3d12_swapchain_unwrap(sw);
    REQUIRE(dxgi);
    REQUIRE(SUCCEEDED(IDXGISwapChain3_GetDesc1(dxgi, &desc)));
    REQUIRE(desc.Width == 80 && desc.Height == 48);
    REQUIRE(desc.Scaling == DXGI_SCALING_NONE);
    IDXGISwapChain3_Release(dxgi);
    present_and_check_color_space(sw, &pl_color_space_hdr10,
        DXGI_FORMAT_R10G10B10A2_UNORM,
        DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, true);

    struct pl_color_space scrgb = {
        .primaries = PL_COLOR_PRIM_BT_709,
        .transfer = PL_COLOR_TRC_SCRGB,
        .hdr = pl_color_space_hdr10.hdr,
    };
    present_and_check_color_space(sw, &scrgb,
        DXGI_FORMAT_R16G16B16A16_FLOAT,
        DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, true);

    present_and_check_color_space(sw, &pl_color_space_srgb,
        DXGI_FORMAT_R8G8B8A8_UNORM,
        DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, false);

    pl_swapchain_destroy(&sw);

    // The flag can only be set at creation. If the caller permits tearing it is
    // therefore present even at sync interval 1, which is what allows switching
    // to variable refresh at runtime (see the test above). A caller that does
    // not permit it must never get it.
    sw = pl_d3d12_create_swapchain(d3d12,
        pl_d3d12_swapchain_params(
            .window = window,
            .width = 64,
            .height = 64,
            .sync_interval = 1,
            .allow_tearing = false));
    REQUIRE(sw);
    IDXGISwapChain3 *vsync_dxgi = pl_d3d12_swapchain_unwrap(sw);
    REQUIRE(vsync_dxgi);
    DXGI_SWAP_CHAIN_DESC1 vsync_desc;
    REQUIRE(SUCCEEDED(IDXGISwapChain3_GetDesc1(vsync_dxgi, &vsync_desc)));
    REQUIRE(!(vsync_desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING));
    IDXGISwapChain3_Release(vsync_dxgi);
    struct pl_swapchain_frame vsync_frame;
    REQUIRE(pl_swapchain_start_frame(sw, &vsync_frame));
    pl_tex_clear(sw->gpu, vsync_frame.fbo,
                 (float[4]) { 0.2f, 0.1f, 0.3f, 1.0f });
    REQUIRE(pl_swapchain_submit_frame(sw));
    pl_swapchain_swap_buffers(sw);
    pl_swapchain_destroy(&sw);

    DestroyWindow(window);
    UnregisterClassW(class_name, instance);
}

static void descriptor_arena_test(pl_d3d12 d3d12)
{
    struct d3d12_desc_range first, second, recycled;
    REQUIRE(pl_d3d12_desc_acquire(d3d12->gpu,
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, &first));
    REQUIRE(pl_d3d12_desc_acquire(d3d12->gpu,
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, &second));
    REQUIRE(first.heap == second.heap);
    REQUIRE(first.start == 0);
    REQUIRE(second.start == 16);
    pl_gpu_finish(d3d12->gpu);

    REQUIRE(pl_d3d12_desc_acquire(d3d12->gpu,
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, &recycled));
    REQUIRE(recycled.heap == first.heap);
    REQUIRE(recycled.start == 0);
    pl_gpu_finish(d3d12->gpu);
}

static void streaming_upload_rollover_test(pl_d3d12 d3d12)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(d3d12->gpu);
    ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(d3d12->gpu);
    REQUIRE(cmd);

    const uint32_t data = 0x12345678;
    ID3D12Resource *first, *second;
    size_t first_offset, second_offset;
    REQUIRE(pl_d3d12_stream_upload(d3d12->gpu, &data, sizeof(data), 4,
                                   &first, &first_offset));
    REQUIRE(first_offset < p->upload.size);

    // Force the next allocation onto a fresh upload page while a command
    // list is open. The rollover must neither submit nor close that list.
    int current_cmd = p->current_cmd;
    uint64_t last_submit = p->last_submit;
    p->upload.used = p->upload.size;
    REQUIRE(pl_d3d12_stream_upload(d3d12->gpu, &data, sizeof(data), 4,
                                   &second, &second_offset));
    REQUIRE(second != first);
    REQUIRE(second_offset == 0);
    REQUIRE(p->current_cmd == current_cmd);
    REQUIRE(p->last_submit == last_submit);
    REQUIRE(p->current_cmd >= 0);
    REQUIRE(p->cmds.elem[p->current_cmd].open);

    // This marker is also validated by the D3D12 debug layer. It would emit
    // COMMAND_LIST_CLOSED if rollover invalidated the cached pointer.
    ID3D12GraphicsCommandList_SetMarker(cmd, 0, "post-rollover", 13);
    pl_gpu_finish(d3d12->gpu);
}

// The streaming page must be reused once the GPU has retired everything
// written into it. Without that, `used` only grows and every fill discards
// and reallocates the whole page.
static void streaming_upload_reuse_test(pl_d3d12 d3d12)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(d3d12->gpu);
    const uint32_t data = 0x0badf00d;
    ID3D12Resource *first, *second;
    size_t first_offset, second_offset;

    REQUIRE(pl_d3d12_stream_upload(d3d12->gpu, &data, sizeof(data), 4,
                                   &first, &first_offset));
    // Give the page a fence and let the GPU retire it.
    pl_d3d12_cmd_begin(d3d12->gpu);
    pl_gpu_finish(d3d12->gpu);
    REQUIRE(p->upload.used > 0);

    REQUIRE(pl_d3d12_stream_upload(d3d12->gpu, &data, sizeof(data), 4,
                                   &second, &second_offset));
    REQUIRE(second == first);      // same page, not a fresh allocation
    REQUIRE(second_offset == 0);   // rewound to the start
    pl_gpu_finish(d3d12->gpu);
}

// `p->fence_event` is shared between the blocking wait and the timed
// `*_poll` paths. A poll that times out leaves its registration armed, so a
// later completion signals the auto-reset event with nobody waiting. Neither
// the wait nor a subsequent poll may treat that stale signal as completion.
static void shared_fence_event_test(pl_d3d12 d3d12)
{
    pl_gpu gpu = d3d12->gpu;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);

    pl_buf buf = pl_buf_create(gpu, pl_buf_params(
        .size = 4 * 1024 * 1024,
        .host_writable = true,
        .host_readable = true,
    ));
    REQUIRE(buf);

    uint8_t *scratch = malloc(buf->params.size);
    REQUIRE(scratch);
    memset(scratch, 0xa5, buf->params.size);
    pl_buf_write(gpu, buf, 0, scratch, buf->params.size);

    // Poll with a tiny timeout. Whether or not it happens to complete in
    // time, the registration may outlive the call.
    pl_buf_poll(gpu, buf, 1);

    // Now arm a fresh fence value and wait for it. If the stale registration
    // were trusted, this would return before the GPU actually got there.
    pl_buf_write(gpu, buf, 0, scratch, buf->params.size);
    uint64_t target = pl_d3d12_cmd_submit(gpu);
    pl_d3d12_wait_fence(gpu, target);
    REQUIRE(ID3D12Fence_GetCompletedValue(p->fence) >= target);

    // Same for the poll itself: a "not busy" result must mean the fence value
    // was really reached.
    if (!pl_buf_poll(gpu, buf, 1000000))
        REQUIRE(ID3D12Fence_GetCompletedValue(p->fence) >= target);

    free(scratch);
    pl_buf_destroy(gpu, &buf);
}

// A compute pass using gl_NumWorkGroups gets its values from a constant
// buffer view carved out of the streaming page. A CBV always describes a full
// 256-byte block, so the upload has to reserve that much - otherwise the view
// runs past the end of the page whenever the allocation lands near its end.
static void num_workgroups_page_boundary_test(pl_d3d12 d3d12)
{
    pl_gpu gpu = d3d12->gpu;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);

    // Make sure a page exists, then leave less than one CBV block of room in
    // it and request a num_workgroups-sized upload, exactly as bind_descriptors
    // does.
    const uint32_t seed = 0;
    ID3D12Resource *res;
    size_t offset;
    REQUIRE(pl_d3d12_stream_upload(gpu, &seed, sizeof(seed), 4, &res, &offset));
    REQUIRE(p->upload.resource);

    p->upload.used = p->upload.size - 16;
    const uint32_t groups[D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT /
                          sizeof(uint32_t)] = {1, 1, 1, 0};
    REQUIRE(pl_d3d12_stream_upload(gpu, groups, sizeof(groups),
                                   D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT,
                                   &res, &offset));
    // Whether this rolled over to a new page or not, a whole CBV block must
    // fit inside the resource starting at `offset`.
    REQUIRE(offset + D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT <=
            p->upload.size);
    pl_gpu_finish(gpu);
}

// Reading back a DEFAULT heap buffer needs a GPU copy. Once a poll reports the
// buffer as idle that copy must already be done, so that the read neither
// submits anything nor waits behind work that was submitted in the meantime.
static void polled_readback_test(pl_d3d12 d3d12)
{
    pl_gpu gpu = d3d12->gpu;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);

    uint32_t data[64], out[64] = {0};
    for (int i = 0; i < PL_ARRAY_SIZE(data); i++)
        data[i] = 0x1000 + i;
    pl_buf buf = pl_buf_create(gpu, pl_buf_params(
        .size = sizeof(data),
        .host_writable = true,
        .host_readable = true,
        .storable = true,
        .initial_data = data,
    ));
    REQUIRE(buf);
    struct pl_buf_d3d12 *buf_p = PL_PRIV(buf);
    REQUIRE(!pl_buf_poll(gpu, buf, UINT64_MAX));
    REQUIRE(buf_p->readback_valid);

    REQUIRE(pl_d3d12_cmd_begin(gpu));
    pl_d3d12_cmd_submit(gpu);
    ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(gpu);
    uint64_t last_submit = p->last_submit;
    REQUIRE(cmd);
    REQUIRE(pl_buf_read(gpu, buf, 0, out, sizeof(out)));
    REQUIRE(p->last_submit == last_submit);
    REQUIRE(pl_d3d12_cmd_begin(gpu) == cmd);
    REQUIRE_MEMEQ(out, data, sizeof(data));

    // Any later write has to invalidate the staged contents
    for (int i = 0; i < PL_ARRAY_SIZE(data); i++)
        data[i] = 0x2000 + i;
    pl_buf_write(gpu, buf, 0, data, sizeof(data));
    REQUIRE(!buf_p->readback_valid);
    REQUIRE(pl_buf_read(gpu, buf, 0, out, sizeof(out)));
    REQUIRE_MEMEQ(out, data, sizeof(data));

    // A partial read only stages the range it needs
    pl_buf_write(gpu, buf, 0, data, sizeof(data));
    REQUIRE(pl_buf_read(gpu, buf, 4 * sizeof(data[0]), out, sizeof(data[0])));
    REQUIRE(out[0] == data[4]);
    REQUIRE(!buf_p->readback_valid);
    REQUIRE(pl_buf_read(gpu, buf, 0, out, sizeof(out)));
    REQUIRE_MEMEQ(out, data, sizeof(data));

    // Copying from a GPU-written mapped (READBACK) buffer into a DEFAULT
    // buffer must wait for the GPU write before reading src_p->map.
    pl_fmt rfmt = pl_find_fmt(gpu, PL_FMT_UINT, 1, 32, 32,
                              PL_FMT_CAP_HOST_READABLE);
    if (rfmt) {
        uint32_t tex_data[64];
        for (int i = 0; i < 64; i++)
            tex_data[i] = 0x3000 + i;
        pl_tex tex = pl_tex_create(gpu, pl_tex_params(
            .w = 64, .h = 1, .format = rfmt, .host_readable = true,
            .initial_data = tex_data,
        ));
        pl_buf rb = pl_buf_create(gpu, pl_buf_params(
            .size = sizeof(tex_data),
            .host_readable = true,
        ));
        REQUIRE(tex && rb);
        REQUIRE(pl_tex_download(gpu, pl_tex_transfer_params(
            .tex = tex, .buf = rb, .row_pitch = sizeof(tex_data),
        )));
        // No pl_gpu_finish() here: pl_buf_copy must wait for the download.
        pl_buf_copy(gpu, buf, 0, rb, 0, sizeof(tex_data));
        REQUIRE(pl_buf_read(gpu, buf, 0, out, sizeof(out)));
        REQUIRE_MEMEQ(out, tex_data, sizeof(tex_data));
        pl_buf_destroy(gpu, &rb);
        pl_tex_destroy(gpu, &tex);
    }

    pl_buf_destroy(gpu, &buf);
    pl_gpu_finish(gpu);
}

struct reentrant_callback {
    pl_gpu gpu;
    pl_buf buf;
    int calls;
};

static void reentrant_callback(void *priv)
{
    struct reentrant_callback *cb = priv;
    cb->calls++;
    pl_buf_destroy(cb->gpu, &cb->buf);
    pl_d3d12_poll(cb->gpu);
}

// Nothing that merely observes or frees resources may submit the command list
// that is being recorded: that would fragment the frame's work into one
// submission per pass, and close the list underneath whoever is recording.
static void no_implicit_submit_test(pl_d3d12 d3d12)
{
    pl_gpu gpu = d3d12->gpu;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);

    struct reentrant_callback cb = { .gpu = gpu };
    cb.buf = pl_buf_create(gpu, pl_buf_params(
        .size = 256, .host_writable = true, .storable = true));
    pl_buf victim = pl_buf_create(gpu, pl_buf_params(
        .size = 256, .host_writable = true, .storable = true));
    pl_timer timer = pl_timer_create(gpu);
    REQUIRE(cb.buf && victim);

    REQUIRE(pl_d3d12_cmd_begin(gpu));
    pl_d3d12_schedule_callback_pending(gpu, reentrant_callback, &cb);
    uint64_t fence = pl_d3d12_cmd_submit(gpu);
    while (ID3D12Fence_GetCompletedValue(p->fence) < fence)
        Sleep(0);
    REQUIRE(!cb.calls);

    // Runs the callback above, before handing out the new list
    ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(gpu);
    REQUIRE(cmd);
    REQUIRE(cb.calls == 1);
    REQUIRE(!cb.buf);

    if (timer) {
        pl_d3d12_timer_start(gpu, timer);
        pl_d3d12_timer_end(gpu, timer);
        REQUIRE(pl_timer_query(gpu, timer) == 0);
    }
    // Polling an already-submitted buffer or texture must not split an
    // unrelated open command list.
    pl_buf polled_buf = pl_buf_create(gpu, pl_buf_params(
        .size = 256, .host_writable = true, .host_readable = true));
    pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, PL_FMT_CAP_SAMPLEABLE);
    pl_tex polled_tex = fmt ? pl_tex_create(gpu, pl_tex_params(
        .w = 4, .h = 4, .format = fmt, .host_writable = true)) : NULL;
    REQUIRE(polled_buf && polled_tex);
    static uint8_t zero[256] = {0};
    pl_buf_write(gpu, polled_buf, 0, zero, sizeof(zero));
    REQUIRE(pl_tex_upload(gpu, pl_tex_transfer_params(
        .tex = polled_tex, .ptr = zero)));
    // Submit and stage readback for polled_buf before opening the unrelated list
    pl_buf_poll(gpu, polled_buf, UINT64_MAX);
    pl_tex_poll(gpu, polled_tex, UINT64_MAX);
    uint64_t pre_poll_fence = p->last_submit;

    cmd = pl_d3d12_cmd_begin(gpu);
    REQUIRE(cmd);
    REQUIRE(!pl_buf_poll(gpu, polled_buf, 0));
    REQUIRE(!pl_tex_poll(gpu, polled_tex, 0));
    pl_buf_destroy(gpu, &victim);
    REQUIRE(p->last_submit == pre_poll_fence);
    REQUIRE(pl_d3d12_cmd_begin(gpu) == cmd);
    pl_gpu_finish(gpu);
    if (timer)
        pl_timer_query(gpu, timer);
    pl_tex_destroy(gpu, &polled_tex);
    pl_buf_destroy(gpu, &polled_buf);
    pl_timer_destroy(gpu, &timer);
}

// Waiting on a host-mapped buffer that was bound in the currently open command
// list must submit the open list instead of deadlocking on an unsubmitted fence.
static void mapped_buf_open_cmd_write_test(pl_d3d12 d3d12)
{
    pl_gpu gpu = d3d12->gpu;
    pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, PL_FMT_CAP_SAMPLEABLE);
    REQUIRE(fmt);
    pl_tex tex = pl_tex_create(gpu, pl_tex_params(
        .w = 4, .h = 4, .format = fmt, .host_writable = true, .host_readable = true));
    REQUIRE(tex);

    const size_t pitch = PL_ALIGN2(4 * 4, gpu->limits.align_tex_xfer_pitch);
    const size_t buf_size = pitch * 4;
    pl_buf mapped = pl_buf_create(gpu, pl_buf_params(
        .size = buf_size,
        .host_mapped = true,
        .host_writable = true,
        .host_readable = true));
    REQUIRE(mapped && mapped->data);

    uint8_t *pat1 = pl_alloc(NULL, buf_size);
    uint8_t *pat2 = pl_alloc(NULL, buf_size);
    memset(pat1, 0x3A, buf_size);
    memset(pat2, 0xC5, buf_size);
    memcpy(mapped->data, pat1, buf_size);

    // Records CopyTextureRegion from `mapped` on the open command list without
    // submitting; mapped->last_use now points to `next_fence + 1`.
    REQUIRE(pl_tex_upload(gpu, pl_tex_transfer_params(
        .tex = tex, .buf = mapped, .row_pitch = pitch)));
    // Writing `mapped` must auto-submit and wait rather than deadlocking.
    pl_buf_write(gpu, mapped, 0, pat2, buf_size);

    uint8_t got[4 * 4 * 4] = {0};
    REQUIRE(pl_tex_download(gpu, pl_tex_transfer_params(
        .tex = tex, .ptr = got)));
    for (size_t i = 0; i < sizeof(got); i++)
        REQUIRE(got[i] == 0x3A);
    REQUIRE(memcmp(mapped->data, pat2, buf_size) == 0);

    pl_free(pat1);
    pl_free(pat2);
    pl_buf_destroy(gpu, &mapped);
    pl_tex_destroy(gpu, &tex);
}

struct dl_cb_ctx {
    int calls;
};

static void dl_done_cb(void *priv)
{
    struct dl_cb_ctx *ctx = priv;
    ctx->calls++;
}

// Downloading a texture into a persistently host-mapped (UPLOAD heap) buffer
// must stage through a READBACK resource so D3D12 does not illegally issue
// CopyTextureRegion into an UPLOAD heap resource.
static void mapped_buf_tex_download_test(pl_d3d12 d3d12)
{
    pl_gpu gpu = d3d12->gpu;
    pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, PL_FMT_CAP_SAMPLEABLE);
    REQUIRE(fmt);
    pl_tex tex = pl_tex_create(gpu, pl_tex_params(
        .w = 8, .h = 4, .format = fmt, .host_writable = true, .host_readable = true));
    REQUIRE(tex);

    uint8_t src[8 * 4 * 4];
    for (size_t i = 0; i < sizeof(src); i++)
        src[i] = (uint8_t) ((i * 37 + 11) & 0xFF);
    REQUIRE(pl_tex_upload(gpu, pl_tex_transfer_params(
        .tex = tex, .ptr = src)));

    const size_t pitch = PL_ALIGN2(8 * 4, gpu->limits.align_tex_xfer_pitch);
    const size_t offset = gpu->limits.align_tex_xfer_offset;
    pl_buf mapped = pl_buf_create(gpu, pl_buf_params(
        .size = offset + pitch * 4,
        .host_mapped = true,
        .host_readable = true));
    REQUIRE(mapped && mapped->data);
    memset(mapped->data, 0, mapped->params.size);

    // Synchronous path
    REQUIRE(pl_tex_download(gpu, pl_tex_transfer_params(
        .tex = tex, .buf = mapped, .buf_offset = offset, .row_pitch = pitch)));
    for (int y = 0; y < 4; y++) {
        REQUIRE(memcmp(mapped->data + offset + y * pitch,
                       src + y * 8 * 4, 8 * 4) == 0);
    }

    // Async callback path
    memset(mapped->data, 0, mapped->params.size);
    struct dl_cb_ctx cb = {0};
    REQUIRE(pl_tex_download(gpu, pl_tex_transfer_params(
        .tex = tex, .buf = mapped, .buf_offset = offset, .row_pitch = pitch,
        .callback = dl_done_cb, .priv = &cb)));
    pl_gpu_finish(gpu);
    REQUIRE(cb.calls == 1);
    for (int y = 0; y < 4; y++) {
        REQUIRE(memcmp(mapped->data + offset + y * pitch,
                       src + y * 8 * 4, 8 * 4) == 0);
    }

    pl_buf_destroy(gpu, &mapped);
    pl_tex_destroy(gpu, &tex);
}

// Holding multiple planes with `defer_submit = true` on all but the last plane
// batches all transitions into a single queue submission.
static void batched_hold_test(pl_d3d12 d3d12)
{
    pl_gpu gpu = d3d12->gpu;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    ID3D12Resource *video = NULL;
    ID3D12Fence *fence = NULL;
    D3D12_HEAP_PROPERTIES heap = { .Type = D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Width = 64,
        .Height = 64,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .Format = DXGI_FORMAT_NV12,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
    };
    HRESULT hr = ID3D12Device_CreateCommittedResource(d3d12->device, &heap,
        D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, NULL,
        &IID_ID3D12Resource, (void **) &video);
    if (FAILED(hr))
        return;
    REQUIRE(SUCCEEDED(ID3D12Device_CreateFence(d3d12->device, 0,
        D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **) &fence)));

    pl_tex y = pl_d3d12_wrap(gpu, pl_d3d12_wrap_params(
        .resource = video, .format = DXGI_FORMAT_R8_UNORM,
        .width = 64, .height = 64, .plane_slice = 0));
    pl_tex uv = pl_d3d12_wrap(gpu, pl_d3d12_wrap_params(
        .resource = video, .format = DXGI_FORMAT_R8G8_UNORM,
        .width = 32, .height = 32, .plane_slice = 1));
    REQUIRE(y && uv);

    pl_d3d12_release_ex(gpu, pl_d3d12_release_params(
        .tex = y, .state = D3D12_RESOURCE_STATE_COMMON));
    pl_d3d12_release_ex(gpu, pl_d3d12_release_params(
        .tex = uv, .state = D3D12_RESOURCE_STATE_COMMON));
    REQUIRE(pl_d3d12_transition_tex(gpu, y, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
    REQUIRE(pl_d3d12_transition_tex(gpu, uv, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
    pl_gpu_finish(gpu);

    uint64_t before = p->last_submit;
    REQUIRE(pl_d3d12_hold_ex(gpu, pl_d3d12_hold_params(
        .tex = y, .state = D3D12_RESOURCE_STATE_COMMON,
        .defer_submit = true)));
    REQUIRE(p->last_submit == before);
    REQUIRE(pl_d3d12_hold_ex(gpu, pl_d3d12_hold_params(
        .tex = uv, .state = D3D12_RESOURCE_STATE_COMMON,
        .signal = { fence, 1 })));
    REQUIRE(p->last_submit == before + 1);
    pl_gpu_finish(gpu);
    REQUIRE(ID3D12Fence_GetCompletedValue(fence) >= 1);

    pl_tex_destroy(gpu, &uv);
    pl_tex_destroy(gpu, &y);
    ID3D12Fence_Release(fence);
    ID3D12Resource_Release(video);
}

// The upload pages of large transfers are recycled instead of reallocated
static void upload_page_recycle_test(pl_d3d12 d3d12)
{
    pl_gpu gpu = d3d12->gpu;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    pl_gpu_finish(gpu);

    const size_t size = 6u << 20; // more than half a page
    uint8_t *map;
    ID3D12Resource *pages[16], *page;
    int num_pages = 0;
    size_t offset;
    for (int i = 0; i < PL_ARRAY_SIZE(pages); i++) {
        REQUIRE(pl_d3d12_cmd_begin(gpu)); // rules out rewinding the page
        REQUIRE(pl_d3d12_stream_alloc(gpu, size, 4, &map, &page, &offset));
        REQUIRE(offset + size <= p->upload.size);
        memset(map, i, size);
        pl_gpu_finish(gpu);

        bool known = false;
        for (int n = 0; n < num_pages; n++)
            known |= pages[n] == page;
        if (!known)
            pages[num_pages++] = page;
    }
    // At most the current page plus the bounded pool of retired ones
    REQUIRE(num_pages <= 5);
    REQUIRE(p->upload_retired.num <= 4);
}

static void fence_interop_format(pl_d3d12 d3d12, DXGI_FORMAT resource_format,
                                 DXGI_FORMAT plane0, DXGI_FORMAT plane1)
{
    ID3D12Resource *video = NULL;
    ID3D12Fence *fence = NULL;
    D3D12_HEAP_PROPERTIES heap = { .Type = D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Width = 64,
        .Height = 64,
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .Format = resource_format,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
    };
    HRESULT hr = ID3D12Device_CreateCommittedResource(d3d12->device, &heap,
        D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, NULL,
        &IID_ID3D12Resource, (void **) &video);
    if (FAILED(hr)) {
        printf("D3D12 video format %d is unavailable, skipping interop test\n",
               resource_format);
        return;
    }
    REQUIRE(SUCCEEDED(ID3D12Device_CreateFence(d3d12->device, 0,
        D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **) &fence)));

    pl_tex y = pl_d3d12_wrap(d3d12->gpu, pl_d3d12_wrap_params(
        .resource = video, .format = plane0,
        .width = 64, .height = 64, .plane_slice = 0));
    pl_tex uv = pl_d3d12_wrap(d3d12->gpu, pl_d3d12_wrap_params(
        .resource = video, .format = plane1,
        .width = 32, .height = 32, .plane_slice = 1));
    REQUIRE(y && uv);
    REQUIRE(SUCCEEDED(ID3D12CommandQueue_Signal(d3d12->queue, fence, 1)));
    pl_d3d12_release_ex(d3d12->gpu, pl_d3d12_release_params(
        .tex = y, .state = D3D12_RESOURCE_STATE_COMMON,
        .wait = { fence, 1 }));
    pl_d3d12_release_ex(d3d12->gpu, pl_d3d12_release_params(
        .tex = uv, .state = D3D12_RESOURCE_STATE_COMMON,
        .wait = { fence, 1 }));
    REQUIRE(pl_d3d12_hold_ex(d3d12->gpu, pl_d3d12_hold_params(
        .tex = y, .state = D3D12_RESOURCE_STATE_COMMON,
        .signal = { fence, 2 })));
    REQUIRE(pl_d3d12_hold_ex(d3d12->gpu, pl_d3d12_hold_params(
        .tex = uv, .state = D3D12_RESOURCE_STATE_COMMON,
        .signal = { fence, 3 })));
    pl_gpu_finish(d3d12->gpu);
    REQUIRE(ID3D12Fence_GetCompletedValue(fence) >= 3);

    pl_tex_destroy(d3d12->gpu, &uv);
    pl_tex_destroy(d3d12->gpu, &y);
    ID3D12Fence_Release(fence);
    ID3D12Resource_Release(video);
}

static void fence_interop_test(pl_d3d12 d3d12)
{
    fence_interop_format(d3d12, DXGI_FORMAT_NV12,
                         DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8G8_UNORM);
    fence_interop_format(d3d12, DXGI_FORMAT_P010,
                         DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16G16_UNORM);
    // FFmpeg exposes 12-bit 4:2:0 surfaces through DXGI P016. The plane view
    // formats are identical to P010, but the resource format still needs its
    // own wrap/state/fence coverage.
    fence_interop_format(d3d12, DXGI_FORMAT_P016,
                         DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16G16_UNORM);
}

static void array_interop_test(pl_d3d12 d3d12)
{
    ID3D12Resource *video = NULL;
    D3D12_HEAP_PROPERTIES heap = { .Type = D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC desc = {
        .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        .Width = 64,
        .Height = 64,
        .DepthOrArraySize = 2,
        .MipLevels = 1,
        .Format = DXGI_FORMAT_NV12,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
    };
    HRESULT hr = ID3D12Device_CreateCommittedResource(d3d12->device, &heap,
        D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, NULL,
        &IID_ID3D12Resource, (void **) &video);
    if (FAILED(hr)) {
        printf("D3D12 NV12 arrays are unavailable, skipping array interop test\n");
        return;
    }

    pl_tex y = pl_d3d12_wrap(d3d12->gpu, pl_d3d12_wrap_params(
        .resource = video, .format = DXGI_FORMAT_R8_UNORM,
        .width = 64, .height = 64, .array_slice = 1, .plane_slice = 0));
    pl_tex uv = pl_d3d12_wrap(d3d12->gpu, pl_d3d12_wrap_params(
        .resource = video, .format = DXGI_FORMAT_R8G8_UNORM,
        .width = 32, .height = 32, .array_slice = 1, .plane_slice = 1));
    REQUIRE(y && uv);

    unsigned subresource = UINT_MAX;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    REQUIRE(pl_d3d12_unwrap(d3d12->gpu, y, &subresource, &format) == video);
    REQUIRE(subresource == 1);
    REQUIRE(format == DXGI_FORMAT_R8_UNORM);
    REQUIRE(pl_d3d12_unwrap(d3d12->gpu, uv, &subresource, &format) == video);
    REQUIRE(subresource == 3);
    REQUIRE(format == DXGI_FORMAT_R8G8_UNORM);

    pl_tex_destroy(d3d12->gpu, &uv);
    pl_tex_destroy(d3d12->gpu, &y);
    ID3D12Resource_Release(video);
}

static void imported_context_test(pl_log log, pl_d3d12 source)
{
    pl_d3d12 imported = pl_d3d12_create(log, pl_d3d12_params(
        .device = source->device,
        .queue = source->queue,
        .min_feature_level = D3D_FEATURE_LEVEL_11_0));
    REQUIRE(imported);
    REQUIRE(imported->device == source->device);
    REQUIRE(imported->queue == source->queue);
    REQUIRE(imported->adapter_luid.LowPart == source->adapter_luid.LowPart);
    REQUIRE(imported->adapter_luid.HighPart == source->adapter_luid.HighPart);
    pl_d3d12_destroy(&imported);
}

int main(void)
{
    pl_log log = pl_test_logger();
    pl_d3d12 d3d12 = pl_d3d12_create(log, pl_d3d12_params(
        .force_software = true,
        .debug = true));
    if (!d3d12)
        return SKIP;

    pl_log_level_update(log, PL_LOG_INFO);
    // The D3D12 backend must expose the native compute-group limit so the
    // polar scaler can select the fastest legal tile dimensions. Keeping a
    // stale software cap here silently regresses full-resolution EWA paths.
    REQUIRE(d3d12->gpu->glsl.max_group_threads ==
            D3D12_CS_THREAD_GROUP_MAX_THREADS_PER_GROUP);
    imported_context_test(log, d3d12);
    gpu_shader_tests(d3d12->gpu);
    descriptor_arena_test(d3d12);
    streaming_upload_rollover_test(d3d12);
    streaming_upload_reuse_test(d3d12);
    num_workgroups_page_boundary_test(d3d12);
    shared_fence_event_test(d3d12);
    polled_readback_test(d3d12);
    no_implicit_submit_test(d3d12);
    mapped_buf_open_cmd_write_test(d3d12);
    mapped_buf_tex_download_test(d3d12);
    batched_hold_test(d3d12);
    upload_page_recycle_test(d3d12);
    fence_interop_test(d3d12);
    array_interop_test(d3d12);
    swapchain_test(d3d12);
    pl_d3d12_destroy(&d3d12);
    return 0;
}
