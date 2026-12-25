/*
 * This file is part of libplacebo.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <math.h>

#include "gpu.h"
#include "../swapchain.h"

struct d3d12_swapchain {
    struct pl_sw_fns impl;
    struct pl_d3d12_swapchain_params params;
    struct d3d12_ctx *ctx;
    IDXGISwapChain3 *swapchain;
    HANDLE latency_event;
    pl_tex backbuffer;
    // Wrapping a backbuffer creates two descriptor heaps plus their views, and
    // destroying it defers four COM releases. The set of backbuffers only
    // changes on ResizeBuffers, so keep the wrappers alive across frames
    // instead of rebuilding them for every present.
    //
    // This is a significant optimization because:
    // 1. Descriptor heap creation is expensive
    // 2. Backbuffer indices cycle through a small set (typically 2-3)
    // 3. Reusing wrappers avoids churn and improves cache locality
    pl_tex backbuffers[DXGI_MAX_SWAP_CHAIN_BUFFERS];
    DXGI_FORMAT format;
    DXGI_COLOR_SPACE_TYPE color_space;
    struct pl_color_space output_csp;    // what is actually being presented
    // The output before SetHDRMetaData() failed, if it did. Together with the
    // two below, this keeps a configuration that DXGI rejects from being
    // retried (and warned about) on every single frame.
    struct pl_color_space requested_csp;
    DXGI_FORMAT rejected_format;         // ResizeBuffers() failed
    DXGI_COLOR_SPACE_TYPE rejected_space; // warned about, or CUSTOM if none
    bool tearing;
    bool tearing_presented;      // first DXGI_PRESENT_ALLOW_TEARING logged
    // Fence values of the last submitted frames, indexed by frame number
    uint64_t frame_fences[DXGI_MAX_SWAP_CHAIN_BUFFERS];
    uint64_t num_frames;
    int latency;
};

static void release_backbuffers(pl_swapchain sw)
{
    struct d3d12_swapchain *p = PL_PRIV(sw);
    for (int i = 0; i < PL_ARRAY_SIZE(p->backbuffers); i++)
        pl_tex_destroy(sw->gpu, &p->backbuffers[i]);
}

static bool check_color_space(struct d3d12_swapchain *p,
                              DXGI_COLOR_SPACE_TYPE color_space)
{
    UINT support = 0;
    HRESULT hr = IDXGISwapChain3_CheckColorSpaceSupport(p->swapchain,
                                                        color_space, &support);
    return SUCCEEDED(hr) &&
           (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT);
}

static bool check_format(struct d3d12_ctx *ctx, DXGI_FORMAT format)
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support = { .Format = format };
    HRESULT hr = ID3D12Device_CheckFeatureSupport(ctx->dev,
        D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support));
    if (FAILED(hr))
        return false;
    UINT wanted = D3D12_FORMAT_SUPPORT1_TEXTURE2D |
                  D3D12_FORMAT_SUPPORT1_RENDER_TARGET |
                  D3D12_FORMAT_SUPPORT1_DISPLAY;
    return (support.Support1 & wanted) == wanted;
}

static DXGI_FORMAT pick_format(struct d3d12_swapchain *p,
                               const struct pl_color_space *hint)
{
    if (p->params.format != DXGI_FORMAT_UNKNOWN)
        return p->params.format;
    if (p->params.color_space == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 &&
        check_format(p->ctx, DXGI_FORMAT_R16G16B16A16_FLOAT))
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    if ((p->params.color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
         p->params.color_space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020) &&
        check_format(p->ctx, DXGI_FORMAT_R10G10B10A2_UNORM))
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    if ((p->params.color_bits > 10 || p->params.alpha_bits > 8 ||
         hint->transfer == PL_COLOR_TRC_SCRGB) &&
        check_format(p->ctx, DXGI_FORMAT_R16G16B16A16_FLOAT))
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    if ((pl_color_transfer_is_hdr(hint->transfer) ||
         pl_color_primaries_is_wide_gamut(hint->primaries) ||
         p->params.color_bits > 8) && p->params.alpha_bits <= 2 &&
        check_format(p->ctx, DXGI_FORMAT_R10G10B10A2_UNORM))
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    return check_format(p->ctx, DXGI_FORMAT_R8G8B8A8_UNORM)
         ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
}

static uint16_t hdr_u16(float value, float scale)
{
    if (!isfinite(value))
        return 0;
    return lroundf(PL_CLAMP(value * scale, 0.0f, 65535.0f));
}

static uint32_t hdr_u32(float value, float scale)
{
    if (!isfinite(value))
        return 0;
    return llround(PL_CLAMP((double) value * scale, 0.0,
                            (double) UINT32_MAX));
}

static DXGI_HDR_METADATA_HDR10 hdr10_metadata(const struct pl_hdr_metadata *hdr)
{
    return (DXGI_HDR_METADATA_HDR10) {
        .RedPrimary = { hdr_u16(hdr->prim.red.x, 50000.0f),
                        hdr_u16(hdr->prim.red.y, 50000.0f) },
        .GreenPrimary = { hdr_u16(hdr->prim.green.x, 50000.0f),
                          hdr_u16(hdr->prim.green.y, 50000.0f) },
        .BluePrimary = { hdr_u16(hdr->prim.blue.x, 50000.0f),
                         hdr_u16(hdr->prim.blue.y, 50000.0f) },
        .WhitePoint = { hdr_u16(hdr->prim.white.x, 50000.0f),
                        hdr_u16(hdr->prim.white.y, 50000.0f) },
        .MaxMasteringLuminance = hdr_u32(hdr->max_luma, 1.0f),
        .MinMasteringLuminance = hdr_u32(hdr->min_luma, 10000.0f),
        .MaxContentLightLevel = hdr_u16(hdr->max_cll, 1.0f),
        .MaxFrameAverageLightLevel = hdr_u16(hdr->max_fall, 1.0f),
    };
}

static struct pl_color_space output_color_space(
    DXGI_COLOR_SPACE_TYPE color_space, const struct pl_color_space *hint)
{
    struct pl_color_space output;
    switch (color_space) {
    case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
        output = (struct pl_color_space) {
            .primaries = PL_COLOR_PRIM_BT_709,
            .transfer = PL_COLOR_TRC_SCRGB,
        };
        break;
    case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
        output = pl_color_space_hdr10;
        break;
    case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020:
        output = (struct pl_color_space) {
            .primaries = PL_COLOR_PRIM_BT_2020,
            .transfer = PL_COLOR_TRC_GAMMA22,
        };
        break;
    default:
        return pl_color_space_srgb;
    }
    // Copy only static HDR10 mastering/light-level metadata (and only for HDR
    // outputs). Copying per-frame dynamic HDR10+/DV fields (scene_max,
    // scene_avg, ootf, bezier) would make pl_color_space_equal() fail every
    // frame and force costly DXGI SetColorSpace1()/SetHDRMetaData() round-trips.
    if (pl_color_transfer_is_hdr(output.transfer)) {
        output.hdr = (struct pl_hdr_metadata) {
            .prim     = hint->hdr.prim,
            .min_luma = hint->hdr.min_luma,
            .max_luma = hint->hdr.max_luma,
            .max_cll  = hint->hdr.max_cll,
            .max_fall = hint->hdr.max_fall,
        };
    }
    return output;
}

static bool resize_buffers(pl_swapchain sw, int width, int height,
                           DXGI_FORMAT format)
{
    struct d3d12_swapchain *p = PL_PRIV(sw);
    if (p->backbuffer) {
        PL_ERR(sw, "Cannot resize a D3D12 swapchain while a frame is active");
        return false;
    }
    DXGI_SWAP_CHAIN_DESC1 desc;
    if (FAILED(IDXGISwapChain3_GetDesc1(p->swapchain, &desc)))
        return false;
    width = PL_DEF(width, (int) desc.Width);
    height = PL_DEF(height, (int) desc.Height);
    if (width == desc.Width && height == desc.Height && format == desc.Format)
        return true;

    // ResizeBuffers requires every queue reference to the old backbuffers to
    // be retired first. Resize is rare and is the one deliberately blocking
    // swapchain operation.
    // The cached wrappers reference the buffers that are about to be replaced.
    release_backbuffers(sw);

    pl_clock_t start = pl_clock_now();
    pl_gpu_finish(sw->gpu);
    pl_log_cpu_time(sw->gpu->log, start, pl_clock_now(),
                    "waiting for D3D12 queue idle before swapchain resize");
    start = pl_clock_now();
    UINT requested_width = PL_MAX(width, 1);
    UINT requested_height = PL_MAX(height, 1);
    HRESULT hr = IDXGISwapChain3_ResizeBuffers(p->swapchain, desc.BufferCount,
        requested_width, requested_height, format, desc.Flags);
    if (FAILED(hr)) {
        pl_d3d12_after_error(p->ctx, hr);
        PL_ERR(sw, "D3D12 swapchain resize failed: %s",
               pl_d3d12_hresult_to_str(hr));
        return false;
    }
    DXGI_SWAP_CHAIN_DESC1 resized;
    hr = IDXGISwapChain3_GetDesc1(p->swapchain, &resized);
    if (FAILED(hr)) {
        pl_d3d12_after_error(p->ctx, hr);
        PL_ERR(sw, "Reading the resized D3D12 swapchain failed: %s",
               pl_d3d12_hresult_to_str(hr));
        return false;
    }
    if (resized.Width != requested_width ||
        resized.Height != requested_height || resized.Format != format)
    {
        PL_ERR(sw, "D3D12 swapchain resize returned %ux%u format %s, "
               "requested %ux%u format %s",
               resized.Width, resized.Height,
               pl_d3d12_dxgi_format_name(resized.Format), requested_width,
               requested_height, pl_d3d12_dxgi_format_name(format));
        return false;
    }
    pl_log_cpu_time(sw->gpu->log, start, pl_clock_now(),
                    "resizing D3D12 swapchain buffers");
    p->format = resized.Format;
    return true;
}

static bool apply_color_config(pl_swapchain sw,
                               const struct pl_color_space *hint,
                               bool initial)
{
    struct d3d12_swapchain *p = PL_PRIV(sw);
    DXGI_FORMAT old_format = p->format;
    DXGI_COLOR_SPACE_TYPE old_color_space = p->color_space;
    DXGI_FORMAT format = pick_format(p, hint);
    if (initial)
        p->rejected_space = DXGI_COLOR_SPACE_CUSTOM;
    if (!initial && format == p->rejected_format)
        format = p->format;

    // The hint arrives once per presented frame, and is the same value on
    // almost all of them. Decide the configuration first and only touch DXGI
    // when something actually changes: SetColorSpace1() and especially
    // SetHDRMetaData() are driver/DWM round-trips, not cheap setters.
    DXGI_COLOR_SPACE_TYPE color_space =
        DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (p->params.color_space != DXGI_COLOR_SPACE_CUSTOM) {
        color_space = p->params.color_space;
    } else if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        color_space = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
    } else if (format == DXGI_FORMAT_R10G10B10A2_UNORM &&
               pl_color_transfer_is_hdr(hint->transfer))
    {
        color_space = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    } else if (pl_color_primaries_is_wide_gamut(hint->primaries)) {
        color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020;
    }

    const DXGI_COLOR_SPACE_TYPE wanted_space = color_space;
    if (color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 &&
        format != DXGI_FORMAT_R10G10B10A2_UNORM)
    {
        if (p->rejected_space != wanted_space)
            PL_WARN(sw, "HDR10 requires an RGB10_A2 swapchain; falling back to SDR");
        p->rejected_space = wanted_space;
        color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    }
    struct pl_color_space output = output_color_space(color_space, hint);

    if (!initial && format == p->format && color_space == p->color_space &&
        pl_color_space_equal(&output, &p->requested_csp))
        return true;

    // Support can appear at any time (e.g. when HDR is enabled in Windows), so
    // a rejected color space is probed again, but only that: nothing is set or
    // logged while the outcome stays the same.
    if (!initial && format == p->format && color_space == p->rejected_space &&
        p->color_space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 &&
        !check_color_space(p, color_space))
        return true;

    if (!resize_buffers(sw, 0, 0, format) && format != p->format) {
        PL_WARN(sw, "Falling back to the existing D3D12 swapchain format");
        p->rejected_format = format;
        format = p->format;
        // The color space was picked for the format that could not be
        // created; re-derive it, and let the checks below sort out a
        // combination the swapchain does not support.
        if (color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 &&
            format != DXGI_FORMAT_R10G10B10A2_UNORM)
        {
            PL_WARN(sw, "HDR10 requires an RGB10_A2 swapchain; "
                    "falling back to SDR");
            color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
            output = output_color_space(color_space, hint);
        }
    }

    if (!check_color_space(p, color_space)) {
        PL_WARN(sw, "DXGI color space %d is unavailable; falling back to SDR",
                (int) color_space);
        p->rejected_space = color_space;
        color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        output = pl_color_space_srgb;
        if (!check_color_space(p, color_space)) {
            PL_ERR(sw, "DXGI exposes no usable SDR presentation color space");
            return false;
        }
    } else if (color_space == wanted_space) {
        p->rejected_space = DXGI_COLOR_SPACE_CUSTOM;
    }
    HRESULT hr = IDXGISwapChain3_SetColorSpace1(p->swapchain, color_space);
    if (FAILED(hr)) {
        pl_d3d12_after_error(p->ctx, hr);
        return false;
    }

    p->requested_csp = output;
    IDXGISwapChain4 *swapchain4 = NULL;
    if (SUCCEEDED(IDXGISwapChain3_QueryInterface(p->swapchain,
            &IID_IDXGISwapChain4, (void **) &swapchain4)))
    {
        bool hdr = pl_color_transfer_is_hdr(output.transfer);
        DXGI_HDR_METADATA_HDR10 metadata = hdr10_metadata(&output.hdr);
        hr = IDXGISwapChain4_SetHDRMetaData(swapchain4,
            hdr ? DXGI_HDR_METADATA_TYPE_HDR10 : DXGI_HDR_METADATA_TYPE_NONE,
            hdr ? sizeof(metadata) : 0, hdr ? &metadata : NULL);
        if (FAILED(hr)) {
            PL_WARN(sw, "Setting HDR10 metadata failed: %s",
                    pl_d3d12_hresult_to_str(hr));
            output.hdr = (struct pl_hdr_metadata) {0};
        }
        IDXGISwapChain4_Release(swapchain4);
    }

    if (initial || format != old_format || color_space != old_color_space) {
        PL_INFO(sw, "D3D12 swapchain: format %s, color space %d",
                pl_d3d12_dxgi_format_name(format), (int) color_space);
    }
    p->format = format;
    p->color_space = color_space;
    p->output_csp = output;
    return true;
}

static void sw_destroy(pl_swapchain sw)
{
    struct d3d12_swapchain *p = PL_PRIV(sw);
    if (p->backbuffer) {
        pl_d3d12_hold_ex(sw->gpu, pl_d3d12_hold_params(
            .tex = p->backbuffer,
            .state = D3D12_RESOURCE_STATE_PRESENT));
        p->backbuffer = NULL;
    }
    release_backbuffers(sw);
    pl_gpu_finish(sw->gpu);
    if (p->latency_event)
        CloseHandle(p->latency_event);
    SAFE_RELEASE(p->swapchain);
    pl_free((void *) sw);
}

static int sw_latency(pl_swapchain sw)
{
    struct d3d12_swapchain *p = PL_PRIV(sw);
    return p->latency;
}

static bool sw_resize(pl_swapchain sw, int *width, int *height)
{
    struct d3d12_swapchain *p = PL_PRIV(sw);
    DXGI_SWAP_CHAIN_DESC1 desc;
    if (FAILED(IDXGISwapChain3_GetDesc1(p->swapchain, &desc)))
        return false;
    int w = PL_DEF(*width, (int) desc.Width);
    int h = PL_DEF(*height, (int) desc.Height);
    p->rejected_format = DXGI_FORMAT_UNKNOWN; // give it another chance
    if (!resize_buffers(sw, w, h, p->format))
        return false;
    if (FAILED(IDXGISwapChain3_GetDesc1(p->swapchain, &desc)))
        return false;
    *width = desc.Width;
    *height = desc.Height;
    return true;
}

static void sw_colorspace_hint(pl_swapchain sw,
                               const struct pl_color_space *hint)
{
    apply_color_config(sw, hint, false);
}

static bool sw_start_frame(pl_swapchain sw,
                           struct pl_swapchain_frame *out_frame)
{
    struct d3d12_swapchain *p = PL_PRIV(sw);
    if (p->ctx->is_failed || p->backbuffer)
        return false;
    if (p->latency_event) {
        DWORD wait = WaitForSingleObject(p->latency_event, 1000);
        if (wait != WAIT_OBJECT_0)
            return false;
    }

    UINT index = IDXGISwapChain3_GetCurrentBackBufferIndex(p->swapchain);
    if (index >= PL_ARRAY_SIZE(p->backbuffers))
        return false;

    if (!p->backbuffers[index]) {
        ID3D12Resource *resource = NULL;
        HRESULT hr = IDXGISwapChain3_GetBuffer(p->swapchain, index,
            &IID_ID3D12Resource, (void **) &resource);
        if (FAILED(hr)) {
            pl_d3d12_after_error(p->ctx, hr);
            return false;
        }
        D3D12_RESOURCE_DESC desc = pl_d3d12_resource_desc(resource);
        p->backbuffers[index] = pl_d3d12_wrap(sw->gpu, pl_d3d12_wrap_params(
            .resource = resource,
            .format = desc.Format,
            .width = desc.Width,
            .height = desc.Height));
        ID3D12Resource_Release(resource);
        if (!p->backbuffers[index])
            return false;
    }

    p->backbuffer = p->backbuffers[index];
    pl_d3d12_release_ex(sw->gpu, pl_d3d12_release_params(
        .tex = p->backbuffer,
        .state = D3D12_RESOURCE_STATE_PRESENT));

    int bits = 0;
    pl_fmt fmt = p->backbuffer->params.format;
    for (int i = 0; i < fmt->num_components; i++)
        bits = PL_MAX(bits, fmt->component_depth[i]);
    *out_frame = (struct pl_swapchain_frame) {
        .fbo = p->backbuffer,
        .flipped = false,
        .color_repr = {
            .sys = PL_COLOR_SYSTEM_RGB,
            .levels = PL_COLOR_LEVELS_FULL,
            .alpha = PL_ALPHA_UNKNOWN,
            .bits = { .sample_depth = bits, .color_depth = bits },
        },
        .color_space = p->output_csp,
    };
    return true;
}

static bool sw_submit_frame(pl_swapchain sw)
{
    struct d3d12_swapchain *p = PL_PRIV(sw);
    if (!p->backbuffer)
        return false;
    bool ok = pl_d3d12_hold_ex(sw->gpu, pl_d3d12_hold_params(
        .tex = p->backbuffer,
        .state = D3D12_RESOURCE_STATE_PRESENT));
    if (!ok) {
        // Do not leave a failed/unheld wrapper cached in `p->backbuffers`
        // where a subsequent start_frame() would reuse it in an inconsistent
        // state.
        for (int i = 0; i < PL_ARRAY_SIZE(p->backbuffers); i++) {
            if (p->backbuffers[i] == p->backbuffer) {
                pl_tex_destroy(sw->gpu, &p->backbuffers[i]);
                break;
            }
        }
    }
    // The wrapper stays cached (and held) until this backbuffer index comes
    // around again; only the "a frame is active" marker is cleared here.
    p->backbuffer = NULL;
    p->frame_fences[p->num_frames++ % PL_ARRAY_SIZE(p->frame_fences)] =
        pl_d3d12_cmd_submit(sw->gpu);
    return ok && !p->ctx->is_failed;
}

static void sw_swap_buffers(pl_swapchain sw)
{
    struct d3d12_swapchain *p = PL_PRIV(sw);
    UINT interval = PL_MIN(PL_MAX(p->params.sync_interval, 0), 4);
    UINT flags = interval == 0 && p->tearing ? DXGI_PRESENT_ALLOW_TEARING : 0;
    if (flags && !p->tearing_presented) {
        p->tearing_presented = true;
        PL_INFO(sw, "presenting with DXGI_PRESENT_ALLOW_TEARING (sync "
                "interval 0) for the first time");
    }
    HRESULT hr = IDXGISwapChain3_Present(p->swapchain, interval, flags);
    if (hr == DXGI_STATUS_OCCLUDED)
        return;
    if (FAILED(hr))
        pl_d3d12_after_error(p->ctx, hr);
}

static const struct pl_sw_fns swapchain_fns = {
    .destroy = sw_destroy,
    .latency = sw_latency,
    .resize = sw_resize,
    .colorspace_hint = sw_colorspace_hint,
    .start_frame = sw_start_frame,
    .submit_frame = sw_submit_frame,
    .swap_buffers = sw_swap_buffers,
};

static IDXGISwapChain3 *create_swapchain(struct d3d12_ctx *ctx,
    const struct pl_d3d12_swapchain_params *params, DXGI_FORMAT format,
    bool *out_tearing, int *out_latency)
{
    IDXGIFactory2 *factory = NULL;
    IDXGIFactory5 *factory5 = NULL;
    IDXGISwapChain1 *swapchain1 = NULL;
    IDXGISwapChain3 *swapchain3 = NULL;
    HRESULT hr;
    if (!ctx->adapter || FAILED(IDXGIAdapter1_GetParent(ctx->adapter,
            &IID_IDXGIFactory2, (void **) &factory)))
        return NULL;

    BOOL tearing = FALSE;
    // DXGI variable-refresh-rate presentation requires a tearing-enabled
    // swapchain, and the capability must be established at creation time so
    // the runtime setter can switch per-present between synchronized and
    // variable presentation. Do not even advertise the capability when the
    // caller did not ask for it: display-resample must run against a fixed
    // VBlank clock.
    if (params->allow_tearing &&
        SUCCEEDED(IDXGIFactory2_QueryInterface(factory,
            &IID_IDXGIFactory5, (void **) &factory5)))
    {
        IDXGIFactory5_CheckFeatureSupport(factory5,
            DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing));
    }
    int latency = PL_DEF(params->max_frame_latency, ctx->max_frame_latency);
    int buffers = PL_DEF(params->buffer_count, latency + 1);
    buffers = PL_MIN(PL_MAX(buffers, 2), DXGI_MAX_SWAP_CHAIN_BUFFERS);
    latency = PL_MIN(PL_MAX(latency, 1), buffers - 1);
    UINT width = PL_DEF(params->width, 1);
    UINT height = PL_DEF(params->height, 1);
    if (params->window && !params->width && !params->height) {
        RECT rc;
        if (GetClientRect(params->window, &rc)) {
            width = PL_MAX(rc.right - rc.left, 1);
            height = PL_MAX(rc.bottom - rc.top, 1);
        }
    }
    DXGI_SWAP_CHAIN_DESC1 desc = {
        .Width = width,
        .Height = height,
        .Format = format,
        .SampleDesc = { .Count = 1 },
        .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
        .BufferCount = buffers,
        // mpv keeps an HWND swapchain pixel-matched to the client area. When
        // entering fullscreen, however, DWM can present the old window-sized
        // buffer before the render thread has processed WM_SIZE and called
        // ResizeBuffers. STRETCH deforms that buffer to the new 16:9 client
        // area. NONE keeps its pixels (and therefore its aspect ratio) intact
        // until the correctly sized fullscreen buffer is ready. Composition
        // and CoreWindow users retain their existing scaling behavior.
        .Scaling = params->window ? DXGI_SCALING_NONE : DXGI_SCALING_STRETCH,
        .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD,
        .AlphaMode = params->window ? DXGI_ALPHA_MODE_IGNORE
                                    : DXGI_ALPHA_MODE_PREMULTIPLIED,
        .Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                 (tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0),
    };
    if (params->window) {
        hr = IDXGIFactory2_CreateSwapChainForHwnd(factory,
            (IUnknown *) ctx->queue, params->window, &desc, NULL, NULL,
            &swapchain1);
    } else if (params->core_window) {
        hr = IDXGIFactory2_CreateSwapChainForCoreWindow(factory,
            (IUnknown *) ctx->queue, params->core_window, &desc, NULL,
            &swapchain1);
    } else {
        hr = IDXGIFactory2_CreateSwapChainForComposition(factory,
            (IUnknown *) ctx->queue, &desc, NULL, &swapchain1);
    }
    if (FAILED(hr)) {
        pl_d3d12_after_error(ctx, hr);
        goto done;
    }
    if (params->window)
        IDXGIFactory2_MakeWindowAssociation(factory, params->window,
            DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES |
            DXGI_MWA_NO_PRINT_SCREEN);
    if (FAILED(IDXGISwapChain1_QueryInterface(swapchain1,
            &IID_IDXGISwapChain3, (void **) &swapchain3)))
        goto done;
    *out_tearing = tearing;
    *out_latency = latency;

done:
    SAFE_RELEASE(swapchain1);
    SAFE_RELEASE(factory5);
    SAFE_RELEASE(factory);
    return swapchain3;
}

void pl_d3d12_swapchain_set_sync_interval(pl_swapchain sw, int sync_interval)
{
    if (!sw || !pl_d3d12_get(sw->gpu))
        return;
    struct d3d12_swapchain *p = PL_PRIV(sw);
    sync_interval = PL_MIN(PL_MAX(sync_interval, 0), 4);
    if (p->params.sync_interval == sync_interval)
        return;
    // Read back by sw_swap_buffers() on every present. A tearing-enabled
    // swapchain may switch between synchronized and variable-refresh
    // presentation per frame; a swapchain created without ALLOW_TEARING
    // always presents synchronized regardless of the interval.
    PL_TRACE(sw, "Switching present mode: sync interval %d -> %d%s",
           p->params.sync_interval, sync_interval,
           sync_interval == 0 && p->tearing ? " (VRR/tearing)" : "");
    p->params.sync_interval = sync_interval;
}

bool pl_d3d12_swapchain_frame_done(pl_swapchain sw, int age, uint64_t timeout)
{
    if (!sw || !pl_d3d12_get(sw->gpu))
        return true;
    struct d3d12_swapchain *p = PL_PRIV(sw);
    if (age < 0 || age >= PL_ARRAY_SIZE(p->frame_fences) || age >= p->num_frames)
        return true;
    uint64_t index = p->num_frames - 1 - age;
    uint64_t fence = p->frame_fences[index % PL_ARRAY_SIZE(p->frame_fences)];
    return pl_d3d12_poll_fence(sw->gpu, fence, timeout);
}

IDXGISwapChain3 *pl_d3d12_swapchain_unwrap(pl_swapchain sw)
{
    if (!sw || !pl_d3d12_get(sw->gpu))
        return NULL;
    struct d3d12_swapchain *p = PL_PRIV(sw);
    IDXGISwapChain3_AddRef(p->swapchain);
    return p->swapchain;
}

pl_swapchain pl_d3d12_create_swapchain(
    pl_d3d12 d3d12, const struct pl_d3d12_swapchain_params *params)
{
    if (!d3d12)
        return NULL;
    const struct pl_d3d12_swapchain_params defaults = {
        PL_D3D12_SWAPCHAIN_DEFAULTS
        .color_space = DXGI_COLOR_SPACE_CUSTOM,
    };
    params = PL_DEF(params, &defaults);
    struct d3d12_ctx *ctx = PL_PRIV(d3d12);
    struct pl_swapchain_t *sw = pl_zalloc_obj(NULL, sw,
                                               struct d3d12_swapchain);
    *sw = (struct pl_swapchain_t) {
        .log = d3d12->gpu->log,
        .gpu = d3d12->gpu,
    };
    struct d3d12_swapchain *p = PL_PRIV(sw);
    *p = (struct d3d12_swapchain) {
        .impl = swapchain_fns,
        .params = *params,
        .ctx = ctx,
        .color_space = DXGI_COLOR_SPACE_CUSTOM,
    };
    DXGI_FORMAT initial = params->format != DXGI_FORMAT_UNKNOWN
                        ? params->format : DXGI_FORMAT_R8G8B8A8_UNORM;
    if (params->swapchain) {
        p->swapchain = params->swapchain;
        IDXGISwapChain3_AddRef(p->swapchain);
        DXGI_SWAP_CHAIN_DESC1 desc;
        if (FAILED(IDXGISwapChain3_GetDesc1(p->swapchain, &desc)))
            goto error;
        initial = desc.Format;
        p->tearing = !!(desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
        p->latency = PL_DEF(params->max_frame_latency,
            PL_DEF(ctx->max_frame_latency,
                   PL_MAX((int) desc.BufferCount - 1, 1)));
    } else {
        p->swapchain = create_swapchain(ctx, params, initial, &p->tearing,
                                        &p->latency);
        if (!p->swapchain)
            goto error;
    }
    int interval = PL_MIN(PL_MAX(params->sync_interval, 0), 4);
    PL_INFO(sw, "D3D12 presentation: sync interval %d, VRR/tearing %s",
            interval,
            p->tearing ? (interval == 0 ? "enabled" : "capable")
                       : "blocked");
    p->format = initial;

    IDXGISwapChain2 *swapchain2 = NULL;
    if (SUCCEEDED(IDXGISwapChain3_QueryInterface(p->swapchain,
            &IID_IDXGISwapChain2, (void **) &swapchain2)))
    {
        IDXGISwapChain2_SetMaximumFrameLatency(swapchain2, p->latency);
        p->latency_event =
            IDXGISwapChain2_GetFrameLatencyWaitableObject(swapchain2);
        IDXGISwapChain2_Release(swapchain2);
    }
    if (!apply_color_config(sw, &pl_color_space_srgb, true))
        goto error;
    return sw;

error:
    PL_FATAL(d3d12->gpu, "Failed creating D3D12 swapchain");
    sw_destroy(sw);
    return NULL;
}
