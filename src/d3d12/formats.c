/*
 * This file is part of libplacebo.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "gpu.h"

#define IDX(...) {__VA_ARGS__}
#define BITS(...) {__VA_ARGS__}
#define FMT(_name, _dxgi, _type, num, size, bits, order) \
    {                                                    \
        .dxgi = DXGI_FORMAT_##_dxgi##_##_type,           \
        .fmt = {                                         \
            .name = _name, .type = PL_FMT_##_type,       \
            .num_components = num,                       \
            .component_depth = bits,                     \
            .texel_size = size, .texel_align = 1,        \
            .internal_size = size, .host_bits = bits,    \
            .sample_order = order,                       \
        },                                               \
    }
#define REGFMT(name, dxgi, type, num, bits) \
    FMT(name, dxgi, type, num, (num) * (bits) / 8, \
        BITS(bits, bits, bits, bits), IDX(0, 1, 2, 3))
#define EMUFMT(_name, _dxgi, _type, in, en, ib, eb) \
    {                                               \
        .dxgi = DXGI_FORMAT_##_dxgi##_##_type,      \
        .fmt = {                                    \
            .name = _name, .type = PL_FMT_##_type,  \
            .num_components = en,                   \
            .component_depth = BITS(ib, ib, ib, ib),\
            .internal_size = (in) * (ib) / 8,       \
            .emulated = true,                       \
            .texel_size = (en) * (eb) / 8,          \
            .texel_align = (eb) / 8,                \
            .host_bits = BITS(eb, eb, eb, eb),      \
            .sample_order = IDX(0, 1, 2, 3),        \
        },                                          \
    }

const struct d3d12_format pl_d3d12_formats[] = {
    REGFMT("r8",       R8,           UNORM, 1,  8),
    REGFMT("rg8",      R8G8,         UNORM, 2,  8),
    EMUFMT("rgb8",     R8G8B8A8,     UNORM, 4, 3, 8, 8),
    REGFMT("rgba8",    R8G8B8A8,     UNORM, 4,  8),
    REGFMT("r16",      R16,          UNORM, 1, 16),
    REGFMT("rg16",     R16G16,       UNORM, 2, 16),
    EMUFMT("rgb16",    R16G16B16A16, UNORM, 4, 3, 16, 16),
    REGFMT("rgba16",   R16G16B16A16, UNORM, 4, 16),

    REGFMT("r8s",      R8,           SNORM, 1,  8),
    REGFMT("rg8s",     R8G8,         SNORM, 2,  8),
    REGFMT("rgba8s",   R8G8B8A8,     SNORM, 4,  8),
    REGFMT("r16s",     R16,          SNORM, 1, 16),
    REGFMT("rg16s",    R16G16,       SNORM, 2, 16),
    REGFMT("rgba16s",  R16G16B16A16, SNORM, 4, 16),

    REGFMT("r16hf",    R16,          FLOAT, 1, 16),
    REGFMT("rg16hf",   R16G16,       FLOAT, 2, 16),
    EMUFMT("rgb16hf",  R16G16B16A16, FLOAT, 4, 3, 16, 16),
    REGFMT("rgba16hf", R16G16B16A16, FLOAT, 4, 16),
    REGFMT("r32f",     R32,          FLOAT, 1, 32),
    REGFMT("rg32f",    R32G32,       FLOAT, 2, 32),
    REGFMT("rgb32f",   R32G32B32,    FLOAT, 3, 32),
    REGFMT("rgba32f",  R32G32B32A32, FLOAT, 4, 32),

    EMUFMT("r16f",     R16,          FLOAT, 1, 1, 16, 32),
    EMUFMT("rg16f",    R16G16,       FLOAT, 2, 2, 16, 32),
    EMUFMT("rgb16f",   R16G16B16A16, FLOAT, 4, 3, 16, 32),
    EMUFMT("rgba16f",  R16G16B16A16, FLOAT, 4, 4, 16, 32),

    REGFMT("r8u",      R8,           UINT, 1, 8),
    REGFMT("rg8u",     R8G8,         UINT, 2, 8),
    REGFMT("rgba8u",   R8G8B8A8,     UINT, 4, 8),
    REGFMT("r16u",     R16,          UINT, 1, 16),
    REGFMT("rg16u",    R16G16,       UINT, 2, 16),
    REGFMT("rgba16u",  R16G16B16A16, UINT, 4, 16),
    REGFMT("r32u",     R32,          UINT, 1, 32),
    REGFMT("rg32u",    R32G32,       UINT, 2, 32),
    REGFMT("rgb32u",   R32G32B32,    UINT, 3, 32),
    REGFMT("rgba32u",  R32G32B32A32, UINT, 4, 32),

    REGFMT("r8i",      R8,           SINT, 1, 8),
    REGFMT("rg8i",     R8G8,         SINT, 2, 8),
    REGFMT("rgba8i",   R8G8B8A8,     SINT, 4, 8),
    REGFMT("r16i",     R16,          SINT, 1, 16),
    REGFMT("rg16i",    R16G16,       SINT, 2, 16),
    REGFMT("rgba16i",  R16G16B16A16, SINT, 4, 16),
    REGFMT("r32i",     R32,          SINT, 1, 32),
    REGFMT("rg32i",    R32G32,       SINT, 2, 32),
    REGFMT("rgb32i",   R32G32B32,    SINT, 3, 32),
    REGFMT("rgba32i",  R32G32B32A32, SINT, 4, 32),

    FMT("rgb10a2",  R10G10B10A2, UNORM, 4, 4,
        BITS(10, 10, 10, 2), IDX(0, 1, 2, 3)),
    FMT("rgb10a2u", R10G10B10A2, UINT, 4, 4,
        BITS(10, 10, 10, 2), IDX(0, 1, 2, 3)),
    FMT("bgra8", B8G8R8A8, UNORM, 4, 4,
        BITS(8, 8, 8, 8), IDX(2, 1, 0, 3)),
    FMT("bgrx8", B8G8R8X8, UNORM, 3, 4,
        BITS(8, 8, 8), IDX(2, 1, 0)),
    FMT("rg11b10f", R11G11B10, FLOAT, 3, 4,
        BITS(11, 11, 10), IDX(0, 1, 2)),
    {0},
};

#undef EMUFMT
#undef REGFMT
#undef FMT
#undef BITS
#undef IDX

void pl_d3d12_setup_formats(struct pl_gpu_t *gpu)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    PL_ARRAY(pl_fmt) formats = {0};

    // Filter out formats that are not supported by this device, and query
    // their capabilities.
    //
    // Format capabilities are queried once at init time and cached in the
    // format structure. This avoids repeated CheckFeatureSupport calls during
    // rendering, which would be expensive and unnecessary since device
    // capabilities don't change during runtime.
    for (int i = 0; pl_d3d12_formats[i].dxgi; i++) {
        const struct d3d12_format *d3d = &pl_d3d12_formats[i];
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support = { .Format = d3d->dxgi };
        if (FAILED(ID3D12Device_CheckFeatureSupport(p->dev,
                D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))))
            continue;

        struct pl_fmt_t *fmt = pl_alloc_obj(gpu, fmt, struct d3d12_format *);
        const struct d3d12_format **priv = PL_PRIV(fmt);
        *fmt = d3d->fmt;
        *priv = d3d;

        for (int c = fmt->num_components; c < 4; c++) {
            fmt->component_depth[c] = 0;
            fmt->host_bits[c] = 0;
            fmt->sample_order[c] = 0;
        }

        D3D12_FORMAT_SUPPORT1 s1 = support.Support1;
        D3D12_FORMAT_SUPPORT2 s2 = support.Support2;
        // `sampleable` also covers integer texel loads. Integer formats do
        // not advertise SHADER_SAMPLE, but are valid SRVs and compile to
        // Texture*.Load in HLSL. SHADER_SAMPLE is only needed for filtering.
        if (s1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D)
            fmt->caps |= PL_FMT_CAP_SAMPLEABLE;
        if (s1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE)
            fmt->caps |= PL_FMT_CAP_LINEAR;
        if (s1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)
            fmt->caps |= PL_FMT_CAP_RENDERABLE;
        if ((s1 & (D3D12_FORMAT_SUPPORT1_RENDER_TARGET |
                   D3D12_FORMAT_SUPPORT1_BLENDABLE)) ==
                  (D3D12_FORMAT_SUPPORT1_RENDER_TARGET |
                   D3D12_FORMAT_SUPPORT1_BLENDABLE))
            fmt->caps |= PL_FMT_CAP_BLENDABLE;
        if (s1 & D3D12_FORMAT_SUPPORT1_IA_VERTEX_BUFFER)
            fmt->caps |= PL_FMT_CAP_VERTEX;
        if ((s1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) &&
            (s2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) && !p->no_compute)
            fmt->caps |= PL_FMT_CAP_STORABLE;
        if ((fmt->caps & PL_FMT_CAP_STORABLE) &&
            (s2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD))
            fmt->caps |= PL_FMT_CAP_READWRITE;
        if (s1 & D3D12_FORMAT_SUPPORT1_BUFFER)
            fmt->caps |= PL_FMT_CAP_TEXEL_UNIFORM;
        if ((s1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) &&
            (s2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) && !p->no_compute)
            fmt->caps |= PL_FMT_CAP_TEXEL_STORAGE;

        // D3D12 can always copy supported texture formats through a readback
        // footprint. The format itself does not need to be CPU-lockable.
        if (s1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D)
            fmt->caps |= PL_FMT_CAP_HOST_READABLE;

        if ((fmt->caps & PL_FMT_CAP_SAMPLEABLE) &&
            (s1 & D3D12_FORMAT_SUPPORT1_SHADER_GATHER))
            fmt->gatherable = true;

        if ((fmt->caps & PL_FMT_CAP_STORABLE) ||
            ((fmt->caps & (PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE)) ==
             (PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE)))
            fmt->caps |= PL_FMT_CAP_BLITTABLE;

        if (fmt->caps & (PL_FMT_CAP_VERTEX | PL_FMT_CAP_TEXEL_UNIFORM |
                         PL_FMT_CAP_TEXEL_STORAGE)) {
            fmt->glsl_type = pl_var_glsl_type_name(pl_var_from_fmt(fmt, ""));
        }
        if (fmt->caps & (PL_FMT_CAP_STORABLE | PL_FMT_CAP_TEXEL_STORAGE))
            fmt->glsl_format = pl_fmt_glsl_format(fmt, fmt->num_components);
        fmt->fourcc = pl_fmt_fourcc(fmt);

        if (!fmt->caps || (fmt->emulated && !(fmt->caps & PL_FMT_CAP_READWRITE))) {
            pl_free(fmt);
            continue;
        }
        PL_ARRAY_APPEND(gpu, formats, fmt);
    }

    gpu->formats = formats.elem;
    gpu->num_formats = formats.num;
}
