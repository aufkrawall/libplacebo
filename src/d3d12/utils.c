/*
 * This file is part of libplacebo.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <string.h>
#include "utils.h"

static const char *hresult_name(HRESULT hr)
{
    switch (hr) {
#define CASE(x) case x: return #x
    CASE(S_OK); CASE(S_FALSE); CASE(E_ABORT); CASE(E_ACCESSDENIED);
    CASE(E_FAIL); CASE(E_HANDLE); CASE(E_INVALIDARG); CASE(E_NOINTERFACE);
    CASE(E_NOTIMPL); CASE(E_OUTOFMEMORY); CASE(E_POINTER); CASE(E_UNEXPECTED);
    CASE(DXGI_ERROR_ACCESS_DENIED); CASE(DXGI_ERROR_ACCESS_LOST);
    CASE(DXGI_ERROR_CANNOT_PROTECT_CONTENT); CASE(DXGI_ERROR_DEVICE_HUNG);
    CASE(DXGI_ERROR_DEVICE_REMOVED); CASE(DXGI_ERROR_DEVICE_RESET);
    CASE(DXGI_ERROR_DRIVER_INTERNAL_ERROR); CASE(DXGI_ERROR_INVALID_CALL);
    CASE(DXGI_ERROR_MORE_DATA); CASE(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
    CASE(DXGI_ERROR_NOT_FOUND); CASE(DXGI_ERROR_UNSUPPORTED);
#undef CASE
    default: return NULL;
    }
}

char *pl_d3d12_hresult_to_str_buf(char *buf, size_t size, HRESULT hr)
{
    const char *name = hresult_name(hr);
    if (name) {
        snprintf(buf, size, "%s (0x%08lx)", name, (unsigned long) hr);
        return buf;
    }

    char *msg = NULL;
    DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER |
                  FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    FormatMessageA(flags, NULL, hr, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                   (char *) &msg, 0, NULL);
    if (msg) {
        size_t len = strlen(msg);
        while (len && (msg[len - 1] == '\r' || msg[len - 1] == '\n'))
            msg[--len] = '\0';
        snprintf(buf, size, "%s (0x%08lx)", msg, (unsigned long) hr);
        LocalFree(msg);
    } else {
        snprintf(buf, size, "HRESULT 0x%08lx", (unsigned long) hr);
    }
    return buf;
}

char *pl_d3d12_to_utf8(void *alloc, const wchar_t *str)
{
    int count = WideCharToMultiByte(CP_UTF8, 0, str, -1, NULL, 0, NULL, NULL);
    if (count <= 0)
        return pl_strdup0(alloc, pl_str0("<unknown>"));
    char *ret = pl_calloc_ptr(alloc, count, ret);
    WideCharToMultiByte(CP_UTF8, 0, str, -1, ret, count, NULL, NULL);
    return ret;
}

struct d3d12_dll_version pl_d3d12_get_dll_version(const wchar_t *name)
{
    struct d3d12_dll_version ret = {0};
    DWORD size = GetFileVersionInfoSizeW(name, &(DWORD){0});
    if (!size)
        return ret;

    void *data = pl_alloc(NULL, size);
    if (!GetFileVersionInfoW(name, 0, size, data))
        goto done;

    VS_FIXEDFILEINFO *ffi = NULL;
    UINT len = 0;
    if (!VerQueryValueW(data, L"\\", (void **) &ffi, &len) || len < sizeof(*ffi))
        goto done;

    ret = (struct d3d12_dll_version) {
        .major = HIWORD(ffi->dwFileVersionMS),
        .minor = LOWORD(ffi->dwFileVersionMS),
        .build = HIWORD(ffi->dwFileVersionLS),
        .revision = LOWORD(ffi->dwFileVersionLS),
    };

done:
    pl_free(data);
    return ret;
}

static void flush_message_queue(struct d3d12_ctx *ctx, const char *header,
                                bool live_report)
{
    if (!ctx->iqueue)
        return;

    static const enum pl_log_level levels[] = {
        [D3D12_MESSAGE_SEVERITY_CORRUPTION] = PL_LOG_FATAL,
        [D3D12_MESSAGE_SEVERITY_ERROR]      = PL_LOG_ERR,
        [D3D12_MESSAGE_SEVERITY_WARNING]    = PL_LOG_WARN,
        [D3D12_MESSAGE_SEVERITY_INFO]       = PL_LOG_DEBUG,
        [D3D12_MESSAGE_SEVERITY_MESSAGE]    = PL_LOG_TRACE,
    };

    uint64_t messages = ID3D12InfoQueue_GetNumStoredMessagesAllowedByRetrievalFilter(ctx->iqueue);
    bool printed = false;
    for (uint64_t i = 0; i < messages; i++) {
        SIZE_T len = 0;
        if (FAILED(ID3D12InfoQueue_GetMessage(ctx->iqueue, i, NULL, &len)))
            break;
        pl_grow((void *) ctx->d3d12, &ctx->debug_msg, len);
        if (FAILED(ID3D12InfoQueue_GetMessage(ctx->iqueue, i, ctx->debug_msg, &len)))
            break;

        // ReportLiveDeviceObjects necessarily runs through an interface that
        // keeps the device alive. Other users (for example a video decoder)
        // may also still own the shared device when libplacebo is destroyed.
        // Neither is a child-object leak; all actionable live children have
        // their own D3D12_MESSAGE_ID_LIVE_* identifiers and remain visible.
        if (live_report &&
            (ctx->debug_msg->ID == D3D12_MESSAGE_ID_LIVE_OBJECT_SUMMARY ||
             ctx->debug_msg->ID == D3D12_MESSAGE_ID_LIVE_DEVICE))
            continue;

        enum pl_log_level level = levels[ctx->debug_msg->Severity];
        if (!printed && pl_msg_test(ctx->log, level)) {
            PL_MSG(ctx, level, "%s:", header);
            printed = true;
        }
        PL_MSG(ctx, level, " %d: %s", (int) ctx->debug_msg->ID,
               ctx->debug_msg->pDescription);
        if (ctx->debug_msg->Severity <= D3D12_MESSAGE_SEVERITY_ERROR)
            pl_debug_abort();
    }
    ID3D12InfoQueue_ClearStoredMessages(ctx->iqueue);
}

void pl_d3d12_flush_message_queue(struct d3d12_ctx *ctx, const char *header)
{
    flush_message_queue(ctx, header, false);
}

void pl_d3d12_flush_live_object_report(struct d3d12_ctx *ctx)
{
    flush_message_queue(ctx, "D3D12 live-object report", true);
}

static const char *dred_name(const char *name_a, const wchar_t *name_w,
                             char **tmp)
{
    if (name_a && name_a[0])
        return name_a;
    if (name_w && name_w[0]) {
        *tmp = pl_d3d12_to_utf8(NULL, name_w);
        return *tmp;
    }
    return "<unnamed>";
}

static void report_dred_allocations(struct d3d12_ctx *ctx, const char *kind,
                                    const D3D12_DRED_ALLOCATION_NODE *node)
{
    int count = 0;
    for (; node && count < 32; node = node->pNext, count++) {
        char *tmp = NULL;
        const char *name = dred_name(node->ObjectNameA, node->ObjectNameW,
                                     &tmp);
        PL_ERR(ctx, "    %s allocation: %s (type %u)", kind, name,
               (unsigned) node->AllocationType);
        pl_free(tmp);
    }
    if (node)
        PL_ERR(ctx, "    Additional %s allocations omitted", kind);
}

void pl_d3d12_report_dred(struct d3d12_ctx *ctx)
{
    // DRED is requested only with the debug path and is queried dynamically,
    // so the Windows 10 1607 runtime remains a valid baseline.
    if (!ctx->iqueue && !ctx->debug_dev && !ctx->debug_dev2)
        return;

    ID3D12DeviceRemovedExtendedData *dred = NULL;
    if (FAILED(ID3D12Device_QueryInterface(ctx->dev,
            &IID_ID3D12DeviceRemovedExtendedData, (void **) &dred)))
        return;

    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT breadcrumbs = {0};
    if (SUCCEEDED(ID3D12DeviceRemovedExtendedData_GetAutoBreadcrumbsOutput(
            dred, &breadcrumbs)))
    {
        const D3D12_AUTO_BREADCRUMB_NODE *node =
            breadcrumbs.pHeadAutoBreadcrumbNode;
        for (int count = 0; node && count < 32; node = node->pNext, count++) {
            char *tmp = NULL;
            const char *name = dred_name(node->pCommandListDebugNameA,
                                         node->pCommandListDebugNameW, &tmp);
            UINT completed = node->pLastBreadcrumbValue
                           ? *node->pLastBreadcrumbValue : 0;
            int last_op = -1;
            if (completed && completed <= node->BreadcrumbCount &&
                node->pCommandHistory)
                last_op = node->pCommandHistory[completed - 1];
            PL_ERR(ctx, "DRED breadcrumb: %s completed %u/%u, last op %d",
                   name, completed, node->BreadcrumbCount, last_op);
            pl_free(tmp);
        }
    }

    D3D12_DRED_PAGE_FAULT_OUTPUT fault = {0};
    if (SUCCEEDED(ID3D12DeviceRemovedExtendedData_GetPageFaultAllocationOutput(
            dred, &fault)) && fault.PageFaultVA)
    {
        PL_ERR(ctx, "DRED page fault at GPU virtual address 0x%016llx",
               (unsigned long long) fault.PageFaultVA);
        report_dred_allocations(ctx, "live",
                                fault.pHeadExistingAllocationNode);
        report_dred_allocations(ctx, "recently freed",
                                fault.pHeadRecentFreedAllocationNode);
    }
    ID3D12DeviceRemovedExtendedData_Release(dred);
}

HRESULT pl_d3d12_check_device_removed(struct d3d12_ctx *ctx, HRESULT hr)
{
    if (!ctx->dev)
        return hr;
    bool was_failed = ctx->is_failed;
    switch (hr) {
    case DXGI_ERROR_DEVICE_HUNG:
    case DXGI_ERROR_DEVICE_RESET:
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
        ctx->is_failed = true;
        break;
    case D3DDDIERR_DEVICEREMOVED:
    case DXGI_ERROR_DEVICE_REMOVED:
        hr = ID3D12Device_GetDeviceRemovedReason(ctx->dev);
        ctx->is_failed = true;
        break;
    }
    if (ctx->is_failed) {
        PL_ERR(ctx, "Direct3D 12 device lost: %s", pl_d3d12_hresult_to_str(hr));
        if (!was_failed)
            pl_d3d12_report_dred(ctx);
    }
    return hr;
}

HRESULT pl_d3d12_after_error(struct d3d12_ctx *ctx, HRESULT hr)
{
    hr = pl_d3d12_check_device_removed(ctx, hr);
    pl_d3d12_flush_message_queue(ctx, "After Direct3D 12 error");
    return hr;
}

const char *pl_d3d12_dxgi_format_name(DXGI_FORMAT fmt)
{
    switch (fmt) {
#define FMT(x) case DXGI_FORMAT_##x: return #x
    FMT(UNKNOWN); FMT(R8_UNORM); FMT(R8G8_UNORM); FMT(R8G8B8A8_UNORM);
    FMT(B8G8R8A8_UNORM); FMT(R10G10B10A2_UNORM); FMT(R16_UNORM);
    FMT(R16G16_UNORM); FMT(R16G16B16A16_UNORM); FMT(R16_FLOAT);
    FMT(R16G16_FLOAT); FMT(R16G16B16A16_FLOAT); FMT(R32_FLOAT);
    FMT(R32G32_FLOAT); FMT(R32G32B32_FLOAT); FMT(R32G32B32A32_FLOAT);
    FMT(NV12); FMT(P010); FMT(P016);
#undef FMT
    default: return "<unknown>";
    }
}
