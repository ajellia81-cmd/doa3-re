// SPDX-License-Identifier: GPL-3.0-or-later
// Smooth Motion operates on resolved frames. Effects, water and UI are already
// composited by the game, with the same ordering in both input pictures.
constexpr char kSmoothMotionMsl[] = R"(#include <metal_stdlib>
using namespace metal;

struct SmoothOut {
    float4 position [[position]];
    float2 uv;
};

vertex SmoothOut smooth_vs(uint id [[vertex_id]]) {
    float2 uv = float2(float((id << 1u) & 2u), float(id & 2u));
    return {float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0), uv};
}

float color_error(float3 a, float3 b) {
    return dot(abs(a - b), float3(0.30, 0.55, 0.15));
}

constant float2 patch_offsets[] = {
    float2(-2, -2), float2(2, -2), float2(0, 0), float2(-2, 2), float2(2, 2)
};

float2 block_motion(texture2d<float> from, texture2d<float> to, sampler pixels,
                    float2 uv, float2 texel) {
    float3 patch[5];
    for (int i = 0; i < 5; ++i) {
        patch[i] = from.sample(pixels, uv + patch_offsets[i] * texel, level(0.0)).rgb;
    }

    float best_error = 0.0;
    for (int i = 0; i < 5; ++i) {
        best_error += color_error(patch[i], to.sample(pixels, uv + patch_offsets[i] * texel, level(0.0)).rgb);
    }
    // Any nonzero candidate costs at least 0.003. Identical blocks, including
    // HUD and letterbox pixels, can avoid both neighborhood searches.
    if (best_error < 0.003) return float2(0);
    float2 best = float2(0);
    // Coarse-to-fine search in quarter-resolution pixels. Prefer the smallest
    // displacement where a flat or repetitive region has several matches.
    for (int step = 4; step >= 1; step /= 2) {
        float2 center = best;
        for (int y = -1; y <= 1; ++y) {
            for (int x = -1; x <= 1; ++x) {
                if (x == 0 && y == 0) continue;
                float2 shift = center + float2(x, y) * float(step);
                float2 candidate = uv + shift * texel;
                if (any(candidate < 0.0) || any(candidate > 1.0)) continue;
                float error = dot(abs(shift), float2(0.003));
                for (int i = 0; i < 5; ++i) {
                    float3 other = to.sample(pixels, candidate + patch_offsets[i] * texel, level(0.0)).rgb;
                    error += color_error(patch[i], other);
                }
                if (error < best_error) {
                    best_error = error;
                    best = shift;
                }
            }
        }
    }
    return best;
}

fragment float4 smooth_motion(SmoothOut in [[stage_in]],
                              texture2d<float> previous [[texture(0)]],
                              texture2d<float> current [[texture(1)]],
                              sampler pixels [[sampler(0)]]) {
    float2 texel = 1.0 / float2(current.get_width(), current.get_height());
    return float4(block_motion(previous, current, pixels, in.uv, texel),
                  block_motion(current, previous, pixels, in.uv, texel));
}

struct SmoothParams { float2 texel; float2 padding; };

float4 smooth_pixel(float2 uv, texture2d<float> previous, texture2d<float> current,
                    texture2d<float> motion, sampler pixels, sampler vectors,
                    constant SmoothParams &p) {
    float4 base = current.sample(pixels, uv, level(0.0));
    float4 flow = motion.sample(vectors, uv, level(0.0));
    float2 a = uv - 0.5 * flow.xy * p.texel;
    float2 b = uv - 0.5 * flow.zw * p.texel;
    if (any(a < 0.0) || any(a > 1.0) || any(b < 0.0) || any(b > 1.0)) return base;

    float3 earlier = previous.sample(pixels, a, level(0.0)).rgb;
    float3 later = all(flow.zw == 0.0f) ? base.rgb : current.sample(pixels, b, level(0.0)).rgb;
    float error = color_error(earlier, later);
    // Blend toward the current source at occlusions, cuts and translucent
    // details that cannot be matched. Soft weights avoid toggle flicker at
    // the boundary between valid and unreliable estimates.
    float agreement = 1.0 - smoothstep(0.6, 2.25, length(flow.xy + flow.zw));
    float confidence = agreement * (1.0 - smoothstep(0.04, 0.15, error));
    return float4(mix(base.rgb, (earlier + later) * 0.5, confidence), base.a);
}

fragment float4 smooth_blend(SmoothOut in [[stage_in]],
                             texture2d<float> previous [[texture(0)]],
                             texture2d<float> current [[texture(1)]],
                             texture2d<float> motion [[texture(2)]],
                             sampler pixels [[sampler(0)]], sampler vectors [[sampler(2)]],
                             constant SmoothParams &p [[buffer(0)]]) {
    return smooth_pixel(in.uv, previous, current, motion, pixels, vectors, p);
}

