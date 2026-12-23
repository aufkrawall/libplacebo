/*
 * This file is part of libplacebo.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "../common.h"
#include "../log.h"

#include <libplacebo/d3d12.h>

const struct pl_d3d12_params pl_d3d12_default_params = { PL_D3D12_DEFAULTS };

pl_d3d12 pl_d3d12_create(pl_log log, const struct pl_d3d12_params *params)
{
    pl_fatal(log, "libplacebo compiled without D3D12 support!");
    return NULL;
}

void pl_d3d12_destroy(pl_d3d12 *d3d12)
{
    pl_assert(!*d3d12);
}

pl_d3d12 pl_d3d12_get(pl_gpu gpu)
{
    return NULL;
}

pl_swapchain pl_d3d12_create_swapchain(
    pl_d3d12 d3d12, const struct pl_d3d12_swapchain_params *params)
{
    pl_unreachable();
}

void pl_d3d12_swapchain_set_sync_interval(pl_swapchain sw, int sync_interval)
{
    pl_unreachable();
}

bool pl_d3d12_swapchain_frame_done(pl_swapchain sw, int age, uint64_t timeout)
{
    pl_unreachable();
}

bool pl_d3d12_idle(pl_d3d12 d3d12)
{
    pl_unreachable();
}

bool pl_d3d12_record_bufs(pl_gpu gpu,
                          const struct pl_d3d12_record_params *params)
{
    pl_unreachable();
}

IDXGISwapChain3 *pl_d3d12_swapchain_unwrap(pl_swapchain sw)
{
    pl_unreachable();
}

pl_tex pl_d3d12_wrap(pl_gpu gpu, const struct pl_d3d12_wrap_params *params)
{
    pl_unreachable();
}

ID3D12Resource *pl_d3d12_unwrap(pl_gpu gpu, pl_tex tex,
                                 unsigned *out_subresource,
                                 DXGI_FORMAT *out_format)
{
    pl_unreachable();
}

void pl_d3d12_release_ex(pl_gpu gpu,
                          const struct pl_d3d12_release_params *params)
{
    pl_unreachable();
}

bool pl_d3d12_hold_ex(pl_gpu gpu, const struct pl_d3d12_hold_params *params)
{
    pl_unreachable();
}
