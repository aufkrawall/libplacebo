/*
 * This file is part of libplacebo.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <initguid.h>
#include "gpu.h"

#define DXGI_ADAPTER_FLAG_SOFTWARE 2

typedef HRESULT (WINAPI *PFN_CREATE_DXGI_FACTORY2)(UINT, REFIID, void **);

const struct pl_d3d12_params pl_d3d12_default_params = { PL_D3D12_DEFAULTS };

// Lazy-loading of D3D12 and DXGI functions.
// This allows libplacebo to be compiled without D3D12 support and
// gracefully fail at runtime if the D3D12 runtime is not available.
//
// The INIT_ONCE mechanism ensures thread-safe one-time initialization.
// Function pointers are resolved at load time, not at device creation,
// which allows early detection of missing D3D12 support.
static INIT_ONCE d3d12_once = INIT_ONCE_STATIC_INIT;
static PFN_D3D12_CREATE_DEVICE pD3D12CreateDevice;
static PFN_D3D12_GET_DEBUG_INTERFACE pD3D12GetDebugInterface;
static PFN_CREATE_DXGI_FACTORY2 pCreateDXGIFactory2;

static void load_d3d12(void)
{
    BOOL pending = FALSE;
    if (!InitOnceBeginInitialize(&d3d12_once, 0, &pending, NULL) || !pending)
        return;

    HMODULE d3d12 = LoadLibraryW(L"d3d12.dll");
    if (d3d12) {
        pD3D12CreateDevice = (void *) GetProcAddress(d3d12, "D3D12CreateDevice");
        pD3D12GetDebugInterface = (void *) GetProcAddress(d3d12, "D3D12GetDebugInterface");
    }
    HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    if (dxgi)
        pCreateDXGIFactory2 = (void *) GetProcAddress(dxgi, "CreateDXGIFactory2");
    InitOnceComplete(&d3d12_once, 0, NULL);
}

static bool luid_is_zero(LUID luid)
{
    return luid.LowPart == 0 && luid.HighPart == 0;
}

static bool luid_equal(LUID a, LUID b)
{
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

// Find a suitable D3D12 adapter.
// This function selects an adapter based on the following criteria:
// 1. If a specific adapter is provided, use it (with AddRef)
// 2. If force_software is set, use WARP (software renderer)
// 3. Otherwise, enumerate adapters and select the first one that:
//    - Matches the requested LUID (if any)
//    - Is not software (unless allow_software is set)
//    - Supports the minimum feature level
//
// The function prefers high-performance adapters when using DXGI 1.6
// (factory6), which typically selects the discrete GPU on hybrid systems.
//
// Returns NULL if no suitable adapter is found.
static IDXGIAdapter1 *find_adapter(struct d3d12_ctx *ctx,
                                   const struct pl_d3d12_params *params,
                                   IDXGIFactory6 *factory6,
                                   IDXGIFactory4 *factory4)
{
    IDXGIAdapter1 *adapter = NULL;
    HRESULT hr;

    if (params->adapter) {
        IDXGIAdapter1_AddRef(params->adapter);
        return params->adapter;
    }

    if (params->force_software) {
        if (!factory4)
            return NULL;
        D3D12(IDXGIFactory4_EnumWarpAdapter(factory4, &IID_IDXGIAdapter1,
                                             (void **) &adapter));
        return adapter;
    }

    for (UINT i = 0;; i++) {
        if (factory6) {
            hr = IDXGIFactory6_EnumAdapterByGpuPreference(
                factory6, i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                &IID_IDXGIAdapter1, (void **) &adapter);
        } else {
            hr = IDXGIFactory4_EnumAdapters1(factory4, i, &adapter);
        }
        if (hr == DXGI_ERROR_NOT_FOUND)
            break;
        if (FAILED(hr))
            goto error;

        DXGI_ADAPTER_DESC1 desc = {0};
        if (FAILED(IDXGIAdapter1_GetDesc1(adapter, &desc)))
            goto error;
        bool software = !!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE);
        bool luid_match = luid_is_zero(params->adapter_luid) ||
                          luid_equal(desc.AdapterLuid, params->adapter_luid);
        bool allowed = !software || params->allow_software;
        if (luid_match && allowed && SUCCEEDED(pD3D12CreateDevice(
                (IUnknown *) adapter, params->min_feature_level,
                &IID_ID3D12Device, NULL)))
        {
            return adapter;
        }
        SAFE_RELEASE(adapter);
    }

    // EnumAdapterByGpuPreference normally excludes WARP. `allow_software`
    // therefore needs an explicit last-resort probe so systems without a
    // usable hardware adapter retain the documented software fallback.
    if (params->allow_software && luid_is_zero(params->adapter_luid) &&
        factory4 && SUCCEEDED(IDXGIFactory4_EnumWarpAdapter(factory4,
            &IID_IDXGIAdapter1, (void **) &adapter)))
    {
        if (SUCCEEDED(pD3D12CreateDevice((IUnknown *) adapter,
                params->min_feature_level, &IID_ID3D12Device, NULL)))
            return adapter;
        SAFE_RELEASE(adapter);
    }

    if (!luid_is_zero(params->adapter_luid))
        PL_ERR(ctx, "No D3D12 adapter matched LUID %08lx%08lx",
               params->adapter_luid.HighPart, params->adapter_luid.LowPart);
    return NULL;

error:
    SAFE_RELEASE(adapter);
    return NULL;
}

static bool init_debug(struct d3d12_ctx *ctx, bool enable, bool external)
{
    if (!enable || !pD3D12GetDebugInterface)
        return true;

    ID3D12Debug *debug = NULL;
    HRESULT hr = pD3D12GetDebugInterface(&IID_ID3D12Debug, (void **) &debug);
    if (FAILED(hr)) {
        PL_WARN(ctx, "D3D12 debug layer unavailable: %s",
                pl_d3d12_hresult_to_str(hr));
        return true;
    }
    ID3D12Debug_EnableDebugLayer(debug);
    SAFE_RELEASE(debug);

    if (!external) {
        ID3D12DeviceRemovedExtendedDataSettings *dred = NULL;
        if (SUCCEEDED(pD3D12GetDebugInterface(
                &IID_ID3D12DeviceRemovedExtendedDataSettings,
                (void **) &dred)))
        {
            ID3D12DeviceRemovedExtendedDataSettings_SetAutoBreadcrumbsEnablement(
                dred, D3D12_DRED_ENABLEMENT_FORCED_ON);
            ID3D12DeviceRemovedExtendedDataSettings_SetPageFaultEnablement(
                dred, D3D12_DRED_ENABLEMENT_FORCED_ON);
            ID3D12DeviceRemovedExtendedDataSettings_Release(dred);
        }
    }

    // Imported devices were created before the debug layer could be enabled,
    // but may still expose the queue when their creator enabled it.
    if (external)
        PL_DEBUG(ctx, "Using externally created D3D12 device");
    return true;
}

static bool supports_feature_level(struct d3d12_ctx *ctx,
                                   ID3D12Device *device,
                                   D3D_FEATURE_LEVEL minimum)
{
    D3D12_FEATURE_DATA_FEATURE_LEVELS levels = {
        .NumFeatureLevels = 1,
        .pFeatureLevelsRequested = &minimum,
    };
    HRESULT hr = ID3D12Device_CheckFeatureSupport(device,
        D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels));
    if (FAILED(hr)) {
        PL_FATAL(ctx, "Failed querying imported D3D12 device feature level: %s",
                 pl_d3d12_hresult_to_str(hr));
        return false;
    }
    if (levels.MaxSupportedFeatureLevel < minimum) {
        PL_FATAL(ctx, "Imported D3D12 device feature level %#x is below required %#x",
                 levels.MaxSupportedFeatureLevel, minimum);
        return false;
    }
    return true;
}

pl_d3d12 pl_d3d12_create(pl_log log, const struct pl_d3d12_params *params)
{
    struct pl_d3d12_params resolved =
        *PL_DEF(params, &pl_d3d12_default_params);
    resolved.min_feature_level = PL_DEF(resolved.min_feature_level,
                                        D3D_FEATURE_LEVEL_11_0);
    params = &resolved;
    bool success = false;
    IDXGIFactory4 *factory4 = NULL;
    IDXGIFactory6 *factory6 = NULL;
    ID3D12Device *queue_dev = NULL;
    HRESULT hr;

    struct pl_d3d12_t *d3d12 = pl_zalloc_obj(NULL, d3d12, struct d3d12_ctx);
    struct d3d12_ctx *ctx = PL_PRIV(d3d12);
    ctx->log = log;
    ctx->d3d12 = d3d12;
    ctx->max_frame_latency = PL_DEF(params->max_frame_latency, 2);

    load_d3d12();
    if (!pD3D12CreateDevice || !pCreateDXGIFactory2) {
        PL_FATAL(ctx, "Direct3D 12 or DXGI runtime is unavailable");
        goto error;
    }

    if (!init_debug(ctx, params->debug, !!params->device))
        goto error;

    UINT factory_flags = params->debug ? DXGI_CREATE_FACTORY_DEBUG : 0;
    hr = pCreateDXGIFactory2(factory_flags, &IID_IDXGIFactory4,
                             (void **) &factory4);
    if (FAILED(hr) && factory_flags)
        hr = pCreateDXGIFactory2(0, &IID_IDXGIFactory4, (void **) &factory4);
    D3D12(hr);
    IDXGIFactory4_QueryInterface(factory4, &IID_IDXGIFactory6,
                                 (void **) &factory6);

    if (params->device) {
        if (!supports_feature_level(ctx, params->device,
                                    params->min_feature_level))
            goto error;
        d3d12->device = params->device;
        ID3D12Device_AddRef(d3d12->device);
    } else {
        ctx->adapter = find_adapter(ctx, params, factory6, factory4);
        if (!ctx->adapter) {
            PL_FATAL(ctx, "No suitable Direct3D 12 adapter found");
            goto error;
        }
        D3D12(pD3D12CreateDevice((IUnknown *) ctx->adapter,
                                  params->min_feature_level,
                                  &IID_ID3D12Device,
                                  (void **) &d3d12->device));
    }
    ctx->dev = d3d12->device;

    if (params->queue) {
        D3D12(ID3D12CommandQueue_GetDevice(params->queue, &IID_ID3D12Device,
                                            (void **) &queue_dev));
        D3D12_COMMAND_QUEUE_DESC queue_desc;
        ID3D12CommandQueue_GetDesc(params->queue, &queue_desc);
        if (queue_dev != d3d12->device ||
            queue_desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
        {
            PL_FATAL(ctx, "Imported command queue is not a DIRECT queue from the imported device");
            goto error;
        }
        d3d12->queue = params->queue;
        ID3D12CommandQueue_AddRef(d3d12->queue);
    } else {
        D3D12_COMMAND_QUEUE_DESC qdesc = {
            .Type = D3D12_COMMAND_LIST_TYPE_DIRECT,
            .Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
        };
        D3D12(ID3D12Device_CreateCommandQueue(d3d12->device, &qdesc,
                                               &IID_ID3D12CommandQueue,
                                               (void **) &d3d12->queue));
    }
    ctx->queue = d3d12->queue;

    ID3D12Device_GetAdapterLuid(d3d12->device, &d3d12->adapter_luid);
    if (!ctx->adapter) {
        for (UINT i = 0;; i++) {
            IDXGIAdapter1 *adapter = NULL;
            hr = IDXGIFactory4_EnumAdapters1(factory4, i, &adapter);
            if (hr == DXGI_ERROR_NOT_FOUND)
                break;
            if (FAILED(hr))
                break;
            DXGI_ADAPTER_DESC1 desc = {0};
            IDXGIAdapter1_GetDesc1(adapter, &desc);
            if (luid_equal(desc.AdapterLuid, d3d12->adapter_luid)) {
                ctx->adapter = adapter;
                break;
            }
            SAFE_RELEASE(adapter);
        }
    }

    if (ctx->adapter) {
        DXGI_ADAPTER_DESC1 desc = {0};
        D3D12(IDXGIAdapter1_GetDesc1(ctx->adapter, &desc));
        char *name = pl_d3d12_to_utf8(NULL, desc.Description);
        d3d12->software = !!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
                          (desc.VendorId == 0x1414 && desc.DeviceId == 0x8c);
        PL_INFO(ctx, "Direct3D 12 device: %s", name);
        PL_INFO(ctx, "    PCI ID: %04x:%04x, LUID: %08lx%08lx",
                desc.VendorId, desc.DeviceId, desc.AdapterLuid.HighPart,
                desc.AdapterLuid.LowPart);
        pl_free(name);
    }

    if (params->debug) {
        ID3D12Device_QueryInterface(d3d12->device, &IID_ID3D12InfoQueue,
                                    (void **) &ctx->iqueue);
        // DebugDevice2 produces useful per-object lifetime diagnostics. Keep
        // the original interface as a runtime fallback for Windows 10 1607.
        if (FAILED(ID3D12Device_QueryInterface(d3d12->device,
                                               &IID_ID3D12DebugDevice2,
                                               (void **) &ctx->debug_dev2)))
        {
            ID3D12Device_QueryInterface(d3d12->device,
                                        &IID_ID3D12DebugDevice,
                                        (void **) &ctx->debug_dev);
        }
        if (ctx->iqueue) {
            // libplacebo render targets can be cleared to arbitrary values,
            // so no single optimized clear value can match every pass. This
            // message is only a performance hint and otherwise floods the
            // validation output.
            D3D12_MESSAGE_ID deny[] = {
                D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE,
            };
            D3D12_INFO_QUEUE_FILTER filter = {
                .DenyList = {
                    .NumIDs = PL_ARRAY_SIZE(deny),
                    .pIDList = deny,
                },
            };
            ID3D12InfoQueue_AddStorageFilterEntries(ctx->iqueue, &filter);
        }
    }

    d3d12->gpu = pl_gpu_create_d3d12(ctx, params);
    if (!d3d12->gpu)
        goto error;

    success = true;
error:
    SAFE_RELEASE(queue_dev);
    SAFE_RELEASE(factory6);
    SAFE_RELEASE(factory4);
    if (!success) {
        pl_d3d12_destroy((pl_d3d12 *) &d3d12);
        return NULL;
    }
    return d3d12;
}

void pl_d3d12_destroy(pl_d3d12 *ptr)
{
    pl_d3d12 d3d12 = *ptr;
    if (!d3d12)
        return;
    struct d3d12_ctx *ctx = PL_PRIV(d3d12);

    pl_gpu_destroy(d3d12->gpu);

    pl_d3d12_flush_message_queue(ctx, "Before D3D12 device destruction");

    // The queue is a device child and must be gone before live-object
    // reporting, otherwise the report would flag libplacebo's own reference.
    if (d3d12->queue)
        ID3D12CommandQueue_Release(d3d12->queue);
    if (ctx->debug_dev2) {
        ID3D12DebugDevice2_ReportLiveDeviceObjects(ctx->debug_dev2,
            D3D12_RLDO_SUMMARY | D3D12_RLDO_DETAIL |
            D3D12_RLDO_IGNORE_INTERNAL);
        pl_d3d12_flush_live_object_report(ctx);
    } else if (ctx->debug_dev) {
        ID3D12DebugDevice_ReportLiveDeviceObjects(ctx->debug_dev,
            D3D12_RLDO_SUMMARY | D3D12_RLDO_DETAIL |
            D3D12_RLDO_IGNORE_INTERNAL);
        pl_d3d12_flush_live_object_report(ctx);
    }
    SAFE_RELEASE(ctx->debug_dev2);
    SAFE_RELEASE(ctx->debug_dev);
    SAFE_RELEASE(ctx->iqueue);
    SAFE_RELEASE(ctx->adapter);
    if (d3d12->device)
        ID3D12Device_Release(d3d12->device);
    pl_free_ptr((void **) ptr);
}
