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
    for (int step = 8; step >= 1; step /= 2) {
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

bool inside_frame(float2 uv) {
    return all(uv >= 0.0f) && all(uv <= 1.0f);
}

struct MotionCandidate {
    float2 displacement;
    float cost;
    float confidence;
};

MotionCandidate evaluate_motion(float2 uv, float2 displacement, float2 texel,
    texture2d<float> previous, texture2d<float> current, texture2d<float> flow,
    sampler pixels, sampler vectors) {
    float2 earlier = uv - 0.5f * displacement * texel;
    float2 later = uv + 0.5f * displacement * texel;
    if (!inside_frame(earlier) || !inside_frame(later)) return {float2(0.0f), 1e6f, 0.0f};

    float2 forward = flow.sample(vectors, earlier, level(0.0)).xy;
    float2 backward = flow.sample(vectors, later, level(0.0)).zw;
    float disagreement = max(length(forward - displacement), length(backward + displacement));
    float residual = 0.0f;
    for (int i = 0; i < 5; ++i) {
        float2 offset = patch_offsets[i] * texel;
        residual += color_error(previous.sample(pixels, earlier + offset, level(0.0)).rgb,
                                current.sample(pixels, later + offset, level(0.0)).rgb);
    }
    residual *= 0.2f;

    // Score evidence at the two endpoints reached by the proposed motion.
    // Camera cuts and occlusions with no matching patch keep the current image.
    float tolerance = min(5.0f, 1.8f + 0.20f * length(displacement));
    float confidence = (1.0f - smoothstep(0.5f, tolerance, disagreement)) *
                       (1.0f - smoothstep(0.04f, 0.16f, residual));
    return {displacement, residual + 0.015f * disagreement + 0.03f * (1.0f - confidence), confidence};
}

fragment float4 smooth_align_midpoint(SmoothOut in [[stage_in]],
                                       texture2d<float> previous [[texture(0)]],
                                       texture2d<float> current [[texture(1)]],
                                       texture2d<float> flow [[texture(2)]],
                                       sampler pixels [[sampler(0)]], sampler vectors [[sampler(2)]]) {
    float2 texel = 1.0f / float2(current.get_width(), current.get_height());
    float4 center = flow.sample(vectors, in.uv, level(0.0));
    // The two flow fields are attached to different source frames. Follow
    // each field back to its source before judging forward/reverse agreement.
    float2 a = in.uv - 0.5f * center.xy * texel;
    float2 b = in.uv - 0.5f * center.zw * texel;
    float2 fromA = flow.sample(vectors, a, level(0.0)).xy;
    float2 fromB = -flow.sample(vectors, b, level(0.0)).zw;
    MotionCandidate forward = evaluate_motion(in.uv, fromA, texel, previous, current, flow, pixels, vectors);
    if (all(fromA == fromB)) return float4(forward.displacement, forward.confidence, 0.0f);
    MotionCandidate backward = evaluate_motion(in.uv, fromB, texel, previous, current, flow, pixels, vectors);
    MotionCandidate chosen = forward.cost <= backward.cost ? forward : backward;
    return float4(chosen.displacement, chosen.confidence, 0.0f);
}

struct SmoothParams { float2 texel; float2 padding; };

float4 smooth_pixel(float2 uv, texture2d<float> previous, texture2d<float> current,
                    texture2d<float> motion, sampler pixels, sampler vectors,
                    constant SmoothParams &p) {
    float4 base = current.sample(pixels, uv, level(0.0));
    float3 track = motion.sample(vectors, uv, level(0.0)).xyz;
    if (track.z <= 0.01f) return base;
    float2 offset = 0.5f * track.xy * p.texel;
    if (!inside_frame(uv - offset) || !inside_frame(uv + offset)) return base;

    float3 earlier = previous.sample(pixels, uv - offset, level(0.0)).rgb;
    float3 later = all(offset == 0.0f) ? base.rgb : current.sample(pixels, uv + offset, level(0.0)).rgb;
    float residual = color_error(earlier, later);

    // Both samples have already been moved to the middle timestamp. Where
    // the earlier sample is covered, prefer the moved current sample instead
    // of pulling a well-tracked detail back to its full-frame position.
    float useEarlier = 0.5f * (1.0f - smoothstep(0.04f, 0.15f, residual));
    float strength = smoothstep(0.18f, 0.80f, track.z);
    // Reject a large per-pixel change at a weakly matched silhouette.
    strength *= 1.0f - (1.0f - track.z) * smoothstep(0.14f, 0.30f, residual);
    return float4(mix(base.rgb, mix(later, earlier, useEarlier), strength), base.a);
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
    for (auto **texture : {&p->smoothHistory, &p->smoothOutput, &p->smoothLow[0], &p->smoothLow[1], &p->smoothFlow, &p->smoothAlignedFlow}) {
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
        p->smoothAlignPipeline = createSmoothPipeline(p, vs, "smooth_align_midpoint", flowFormat, 3u, 0u);
        p->smoothBlendPipeline = createSmoothPipeline(p, vs, "smooth_blend", imageFormat, 3u, 1u);
        p->smoothGammaPipeline = createSmoothPipeline(p, vs, "smooth_blend_gamma", imageFormat, 3u, 2u);
        SDL_ReleaseGPUShader(p->device, vs);
    }
    if (!p->smoothMotionPipeline || !p->smoothAlignPipeline || !p->smoothBlendPipeline) return false;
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
    const uint32_t flowW = (w + kSmoothBlock - 1) / kSmoothBlock;
    const uint32_t flowH = (h + kSmoothBlock - 1) / kSmoothBlock;
    p->smoothFlow = makeTexture(flowW, flowH, flowFormat);
    p->smoothAlignedFlow = makeTexture(flowW, flowH, flowFormat);
    if (p->smoothHistory && p->smoothOutput && p->smoothLow[0] && p->smoothLow[1] &&
        p->smoothFlow && p->smoothAlignedFlow) return true;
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
            {p->smoothLow[slot ^ 1u], p->filter_sampler}, {p->smoothLow[slot], p->filter_sampler},
            {p->smoothFlow, p->filter_sampler}
        };
        if (drawSmoothPass(commands, p->smoothFlow, p->smoothMotionPipeline, endpoints, 2u) &&
            drawSmoothPass(commands, p->smoothAlignedFlow, p->smoothAlignPipeline, endpoints, 3u)) {
            const SDL_GPUTextureSamplerBinding sources[] = {
                {p->smoothHistory, p->filter_sampler}, {current, p->filter_sampler},
                {p->smoothAlignedFlow, p->filter_sampler}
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