fragment float4 smooth_blend_gamma(SmoothOut in [[stage_in]],
                                   texture2d<float> previous [[texture(0)]],
                                   texture2d<float> current [[texture(1)]],
                                   texture2d<float> motion [[texture(2)]],
                                   sampler pixels [[sampler(0)]], sampler vectors [[sampler(2)]],
                                   constant SmoothParams &p [[buffer(0)]],
                                   constant float4 *ramp [[buffer(1)]]) {
    float4 c = smooth_pixel(in.uv, previous, current, motion, pixels, vectors, p);
    uint3 i = uint3(saturate(c.rgb) * 255.0 + 0.5);
    return float4(ramp[i.r].r, ramp[i.g].g, ramp[i.b].b, c.a);
}
)";

constexpr uint32_t kSmoothDownsample = 4u;
constexpr uint32_t kSmoothBlock = 24u;

void releaseSmoothTextures(RecompD3dPresenter *p)
{
    for (auto **texture : {&p->smoothHistory, &p->smoothOutput, &p->smoothLow[0], &p->smoothLow[1], &p->smoothFlow}) {
        if (*texture) SDL_ReleaseGPUTexture(p->device, *texture);
        *texture = nullptr;
    }
    p->smoothHistoryValid = false;
}

SDL_GPUGraphicsPipeline *createSmoothPipeline(RecompD3dPresenter *p, SDL_GPUShader *vs,
    const char *entrypoint, SDL_GPUTextureFormat format, uint32_t samplers, uint32_t uniforms)
{
    SDL_GPUShaderCreateInfo shader{};
    shader.code = reinterpret_cast<const Uint8 *>(kSmoothMotionMsl);
    shader.code_size = sizeof kSmoothMotionMsl - 1u;
    shader.entrypoint = entrypoint;
    shader.format = SDL_GPU_SHADERFORMAT_MSL;
    shader.stage = SDL_GPU_SHADERSTAGE_FRAGMENT;
    shader.num_samplers = samplers;
    shader.num_uniform_buffers = uniforms;
    auto *fs = SDL_CreateGPUShader(p->device, &shader);
    if (!fs) return nullptr;

    SDL_GPUColorTargetDescription color{};
    color.format = format;
    SDL_GPUGraphicsPipelineCreateInfo spec{};
    spec.vertex_shader = vs;
    spec.fragment_shader = fs;
    spec.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    spec.target_info.color_target_descriptions = &color;
    spec.target_info.num_color_targets = 1;
    auto *pipeline = SDL_CreateGPUGraphicsPipeline(p->device, &spec);
    SDL_ReleaseGPUShader(p->device, fs);
    return pipeline;
}

bool prepareSmoothMotion(RecompD3dPresenter *p)
{
    constexpr auto imageFormat = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    constexpr auto flowFormat = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    if (!p->smoothMotionPipeline) {
        SDL_GPUShaderCreateInfo vertex{};
        vertex.code = reinterpret_cast<const Uint8 *>(kSmoothMotionMsl);
        vertex.code_size = sizeof kSmoothMotionMsl - 1u;
        vertex.entrypoint = "smooth_vs";
        vertex.format = SDL_GPU_SHADERFORMAT_MSL;
        vertex.stage = SDL_GPU_SHADERSTAGE_VERTEX;
        auto *vs = SDL_CreateGPUShader(p->device, &vertex);
        if (!vs) return false;
        p->smoothMotionPipeline = createSmoothPipeline(p, vs, "smooth_motion", flowFormat, 2u, 0u);
        p->smoothBlendPipeline = createSmoothPipeline(p, vs, "smooth_blend", imageFormat, 3u, 1u);
        p->smoothGammaPipeline = createSmoothPipeline(p, vs, "smooth_blend_gamma", imageFormat, 3u, 2u);
        SDL_ReleaseGPUShader(p->device, vs);
    }
    if (!p->smoothMotionPipeline || !p->smoothBlendPipeline) return false;
    if (p->smoothHistory) return true;

    const uint32_t w = mainWidth(p), h = mainHeight(p);
    const auto makeTexture = [&](uint32_t width, uint32_t height, SDL_GPUTextureFormat format) {
        SDL_GPUTextureCreateInfo spec{};
        spec.type = SDL_GPU_TEXTURETYPE_2D;
        spec.format = format;
        spec.width = width;
        spec.height = height;
        spec.layer_count_or_depth = spec.num_levels = 1;
        spec.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        return SDL_CreateGPUTexture(p->device, &spec);
    };
    p->smoothHistory = makeTexture(w, h, imageFormat);
    p->smoothOutput = makeTexture(w, h, imageFormat);
    p->smoothLow[0] = makeTexture((w + kSmoothDownsample - 1) / kSmoothDownsample,
                                  (h + kSmoothDownsample - 1) / kSmoothDownsample, imageFormat);
    p->smoothLow[1] = makeTexture((w + kSmoothDownsample - 1) / kSmoothDownsample,
                                  (h + kSmoothDownsample - 1) / kSmoothDownsample, imageFormat);
    p->smoothFlow = makeTexture((w + kSmoothBlock - 1) / kSmoothBlock,
                                (h + kSmoothBlock - 1) / kSmoothBlock, flowFormat);
    if (p->smoothHistory && p->smoothOutput && p->smoothLow[0] && p->smoothLow[1] && p->smoothFlow) return true;
    releaseSmoothTextures(p);
    return false;
}

