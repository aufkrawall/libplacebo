/*
 * This file is part of libplacebo.
 *
 * libplacebo is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef LIBPLACEBO_D3D12_H_
#define LIBPLACEBO_D3D12_H_

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <libplacebo/gpu.h>
#include <libplacebo/swapchain.h>

PL_API_BEGIN

// Structure representing a Direct3D 12 device, its DIRECT command queue and
// the associated libplacebo GPU. The exposed interfaces remain owned by this
// object; callers must AddRef them before retaining them independently.
typedef const struct pl_d3d12_t {
    pl_gpu gpu;
    ID3D12Device *device;
    ID3D12CommandQueue *queue;
    LUID adapter_luid;
    bool software;
} *pl_d3d12;

struct pl_d3d12_params {
    // Optional imported device and queue. If queue is supplied, device is
    // required. The queue must be a DIRECT queue created from device. Both
    // interfaces are AddRef'd for the lifetime of pl_d3d12.
    ID3D12Device *device;
    ID3D12CommandQueue *queue;

    // Adapter selection. adapter takes precedence over adapter_luid. If both
    // are unset, the high-performance adapter selected by DXGI is used.
    IDXGIAdapter1 *adapter;
    LUID adapter_luid;
    bool allow_software;
    bool force_software;

    // Device/backend behavior.
    bool debug;
    bool no_compute;
    bool use_dxil;                       // experimental: SM 6.0/DXIL shader path
    D3D_FEATURE_LEVEL min_feature_level; // defaults to 11_0
    int max_frame_latency;
};

#define PL_D3D12_DEFAULTS       \
    .allow_software = true,     \
    .min_feature_level = D3D_FEATURE_LEVEL_11_0,

#define pl_d3d12_params(...) \
    (&(struct pl_d3d12_params) { PL_D3D12_DEFAULTS __VA_ARGS__ })

PL_API extern const struct pl_d3d12_params pl_d3d12_default_params;
PL_API pl_d3d12 pl_d3d12_create(pl_log log,
                                const struct pl_d3d12_params *params);
PL_API void pl_d3d12_destroy(pl_d3d12 *d3d12);
PL_API pl_d3d12 pl_d3d12_get(pl_gpu gpu);

struct pl_d3d12_swapchain_params {
    // Optional swapchain to wrap. It must have been created for d3d12->queue.
    IDXGISwapChain3 *swapchain;

    int width;
    int height;
    HWND window;
    IUnknown *core_window;

    // Number of back buffers, clamped to the DXGI-supported range. A value of
    // zero selects max_frame_latency + 1, with a minimum of two.
    int buffer_count;
    int max_frame_latency;

    // Presentation behavior. sync_interval defaults to 1. Tearing/VRR is
    // advertised and used only for interval 0 and only if DXGI reports
    // support. Internally created synchronized swapchains deliberately omit
    // ALLOW_TEARING so display-resample observes a fixed VBlank clock.
    int sync_interval;
    bool allow_tearing;

    // Optional output overrides. UNKNOWN/-1 leave selection to the color-space
    // hint and requested color/alpha precision.
    DXGI_FORMAT format;
    DXGI_COLOR_SPACE_TYPE color_space;
    uint8_t alpha_bits;
    uint8_t color_bits;
};

#define PL_D3D12_SWAPCHAIN_DEFAULTS         \
    .sync_interval = 1,                     \
    .format = DXGI_FORMAT_UNKNOWN,          \
    .color_space = DXGI_COLOR_SPACE_CUSTOM,
#define pl_d3d12_swapchain_params(...) \
    (&(struct pl_d3d12_swapchain_params) { \
        PL_D3D12_SWAPCHAIN_DEFAULTS __VA_ARGS__ })

PL_API pl_swapchain pl_d3d12_create_swapchain(
    pl_d3d12 d3d12, const struct pl_d3d12_swapchain_params *params);

// Switch the presentation interval at runtime, without recreating the
// swapchain. This is what makes variable-refresh-rate presentation
// switchable per frame: a swapchain created with ALLOW_TEARING can present
// synchronized (interval >= 1) or tearing/variable (interval 0, which applies
// DXGI_PRESENT_ALLOW_TEARING) at any time. Must be called from the same thread
// as the other swapchain functions (mpv: the VO thread). Values outside
// 0..4 are clamped.
PL_API void pl_d3d12_swapchain_set_sync_interval(pl_swapchain sw,
                                                 int sync_interval);

// Return whether the GPU has finished rendering a submitted frame, after
// waiting for at most `timeout` nanoseconds. `age` counts back from the most
// recently submitted frame, which is 0. Frames that were never submitted, or
// that are older than the swapchain keeps track of, count as finished.
//
// DXGI flips a frame when both the present and its rendering are done. A
// caller that paces its presents therefore only controls the time of the flip
// if the frame is finished by then, which this function can tell.
PL_API bool pl_d3d12_swapchain_frame_done(pl_swapchain sw, int age,
                                          uint64_t timeout);

// Return whether the GPU has finished everything that was submitted so far, i.e.
// whether it is waiting for more work. Does not count commands which are recorded
// but not flushed yet.
PL_API bool pl_d3d12_idle(pl_d3d12 d3d12);

// --- Caller-recorded compute ----------------------------------------------
//
// Record caller-owned D3D12 work (e.g. DirectML dispatches) into the open
// command list of the pl_d3d12 DIRECT queue, with libplacebo-owned buffers
// transitioned into the requested states and a shader-visible descriptor
// heap bound. The work stays strictly ordered with libplacebo's own submits
// on the same queue (no extra synchronization), which keeps the
// single-DIRECT-queue contract intact.

struct pl_d3d12_buf_access {
    pl_buf buf;                      // libplacebo-owned buffer
    D3D12_RESOURCE_STATES state;     // state the buffer must be in for the
                                     // duration of the callback
};

struct pl_d3d12_record_params {
    // Buffers to transition before the callback runs. The resources are
    // handed to the callback in this order. Transitions are recorded on the
    // open command list and the state tracker keeps the new states, so
    // libplacebo transitions them back lazily on their next use.
    struct pl_d3d12_buf_access *buffers;
    int num_buffers;

    // Capacity (in descriptors) of the shader-visible CBV/SRV/UAV heap range
    // the callback may bind. Must be > 0 when the callback binds a DML
    // binding table; the heap plus both handles at the range start are
    // passed to the callback.
    int descriptor_count;

    // Optional GPU timer bracketing the callback's recorded work.
    pl_timer timer;

    // Called with the command list open, the descriptor heap set, and the
    // buffers transitioned. Returns false to fail the whole submission.
    bool (*callback)(void *priv, ID3D12GraphicsCommandList *cmd,
                     ID3D12Resource *const *resources,
                     ID3D12DescriptorHeap *heap,
                     D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                     D3D12_GPU_DESCRIPTOR_HANDLE gpu);
    void *priv;
};

PL_API bool pl_d3d12_record_bufs(pl_gpu gpu,
                                 const struct pl_d3d12_record_params *params);

// Returns an AddRef'd swapchain. The caller must Release it.
PL_API IDXGISwapChain3 *pl_d3d12_swapchain_unwrap(pl_swapchain sw);

struct pl_d3d12_wrap_params {
    ID3D12Resource *resource;
    DXGI_FORMAT format;
    int width;
    int height;
    int depth;
    unsigned mip_level;
    unsigned array_slice;
    unsigned plane_slice;
    void *user_data;
    pl_debug_tag debug_tag;
};

#define pl_d3d12_wrap_params(...) \
    (&(struct pl_d3d12_wrap_params) { .debug_tag = PL_DEBUG_TAG, __VA_ARGS__ })

// External resources are initially held by the caller and must be released to
// libplacebo before use. Multiple wrappers for the same resource are allowed
// only when they address distinct subresources.
PL_API pl_tex pl_d3d12_wrap(pl_gpu gpu,
                            const struct pl_d3d12_wrap_params *params);

// Returns a borrowed resource pointer. The wrapper must outlive its use.
PL_API ID3D12Resource *pl_d3d12_unwrap(pl_gpu gpu, pl_tex tex,
                                       unsigned *out_subresource,
                                       DXGI_FORMAT *out_format);

typedef struct pl_d3d12_fence {
    ID3D12Fence *fence;
    uint64_t value;
} pl_d3d12_fence;

struct pl_d3d12_release_params {
    pl_tex tex;
    D3D12_RESOURCE_STATES state;
    pl_d3d12_fence wait;
};

#define pl_d3d12_release_params(...) \
    (&(struct pl_d3d12_release_params) { __VA_ARGS__ })

// Transfer an externally held texture to libplacebo. If wait.fence is set,
// the DIRECT queue waits for wait.value without blocking the CPU.
PL_API void pl_d3d12_release_ex(
    pl_gpu gpu, const struct pl_d3d12_release_params *params);

struct pl_d3d12_hold_params {
    pl_tex tex;
    D3D12_RESOURCE_STATES state;
    pl_d3d12_fence signal;
    // If true (and `signal.fence` is NULL), record the transition on the
    // currently open command list without submitting it yet, so callers
    // holding multiple planes can submit all transitions together on the
    // final plane's hold call.
    bool defer_submit;
};

#define pl_d3d12_hold_params(...) \
    (&(struct pl_d3d12_hold_params) { __VA_ARGS__ })

// Transfer a texture back to the caller. The requested state transition and
// signal are submitted immediately, but this call never waits for completion.
PL_API bool pl_d3d12_hold_ex(pl_gpu gpu,
                             const struct pl_d3d12_hold_params *params);

PL_API_END

#endif // LIBPLACEBO_D3D12_H_
