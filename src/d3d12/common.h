/*
 * This file is part of libplacebo.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>

#include "../common.h"
#include "../log.h"

#include <libplacebo/d3d12.h>

struct d3d12_ctx {
    pl_log log;
    pl_d3d12 d3d12;
    ID3D12Device *dev;             // borrowed from d3d12
    ID3D12CommandQueue *queue;     // borrowed from d3d12
    IDXGIAdapter1 *adapter;

    ID3D12InfoQueue *iqueue;
    ID3D12DebugDevice2 *debug_dev2;
    ID3D12DebugDevice *debug_dev;
    D3D12_MESSAGE *debug_msg;
    int max_frame_latency;

    bool is_failed;
};

// DDK value occasionally returned instead of DXGI_ERROR_DEVICE_REMOVED.
#define D3DDDIERR_DEVICEREMOVED (0x88760870)
