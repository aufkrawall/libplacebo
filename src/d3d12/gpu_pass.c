/*
 * This file is part of libplacebo.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "gpu.h"
#include "../cache.h"

#include <string.h>

static SpvExecutionModel stage_to_spv(enum glsl_shader_stage stage)
{
    static const SpvExecutionModel models[] = {
        [GLSL_SHADER_VERTEX]   = SpvExecutionModelVertex,
        [GLSL_SHADER_FRAGMENT] = SpvExecutionModelFragment,
        [GLSL_SHADER_COMPUTE]  = SpvExecutionModelGLCompute,
    };
    return models[stage];
}

static const char *shader_target(enum glsl_shader_stage stage)
{
    switch (stage) {
    case GLSL_SHADER_VERTEX:   return "vs_5_1";
    case GLSL_SHADER_FRAGMENT: return "ps_5_1";
    case GLSL_SHADER_COMPUTE:  return "cs_5_1";
    }
    return NULL;
}

// Bytecode for a single shader stage. Either `blob` (freshly compiled) or
// `cache` (retrieved from the pl_cache) owns the data; the caller keeps both
// alive until the pipeline state has been created and then releases/reinserts
// the respective owner.
struct d3d12_bytecode {
    const void *data;
    size_t size;
    ID3DBlob *blob;
    pl_cache_obj cache;
};

PL_PACKED_BEGIN
struct PL_PACKED d3d12_cache_header {
    uint32_t bc_len;
    uint8_t num_workgroups_used;
};
PL_PACKED_END

// Unique seed to distinguish D3D12 DXBC cache entries from other backends.
#define CACHE_KEY_D3D12_DXBC 0xD12D12C0B1C0DEull

static uint64_t d3d12_pass_cache_signature(pl_gpu gpu,
                                           const struct pl_pass_params *params,
                                           enum glsl_shader_stage stage,
                                           int num_workgroups_binding)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);

    uint64_t hash = CACHE_KEY_D3D12_DXBC;
    pl_hash_merge(&hash, (uint64_t) stage);
    pl_hash_merge(&hash, pl_str0_hash(params->glsl_shader));
    if (params->type == PL_PASS_RASTER && stage == GLSL_SHADER_VERTEX)
        pl_hash_merge(&hash, pl_str0_hash(params->vertex_shader));

    // Descriptor layout and synthetic num_workgroups CBV slot directly shape
    // the HLSL register mappings baked into the compiled DXBC bytecode.
    pl_hash_merge(&hash, (uint64_t) params->num_descriptors);
    for (int i = 0; i < params->num_descriptors; i++) {
        const struct pl_desc *desc = &params->descriptors[i];
        pl_hash_merge(&hash, (uint64_t) desc->type);
        pl_hash_merge(&hash, (uint64_t) desc->binding);
        pl_hash_merge(&hash, (uint64_t) desc->access);
    }
    if (stage == GLSL_SHADER_COMPUTE)
        pl_hash_merge(&hash, (uint64_t) num_workgroups_binding);

    // Compiler/toolchain versions change the generated DXBC bytecode, so they
    // are part of the verification signature.
    pl_hash_merge(&hash, p->spirv->signature);

    unsigned spvc_major, spvc_minor, spvc_patch;
    spvc_get_version(&spvc_major, &spvc_minor, &spvc_patch);
    pl_hash_merge(&hash, spvc_major);
    pl_hash_merge(&hash, spvc_minor);
    pl_hash_merge(&hash, spvc_patch);

    pl_hash_merge(&hash, ((uint64_t) p->compiler_version.major << 48)
                       | ((uint64_t) p->compiler_version.minor << 32)
                       | ((uint64_t) p->compiler_version.build << 16)
                       |  (uint64_t) p->compiler_version.revision);
    pl_hash_merge(&hash, (uint64_t) p->feature_level);
    return hash;
}

#define SC(call)                                                            \
    do {                                                                    \
        spvc_result res_ = (call);                                          \
        if (res_ != SPVC_SUCCESS) {                                         \
            PL_ERR(gpu, "%s: %s (%d)", #call,                             \
                   sc ? spvc_context_get_last_error_string(sc) : "", res_);\
            goto error;                                                     \
        }                                                                   \
    } while (0)

static void classify_desc(const struct pl_desc *desc,
                          bool *cbv, bool *srv, bool *uav, bool *sampler)
{
    *cbv = *srv = *uav = *sampler = false;
    switch (desc->type) {
    case PL_DESC_BUF_UNIFORM:
        *cbv = true;
        break;
    case PL_DESC_SAMPLED_TEX:
        *srv = *sampler = true;
        break;
    case PL_DESC_BUF_TEXEL_UNIFORM:
        *srv = true;
        break;
    case PL_DESC_STORAGE_IMG:
    case PL_DESC_BUF_STORAGE:
    case PL_DESC_BUF_TEXEL_STORAGE:
        if (desc->access == PL_DESC_ACCESS_READONLY)
            *srv = true;
        else
            *uav = true;
        break;
    case PL_DESC_INVALID:
    case PL_DESC_TYPE_COUNT:
        break;
    }
}

static bool compile_shader(pl_gpu gpu, struct pl_pass_t *pass,
                           enum glsl_shader_stage stage, const char *glsl,
                           bool *num_workgroups_used,
                           int num_workgroups_binding,
                           struct d3d12_bytecode *out)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    pl_cache cache = pl_gpu_cache(gpu);
    pl_cache_obj obj = {0};
    obj.key = d3d12_pass_cache_signature(gpu, &pass->params, stage,
                                         num_workgroups_binding);
    if (cache && pl_cache_get(cache, &obj)) {
        if (obj.size >= sizeof(struct d3d12_cache_header)) {
            const struct d3d12_cache_header *hdr = obj.data;
            if (hdr->bc_len == obj.size - sizeof(*hdr)) {
                *num_workgroups_used = hdr->num_workgroups_used;
                *out = (struct d3d12_bytecode) {
                    .data = (const uint8_t *) obj.data + sizeof(*hdr),
                    .size = hdr->bc_len,
                    .cache = obj,
                };
                if (stage != GLSL_SHADER_VERTEX)
                    PL_DEBUG(gpu, "Using cached DXBC shaders");
                return true;
            }
        }
        pl_cache_obj_free(&obj);
    }

    void *tmp = pl_tmp(NULL);
    spvc_context sc = NULL;
    spvc_compiler compiler = NULL;
    const char *hlsl = NULL;
    ID3DBlob *bytecode = NULL;
    ID3DBlob *errors = NULL;
    bool success = false;

    pl_clock_t start = pl_clock_now();
    pl_str spirv = pl_spirv_compile_glsl(p->spirv, tmp, gpu->glsl, stage, glsl);
    if (!spirv.len)
        goto error;
    pl_clock_t after_glsl = pl_clock_now();
    pl_log_cpu_time(gpu->log, start, after_glsl,
                    "translating GLSL to SPIR-V");

    SC(spvc_context_create(&sc));
    spvc_parsed_ir ir;
    SC(spvc_context_parse_spirv(sc, (SpvId *) spirv.buf,
                                spirv.len / sizeof(SpvId), &ir));
    SC(spvc_context_create_compiler(sc, SPVC_BACKEND_HLSL, ir,
                                    SPVC_CAPTURE_MODE_TAKE_OWNERSHIP,
                                    &compiler));

    // GLSL identifiers such as `frac` are legal variable names but shadow
    // HLSL intrinsics after translation. SPIRV-Cross only sanitizes reserved
    // language keywords, not the much larger intrinsic namespace, so give
    // all named SPIR-V IDs deterministic backend-private names.
    const SpvId *words = (const SpvId *) spirv.buf;
    uint32_t id_bound = spirv.len >= 4 * sizeof(SpvId) ? words[3] : 0;
    for (SpvId id = 1; id < id_bound; id++) {
        const char *name = spvc_compiler_get_name(compiler, id);
        if (!name || !name[0])
            continue;
        char safe_name[32];
        snprintf(safe_name, sizeof(safe_name), "_pl_%u", (unsigned) id);
        spvc_compiler_set_name(compiler, id, safe_name);
    }

    spvc_compiler_options options;
    SC(spvc_compiler_create_compiler_options(compiler, &options));
    SC(spvc_compiler_options_set_uint(options,
        SPVC_COMPILER_OPTION_HLSL_SHADER_MODEL, 51));
    SC(spvc_compiler_options_set_bool(options,
        SPVC_COMPILER_OPTION_HLSL_NONWRITABLE_UAV_TEXTURE_AS_SRV, SPVC_TRUE));
    if (stage == GLSL_SHADER_VERTEX) {
        SC(spvc_compiler_options_set_bool(options,
            SPVC_COMPILER_OPTION_FLIP_VERTEX_Y, SPVC_TRUE));
    }
    SC(spvc_compiler_install_compiler_options(compiler, options));

    // Keep all resources in descriptor set 0 and preserve libplacebo's
    // binding numbers in their native HLSL register namespace. This allows a
    // compact Root Signature 1.0 with reflected CBV/SRV/UAV tables and works
    // on Resource Binding Tier 1 hardware (see `fill_null_descriptors`).
    for (int i = 0; i < pass->params.num_descriptors; i++) {
        const struct pl_desc *desc = &pass->params.descriptors[i];
        bool cbv, srv, uav, sampler;
        classify_desc(desc, &cbv, &srv, &uav, &sampler);
        spvc_hlsl_resource_binding binding;
        spvc_hlsl_resource_binding_init(&binding);
        binding.stage = stage_to_spv(stage);
        binding.desc_set = 0;
        binding.binding = desc->binding;
        if (cbv)     binding.cbv.register_binding = desc->binding;
        if (srv)     binding.srv.register_binding = desc->binding;
        if (uav)     binding.uav.register_binding = desc->binding;
        if (sampler) binding.sampler.register_binding = desc->binding;
        SC(spvc_compiler_hlsl_add_resource_binding(compiler, &binding));
    }

    if (stage == GLSL_SHADER_COMPUTE) {
        spvc_variable_id id =
            spvc_compiler_hlsl_remap_num_workgroups_builtin(compiler);
        if (id) {
            *num_workgroups_used = true;
            spvc_compiler_set_decoration(compiler, id,
                                         SpvDecorationDescriptorSet, 0);
            spvc_compiler_set_decoration(compiler, id, SpvDecorationBinding,
                                         num_workgroups_binding);
            spvc_hlsl_resource_binding binding;
            spvc_hlsl_resource_binding_init(&binding);
            binding.stage = stage_to_spv(stage);
            binding.desc_set = 0;
            binding.binding = num_workgroups_binding;
            binding.cbv.register_binding = num_workgroups_binding;
            SC(spvc_compiler_hlsl_add_resource_binding(compiler, &binding));
        }
    }

    SC(spvc_compiler_compile(compiler, &hlsl));
    pl_clock_t after_spvc = pl_clock_now();
    pl_log_cpu_time(gpu->log, after_glsl, after_spvc,
                    "translating SPIR-V to HLSL");

    HRESULT hr = p->D3DCompile(hlsl, strlen(hlsl), NULL, NULL, NULL, "main",
        shader_target(stage),
        D3DCOMPILE_SKIP_VALIDATION | D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0, &bytecode, &errors);
    if (FAILED(hr)) {
        PL_ERR(gpu, "D3DCompile failed: %s", pl_d3d12_hresult_to_str(hr));
        if (errors) {
            PL_ERR(gpu, "%.*s", (int) ID3D10Blob_GetBufferSize(errors),
                   (char *) ID3D10Blob_GetBufferPointer(errors));
        }
        SAFE_RELEASE(bytecode);
        goto error;
    }
    pl_log_cpu_time(gpu->log, after_spvc, pl_clock_now(),
                    "translating HLSL to DXBC");

    *out = (struct d3d12_bytecode) {
        .data = ID3D10Blob_GetBufferPointer(bytecode),
        .size = ID3D10Blob_GetBufferSize(bytecode),
        .blob = bytecode,
    };

    if (cache) {
        size_t size = sizeof(struct d3d12_cache_header) + out->size;
        struct d3d12_cache_header *hdr = pl_alloc(NULL, size);
        *hdr = (struct d3d12_cache_header) {
            .bc_len = out->size,
            .num_workgroups_used = *num_workgroups_used,
        };
        memcpy(hdr + 1, out->data, out->size);
        pl_cache_set(cache, &(pl_cache_obj) {
            .key = obj.key,
            .data = hdr,
            .size = size,
            .free = pl_free,
        });
    }

    success = true;
error:
    if (hlsl) {
        int level = bytecode ? PL_LOG_DEBUG : PL_LOG_ERR;
        PL_MSG(gpu, level, "D3D12 HLSL source:");
        pl_msg_source(gpu->log, level, hlsl);
    }
    SAFE_RELEASE(errors);
    if (sc)
        spvc_context_destroy(sc);
    pl_free(tmp);
    return success;
}

static bool create_root_signature(pl_gpu gpu, struct pl_pass_t *pass)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    struct pl_pass_d3d12 *pass_p = PL_PRIV(pass);
    D3D12_DESCRIPTOR_RANGE ranges[3];
    UINT num_ranges = 0;
    if (pass_p->num_cbv) {
        ranges[num_ranges++] = (D3D12_DESCRIPTOR_RANGE) {
            .RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV,
            .NumDescriptors = pass_p->num_cbv,
            .BaseShaderRegister = 0,
            .OffsetInDescriptorsFromTableStart = pass_p->cbv_offset,
        };
    }
    if (pass_p->num_srv) {
        ranges[num_ranges++] = (D3D12_DESCRIPTOR_RANGE) {
            .RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
            .NumDescriptors = pass_p->num_srv,
            .BaseShaderRegister = 0,
            .OffsetInDescriptorsFromTableStart = pass_p->srv_offset,
        };
    }
    if (pass_p->num_uav) {
        ranges[num_ranges++] = (D3D12_DESCRIPTOR_RANGE) {
            .RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV,
            .NumDescriptors = pass_p->num_uav,
            .BaseShaderRegister = 0,
            .OffsetInDescriptorsFromTableStart = pass_p->uav_offset,
        };
    }
    D3D12_DESCRIPTOR_RANGE sampler_range = {
        .RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER,
        .NumDescriptors = pass_p->num_sampler,
        .BaseShaderRegister = 0,
        .OffsetInDescriptorsFromTableStart = 0,
    };
    D3D12_ROOT_PARAMETER roots[2];
    UINT num_roots = 0;
    pass_p->resource_root = pass_p->sampler_root = -1;
    if (num_ranges) {
        pass_p->resource_root = num_roots;
        roots[num_roots++] = (D3D12_ROOT_PARAMETER) {
            .ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
            .DescriptorTable = {
                .NumDescriptorRanges = num_ranges,
                .pDescriptorRanges = ranges,
            },
            .ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL,
        };
    }
    if (pass_p->num_sampler) {
        pass_p->sampler_root = num_roots;
        roots[num_roots++] = (D3D12_ROOT_PARAMETER) {
            .ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
            .DescriptorTable = {
                .NumDescriptorRanges = 1,
                .pDescriptorRanges = &sampler_range,
            },
            .ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL,
        };
    }
    D3D12_ROOT_SIGNATURE_DESC desc = {
        .NumParameters = num_roots,
        .pParameters = roots,
        .Flags = pass->params.type == PL_PASS_RASTER
               ? D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
               : D3D12_ROOT_SIGNATURE_FLAG_NONE,
    };
    ID3DBlob *blob = NULL, *errors = NULL;
    HRESULT hr = p->D3D12SerializeRootSignature(&desc,
        D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    if (FAILED(hr)) {
        if (errors) {
            PL_ERR(gpu, "%.*s", (int) ID3D10Blob_GetBufferSize(errors),
                   (char *) ID3D10Blob_GetBufferPointer(errors));
        }
        pl_d3d12_after_error(ctx, hr);
        goto error;
    }
    D3D12(ID3D12Device_CreateRootSignature(p->dev, 0,
        ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
        &IID_ID3D12RootSignature, (void **) &pass_p->root_signature));
    SAFE_RELEASE(blob);
    SAFE_RELEASE(errors);
    return true;

error:
    SAFE_RELEASE(blob);
    SAFE_RELEASE(errors);
    return false;
}

static bool create_raster_pipeline(pl_gpu gpu, struct pl_pass_t *pass,
                                   const void *vs_data, size_t vs_size,
                                   const void *ps_data, size_t ps_size)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    struct pl_pass_d3d12 *pass_p = PL_PRIV(pass);
    const struct pl_pass_params *params = &pass->params;
    D3D12_INPUT_ELEMENT_DESC *inputs = pl_calloc_ptr(
        NULL, params->num_vertex_attribs, inputs);
    for (int i = 0; i < params->num_vertex_attribs; i++) {
        const struct pl_vertex_attrib *va = &params->vertex_attribs[i];
        inputs[i] = (D3D12_INPUT_ELEMENT_DESC) {
            .SemanticName = "TEXCOORD",
            .SemanticIndex = va->location,
            .Format = pl_fmt_to_d3d12(va->fmt),
            .InputSlot = 0,
            .AlignedByteOffset = va->offset,
            .InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,
        };
    }
    static const D3D12_BLEND blends[] = {
        [PL_BLEND_ZERO] = D3D12_BLEND_ZERO,
        [PL_BLEND_ONE] = D3D12_BLEND_ONE,
        [PL_BLEND_SRC_ALPHA] = D3D12_BLEND_SRC_ALPHA,
        [PL_BLEND_ONE_MINUS_SRC_ALPHA] = D3D12_BLEND_INV_SRC_ALPHA,
    };
    D3D12_RENDER_TARGET_BLEND_DESC target_blend = {
        .RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL,
    };
    if (params->blend_params) {
        target_blend.BlendEnable = TRUE;
        target_blend.SrcBlend = blends[params->blend_params->src_rgb];
        target_blend.DestBlend = blends[params->blend_params->dst_rgb];
        target_blend.BlendOp = D3D12_BLEND_OP_ADD;
        target_blend.SrcBlendAlpha = blends[params->blend_params->src_alpha];
        target_blend.DestBlendAlpha = blends[params->blend_params->dst_alpha];
        target_blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {
        .pRootSignature = pass_p->root_signature,
        .VS = { vs_data, vs_size },
        .PS = { ps_data, ps_size },
        .BlendState = {
            .RenderTarget = { [0] = target_blend },
        },
        .SampleMask = UINT_MAX,
        .RasterizerState = {
            .FillMode = D3D12_FILL_MODE_SOLID,
            .CullMode = D3D12_CULL_MODE_NONE,
            .DepthBias = D3D12_DEFAULT_DEPTH_BIAS,
            .DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP,
            .SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS,
            .DepthClipEnable = TRUE,
        },
        .DepthStencilState = {
            .DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO,
            .DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS,
            .StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK,
            .StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK,
        },
        .InputLayout = { inputs, params->num_vertex_attribs },
        .PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
        .NumRenderTargets = 1,
        .RTVFormats = { [0] = pl_fmt_to_d3d12(params->target_format) },
        .SampleDesc = { .Count = 1 },
    };
    HRESULT hr = ID3D12Device_CreateGraphicsPipelineState(p->dev, &desc,
        &IID_ID3D12PipelineState, (void **) &pass_p->pipeline);
    pl_free(inputs);
    if (FAILED(hr)) {
        pl_d3d12_after_error(ctx, hr);
        return false;
    }
    return true;
}

static bool create_compute_pipeline(pl_gpu gpu, struct pl_pass_t *pass,
                                    const void *cs_data, size_t cs_size)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    struct pl_pass_d3d12 *pass_p = PL_PRIV(pass);
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {
        .pRootSignature = pass_p->root_signature,
        .CS = { cs_data, cs_size },
    };
    D3D12(ID3D12Device_CreateComputePipelineState(p->dev, &desc,
        &IID_ID3D12PipelineState, (void **) &pass_p->pipeline));
    return true;
error:
    return false;
}

void pl_d3d12_pass_destroy(pl_gpu gpu, pl_pass pass)
{
    if (!pass)
        return;
    struct pl_pass_d3d12 *pass_p = PL_PRIV(pass);
    pl_d3d12_defer_release(gpu, (IUnknown *) pass_p->pipeline);
    pl_d3d12_defer_release(gpu, (IUnknown *) pass_p->root_signature);
    pl_free((void *) pass);
}

const struct pl_pass_t *pl_d3d12_pass_create(
    pl_gpu gpu, const struct pl_pass_params *params)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    if (p->use_dxil) {
        // The DXC-based SM 6.0/DXIL compilation path (process-loadable
        // dxcompiler.dll plus signature validation) is not implemented in
        // this tree. Fail loudly instead of silently compiling DXBC, which
        // would defeat the purpose of the experimental flag.
        PL_ERR(gpu, "DXIL (SM 6.0) shader compilation is not implemented in "
               "this tree; create passes with --d3d12-dxil=no (default)");
        return NULL;
    }

    struct pl_pass_t *pass = pl_zalloc_obj(NULL, pass, struct pl_pass_d3d12);
    pass->params = pl_pass_params_copy(pass, params);
    struct pl_pass_d3d12 *pass_p = PL_PRIV(pass);

    int max_binding = -1;
    for (int i = 0; i < params->num_descriptors; i++) {
        const struct pl_desc *desc = &params->descriptors[i];
        bool cbv, srv, uav, sampler;
        classify_desc(desc, &cbv, &srv, &uav, &sampler);
        unsigned count = desc->binding + 1;
        if (cbv) pass_p->num_cbv = PL_MAX(pass_p->num_cbv, count);
        if (srv) pass_p->num_srv = PL_MAX(pass_p->num_srv, count);
        if (uav) pass_p->num_uav = PL_MAX(pass_p->num_uav, count);
        if (sampler) pass_p->num_sampler = PL_MAX(pass_p->num_sampler, count);
        max_binding = PL_MAX(max_binding, desc->binding);
    }
    pass_p->num_workgroups_binding = max_binding + 1;
    pass_p->cbv_offset = 0;
    pass_p->srv_offset = pass_p->num_cbv;
    pass_p->uav_offset = pass_p->srv_offset + pass_p->num_srv;
    pass_p->sampler_offset = 0;

    struct d3d12_bytecode vs = {0}, ps = {0}, cs = {0};
    if (params->type == PL_PASS_RASTER) {
        if (!compile_shader(gpu, pass, GLSL_SHADER_VERTEX,
                            params->vertex_shader, &pass_p->num_workgroups_used,
                            pass_p->num_workgroups_binding, &vs) ||
            !compile_shader(gpu, pass, GLSL_SHADER_FRAGMENT,
                            params->glsl_shader, &pass_p->num_workgroups_used,
                            pass_p->num_workgroups_binding, &ps))
        {
            goto error;
        }
    } else {
        if (!compile_shader(gpu, pass, GLSL_SHADER_COMPUTE,
                            params->glsl_shader, &pass_p->num_workgroups_used,
                            pass_p->num_workgroups_binding, &cs))
            goto error;
        if (pass_p->num_workgroups_used)
            pass_p->num_cbv = PL_MAX(pass_p->num_cbv,
                                     (unsigned) pass_p->num_workgroups_binding + 1);
    }
    pass_p->srv_offset = pass_p->num_cbv;
    pass_p->uav_offset = pass_p->srv_offset + pass_p->num_srv;
    if (!create_root_signature(gpu, pass))
        goto error;
    if (params->type == PL_PASS_RASTER) {
        if (!create_raster_pipeline(gpu, pass, vs.data, vs.size,
                                    ps.data, ps.size))
            goto error;
    } else if (!create_compute_pipeline(gpu, pass, cs.data, cs.size)) {
        goto error;
    }

    // Reinsert cache entries so later lookups (e.g. after dispatch cache
    // eviction) hit the in-memory cache instead of the disk backend.
    pl_cache cache = pl_gpu_cache(gpu);
    if (vs.cache.data)
        pl_cache_set(cache, &vs.cache);
    if (ps.cache.data)
        pl_cache_set(cache, &ps.cache);
    if (cs.cache.data)
        pl_cache_set(cache, &cs.cache);
    SAFE_RELEASE(vs.blob);
    SAFE_RELEASE(ps.blob);
    SAFE_RELEASE(cs.blob);
    return pass;

error:
    pl_cache_obj_free(&vs.cache);
    pl_cache_obj_free(&ps.cache);
    pl_cache_obj_free(&cs.cache);
    SAFE_RELEASE(vs.blob);
    SAFE_RELEASE(ps.blob);
    SAFE_RELEASE(cs.blob);
    pl_d3d12_pass_destroy(gpu, pass);
    return NULL;
}

static D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle(ID3D12DescriptorHeap *heap,
                                               UINT index, UINT increment)
{
    D3D12_CPU_DESCRIPTOR_HANDLE handle = pl_d3d12_cpu_heap_start(heap);
    handle.ptr += (SIZE_T) index * increment;
    return handle;
}

static D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle(ID3D12DescriptorHeap *heap,
                                               UINT index, UINT increment)
{
    D3D12_GPU_DESCRIPTOR_HANDLE handle = pl_d3d12_gpu_heap_start(heap);
    handle.ptr += (UINT64) index * increment;
    return handle;
}

bool pl_d3d12_desc_acquire(pl_gpu gpu, D3D12_DESCRIPTOR_HEAP_TYPE type,
                           UINT count, struct d3d12_desc_range *out)
{
    *out = (struct d3d12_desc_range) {0};
    if (!count)
        return true;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;

    if (!pl_d3d12_cmd_begin(gpu))
        return false;
    pl_d3d12_poll(gpu);
    uint64_t done = ID3D12Fence_GetCompletedValue(p->fence);
    if (done == UINT64_MAX) {
        pl_d3d12_after_error(ctx, DXGI_ERROR_DEVICE_REMOVED);
        return false;
    }
    uint64_t pending = pl_d3d12_pending_fence(gpu);
    for (int i = 0; i < p->desc_pages.num; i++) {
        struct d3d12_desc_page *page = &p->desc_pages.elem[i];
        if (page->type != type)
            continue;
        if (page->fence_value != pending) {
            if (page->fence_value > done)
                continue;
            page->used = 0;
            page->fence_value = pending;
        }
        if (page->capacity - page->used < count)
            continue;
        *out = (struct d3d12_desc_range) {
            .heap = page->heap,
            .start = page->used,
        };
        page->used += count;
        return true;
    }

    UINT maximum = type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
                 ? D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE
                 : D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1;
    if (count > maximum) {
        PL_ERR(gpu, "D3D12 descriptor table requires %u descriptors (maximum %u)",
               count, maximum);
        return false;
    }
    UINT capacity = type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? 256 : 4096;
    while (capacity < count)
        capacity = PL_MIN(capacity * 2, maximum);
    D3D12_DESCRIPTOR_HEAP_DESC desc = {
        .Type = type,
        .NumDescriptors = capacity,
        .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
    };
    struct d3d12_desc_page page = {
        .type = type,
        .capacity = capacity,
        .used = count,
        .fence_value = pending,
    };
    D3D12(ID3D12Device_CreateDescriptorHeap(p->dev, &desc,
        &IID_ID3D12DescriptorHeap, (void **) &page.heap));
    *out = (struct d3d12_desc_range) { .heap = page.heap };
    PL_ARRAY_APPEND(gpu, p->desc_pages, page);
    return true;
error:
    return false;
}

#define D3D12_MAX_FREE_VIEW_HEAPS 64

bool pl_d3d12_view_heap_acquire(pl_gpu gpu, D3D12_DESCRIPTOR_HEAP_TYPE type,
                                UINT count, ID3D12DescriptorHeap **out)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    struct d3d12_ctx *ctx = p->ctx;
    for (int i = p->view_heaps.num - 1; i >= 0; i--) {
        D3D12_DESCRIPTOR_HEAP_DESC have =
            pl_d3d12_heap_desc(p->view_heaps.elem[i]);
        if (have.Type != type || have.NumDescriptors != count)
            continue;
        *out = p->view_heaps.elem[i];
        PL_ARRAY_REMOVE_AT(p->view_heaps, i);
        return true;
    }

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

// These heaps are not shader visible. Descriptors are copied out of them while
// recording (CopyDescriptors, OMSetRenderTargets, ClearRenderTargetView), and
// the GPU never accesses them, so they can be reused without any fence.
void pl_d3d12_view_heap_release(pl_gpu gpu, ID3D12DescriptorHeap *heap)
{
    if (!heap)
        return;
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    if (p->view_heaps.num >= D3D12_MAX_FREE_VIEW_HEAPS) {
        ID3D12DescriptorHeap_Release(heap);
        return;
    }
    PL_ARRAY_APPEND(gpu, p->view_heaps, heap);
}

static void uav_barrier(ID3D12GraphicsCommandList *cmd,
                        ID3D12Resource *resource)
{
    D3D12_RESOURCE_BARRIER barrier = {
        .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV,
        .UAV = { .pResource = resource },
    };
    ID3D12GraphicsCommandList_ResourceBarrier(cmd, 1, &barrier);
}

// The register ranges are sparse: every descriptor type is indexed by the same
// libplacebo binding number, so each range has holes where another type sits.
// Resource Binding Tiers 1 and 2 require all descriptors of a bound table to be
// initialized, even those the shader never references.
static void fill_null_descriptors(struct pl_gpu_d3d12 *p,
                                  const struct pl_pass_d3d12 *pass_p,
                                  const struct d3d12_desc_range *resources,
                                  const struct d3d12_desc_range *samplers,
                                  UINT view_inc, UINT sampler_inc)
{
    static const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv = {0};
    static const D3D12_SHADER_RESOURCE_VIEW_DESC srv = {
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
        .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
        .Texture2D.MipLevels = 1,
    };
    static const D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D,
    };
    static const D3D12_SAMPLER_DESC sampler = {
        .Filter = D3D12_FILTER_MIN_MAG_MIP_POINT,
        .AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        .AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        .AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        .MaxAnisotropy = 1,
        .ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER,
        .MaxLOD = D3D12_FLOAT32_MAX,
    };

    for (unsigned i = 0; i < pass_p->num_cbv; i++) {
        ID3D12Device_CreateConstantBufferView(p->dev, &cbv,
            cpu_handle(resources->heap, resources->start +
                       pass_p->cbv_offset + i, view_inc));
    }
    for (unsigned i = 0; i < pass_p->num_srv; i++) {
        ID3D12Device_CreateShaderResourceView(p->dev, NULL, &srv,
            cpu_handle(resources->heap, resources->start +
                       pass_p->srv_offset + i, view_inc));
    }
    for (unsigned i = 0; i < pass_p->num_uav; i++) {
        ID3D12Device_CreateUnorderedAccessView(p->dev, NULL, NULL, &uav,
            cpu_handle(resources->heap, resources->start +
                       pass_p->uav_offset + i, view_inc));
    }
    for (unsigned i = 0; i < pass_p->num_sampler; i++) {
        ID3D12Device_CreateSampler(p->dev, &sampler,
            cpu_handle(samplers->heap, samplers->start + i, sampler_inc));
    }
}

static bool bind_descriptors(pl_gpu gpu,
                             const struct pl_pass_run_params *params,
                             struct d3d12_desc_range *resource_range,
                             struct d3d12_desc_range *sampler_range)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    pl_pass pass = params->pass;
    struct pl_pass_d3d12 *pass_p = PL_PRIV(pass);
    UINT resources = pass_p->num_cbv + pass_p->num_srv + pass_p->num_uav;
    if (!pl_d3d12_desc_acquire(gpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                               resources, resource_range) ||
        !pl_d3d12_desc_acquire(gpu, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
                               pass_p->num_sampler, sampler_range))
        return false;
    UINT view_inc = ID3D12Device_GetDescriptorHandleIncrementSize(
        p->dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    UINT sampler_inc = ID3D12Device_GetDescriptorHandleIncrementSize(
        p->dev, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(gpu);
    if (!cmd)
        return false;
    if (p->binding_tier < D3D12_RESOURCE_BINDING_TIER_3) {
        fill_null_descriptors(p, pass_p, resource_range, sampler_range,
                              view_inc, sampler_inc);
    }

    for (int i = 0; i < pass->params.num_descriptors; i++) {
        const struct pl_desc *desc = &pass->params.descriptors[i];
        const struct pl_desc_binding *binding = &params->desc_bindings[i];
        bool cbv, srv, uav, sampler;
        classify_desc(desc, &cbv, &srv, &uav, &sampler);
        D3D12_CPU_DESCRIPTOR_HANDLE source = {0};
        if (cbv) {
            pl_buf buf = binding->object;
            struct pl_buf_d3d12 *buf_p = PL_PRIV(buf);
            pl_d3d12_transition_buf(gpu, buf,
                D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
            D3D12_CONSTANT_BUFFER_VIEW_DESC view = {
                .BufferLocation = buf_p->gpu_address,
                .SizeInBytes = PL_ALIGN2(buf->params.size,
                    D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT),
            };
            ID3D12Device_CreateConstantBufferView(p->dev, &view,
                cpu_handle(resource_range->heap, resource_range->start +
                           pass_p->cbv_offset + desc->binding,
                           view_inc));
            buf_p->last_use = pl_d3d12_pending_fence(gpu);
        } else if (desc->type == PL_DESC_SAMPLED_TEX ||
                   desc->type == PL_DESC_STORAGE_IMG)
        {
            pl_tex tex = binding->object;
            struct pl_tex_d3d12 *tex_p = PL_PRIV(tex);
            // A failed transition means the texture is externally held or the
            // device is gone; binding it anyway would run the pass against a
            // resource in a state this backend does not own.
            if (srv) {
                if (!pl_d3d12_transition_tex(gpu, tex,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
                    return false;
                // Copying a descriptor from a view that was never created
                // would sample whatever the destination slot held last, so
                // fail the pass instead.
                if (!tex_p->has_srv) {
                    PL_ERR(gpu, "Sampled D3D12 texture has no shader resource "
                           "view (DENY_SHADER_RESOURCE)");
                    return false;
                }
                source = tex_p->srv;
            } else {
                if (!pl_d3d12_transition_tex(gpu, tex,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
                    return false;
                if (!tex_p->has_uav) {
                    PL_ERR(gpu, "Storage D3D12 texture has no unordered-access view");
                    return false;
                }
                source = tex_p->uav;
                uav_barrier(cmd, tex_p->resource);
            }
            tex_p->last_use = pl_d3d12_pending_fence(gpu);
        } else {
            pl_buf buf = binding->object;
            struct pl_buf_d3d12 *buf_p = PL_PRIV(buf);
            if (srv) {
                pl_d3d12_transition_buf(gpu, buf,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                if (!buf_p->has_srv) {
                    PL_ERR(gpu, "Sampled D3D12 buffer has no shader resource view");
                    return false;
                }
                source = buf_p->srv;
            } else {
                pl_d3d12_transition_buf(gpu, buf,
                                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                if (!buf_p->has_uav) {
                    PL_ERR(gpu, "Storage D3D12 buffer has no unordered-access view");
                    return false;
                }
                source = buf_p->uav;
                uav_barrier(cmd, buf_p->resource);
            }
            buf_p->last_use = pl_d3d12_pending_fence(gpu);
        }
        if (srv) {
            ID3D12Device_CopyDescriptorsSimple(p->dev, 1,
                cpu_handle(resource_range->heap, resource_range->start +
                           pass_p->srv_offset + desc->binding,
                           view_inc), source,
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else if (uav) {
            ID3D12Device_CopyDescriptorsSimple(p->dev, 1,
                cpu_handle(resource_range->heap, resource_range->start +
                           pass_p->uav_offset + desc->binding,
                           view_inc), source,
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }

        if (sampler) {
            static const D3D12_TEXTURE_ADDRESS_MODE addresses[] = {
                [PL_TEX_ADDRESS_CLAMP] = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                [PL_TEX_ADDRESS_REPEAT] = D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                [PL_TEX_ADDRESS_MIRROR] = D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
            };
            static const D3D12_FILTER filters[] = {
                [PL_TEX_SAMPLE_NEAREST] = D3D12_FILTER_MIN_MAG_MIP_POINT,
                [PL_TEX_SAMPLE_LINEAR] = D3D12_FILTER_MIN_MAG_MIP_LINEAR,
            };
            D3D12_SAMPLER_DESC sampler_desc = {
                .Filter = filters[binding->sample_mode],
                .AddressU = addresses[binding->address_mode],
                .AddressV = addresses[binding->address_mode],
                .AddressW = addresses[binding->address_mode],
                .MaxAnisotropy = 1,
                .ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER,
                .MinLOD = 0,
                .MaxLOD = D3D12_FLOAT32_MAX,
            };
            ID3D12Device_CreateSampler(p->dev, &sampler_desc,
                cpu_handle(sampler_range->heap,
                           sampler_range->start + desc->binding, sampler_inc));
        }
    }

    if (pass_p->num_workgroups_used) {
        // A CBV must be a multiple of the constant-buffer placement alignment
        // and must lie entirely inside its resource, so reserve the full
        // aligned size rather than just the four values. Uploading only
        // `sizeof(groups)` could leave the view describing bytes past the end
        // of the streaming page.
        uint32_t groups[D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT /
                        sizeof(uint32_t)] = {
            params->compute_groups[0], params->compute_groups[1],
            params->compute_groups[2], 0,
        };
        ID3D12Resource *upload;
        size_t offset;
        if (!pl_d3d12_stream_upload(gpu, groups, sizeof(groups),
                D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT,
                &upload, &offset))
            return false;
        D3D12_CONSTANT_BUFFER_VIEW_DESC view = {
            .BufferLocation = ID3D12Resource_GetGPUVirtualAddress(upload) + offset,
            .SizeInBytes = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT,
        };
        ID3D12Device_CreateConstantBufferView(p->dev, &view,
            cpu_handle(resource_range->heap, resource_range->start +
                pass_p->cbv_offset + pass_p->num_workgroups_binding,
                view_inc));
    }
    return true;
}

void pl_d3d12_pass_run(pl_gpu gpu,
                       const struct pl_pass_run_params *params)
{
    struct pl_gpu_d3d12 *p = PL_PRIV(gpu);
    pl_pass pass = params->pass;
    struct pl_pass_d3d12 *pass_p = PL_PRIV(pass);
    struct d3d12_desc_range resources = {0}, samplers = {0};
    if (!bind_descriptors(gpu, params, &resources, &samplers)) {
        // Dropping the pass leaves the target untouched; that must never be
        // silent, or a frame presents unrendered content with no diagnosis.
        PL_ERR(gpu, "Failed binding pass descriptors, pass dropped");
        goto done;
    }
    ID3D12GraphicsCommandList *cmd = pl_d3d12_cmd_begin(gpu);
    if (!cmd)
        goto done;
    ID3D12DescriptorHeap *heaps[2];
    UINT num_heaps = 0;
    if (resources.heap) heaps[num_heaps++] = resources.heap;
    if (samplers.heap) heaps[num_heaps++] = samplers.heap;
    if (num_heaps)
        ID3D12GraphicsCommandList_SetDescriptorHeaps(cmd, num_heaps, heaps);
    ID3D12GraphicsCommandList_SetPipelineState(cmd, pass_p->pipeline);

    bool raster = pass->params.type == PL_PASS_RASTER;
    if (raster) {
        ID3D12GraphicsCommandList_SetGraphicsRootSignature(cmd,
                                                           pass_p->root_signature);
        if (pass_p->resource_root >= 0)
            ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cmd,
                pass_p->resource_root, gpu_handle(resources.heap,
                    resources.start,
                    ID3D12Device_GetDescriptorHandleIncrementSize(p->dev,
                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)));
        if (pass_p->sampler_root >= 0)
            ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(cmd,
                pass_p->sampler_root, gpu_handle(samplers.heap,
                    samplers.start,
                    ID3D12Device_GetDescriptorHandleIncrementSize(p->dev,
                        D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)));

        struct pl_tex_d3d12 *target = PL_PRIV(params->target);
        if (!target->has_rtv) {
            PL_ERR(gpu, "Raster D3D12 target has no render-target view");
            goto done;
        }
        if (!pl_d3d12_transition_tex(gpu, params->target,
                                     D3D12_RESOURCE_STATE_RENDER_TARGET))
            goto done;
        if (!pass->params.load_target) {
            D3D12_DISCARD_REGION discard = {
                .FirstSubresource = target->subresource,
                .NumSubresources = 1,
            };
            ID3D12GraphicsCommandList_DiscardResource(cmd, target->resource,
                                                       &discard);
        }
        ID3D12GraphicsCommandList_OMSetRenderTargets(cmd, 1, &target->rtv,
                                                     FALSE, NULL);
        D3D12_VIEWPORT viewport = {
            .TopLeftX = params->viewport.x0,
            .TopLeftY = params->viewport.y0,
            .Width = pl_rect_w(params->viewport),
            .Height = pl_rect_h(params->viewport),
            .MinDepth = 0,
            .MaxDepth = 1,
        };
        D3D12_RECT scissors = {
            params->scissors.x0, params->scissors.y0,
            params->scissors.x1, params->scissors.y1,
        };
        ID3D12GraphicsCommandList_RSSetViewports(cmd, 1, &viewport);
        ID3D12GraphicsCommandList_RSSetScissorRects(cmd, 1, &scissors);
        static const D3D12_PRIMITIVE_TOPOLOGY topologies[] = {
            [PL_PRIM_TRIANGLE_LIST] = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST,
            [PL_PRIM_TRIANGLE_STRIP] = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP,
        };
        ID3D12GraphicsCommandList_IASetPrimitiveTopology(cmd,
            topologies[pass->params.vertex_type]);

        D3D12_VERTEX_BUFFER_VIEW vbv = {
            .StrideInBytes = pass->params.vertex_stride,
        };
        if (params->vertex_data) {
            ID3D12Resource *upload;
            size_t offset, size = pl_vertex_buf_size(params);
            if (!pl_d3d12_stream_upload(gpu, params->vertex_data, size, 4,
                                        &upload, &offset))
                goto done;
            vbv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(upload) + offset;
            vbv.SizeInBytes = size;
        } else {
            struct pl_buf_d3d12 *buf = PL_PRIV(params->vertex_buf);
            pl_d3d12_transition_buf(gpu, params->vertex_buf,
                D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
            vbv.BufferLocation = buf->gpu_address + params->buf_offset;
            vbv.SizeInBytes = params->vertex_buf->params.size - params->buf_offset;
            buf->last_use = pl_d3d12_pending_fence(gpu);
        }
        ID3D12GraphicsCommandList_IASetVertexBuffers(cmd, 0, 1, &vbv);

        if (params->index_data || params->index_buf) {
            D3D12_INDEX_BUFFER_VIEW ibv = {
                .Format = params->index_fmt == PL_INDEX_UINT16
                        ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT,
            };
            if (params->index_data) {
                ID3D12Resource *upload;
                size_t offset, size = pl_index_buf_size(params);
                if (!pl_d3d12_stream_upload(gpu, params->index_data, size, 4,
                                            &upload, &offset))
                    goto done;
                ibv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(upload) + offset;
                ibv.SizeInBytes = size;
            } else {
                struct pl_buf_d3d12 *buf = PL_PRIV(params->index_buf);
                pl_d3d12_transition_buf(gpu, params->index_buf,
                                        D3D12_RESOURCE_STATE_INDEX_BUFFER);
                ibv.BufferLocation = buf->gpu_address + params->index_offset;
                ibv.SizeInBytes = params->index_buf->params.size - params->index_offset;
                buf->last_use = pl_d3d12_pending_fence(gpu);
            }
            ID3D12GraphicsCommandList_IASetIndexBuffer(cmd, &ibv);
            pl_d3d12_timer_start(gpu, params->timer);
            ID3D12GraphicsCommandList_DrawIndexedInstanced(cmd,
                params->vertex_count, 1, 0, 0, 0);
            pl_d3d12_timer_end(gpu, params->timer);
        } else {
            pl_d3d12_timer_start(gpu, params->timer);
            ID3D12GraphicsCommandList_DrawInstanced(cmd,
                params->vertex_count, 1, 0, 0);
            pl_d3d12_timer_end(gpu, params->timer);
        }
        target->last_use = pl_d3d12_pending_fence(gpu);
    } else {
        ID3D12GraphicsCommandList_SetComputeRootSignature(cmd,
                                                          pass_p->root_signature);
        if (pass_p->resource_root >= 0)
            ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cmd,
                pass_p->resource_root, gpu_handle(resources.heap,
                    resources.start,
                    ID3D12Device_GetDescriptorHandleIncrementSize(p->dev,
                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)));
        if (pass_p->sampler_root >= 0)
            ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(cmd,
                pass_p->sampler_root, gpu_handle(samplers.heap,
                    samplers.start,
                    ID3D12Device_GetDescriptorHandleIncrementSize(p->dev,
                        D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)));
        pl_d3d12_timer_start(gpu, params->timer);
        ID3D12GraphicsCommandList_Dispatch(cmd, params->compute_groups[0],
            params->compute_groups[1], params->compute_groups[2]);
        pl_d3d12_timer_end(gpu, params->timer);
    }

done:
    pl_d3d12_flush_message_queue(p->ctx, "After D3D12 pass run");
}