bool drawSmoothPass(SDL_GPUCommandBuffer *cmdbuf, SDL_GPUTexture *target, SDL_GPUGraphicsPipeline *pipeline,
    const SDL_GPUTextureSamplerBinding *inputs, uint32_t count, const float *params = nullptr,
    const float (*gamma)[4] = nullptr)
{
    SDL_GPUColorTargetInfo color{};
    color.texture = target;
    color.load_op = SDL_GPU_LOADOP_DONT_CARE;
    color.store_op = SDL_GPU_STOREOP_STORE;
    auto *pass = SDL_BeginGPURenderPass(cmdbuf, &color, 1, nullptr);
    if (!pass) return false;
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    SDL_BindGPUFragmentSamplers(pass, 0, inputs, count);
    if (params) SDL_PushGPUFragmentUniformData(cmdbuf, 0, params, sizeof(float) * 4);
    if (gamma) SDL_PushGPUFragmentUniformData(cmdbuf, 1, gamma, sizeof(float) * 4 * 256);
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    return true;
}

// Keep both reduced endpoints up to date even when the optional drawable is
// unavailable. The native submission saves full-size history after matching.
SDL_GPUTexture *makeSmoothFrame(RecompD3dPresenter *p, SDL_GPUCommandBuffer *commands,
    bool interpolate, bool frontend, bool drawableAvailable, SDL_GPUTexture *directTarget)
{
    const uint32_t w = mainWidth(p), h = mainHeight(p);
    const uint32_t lowW = (w + kSmoothDownsample - 1) / kSmoothDownsample;
    const uint32_t lowH = (h + kSmoothDownsample - 1) / kSmoothDownsample;
    SDL_GPUTexture *current = p->backbuffer_resolve;
    const unsigned slot = p->smoothLowIndex;
    SDL_GPUBlitInfo downsample{};
    downsample.source.texture = current;
    downsample.source.w = w;
    downsample.source.h = h;
    downsample.destination.texture = p->smoothLow[slot];
    downsample.destination.w = lowW;
    downsample.destination.h = lowH;
    downsample.load_op = SDL_GPU_LOADOP_DONT_CARE;
    downsample.filter = SDL_GPU_FILTER_LINEAR;
    SDL_BlitGPUTexture(commands, &downsample);

    SDL_GPUTexture *result = current;
    if (drawableAvailable && interpolate && p->smoothHistoryValid && p->smoothFrontend == frontend) {
        const SDL_GPUTextureSamplerBinding endpoints[] = {
            {p->smoothLow[slot ^ 1u], p->filter_sampler}, {p->smoothLow[slot], p->filter_sampler}
        };
        if (drawSmoothPass(commands, p->smoothFlow, p->smoothMotionPipeline, endpoints, 2u)) {
            const SDL_GPUTextureSamplerBinding sources[] = {
                {p->smoothHistory, p->filter_sampler}, {current, p->filter_sampler}, {p->smoothFlow, p->filter_sampler}
            };
            const float params[] = {1.0f / lowW, 1.0f / lowH, 0.0f, 0.0f};
            const bool direct = directTarget && (!p->gamma_enabled || p->smoothGammaPipeline);
            const bool gamma = direct && p->gamma_enabled;
            SDL_GPUTexture *target = direct ? directTarget : p->smoothOutput;
            SDL_GPUGraphicsPipeline *pipeline = gamma ? p->smoothGammaPipeline : p->smoothBlendPipeline;
            if (drawSmoothPass(commands, target, pipeline, sources, 3u, params,
                               gamma ? p->gamma_ramp : nullptr)) {
                result = target;
            }
        }
    }

    p->smoothLowIndex ^= 1u;
    p->smoothFrontend = frontend;
    return result;
}
