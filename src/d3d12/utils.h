/*
 * This file is part of libplacebo.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include "common.h"

void pl_d3d12_flush_message_queue(struct d3d12_ctx *ctx, const char *header);
void pl_d3d12_flush_live_object_report(struct d3d12_ctx *ctx);
HRESULT pl_d3d12_check_device_removed(struct d3d12_ctx *ctx, HRESULT hr);
HRESULT pl_d3d12_after_error(struct d3d12_ctx *ctx, HRESULT hr);
void pl_d3d12_report_dred(struct d3d12_ctx *ctx);

#define D3D12(call)                                                       \
    do {                                                                  \
        HRESULT hr_ = (call);                                             \
        if (FAILED(hr_)) {                                                \
            hr_ = pl_d3d12_after_error(ctx, hr_);                         \
            PL_ERR(ctx, "%s: %s (%s:%d)", #call,                        \
                   pl_d3d12_hresult_to_str(hr_), __FILE__, __LINE__);      \
            goto error;                                                   \
        }                                                                 \
    } while (0)

#define SAFE_RELEASE(iface)                   \
    do {                                      \
        if (iface)                            \
            (iface)->lpVtbl->Release(iface);  \
        (iface) = NULL;                       \
    } while (0)

#define pl_d3d12_hresult_to_str(hr) \
    pl_d3d12_hresult_to_str_buf((char[256]){0}, 256, (hr))
char *pl_d3d12_hresult_to_str_buf(char *buf, size_t size, HRESULT hr);

char *pl_d3d12_to_utf8(void *alloc, const wchar_t *str);

struct d3d12_dll_version {
    uint16_t major, minor, build, revision;
};

struct d3d12_dll_version pl_d3d12_get_dll_version(const wchar_t *name);
const char *pl_d3d12_dxgi_format_name(DXGI_FORMAT fmt);
