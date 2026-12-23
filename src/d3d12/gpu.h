/*
 * This file is part of libplacebo.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include <stdalign.h>
#include <d3dcompiler.h>
#include <spirv_cross_c.h>

#include "../gpu.h"
#include "../glsl/spirv.h"
#include "common.h"
#include "utils.h"

// Methods returning structs use hidden output arguments in the C COM ABI.
// Keeping these wrappers here makes the implementation read like the C++ API
// while remaining compatible with clang-cl, MSVC and MinGW C compilers.
static inline D3D12_RESOURCE_DESC pl_d3d12_resource_desc(ID3D12Resource *res)
{
    D3D12_RESOURCE_DESC desc;
    ID3D12Resource_GetDesc(res, &desc);
    return desc;
}

static inline D3D12_DESCRIPTOR_HEAP_DESC
pl_d3d12_heap_desc(ID3D12DescriptorHeap *heap)
{
    D3D12_DESCRIPTOR_HEAP_DESC desc;
    ID3D12DescriptorHeap_GetDesc(heap, &desc);
    return desc;
}

static inline D3D12_CPU_DESCRIPTOR_HANDLE
pl_d3d12_cpu_heap_start(ID3D12DescriptorHeap *heap)
{
    D3D12_CPU_DESCRIPTOR_HANDLE handle;
    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap, &handle);
    return handle;
}

static inline D3D12_GPU_DESCRIPTOR_HANDLE
pl_d3d12_gpu_heap_start(ID3D12DescriptorHeap *heap)
{
    D3D12_GPU_DESCRIPTOR_HANDLE handle;
    ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(heap, &handle);
    return handle;
}

static inline unsigned pl_d3d12_calc_subresource(unsigned mip,
    unsigned array_slice, unsigned plane, unsigned mip_levels,
    unsigned array_size)
{
    return mip + array_slice * mip_levels +
           plane * mip_levels * array_size;
}

typedef HRESULT (WINAPI *pD3DCompile)(LPCVOID, SIZE_T, LPCSTR,
    const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT,
    ID3DBlob **, ID3DBlob **);
typedef HRESULT (WINAPI *pD3D12SerializeRootSignature)(
    const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION,
    ID3DBlob **, ID3DBlob **);

struct d3d12_cmd {
    ID3D12CommandAllocator *alloc;
    ID3D12GraphicsCommandList *list;
    uint64_t fence_value;
    bool open;
};

struct d3d12_deferred {
    IUnknown *object;
    uint64_t fence_value;
};

struct d3d12_callback {
    void (*callback)(void *priv);
    void *priv;
    uint64_t fence_value;
};

struct d3d12_stream {
    ID3D12Resource *resource;
    uint8_t *map;
    size_t size;
    size_t used;
    uint64_t fence_value;
};

struct d3d12_desc_page {
    ID3D12DescriptorHeap *heap;
    D3D12_DESCRIPTOR_HEAP_TYPE type;
    UINT capacity;
    UINT used;
    uint64_t fence_value;
};

struct d3d12_desc_range {
    ID3D12DescriptorHeap *heap;
    UINT start;
};

struct pl_gpu_d3d12 {
    struct pl_gpu_fns impl;
    struct d3d12_ctx *ctx;
    ID3D12Device *dev;
    ID3D12CommandQueue *queue;
    bool use_dxil;

    pl_spirv spirv;
    HMODULE d3dcompiler_module;
    HMODULE d3d12_module;
    pD3DCompile D3DCompile;
    pD3D12SerializeRootSignature D3D12SerializeRootSignature;
    struct d3d12_dll_version compiler_version;

    ID3D12Fence *fence;
    HANDLE fence_event;
    uint64_t next_fence;
    uint64_t last_submit;

    PL_ARRAY(struct d3d12_cmd) cmds;
    int current_cmd;
    PL_ARRAY(struct d3d12_deferred) deferred;
    PL_ARRAY(struct d3d12_callback) callbacks;
    bool in_callback; // completion callbacks are being run
    PL_ARRAY(struct d3d12_desc_page) desc_pages;
    PL_ARRAY(ID3D12DescriptorHeap *) view_heaps; // unused, for recycling

    struct d3d12_stream upload;
    PL_ARRAY(struct d3d12_stream) upload_retired; // full pages, for reuse
    D3D_FEATURE_LEVEL feature_level;
    D3D12_RESOURCE_BINDING_TIER binding_tier;
    bool no_compute;

    // Each wrapped subresource is tracked independently.  D3D12 video
    // surfaces are commonly texture arrays and may expose two planes from the
    // same ID3D12Resource, but exposing the same subresource twice would make
    // state tracking ambiguous.
    PL_ARRAY(struct pl_tex_d3d12 *) external_textures;
};

pl_gpu pl_gpu_create_d3d12(struct d3d12_ctx *ctx,
                           const struct pl_d3d12_params *params);

ID3D12GraphicsCommandList *pl_d3d12_cmd_begin(pl_gpu gpu);
uint64_t pl_d3d12_cmd_submit(pl_gpu gpu);
void pl_d3d12_wait_fence(pl_gpu gpu, uint64_t value);
// Wait for at most `timeout` nanoseconds, and return whether `value` was reached.
bool pl_d3d12_poll_fence(pl_gpu gpu, uint64_t value, uint64_t timeout);
void pl_d3d12_poll(pl_gpu gpu);
void pl_d3d12_defer_release(pl_gpu gpu, IUnknown *object);
void pl_d3d12_schedule_callback(pl_gpu gpu, void (*callback)(void *), void *priv);
void pl_d3d12_schedule_callback_pending(pl_gpu gpu, void (*callback)(void *), void *priv);
void pl_d3d12_timer_start(pl_gpu gpu, pl_timer timer);
void pl_d3d12_timer_end(pl_gpu gpu, pl_timer timer);
bool pl_d3d12_desc_acquire(pl_gpu gpu, D3D12_DESCRIPTOR_HEAP_TYPE type,
                           UINT count, struct d3d12_desc_range *out);

// CPU-only descriptor heaps holding the views of a single resource. Zero-copy
// video wraps and unwraps every plane of every frame, so these are recycled.
bool pl_d3d12_view_heap_acquire(pl_gpu gpu, D3D12_DESCRIPTOR_HEAP_TYPE type,
                                UINT count, ID3D12DescriptorHeap **out);
void pl_d3d12_view_heap_release(pl_gpu gpu, ID3D12DescriptorHeap *heap);

// Reserve `size` bytes in the current upload page. `map` is write-combined
// memory, and must be written before the next submission.
bool pl_d3d12_stream_alloc(pl_gpu gpu, size_t size, size_t align,
                           uint8_t **map, ID3D12Resource **resource,
                           size_t *offset);
bool pl_d3d12_stream_upload(pl_gpu gpu, const void *data, size_t size,
                            size_t align, ID3D12Resource **resource,
                            size_t *offset);
uint64_t pl_d3d12_pending_fence(pl_gpu gpu);

struct d3d12_format {
    DXGI_FORMAT dxgi;
    struct pl_fmt_t fmt;
};

extern const struct d3d12_format pl_d3d12_formats[];
void pl_d3d12_setup_formats(struct pl_gpu_t *gpu);

static inline DXGI_FORMAT pl_fmt_to_d3d12(pl_fmt fmt)
{
    const struct d3d12_format **p = PL_PRIV(fmt);
    return (*p)->dxgi;
}

struct pl_buf_d3d12 {
    ID3D12Resource *resource;
    ID3D12Resource *readback;
    ID3D12DescriptorHeap *view_heap;
    D3D12_RESOURCE_STATES state;
    uint8_t *map;
    size_t alloc_size;
    D3D12_GPU_VIRTUAL_ADDRESS gpu_address;
    D3D12_CPU_DESCRIPTOR_HANDLE srv;
    D3D12_CPU_DESCRIPTOR_HANDLE uav;
    bool has_srv;
    bool has_uav;
    uint64_t last_use;
    // Fence of the last copy into `readback`, and whether that copy still
    // holds the current contents of the entire buffer
    uint64_t readback_fence;
    bool readback_valid;
};

struct pl_tex_d3d12 {
    ID3D12Resource *resource;
    ID3D12Resource *readback;
    ID3D12DescriptorHeap *view_heap;
    ID3D12DescriptorHeap *rtv_heap;
    D3D12_RESOURCE_STATES state;
    unsigned subresource;
    unsigned mip_level;
    unsigned array_slice;
    unsigned plane_slice;
    DXGI_FORMAT view_format;
    pl_fmt texel_fmt;
    D3D12_CPU_DESCRIPTOR_HANDLE srv;
    D3D12_CPU_DESCRIPTOR_HANDLE uav;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    bool has_srv;
    bool has_uav;
    bool has_rtv;
    bool external;
    bool held;
    uint64_t last_use;
};

void pl_d3d12_buf_destroy(pl_gpu, pl_buf);
pl_buf pl_d3d12_buf_create(pl_gpu, const struct pl_buf_params *);
void pl_d3d12_buf_write(pl_gpu, pl_buf, size_t, const void *, size_t);
bool pl_d3d12_buf_read(pl_gpu, pl_buf, size_t, void *, size_t);
void pl_d3d12_buf_copy(pl_gpu, pl_buf, size_t, pl_buf, size_t, size_t);
bool pl_d3d12_buf_poll(pl_gpu, pl_buf, uint64_t);

void pl_d3d12_tex_destroy(pl_gpu, pl_tex);
pl_tex pl_d3d12_tex_create(pl_gpu, const struct pl_tex_params *);
void pl_d3d12_tex_invalidate(pl_gpu, pl_tex);
void pl_d3d12_tex_clear_ex(pl_gpu, pl_tex, union pl_clear_color);
void pl_d3d12_tex_blit(pl_gpu, const struct pl_tex_blit_params *);
bool pl_d3d12_tex_upload(pl_gpu, const struct pl_tex_transfer_params *);
bool pl_d3d12_tex_download(pl_gpu, const struct pl_tex_transfer_params *);
bool pl_d3d12_tex_poll(pl_gpu, pl_tex, uint64_t);

bool pl_d3d12_transition_tex(pl_gpu gpu, pl_tex tex,
                             D3D12_RESOURCE_STATES state);
void pl_d3d12_transition_buf(pl_gpu gpu, pl_buf buf,
                             D3D12_RESOURCE_STATES state);

void pl_d3d12_pass_destroy(pl_gpu, pl_pass);
const struct pl_pass_t *pl_d3d12_pass_create(pl_gpu,
                                             const struct pl_pass_params *);
void pl_d3d12_pass_run(pl_gpu, const struct pl_pass_run_params *);

enum d3d12_binding_kind {
    D3D12_BINDING_NONE,
    D3D12_BINDING_CBV,
    D3D12_BINDING_SRV,
    D3D12_BINDING_UAV,
    D3D12_BINDING_SAMPLER,
    D3D12_BINDING_NUM_WORKGROUPS,
};

struct d3d12_shader_binding {
    enum d3d12_binding_kind kind;
    int desc_index;
    int binding;
};

struct d3d12_shader_stage {
    PL_ARRAY(struct d3d12_shader_binding) bindings;
};

struct pl_pass_d3d12 {
    ID3D12RootSignature *root_signature;
    ID3D12PipelineState *pipeline;

    struct d3d12_shader_stage vertex;
    struct d3d12_shader_stage main;
    bool num_workgroups_used;
    int num_workgroups_binding;

    unsigned num_cbv;
    unsigned num_srv;
    unsigned num_uav;
    unsigned num_sampler;
    unsigned cbv_offset;
    unsigned srv_offset;
    unsigned uav_offset;
    unsigned sampler_offset;
    int resource_root;
    int sampler_root;
};
