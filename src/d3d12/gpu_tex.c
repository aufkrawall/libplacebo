/*
 * This file is part of libplacebo.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "gpu.h"

static bool create_heap(pl_gpu gpu, D3D12_DESCRIPTOR_HEAP_TYPE type,
                        UINT count, ID3D12DescriptorHeap **out)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    D3D12_DESCRIPTOR_HEAP_DESC desc = {
        .Type = type,
        .NumDescriptors = count,
    };
    D3D12(ID3D12Device_CreateDescriptorHeap(p->dev, &desc,
        &IID_ID3D12DescriptorHeap, (void **) out));
    return true;
error:
    return false;
}

static pl_fmt find_dxgi_format(pl_gpu gpu, DXGI_FORMAT fmt)
{
    for (int i = 0; i < gpu->num_formats; i++) {
        if (pl_fmt_to_d3d12(gpu->formats[i]) == fmt)
            return gpu->formats[i];
    }
    return NULL;
}

static bool init_views(pl_gpu gpu, pl_tex tex)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct pl_tex_d3d12 *tex_p = PL_PRIV(tex);
    D3D12_RESOURCE_DESC resource_desc =
        pl_d3d12_resource_desc(tex_p->resource);
    bool need_srv = tex->params.sampleable || tex->params.storable;
    bool need_uav = tex->params.storable;

    if (need_srv || need_uav) {
        if (!create_heap(gpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                         need_srv + need_uav, &tex_p->view_heap))
            return false;
    }
    UINT inc = ID3D12Device_GetDescriptorHandleIncrementSize(
        p->dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE handle = {0};
    if (tex_p->view_heap)
        handle = pl_d3d12_cpu_heap_start(tex_p->view_heap);

    if (need_srv) {
        tex_p->srv = handle;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv = {
            .Format = tex_p->view_format,
            .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
        };
        switch (resource_desc.Dimension) {
        case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
            if (resource_desc.DepthOrArraySize > 1) {
                srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
                srv.Texture1DArray.MostDetailedMip = tex_p->mip_level;
                srv.Texture1DArray.MipLevels = 1;
                srv.Texture1DArray.FirstArraySlice = tex_p->array_slice;
                srv.Texture1DArray.ArraySize = 1;
            } else {
                srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
                srv.Texture1D.MostDetailedMip = tex_p->mip_level;
                srv.Texture1D.MipLevels = 1;
            }
            break;
        case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
            if (resource_desc.DepthOrArraySize > 1) {
                srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                srv.Texture2DArray.MostDetailedMip = tex_p->mip_level;
                srv.Texture2DArray.MipLevels = 1;
                srv.Texture2DArray.FirstArraySlice = tex_p->array_slice;
                srv.Texture2DArray.ArraySize = 1;
                srv.Texture2DArray.PlaneSlice = tex_p->plane_slice;
            } else {
                srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                srv.Texture2D.MostDetailedMip = tex_p->mip_level;
                srv.Texture2D.MipLevels = 1;
                srv.Texture2D.PlaneSlice = tex_p->plane_slice;
            }
            break;
        case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            srv.Texture3D.MostDetailedMip = tex_p->mip_level;
            srv.Texture3D.MipLevels = 1;
            break;
        default:
            return false;
        }
        ID3D12Device_CreateShaderResourceView(p->dev, tex_p->resource, &srv,
                                               tex_p->srv);
        tex_p->has_srv = true;
        handle.ptr += inc;
    }

    if (need_uav) {
        tex_p->uav = handle;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {
            .Format = tex_p->view_format,
        };
        switch (resource_desc.Dimension) {
        case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
            if (resource_desc.DepthOrArraySize > 1) {
                uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
                uav.Texture1DArray.MipSlice = tex_p->mip_level;
                uav.Texture1DArray.FirstArraySlice = tex_p->array_slice;
                uav.Texture1DArray.ArraySize = 1;
            } else {
                uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
                uav.Texture1D.MipSlice = tex_p->mip_level;
            }
            break;
        case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
            if (resource_desc.DepthOrArraySize > 1) {
                uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                uav.Texture2DArray.MipSlice = tex_p->mip_level;
                uav.Texture2DArray.FirstArraySlice = tex_p->array_slice;
                uav.Texture2DArray.ArraySize = 1;
                uav.Texture2DArray.PlaneSlice = tex_p->plane_slice;
            } else {
                uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                uav.Texture2D.MipSlice = tex_p->mip_level;
                uav.Texture2D.PlaneSlice = tex_p->plane_slice;
            }
            break;
        case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            uav.Texture3D.MipSlice = tex_p->mip_level;
            uav.Texture3D.FirstWSlice = 0;
            uav.Texture3D.WSize = tex->params.d;
            break;
        default:
            return false;
        }
        ID3D12Device_CreateUnorderedAccessView(p->dev, tex_p->resource, NULL,
                                               &uav, tex_p->uav);
        tex_p->has_uav = true;
    }

    if (tex->params.renderable) {
        if (!create_heap(gpu, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1,
                         &tex_p->rtv_heap))
            return false;
        tex_p->rtv = pl_d3d12_cpu_heap_start(tex_p->rtv_heap);
        D3D12_RENDER_TARGET_VIEW_DESC rtv = { .Format = tex_p->view_format };
        switch (resource_desc.Dimension) {
        case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
            if (resource_desc.DepthOrArraySize > 1) {
                rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1DARRAY;
                rtv.Texture1DArray.MipSlice = tex_p->mip_level;
                rtv.Texture1DArray.FirstArraySlice = tex_p->array_slice;
                rtv.Texture1DArray.ArraySize = 1;
            } else {
                rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1D;
                rtv.Texture1D.MipSlice = tex_p->mip_level;
            }
            break;
        case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
            if (resource_desc.DepthOrArraySize > 1) {
                rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
                rtv.Texture2DArray.MipSlice = tex_p->mip_level;
                rtv.Texture2DArray.FirstArraySlice = tex_p->array_slice;
                rtv.Texture2DArray.ArraySize = 1;
                rtv.Texture2DArray.PlaneSlice = tex_p->plane_slice;
            } else {
                rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                rtv.Texture2D.MipSlice = tex_p->mip_level;
                rtv.Texture2D.PlaneSlice = tex_p->plane_slice;
            }
            break;
        case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
            rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
            rtv.Texture3D.MipSlice = tex_p->mip_level;
            rtv.Texture3D.FirstWSlice = 0;
            rtv.Texture3D.WSize = tex->params.d;
            break;
        default:
            return false;
        }
        ID3D12Device_CreateRenderTargetView(p->dev, tex_p->resource, &rtv,
                                             tex_p->rtv);
        tex_p->has_rtv = true;
    }
    return true;
}

bool pl_d3d12_transition_tex(pl_gpu gpu, pl_tex tex,
                             D3D12_RESOURCE_STATES state)
{
    struct pl_tex_d3d12 *tex_p = PL_PRIV(tex);
    if (tex_p->held) {
        PL_ERR(gpu, "Attempted to use an externally held D3D12 texture");
        return false;
    }
    if (tex_p->state == state)
        return true;
    ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(gpu);
    if (!cmd)
        return false;
    D3D12_RESOURCE_BARRIER barrier = {
        .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = {
            .pResource = tex_p->resource,
            .Subresource = tex_p->subresource,
            .StateBefore = tex_p->state,
            .StateAfter = state,
        },
    };
    ID3D12GraphicsCommandList_ResourceBarrier(cmd, 1, &barrier);
    tex_p->state = state;
    tex_p->last_use = pl_d3d12_pending_fence(gpu);
    return true;
}

void pl_d3d12_tex_destroy(pl_gpu gpu, pl_tex tex)
{
    if (!tex)
        return;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct pl_tex_d3d12 *tex_p = PL_PRIV(tex);
    if (tex_p->external) {
        for (int i = 0; i < p->external_textures.num; i++) {
            if (p->external_textures.elem[i] == tex_p) {
                PL_ARRAY_REMOVE_AT(p->external_textures, i);
                break;
            }
        }
    }
    pl_d3d12_defer_release(gpu, (IUnknown *) tex_p->view_heap);
    pl_d3d12_defer_release(gpu, (IUnknown *) tex_p->rtv_heap);
    pl_d3d12_defer_release(gpu, (IUnknown *) tex_p->readback);
    pl_d3d12_defer_release(gpu, (IUnknown *) tex_p->resource);
    pl_free((void *) tex);
}

pl_tex pl_d3d12_tex_create(pl_gpu gpu, const struct pl_tex_params *params)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    struct pl_tex_t *tex = pl_zalloc_obj(NULL, tex, struct pl_tex_d3d12);
    tex->params = *params;
    tex->params.initial_data = NULL;
    tex->sampler_type = PL_SAMPLER_NORMAL;
    struct pl_tex_d3d12 *tex_p = PL_PRIV(tex);
    tex_p->view_format = pl_fmt_to_d3d12(params->format);

    if (params->format->emulated) {
        tex_p->texel_fmt = pl_find_fmt(gpu, params->format->type, 1, 0,
            params->format->host_bits[0], PL_FMT_CAP_TEXEL_UNIFORM);
        if (!tex_p->texel_fmt)
            goto error;
        tex->params.storable = true;
    }
    tex->params.sampleable |= params->blit_src;
    tex->params.renderable |= params->blit_dst;

    D3D12_RESOURCE_DESC desc = {
        .Width = params->w,
        .Height = PL_DEF(params->h, 1),
        .DepthOrArraySize = 1,
        .MipLevels = 1,
        .Format = tex_p->view_format,
        .SampleDesc.Count = 1,
        .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
    };
    switch (pl_tex_params_dimension(*params)) {
    case 1:
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
        desc.Height = 1;
        break;
    case 2:
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        break;
    case 3:
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        desc.DepthOrArraySize = params->d;
        break;
    default:
        goto error;
    }
    if (tex->params.renderable)
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (tex->params.storable)
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    D3D12_HEAP_PROPERTIES heap = { .Type = D3D12_HEAP_TYPE_DEFAULT };
    D3D12_CLEAR_VALUE clear = {
        .Format = desc.Format,
        .Color = { 0.0f, 0.0f, 0.0f, 0.0f },
    };
    tex_p->state = D3D12_RESOURCE_STATE_COMMON;
    D3D12(ID3D12Device_CreateCommittedResource(p->dev, &heap,
        D3D12_HEAP_FLAG_NONE, &desc, tex_p->state,
        tex->params.renderable ? &clear : NULL,
        &IID_ID3D12Resource, (void **) &tex_p->resource));
    if (!init_views(gpu, tex))
        goto error;

    if (params->initial_data) {
        struct pl_tex_transfer_params upload = {
            .tex = tex,
            .ptr = (void *) params->initial_data,
            .rc = { 0, 0, 0, params->w, params->h, params->d },
        };
        bool writable = tex->params.host_writable;
        tex->params.host_writable = true;
        bool ok = pl_tex_upload(gpu, &upload);
        tex->params.host_writable = writable;
        if (!ok)
            goto error;
    }
    return tex;

error:
    pl_d3d12_tex_destroy(gpu, tex);
    return NULL;
}

pl_tex pl_d3d12_wrap(pl_gpu gpu, const struct pl_d3d12_wrap_params *params)
{
    if (!pl_d3d12_get(gpu) || !params || !params->resource)
        return NULL;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    D3D12_RESOURCE_DESC desc = pl_d3d12_resource_desc(params->resource);
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        desc.Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN ||
        desc.SampleDesc.Count != 1 || params->mip_level >= desc.MipLevels ||
        (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D &&
         params->array_slice >= desc.DepthOrArraySize))
    {
        PL_ERR(gpu, "D3D12 resource is not suitable for wrapping");
        return NULL;
    }

    D3D12_FEATURE_DATA_FORMAT_INFO info = { .Format = desc.Format };
    UINT planes = 1;
    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(p->dev,
            D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info))))
        planes = info.PlaneCount;
    if (params->plane_slice >= planes) {
        PL_ERR(gpu, "D3D12 plane slice %u is out of range (%u planes)",
               params->plane_slice, planes);
        return NULL;
    }

    DXGI_FORMAT view_format = params->format == DXGI_FORMAT_UNKNOWN
                            ? desc.Format : params->format;
    pl_fmt fmt = find_dxgi_format(gpu, view_format);
    if (!fmt || !(fmt->caps & PL_FMT_CAP_SAMPLEABLE)) {
        PL_ERR(gpu, "D3D12 view format %s is not sampleable",
               pl_d3d12_dxgi_format_name(view_format));
        return NULL;
    }

    unsigned array_slice = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                         ? 0 : params->array_slice;
    unsigned subresource = pl_d3d12_calc_subresource(params->mip_level, array_slice,
        params->plane_slice, desc.MipLevels, desc.DepthOrArraySize);
    for (int i = 0; i < p->external_textures.num; i++) {
        struct pl_tex_d3d12 *other = p->external_textures.elem[i];
        if (other->resource == params->resource &&
            other->subresource == subresource)
        {
            PL_ERR(gpu, "D3D12 subresource is already wrapped");
            return NULL;
        }
    }

    struct pl_tex_t *tex = pl_zalloc_obj(NULL, tex, struct pl_tex_d3d12);
    tex->params = (struct pl_tex_params) {
        .w = PL_DEF(params->width, (int) (desc.Width >> params->mip_level)),
        .h = PL_DEF(params->height, (int) (desc.Height >> params->mip_level)),
        .d = params->depth,
        .format = fmt,
        .sampleable = !(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE),
        .blit_src = !(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE),
        .user_data = params->user_data,
        .debug_tag = params->debug_tag,
    };
    if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) {
        tex->params.renderable = true;
        tex->params.blit_dst = true;
    }
    if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
        tex->params.storable = true;
        tex->params.blit_dst = true;
    }
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
        tex->params.h = 0;
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        tex->params.d = PL_DEF(params->depth,
            (int) (desc.DepthOrArraySize >> params->mip_level));
    tex->sampler_type = PL_SAMPLER_NORMAL;
    struct pl_tex_d3d12 *tex_p = PL_PRIV(tex);
    *tex_p = (struct pl_tex_d3d12) {
        .resource = params->resource,
        .state = D3D12_RESOURCE_STATE_COMMON,
        .subresource = subresource,
        .mip_level = params->mip_level,
        .array_slice = array_slice,
        .plane_slice = params->plane_slice,
        .view_format = view_format,
        .external = true,
        .held = true,
    };
    ID3D12Resource_AddRef(tex_p->resource);
    if (!init_views(gpu, tex)) {
        pl_d3d12_tex_destroy(gpu, tex);
        return NULL;
    }
    PL_ARRAY_APPEND(gpu, p->external_textures, tex_p);
    return tex;
}

ID3D12Resource *pl_d3d12_unwrap(pl_gpu gpu, pl_tex tex,
                                 unsigned *out_subresource,
                                 DXGI_FORMAT *out_format)
{
    if (!pl_d3d12_get(gpu) || !tex)
        return NULL;
    struct pl_tex_d3d12 *tex_p = PL_PRIV(tex);
    if (out_subresource)
        *out_subresource = tex_p->subresource;
    if (out_format)
        *out_format = tex_p->view_format;
    return tex_p->resource;
}

void pl_d3d12_release_ex(pl_gpu gpu,
                         const struct pl_d3d12_release_params *params)
{
    if (!pl_d3d12_get(gpu) || !params || !params->tex)
        return;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct pl_tex_d3d12 *tex_p = PL_PRIV(params->tex);
    if (!tex_p->external || !tex_p->held) {
        PL_ERR(gpu, "D3D12 texture is not externally held");
        return;
    }
    if (params->wait.fence) {
        ID3D12Fence_AddRef(params->wait.fence);
        HRESULT hr = ID3D12CommandQueue_Wait(p->queue, params->wait.fence,
                                             params->wait.value);
        if (FAILED(hr)) {
            IUnknown_Release((IUnknown *) params->wait.fence);
            pl_d3d12_after_error(p->ctx, hr);
            return;
        }
        // An empty command list puts the internal timeline signal after the
        // external wait, keeping the fence alive until the queue consumed it.
        // Without that list there is no future signal to point `last_use` at,
        // and `pl_tex_poll` would report the texture ready before the queued
        // wait completes, so bail instead of publishing a stale value.
        if (!pl_d3d12_cmd_begin(gpu)) {
            IUnknown_Release((IUnknown *) params->wait.fence);
            return;
        }
        pl_d3d12_defer_release(gpu, (IUnknown *) params->wait.fence);

        // The texture is only usable once the queued wait completes, so make
        // `pl_tex_poll` reflect that: the next submission's fence signal
        // happens strictly after the external wait on the same queue.
        tex_p->last_use = pl_d3d12_pending_fence(gpu);
    }
    tex_p->state = params->state;
    tex_p->held = false;
}

bool pl_d3d12_hold_ex(pl_gpu gpu,
                      const struct pl_d3d12_hold_params *params)
{
    if (!pl_d3d12_get(gpu) || !params || !params->tex)
        return false;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct pl_tex_d3d12 *tex_p = PL_PRIV(params->tex);
    if (!tex_p->external || tex_p->held)
        return false;

    if (!pl_d3d12_transition_tex(gpu, params->tex, params->state))
        return false;
    uint64_t expected = pl_d3d12_pending_fence(gpu);
    uint64_t internal = pl_d3d12_cmd_submit(gpu);
    if (internal < expected || p->ctx->is_failed)
        return false;
    tex_p->last_use = internal;
    if (params->signal.fence) {
        ID3D12Fence_AddRef(params->signal.fence);
        HRESULT hr = ID3D12CommandQueue_Signal(p->queue, params->signal.fence,
                                               params->signal.value);
        if (FAILED(hr)) {
            IUnknown_Release((IUnknown *) params->signal.fence);
            pl_d3d12_after_error(p->ctx, hr);
            return false;
        }
        // Keeps the external fence alive until the queue has consumed the
        // signal above.
        if (!pl_d3d12_cmd_begin(gpu)) {
            IUnknown_Release((IUnknown *) params->signal.fence);
            return false;
        }
        pl_d3d12_defer_release(gpu, (IUnknown *) params->signal.fence);
    }
    tex_p->held = true;
    return true;
}

void pl_d3d12_tex_invalidate(pl_gpu gpu, pl_tex tex)
{
    // DiscardResource requires the resource to already be in a usage-specific
    // state (RTV/UAV/DSV), while libplacebo deliberately calls invalidate
    // before deciding the next use. A no-op is both legal and avoids forcing
    // an otherwise unnecessary transition; the following clear/copy fully
    // overwrites the invalidated region.
}

void pl_d3d12_tex_clear_ex(pl_gpu gpu, pl_tex tex, union pl_clear_color color)
{
    struct pl_tex_d3d12 *tex_p = PL_PRIV(tex);
    if (!tex_p->has_rtv) {
        PL_ERR(gpu, "D3D12 clear requires a render-target view");
        return;
    }
    // A failed transition means the texture is externally held (or the device
    // is gone); clearing it anyway would record work against a resource in a
    // state this backend does not own.
    if (!pl_d3d12_transition_tex(gpu, tex, D3D12_RESOURCE_STATE_RENDER_TARGET))
        return;
    ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(gpu);
    if (!cmd)
        return;
    float values[4];
    const float *clear = color.f;
    if (tex->params.format->type == PL_FMT_UINT) {
        for (int i = 0; i < 4; i++) values[i] = color.u[i];
        clear = values;
    } else if (tex->params.format->type == PL_FMT_SINT) {
        for (int i = 0; i < 4; i++) values[i] = color.i[i];
        clear = values;
    }
    ID3D12GraphicsCommandList_ClearRenderTargetView(cmd, tex_p->rtv, clear,
                                                    0, NULL);
    tex_p->last_use = pl_d3d12_pending_fence(gpu);
}

void pl_d3d12_tex_blit(pl_gpu gpu, const struct pl_tex_blit_params *params)
{
    pl_rect3d src_rc = params->src_rc, dst_rc = params->dst_rc;
    pl_rect3d src_norm = src_rc, dst_norm = dst_rc;
    pl_rect3d_normalize(&src_norm);
    pl_rect3d_normalize(&dst_norm);
    bool same_size = pl_rect_w(src_norm) == pl_rect_w(dst_norm) &&
                     pl_rect_h(src_norm) == pl_rect_h(dst_norm) &&
                     pl_rect_d(src_norm) == pl_rect_d(dst_norm);
    bool unflipped = pl_rect3d_eq(src_rc, src_norm) &&
                     pl_rect3d_eq(dst_rc, dst_norm);
    if (same_size && unflipped &&
        pl_fmt_to_d3d12(params->src->params.format) ==
        pl_fmt_to_d3d12(params->dst->params.format))
    {
        struct pl_tex_d3d12 *src_p = PL_PRIV(params->src);
        struct pl_tex_d3d12 *dst_p = PL_PRIV(params->dst);
        if (!pl_d3d12_transition_tex(gpu, params->src,
                                     D3D12_RESOURCE_STATE_COPY_SOURCE) ||
            !pl_d3d12_transition_tex(gpu, params->dst,
                                     D3D12_RESOURCE_STATE_COPY_DEST))
            return;
        ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(gpu);
        if (!cmd)
            return;
        D3D12_TEXTURE_COPY_LOCATION src = {
            .pResource = src_p->resource,
            .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
            .SubresourceIndex = src_p->subresource,
        };
        D3D12_TEXTURE_COPY_LOCATION dst = {
            .pResource = dst_p->resource,
            .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
            .SubresourceIndex = dst_p->subresource,
        };
        D3D12_BOX box = {
            .left = src_norm.x0, .top = src_norm.y0, .front = src_norm.z0,
            .right = src_norm.x1, .bottom = src_norm.y1, .back = src_norm.z1,
        };
        ID3D12GraphicsCommandList_CopyTextureRegion(cmd, &dst, dst_norm.x0,
            dst_norm.y0, dst_norm.z0, &src, &box);
        src_p->last_use = dst_p->last_use = pl_d3d12_pending_fence(gpu);
    } else {
        pl_tex_blit_raster(gpu, params);
    }
}

static void make_footprint(pl_tex tex, const struct pl_tex_transfer_params *params,
                           UINT64 offset,
                           D3D12_PLACED_SUBRESOURCE_FOOTPRINT *out,
                           UINT64 *out_size)
{
    UINT width = pl_rect_w(params->rc);
    UINT height = PL_MAX(pl_rect_h(params->rc), 1);
    UINT depth = PL_MAX(pl_rect_d(params->rc), 1);
    UINT64 row_size = (UINT64) width * tex->params.format->texel_size;
    UINT row_pitch = PL_ALIGN2(row_size, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    *out = (D3D12_PLACED_SUBRESOURCE_FOOTPRINT) {
        .Offset = PL_ALIGN2(offset, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT),
        .Footprint = {
            .Format = pl_fmt_to_d3d12(tex->params.format),
            .Width = width,
            .Height = height,
            .Depth = depth,
            .RowPitch = row_pitch,
        },
    };
    *out_size = out->Offset + (UINT64) row_pitch * height * depth;
}

bool pl_d3d12_tex_upload(pl_gpu gpu,
                         const struct pl_tex_transfer_params *params)
{
    pl_tex tex = params->tex;
    struct pl_tex_d3d12 *tex_p = PL_PRIV(tex);
    if (tex->params.format->emulated) {
        struct pl_tex_transfer_params *slices = NULL;
        int num = pl_tex_transfer_slices(gpu, tex_p->texel_fmt, params, &slices);
        bool ok = num > 0;
        if (ok)
            pl_d3d12_timer_start(gpu, params->timer);
        for (int i = 0; ok && i < num; i++) {
            pl_buf tmp = pl_buf_create(gpu, pl_buf_params(
                .memory_type = PL_BUF_MEM_DEVICE,
                .format = tex_p->texel_fmt,
                .size = pl_tex_transfer_size(&slices[i]),
                .initial_data = slices[i].ptr,
                .storable = true));
            if (!tmp) { ok = false; break; }
            slices[i].ptr = NULL;
            slices[i].buf = tmp;
            slices[i].buf_offset = 0;
            ok = pl_tex_upload_texel(gpu, &slices[i]);
            pl_buf_destroy(gpu, &tmp);
        }
        if (num > 0)
            pl_d3d12_timer_end(gpu, params->timer);
        pl_free(slices);
        if (ok && params->callback)
            pl_d3d12_schedule_callback_pending(gpu, params->callback, params->priv);
        return ok;
    }

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    UINT64 alloc_size;
    make_footprint(tex, params, params->buf_offset, &footprint, &alloc_size);
    ID3D12Resource *src_resource = NULL;
    size_t src_offset = 0;

    if (params->buf) {
        struct pl_buf_d3d12 *buf_p = PL_PRIV(params->buf);
        if ((params->buf_offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) ||
            (params->row_pitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT))
        {
            PL_ERR(gpu, "D3D12 buffer texture transfer is not footprint-aligned");
            return false;
        }
        footprint.Offset = params->buf_offset;
        footprint.Footprint.RowPitch = params->row_pitch;
        src_resource = buf_p->resource;
        pl_d3d12_transition_buf(gpu, params->buf,
                                D3D12_RESOURCE_STATE_COPY_SOURCE);
        buf_p->last_use = pl_d3d12_pending_fence(gpu);
    } else {
        size_t row_size = pl_rect_w(params->rc) * tex->params.format->texel_size;
        size_t height = PL_MAX(pl_rect_h(params->rc), 1);
        size_t depth = PL_MAX(pl_rect_d(params->rc), 1);
        size_t packed_size = footprint.Footprint.RowPitch * height * depth;
        void *tmp = pl_alloc(NULL, packed_size);
        memset(tmp, 0, packed_size);
        for (size_t z = 0; z < depth; z++) {
            for (size_t y = 0; y < height; y++) {
                memcpy((uint8_t *) tmp + z * footprint.Footprint.RowPitch * height +
                       y * footprint.Footprint.RowPitch,
                       (uint8_t *) params->ptr + z * params->depth_pitch +
                       y * params->row_pitch, row_size);
            }
        }
        bool ok = pl_d3d12_stream_upload(gpu, tmp, packed_size,
            D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, &src_resource, &src_offset);
        pl_free(tmp);
        if (!ok)
            return false;
        footprint.Offset = src_offset;
    }

    if (!pl_d3d12_transition_tex(gpu, tex, D3D12_RESOURCE_STATE_COPY_DEST))
        return false;
    ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(gpu);
    if (!cmd)
        return false;
    D3D12_TEXTURE_COPY_LOCATION src = {
        .pResource = src_resource,
        .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
        .PlacedFootprint = footprint,
    };
    D3D12_TEXTURE_COPY_LOCATION dst = {
        .pResource = tex_p->resource,
        .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
        .SubresourceIndex = tex_p->subresource,
    };
    pl_d3d12_timer_start(gpu, params->timer);
    ID3D12GraphicsCommandList_CopyTextureRegion(cmd, &dst, params->rc.x0,
        params->rc.y0, params->rc.z0, &src, NULL);
    pl_d3d12_timer_end(gpu, params->timer);
    tex_p->last_use = pl_d3d12_pending_fence(gpu);
    if (params->callback)
        pl_d3d12_schedule_callback_pending(gpu, params->callback, params->priv);
    return true;
}

struct download_callback {
    ID3D12Resource *resource;
    void *dst;
    size_t dst_row_pitch;
    size_t dst_depth_pitch;
    size_t src_row_pitch;
    size_t row_size;
    size_t height;
    size_t depth;
    void (*callback)(void *);
    void *priv;
};

static void finish_download(void *opaque)
{
    struct download_callback *cb = opaque;
    void *map = NULL;
    if (SUCCEEDED(ID3D12Resource_Map(cb->resource, 0, NULL, &map))) {
        for (size_t z = 0; z < cb->depth; z++) {
            for (size_t y = 0; y < cb->height; y++) {
                memcpy((uint8_t *) cb->dst + z * cb->dst_depth_pitch +
                       y * cb->dst_row_pitch,
                       (uint8_t *) map + z * cb->src_row_pitch * cb->height +
                       y * cb->src_row_pitch, cb->row_size);
            }
        }
        ID3D12Resource_Unmap(cb->resource, 0, NULL);
    }
    if (cb->callback)
        cb->callback(cb->priv);
    IUnknown_Release((IUnknown *) cb->resource);
    pl_free(cb);
}

bool pl_d3d12_tex_download(pl_gpu gpu,
                           const struct pl_tex_transfer_params *params)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    pl_tex tex = params->tex;
    struct pl_tex_d3d12 *tex_p = PL_PRIV(tex);
    if (tex->params.format->emulated) {
        struct pl_tex_transfer_params *slices = NULL;
        pl_buf tmp = NULL;
        int num = pl_tex_transfer_slices(gpu, tex_p->texel_fmt, params,
                                         &slices);
        bool ok = num > 0;
        if (ok)
            pl_d3d12_timer_start(gpu, params->timer);

        for (int i = 0; ok && i < num; i++) {
            size_t size = pl_tex_transfer_size(&slices[i]);
            ok = pl_buf_recreate(gpu, &tmp, pl_buf_params(
                .memory_type = PL_BUF_MEM_DEVICE,
                .format = tex_p->texel_fmt,
                .size = size,
                .storable = true,
                .host_readable = true));
            if (!ok) {
                PL_ERR(gpu, "Failed creating emulated texture readback buffer");
                break;
            }

            void *dst = slices[i].ptr;
            size_t dst_offset = slices[i].buf_offset;
            slices[i].ptr = NULL;
            slices[i].buf = tmp;
            slices[i].buf_offset = 0;
            ok = pl_tex_download_texel(gpu, &slices[i]);
            if (!ok)
                break;

            if (params->buf) {
                pl_buf_copy(gpu, params->buf, dst_offset, tmp, 0, size);
            } else {
                ok = pl_buf_read(gpu, tmp, 0, dst, size);
            }
        }

        if (num > 0)
            pl_d3d12_timer_end(gpu, params->timer);
        pl_buf_destroy(gpu, &tmp);
        pl_free(slices);
        if (ok && params->callback)
            params->callback(params->priv);
        return ok;
    }

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    UINT64 alloc_size;
    make_footprint(tex, params, params->buf_offset, &footprint, &alloc_size);
    ID3D12Resource *dst_resource = NULL;
    bool host = !params->buf;
    if (params->buf) {
        struct pl_buf_d3d12 *buf_p = PL_PRIV(params->buf);
        if ((params->buf_offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) ||
            (params->row_pitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT))
        {
            PL_ERR(gpu, "D3D12 buffer texture transfer is not footprint-aligned");
            return false;
        }
        footprint.Offset = params->buf_offset;
        footprint.Footprint.RowPitch = params->row_pitch;
        dst_resource = buf_p->resource;
        pl_d3d12_transition_buf(gpu, params->buf,
                                D3D12_RESOURCE_STATE_COPY_DEST);
        buf_p->last_use = pl_d3d12_pending_fence(gpu);
    } else {
        D3D12_HEAP_PROPERTIES heap = { .Type = D3D12_HEAP_TYPE_READBACK };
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
            D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void **) &dst_resource));
    }

    if (!pl_d3d12_transition_tex(gpu, tex, D3D12_RESOURCE_STATE_COPY_SOURCE))
        goto error;
    ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(gpu);
    if (!cmd)
        goto error;
    D3D12_TEXTURE_COPY_LOCATION src = {
        .pResource = tex_p->resource,
        .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
        .SubresourceIndex = tex_p->subresource,
    };
    D3D12_TEXTURE_COPY_LOCATION dst = {
        .pResource = dst_resource,
        .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
        .PlacedFootprint = footprint,
    };
    D3D12_BOX box = {
        .left = params->rc.x0, .top = params->rc.y0, .front = params->rc.z0,
        .right = params->rc.x1, .bottom = params->rc.y1, .back = params->rc.z1,
    };
    pl_d3d12_timer_start(gpu, params->timer);
    ID3D12GraphicsCommandList_CopyTextureRegion(cmd, &dst, 0, 0, 0, &src, &box);
    pl_d3d12_timer_end(gpu, params->timer);
    tex_p->last_use = pl_d3d12_pending_fence(gpu);
    if (!host) {
        if (params->callback)
            pl_d3d12_schedule_callback(gpu, params->callback, params->priv);
        return true;
    }

    struct download_callback *cb = pl_zalloc(NULL, sizeof(*cb));
    *cb = (struct download_callback) {
        .resource = dst_resource,
        .dst = params->ptr,
        .dst_row_pitch = params->row_pitch,
        .dst_depth_pitch = params->depth_pitch,
        .src_row_pitch = footprint.Footprint.RowPitch,
        .row_size = pl_rect_w(params->rc) * tex->params.format->texel_size,
        .height = PL_MAX(pl_rect_h(params->rc), 1),
        .depth = PL_MAX(pl_rect_d(params->rc), 1),
        .callback = params->callback,
        .priv = params->priv,
    };
    if (params->callback) {
        pl_d3d12_schedule_callback(gpu, finish_download, cb);
    } else {
        uint64_t fence = pl_d3d12_cmd_submit(gpu);
        pl_d3d12_wait_fence(gpu, fence);
        finish_download(cb);
    }
    return true;

error:
    if (host)
        SAFE_RELEASE(dst_resource);
    return false;
}

bool pl_d3d12_tex_poll(pl_gpu gpu, pl_tex tex, uint64_t timeout)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct pl_tex_d3d12 *tex_p = PL_PRIV(tex);
    if (!tex_p->last_use)
        return false;

    pl_d3d12_cmd_submit(gpu);
    if (ID3D12Fence_GetCompletedValue(p->fence) >= tex_p->last_use)
        return false;
    if (!timeout)
        return true;
    if (timeout == UINT64_MAX) {
        pl_d3d12_wait_fence(gpu, tex_p->last_use);
        return false;
    }

    HRESULT hr = ID3D12Fence_SetEventOnCompletion(p->fence,
        tex_p->last_use, p->fence_event);
    if (FAILED(hr))
        return true;
    DWORD ms = timeout / UINT64_C(1000000) +
               !!(timeout % UINT64_C(1000000));
    WaitForSingleObject(p->fence_event, ms);
    // `p->fence_event` is shared, so the wait may have consumed a signal from
    // an abandoned registration. The fence value decides.
    // Note: This is safe because we re-check the fence value after the wait,
    // which correctly handles spurious wakeups from other fence operations.
    return ID3D12Fence_GetCompletedValue(p->fence) < tex_p->last_use;
}
