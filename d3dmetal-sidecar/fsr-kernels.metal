// Derived from AMD FidelityFX SDK v2.1.0 RCAS at commit
// 0836aa7f24058b3f8d035a88c0774457d78fc98e.
// Copyright (C) 2025 Advanced Micro Devices, Inc.
// SPDX-License-Identifier: MIT

#include <metal_stdlib>
using namespace metal;

// FSR3 Exposure() treats a zero texel (including the default exposure) as unity.
static float fsr_exposure(texture2d<float, access::read> source) {
    float value = source.read(uint2(0)).r;
    return value == 0.0f ? 1.0f : value;
}

kernel void yaagl_metalfx_exposure_r_to_r16(
    texture2d<float, access::read> source [[texture(0)]],
    texture2d<half, access::write> destination [[texture(1)]]) {
    const float exposure = fsr_exposure(source);
    destination.write(half4(half(exposure), half(0.0), half(0.0), half(1.0)), uint2(0, 0));
}

struct YaaglFsrParams {
    uint2 sourceOrigin;
    uint2 compositionOrigin;
    uint2 destinationOrigin;
    uint2 extent;
    uint2 dispatchOrigin;
    uint2 dispatchExtent;
    uint transfer;
    uint flags;
    float sharpness;
};

enum : uint {
    YaaglFsrHasReactive = 1u << 0,
    YaaglFsrHasComposition = 1u << 1,
    YaaglFsrHasExposure = 1u << 3,
    YaaglFsrCenteredOutput = 1u << 4,
};

static float3 inverse_srgb(float3 value) {
    return select(value / 12.92f, powr((value + 0.055f) / 1.055f, 2.4f),
                  value > 0.04045f);
}

static float3 forward_srgb(float3 value) {
    value = max(value, 0.0f);
    return select(value * 12.92f, 1.055f * powr(value, 1.0f / 2.4f) - 0.055f,
                  value > 0.0031308f);
}

static float3 inverse_pq(float3 value) {
    constexpr float m1 = 0.1593017578125f;
    constexpr float m2 = 78.84375f;
    constexpr float c1 = 0.8359375f;
    constexpr float c2 = 18.8515625f;
    constexpr float c3 = 18.6875f;
    float3 p = powr(clamp(value, 0.0f, 1.0f), 1.0f / m2);
    return powr(max(p - c1, 0.0f) / max(c2 - c3 * p, 1.0e-7f), 1.0f / m1);
}

static float3 forward_pq(float3 value) {
    constexpr float m1 = 0.1593017578125f;
    constexpr float m2 = 78.84375f;
    constexpr float c1 = 0.8359375f;
    constexpr float c2 = 18.8515625f;
    constexpr float c3 = 18.6875f;
    float3 p = powr(max(value, 0.0f), m1);
    return powr((c1 + c2 * p) / (1.0f + c3 * p), m2);
}

static float3 inverse_transfer(float3 value, uint transfer) {
    if (transfer == 1u) return inverse_srgb(value);
    if (transfer == 2u) return inverse_pq(value);
    return value;
}

static float3 forward_transfer(float3 value, uint transfer) {
    if (transfer == 1u) return forward_srgb(value);
    if (transfer == 2u) return forward_pq(value);
    return value;
}

kernel void yaagl_fsr_linearize(
    texture2d<float, access::read> source [[texture(0)]],
    texture2d<float, access::write> destination [[texture(1)]],
    constant YaaglFsrParams& params [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    if (any(tid >= params.extent)) return;
    uint2 sourcePosition = params.sourceOrigin + tid;
    uint2 destinationPosition = params.destinationOrigin + tid;
    float4 color = source.read(sourcePosition);
    color.rgb = inverse_transfer(color.rgb, params.transfer);
    destination.write(color, destinationPosition);
}

kernel void yaagl_fsr_combine_masks(
    texture2d<float, access::read> reactive [[texture(0)]],
    texture2d<float, access::read> composition [[texture(1)]],
    texture2d<float, access::write> destination [[texture(2)]],
    constant YaaglFsrParams& params [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    if (any(tid >= params.dispatchExtent)) return;
    uint2 sourceOffset = min(tid, params.extent - 1u);
    uint2 sourcePosition = params.sourceOrigin + sourceOffset;
    uint2 destinationPosition = params.destinationOrigin + tid;
    float r = (params.flags & YaaglFsrHasReactive) ? reactive.read(sourcePosition).r : 0.0f;
    float c = (params.flags & YaaglFsrHasComposition)
        ? composition.read(params.compositionOrigin + sourceOffset).r : 0.0f;
    destination.write(float4(max(clamp(r, 0.0f, 1.0f), clamp(c, 0.0f, 1.0f))),
                      destinationPosition);
}

kernel void yaagl_fsr_stage(
    texture2d<float, access::read> source [[texture(0)]],
    texture2d<float, access::write> destination [[texture(1)]],
    constant uint4& rect [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    destination.write(source.read(rect.xy + min(tid, rect.zw - 1u)), tid);
}

kernel void yaagl_fsr_extend_edges(
    texture2d<float, access::read> source [[texture(0)]],
    texture2d<float, access::write> destination [[texture(1)]],
    constant YaaglFsrParams& params [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    if (any(tid >= params.dispatchExtent)) return;
    uint2 position = params.dispatchOrigin + tid;
    // Source and destination alias, but active source pixels are never written.
    destination.write(source.read(min(position, params.extent - 1u)), position);
}

kernel void yaagl_sr_resample_motion(
    texture2d<float, access::read> source [[texture(0)]],
    texture2d<float, access::write> destination [[texture(1)]],
    constant YaaglFsrParams& params [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    if (any(tid >= params.dispatchExtent)) return;
    // Point-resample the whole active field, not its centered crop. Preserve
    // vector values; the scaler's per-axis scale converts O pixels to Q once.
    uint2 position = min(uint2((float2(tid) + 0.5f) * float2(params.extent) /
                              float2(params.dispatchExtent)), params.extent - 1u);
    destination.write(source.read(params.sourceOrigin + position),
                      params.destinationOrigin + tid);
}

static float3 rcas_load(texture2d<float, access::read> source, int2 position,
                        uint2 lower, uint2 upper, float exposure) {
    int2 bounded = clamp(position, int2(lower), int2(upper - 1u));
    return source.read(uint2(bounded)).rgb * exposure;
}

static float3 rcas(texture2d<float, access::read> source, uint2 position,
                   uint2 lower, uint2 upper, float sharpness, float exposure, float3 center) {
    int2 p = int2(position);
    float3 b = rcas_load(source, p + int2(0, -1), lower, upper, exposure);
    float3 d = rcas_load(source, p + int2(-1, 0), lower, upper, exposure);
    float3 e = center * exposure;
    float3 f = rcas_load(source, p + int2(1, 0), lower, upper, exposure);
    float3 h = rcas_load(source, p + int2(0, 1), lower, upper, exposure);

    float bL = b.b * 0.5f + (b.r * 0.5f + b.g);
    float dL = d.b * 0.5f + (d.r * 0.5f + d.g);
    float eL = e.b * 0.5f + (e.r * 0.5f + e.g);
    float fL = f.b * 0.5f + (f.r * 0.5f + f.g);
    float hL = h.b * 0.5f + (h.r * 0.5f + h.g);

    float range = max(max(max(bL, dL), max(eL, fL)), hL) -
                  min(min(min(bL, dL), min(eL, fL)), hL);
    float nz = saturate(abs(0.25f * (bL + dL + fL + hL) - eL) / range);
    nz = -0.5f * nz + 1.0f;

    float3 mn4 = min(min(b, d), min(f, h));
    float3 mx4 = max(max(b, d), max(f, h));
    float lowerLimiterMultiplier = saturate(eL / min(min(bL, dL), min(fL, hL)));
    float3 hitMin = mn4 / (4.0f * mx4) * lowerLimiterMultiplier;
    float3 hitMax = (1.0f - mx4) / (4.0f * mn4 - 4.0f);
    float3 lobes = max(-hitMin, hitMax);
    float lobe = max(-0.1875f, min(max(max(lobes.r, lobes.g), lobes.b), 0.0f));

    // FidelityFX maps API sharpness [0,1] to stops (2 - 2*sharpness), then FsrRcasCon
    // maps stops with exp2(-stops).
    lobe *= exp2(-((-2.0f * sharpness) + 2.0f)) * nz;
    float reciprocal = 1.0f / (4.0f * lobe + 1.0f);
    return (lobe * (b + d + h + f) + e) * reciprocal / exposure;
}

constant bool yaagl_fsr_sharpen_enabled [[function_constant(0)]];

kernel void yaagl_fsr_finish(
    texture2d<float, access::read> source [[texture(0)]],
    texture2d<float, access::write> destination [[texture(1)]],
    texture2d<float, access::read> exposureTexture [[texture(2)]],
    constant YaaglFsrParams& params [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    if (any(tid >= params.dispatchExtent)) return;
    uint2 destinationPosition = params.dispatchOrigin + tid;
    if ((params.flags & YaaglFsrCenteredOutput) &&
        (any(destinationPosition < params.destinationOrigin) ||
         any(destinationPosition >= params.destinationOrigin + params.extent))) {
        destination.write(float4(0.0f, 0.0f, 0.0f, 1.0f), destinationPosition);
        return;
    }
    uint2 sourcePosition = params.sourceOrigin + destinationPosition - params.destinationOrigin;
    float4 color = source.read(sourcePosition);
    if (yaagl_fsr_sharpen_enabled) {
        // preExposure belongs to the temporal scaler, not RCAS. MetalFX does
        // not expose its automatic exposure to subsequent compute passes.
        float exposure = (params.flags & YaaglFsrHasExposure) ? fsr_exposure(exposureTexture) : 1.0f;
        color.rgb = rcas(source, sourcePosition, params.sourceOrigin,
                         params.sourceOrigin + params.extent, params.sharpness, exposure, color.rgb);
    }
    color.rgb = forward_transfer(color.rgb, params.transfer);
    destination.write(color, destinationPosition);
}

struct YaaglSrDebugParams {
    uint2 outputOrigin;
    uint2 outputExtent;
    uint2 depthOrigin;
    uint2 depthExtent;
    uint2 motionOrigin;
    uint2 motionExtent;
    float2 motionScale;
    uint depthInverted;
    uint transfer;
};

static float sr_debug_depth(texture2d<float, access::read> depth, uint2 p) {
    return depth.read(p).r;
}

static float sr_debug_depth(depth2d<float, access::read> depth, uint2 p) {
    return depth.read(p);
}

template<typename Depth>
static void sr_debug_view(texture2d<float, access::read> color, Depth depth,
                          texture2d<float, access::read> motion,
                          texture2d<float, access::write> output,
                          constant YaaglSrDebugParams& params, uint2 tid) {
    if (any(tid >= params.outputExtent)) return;
    uint panel = min((tid.x * 3u) / params.outputExtent.x, 2u);
    uint start = (panel * params.outputExtent.x + 2u) / 3u;
    uint end = ((panel + 1u) * params.outputExtent.x + 2u) / 3u;
    float2 uv = (float2(tid.x - start, tid.y) + 0.5f) /
                float2(max(end - start, 1u), params.outputExtent.y);
    float3 value;
    if (panel == 0u) {
        uint2 p = min(uint2(uv * float2(color.get_width(), color.get_height())),
                      uint2(color.get_width(), color.get_height()) - 1u);
        value = forward_transfer(color.read(p).rgb, params.transfer);
    } else if (panel == 1u) {
        uint2 p = params.depthOrigin +
                  min(uint2(uv * float2(params.depthExtent)), params.depthExtent - 1u);
        float d = sr_debug_depth(depth, p);
        value = float3(params.depthInverted ? 1.0f - d : d);
    } else {
        uint2 p = params.motionOrigin +
                  min(uint2(uv * float2(params.motionExtent)), params.motionExtent - 1u);
        float2 m = motion.read(p).rg * params.motionScale;
        value = float3(0.5f + m / 64.0f, length(m) / 32.0f);
    }
    output.write(float4(saturate(value), 1.0f), params.outputOrigin + tid);
}

kernel void yaagl_sr_debug_view(
    texture2d<float, access::read> color [[texture(0)]],
    texture2d<float, access::read> depth [[texture(1)]],
    texture2d<float, access::read> motion [[texture(2)]],
    texture2d<float, access::write> output [[texture(3)]],
    constant YaaglSrDebugParams& params [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    sr_debug_view(color, depth, motion, output, params, tid);
}

kernel void yaagl_sr_debug_depth_view(
    texture2d<float, access::read> color [[texture(0)]],
    depth2d<float, access::read> depth [[texture(1)]],
    texture2d<float, access::read> motion [[texture(2)]],
    texture2d<float, access::write> output [[texture(3)]],
    constant YaaglSrDebugParams& params [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    sr_debug_view(color, depth, motion, output, params, tid);
}

// Frame interpolation performs transfer conversion in an RGBA16Float scene domain.
struct YaaglFgParams {
    int2 sourceOrigin;
    uint2 extent;
    uint2 sourceExtent;
    uint2 motionTargetExtent;
    uint2 outputExtent;
    float2 motionScale;
    float2 jitterCancellation;
    float minLuminance;
    float maxLuminance;
    uint transfer;
    uint debugFlags;
    uint reset;
    uint disableHint;
    uint2 uiOrigin, sceneOrigin, presentOrigin;
    uint uiMode;
    uint reconstructCameraMotion;
    float4x4 clipToPreviousClip;
    float motionVectorsInvalidValue;
    uint motionVectorsInvalidValuePresent;
    float2 sourceJitterUv;
    float2 sourceUvScale;
    float2 sourceUvOffset;
    uint depthDilation;
    uint depthInverted;
};

static uint2 fg_source_position(uint2 tid, constant YaaglFgParams& params) {
    float2 uv = (float2(tid) + 0.5f) / float2(params.extent) *
                params.sourceUvScale + params.sourceUvOffset + params.sourceJitterUv;
    return uint2(clamp(floor(uv * float2(params.sourceExtent)),
                       float2(0.0f), float2(params.sourceExtent - 1u)));
}

static uint2 fg_nearest_depth(texture2d<float, access::read> source, uint2 center,
                              constant YaaglFgParams& params) {
    uint2 nearest = center;
    if (!params.depthDilation) return nearest;
    float nearestDepth = source.read(center).r;
    const int2 offsets[8] = {int2(1, 0), int2(0, 1), int2(0, -1), int2(-1, 0),
                            int2(-1, 1), int2(1, 1), int2(-1, -1), int2(1, -1)};
    for (uint i = 0; i < 8; ++i) {
        int2 position = int2(center) + offsets[i];
        if (any(position < 0) || any(position >= int2(params.sourceExtent))) continue;
        float candidate = source.read(uint2(position)).r;
        if (params.depthInverted ? candidate > nearestDepth : candidate < nearestDepth) {
            nearest = uint2(position);
            nearestDepth = candidate;
        }
    }
    return nearest;
}

struct FgDepthSample {
    uint2 position;
    float depth;
};

static FgDepthSample fg_gather_nearest_depth(texture2d<float> source, uint2 center,
                                            constant YaaglFgParams& params) {
    if (!params.depthDilation) return {center, source.read(center).r};
    constexpr sampler gatherSampler(coord::pixel, address::clamp_to_edge, filter::nearest);
    const float2 position = float2(center);
    const float4 topLeft = source.gather(gatherSampler, position);
    const float4 topRight = source.gather(gatherSampler, position + float2(1.0f, 0.0f));
    const float4 bottomLeft = source.gather(gatherSampler, position + float2(0.0f, 1.0f));
    const float4 bottomRight = source.gather(gatherSampler, position + 1.0f);
    FgDepthSample nearest{center, topLeft.y};
    const int2 offsets[8] = {int2(1, 0), int2(0, 1), int2(0, -1), int2(-1, 0),
                            int2(-1, 1), int2(1, 1), int2(-1, -1), int2(1, -1)};
    const float depths[8] = {topRight.y, bottomLeft.y, topLeft.z, topLeft.x,
                            bottomLeft.x, bottomRight.y, topLeft.w, topRight.z};
    for (uint i = 0; i < 8; ++i) {
        int2 candidatePosition = int2(center) + offsets[i];
        if (any(candidatePosition < 0) || any(candidatePosition >= int2(params.sourceExtent))) continue;
        float candidate = depths[i];
        if (params.depthInverted ? candidate > nearest.depth : candidate < nearest.depth) {
            nearest.position = uint2(candidatePosition);
            nearest.depth = candidate;
        }
    }
    return nearest;
}

static uint2 fg_motion_position(uint2 tid, uint2 depthPosition,
                                constant YaaglFgParams& depth,
                                constant YaaglFgParams& motion) {
    if (!depth.depthDilation) return fg_source_position(tid, motion);
    // Use the selected depth sample's stable position on the motion grid too.
    float2 stable = (float2(depthPosition) + 0.5f) / float2(depth.sourceExtent) -
                    depth.sourceJitterUv;
    float2 local = (stable - depth.sourceUvOffset) / depth.sourceUvScale;
    float2 uv = local * motion.sourceUvScale + motion.sourceUvOffset + motion.sourceJitterUv;
    return uint2(clamp(floor(uv * float2(motion.sourceExtent)),
                       float2(0.0f), float2(motion.sourceExtent - 1u)));
}

static float3 fg_decode(float3 value, constant YaaglFgParams& params) {
    if (params.transfer == 0u) return inverse_srgb(value);
    if (params.transfer == 1u)
        return inverse_pq(value) * (10000.0f / params.maxLuminance);
    float low = params.minLuminance / 80.0f;
    float range = (params.maxLuminance - params.minLuminance) / 80.0f;
    return (value - low) / range;
}

static float3 fg_encode(float3 value, constant YaaglFgParams& params) {
    if (params.transfer == 0u) return forward_srgb(value);
    if (params.transfer == 1u)
        return forward_pq(value * (params.maxLuminance / 10000.0f));
    float low = params.minLuminance / 80.0f;
    float range = (params.maxLuminance - params.minLuminance) / 80.0f;
    return value * range + low;
}

kernel void yaagl_fg_decode_crop(
    texture2d<float, access::read> source [[texture(0)]],
    texture2d<float, access::write> destination [[texture(1)]],
    constant YaaglFgParams& params [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    if (any(tid >= params.extent)) return;
    float4 color = source.read(uint2(params.sourceOrigin) + tid);
    color.rgb = fg_decode(color.rgb, params);
    destination.write(color, tid);
}

kernel void yaagl_fg_decode_distortion(
    texture2d<float, access::read> source [[texture(0)]],
    texture2d<float, access::write> destination [[texture(1)]],
    constant YaaglFgParams& params [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    if (any(tid >= params.extent)) return;
    // NGX PrecisionInfo: hi = lo * Scale + Bias, for all four field channels.
    destination.write(source.read(uint2(params.sourceOrigin) + tid) * params.motionScale.x + params.motionScale.y, tid);
}

kernel void yaagl_fg_decode_scene_ui(
    texture2d<float, access::read> scene [[texture(0)]],
    texture2d<float, access::write> color [[texture(1)]],
    texture2d<float, access::read> present [[texture(2)]],
    texture2d<float, access::write> ui [[texture(3)]],
    constant YaaglFgParams* params [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    if (any(tid >= params[0].extent)) return;
    float4 sceneColor = scene.read(uint2(params[0].sourceOrigin) + tid);
    sceneColor.rgb = fg_decode(sceneColor.rgb, params[0]);
    color.write(sceneColor, tid);
    float4 uiColor = present.read(uint2(params[1].sourceOrigin) + tid);
    uiColor.rgb = fg_decode(uiColor.rgb, params[1]);
    ui.write(uiColor, tid);
}

static float2 fg_motion(float2 value, float depth,
                        constant YaaglFgParams& params, uint2 tid) {
    // Either invalid component invalidates the object vector; camera reprojection is still applied below.
    if (params.motionVectorsInvalidValuePresent &&
        (value.x == params.motionVectorsInvalidValue || value.y == params.motionVectorsInvalidValue))
        value = 0.0f;
    float2 pixels = (value * params.motionScale - params.jitterCancellation) *
                    float2(params.outputExtent) / float2(params.motionTargetExtent);
    if (params.reconstructCameraMotion) {
        float2 uv = (float2(params.sourceOrigin) + float2(tid) + 0.5f) /
                    float2(params.outputExtent) + params.sourceUvOffset;
        float4 clip = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), depth, 1.0f);
        // NGX rows occupy Metal columns: this is the public row-vector transform.
        float4 previous = params.clipToPreviousClip * clip;
        if (all(isfinite(previous)) && abs(previous.w) > 1.0e-6f)
            pixels += (previous.xy / previous.w - clip.xy) * float2(0.5f, -0.5f) * float2(params.outputExtent);
    }
    return pixels;
}

static void fg_normalize_depth_motion(
    texture2d<float, access::read> motion,
    texture2d<half, access::write> normalizedMotion,
    texture2d<float> depth,
    texture2d<float, access::write> normalizedDepth,
    constant YaaglFgParams* params, uint2 tid) {
    if (any(tid >= params[0].extent)) return;
    FgDepthSample nearest = fg_gather_nearest_depth(depth, fg_source_position(tid, params[0]), params[0]);
    normalizedDepth.write(float4(nearest.depth, 0.0f, 0.0f, 1.0f), tid);
    float2 value = motion.read(uint2(params[1].sourceOrigin) +
        fg_motion_position(tid, nearest.position, params[0], params[1])).xy;
    float2 pixels = fg_motion(value, nearest.depth, params[1], tid);
    // Preserve finite saturation from the former truncating RG16Float store.
    // Leave genuine infinity and NaN unchanged, including invalid-vector handling.
    pixels = select(pixels, clamp(pixels, -65504.0f, 65504.0f), isfinite(pixels));
    normalizedMotion.write(half4(half2(pixels), 0.0h, 0.0h), tid);
}

kernel void yaagl_fg_normalize_motion(
    texture2d<float, access::read> motion [[texture(0)]],
    texture2d<half, access::write> normalizedMotion [[texture(1)]],
    texture2d<float> depth [[texture(2)]],
    texture2d<float, access::write> normalizedDepth [[texture(3)]],
    constant YaaglFgParams* params [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    fg_normalize_depth_motion(motion, normalizedMotion, depth, normalizedDepth, params, tid);
}

kernel void yaagl_fg_normalize_depth_motion_r32(
    texture2d<float, access::read> motion [[texture(0)]],
    texture2d<half, access::write> normalizedMotion [[texture(1)]],
    texture2d<float> depth [[texture(2)]],
    texture2d<float, access::write> normalizedDepth [[texture(3)]],
    constant YaaglFgParams* params [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    fg_normalize_depth_motion(motion, normalizedMotion, depth, normalizedDepth, params, tid);
}

// Scene decode and depth/motion normalization share the configuration's output
// grid. One dispatch runs both unchanged bodies for the same coordinate.
// params: [0] scene, [1] UI, [2] depth, [3] motion (consecutive FgParams slots).
static void fg_decode_scene(texture2d<float, access::read> scene,
                            texture2d<float, access::write> color,
                            constant YaaglFgParams& params, uint2 tid) {
    if (any(tid >= params.extent)) return;
    float4 sceneColor = scene.read(uint2(params.sourceOrigin) + tid);
    sceneColor.rgb = fg_decode(sceneColor.rgb, params);
    color.write(sceneColor, tid);
}

kernel void yaagl_fg_prepass(
    texture2d<float, access::read> scene [[texture(0)]],
    texture2d<float, access::write> color [[texture(1)]],
    texture2d<float, access::read> motion [[texture(2)]],
    texture2d<half, access::write> normalizedMotion [[texture(3)]],
    texture2d<float> depth [[texture(4)]],
    texture2d<float, access::write> normalizedDepth [[texture(5)]],
    constant YaaglFgParams* params [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    fg_decode_scene(scene, color, params[0], tid);
    fg_normalize_depth_motion(motion, normalizedMotion, depth, normalizedDepth, params + 2, tid);
}

kernel void yaagl_fg_prepass_ui(
    texture2d<float, access::read> scene [[texture(0)]],
    texture2d<float, access::write> color [[texture(1)]],
    texture2d<float, access::read> motion [[texture(2)]],
    texture2d<half, access::write> normalizedMotion [[texture(3)]],
    texture2d<float> depth [[texture(4)]],
    texture2d<float, access::write> normalizedDepth [[texture(5)]],
    texture2d<float, access::read> present [[texture(6)]],
    texture2d<float, access::write> ui [[texture(7)]],
    constant YaaglFgParams* params [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    fg_decode_scene(scene, color, params[0], tid);
    if (all(tid < params[1].extent)) {
        float4 uiColor = present.read(uint2(params[1].sourceOrigin) + tid);
        uiColor.rgb = fg_decode(uiColor.rgb, params[1]);
        ui.write(uiColor, tid);
    }
    fg_normalize_depth_motion(motion, normalizedMotion, depth, normalizedDepth, params + 2, tid);
}

kernel void yaagl_fg_encode_scatter(
    texture2d<float, access::read> source [[texture(0)]],
    texture2d<float, access::write> destination [[texture(1)]],
    texture2d<float, access::read> depth [[texture(2)]],
    texture2d<float, access::read> motion [[texture(3)]],
    texture2d<float, access::read> ui [[texture(4)]],
    texture2d<float, access::read> scene [[texture(5)]],
    texture2d<float, access::read> present [[texture(6)]],
    constant YaaglFgParams& params [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    if (any(tid >= params.extent)) return;
    float4 color = source.read(tid);
    color.rgb = fg_encode(color.rgb, params);
    if (params.uiMode) {
        float4 overlay = ui.read(params.uiOrigin + tid);
        float alpha = clamp(params.uiMode == 1u ? overlay.a : overlay.r, 0.0f, 1.0f);
        // NGX defines premultiplication in the supplied color domain. Recompose
        // after encoding, not through MetalFX's undocumented UI alpha convention.
        float3 uiColor = params.uiMode == 1u ? overlay.rgb :
            present.read(params.presentOrigin + tid).rgb -
            (1.0f - alpha) * scene.read(params.sceneOrigin + tid).rgb;
        color.rgb = uiColor + (1.0f - alpha) * color.rgb;
        color.a = alpha + (1.0f - alpha) * color.a;
    }
    // Provider diagnostics: generated color / normalized game motion / depth.
    // MetalFX does not expose its internal optical-flow or disocclusion buffers.
    if (params.debugFlags & 4u) {
        uint panel = min(tid.x * 3u / params.extent.x, 2u);
        uint2 position = uint2(min((tid.x * 3u) % params.extent.x, params.extent.x - 1u), tid.y);
        if (panel == 0u) {
            color = source.read(position);
            color.rgb = fg_encode(color.rgb, params);
        } else if (panel == 1u) {
            float2 mv = motion.read(position).xy;
            color = float4(clamp(0.5f + mv * 0.1f, 0.0f, 1.0f), 0.5f, 1.0f);
        } else {
            float value = clamp(depth.read(position).r, 0.0f, 1.0f);
            color = float4(value, value, value, 1.0f);
        }
    }
    if ((params.debugFlags & 1u) && (tid.x < 2u || tid.x + 2u >= params.extent.x))
        color = float4(0.0f, 1.0f, 0.0f, 1.0f);
    if ((params.debugFlags & 2u) && tid.x < 16u && tid.y < 16u)
        color = params.reset ? float4(1.0f, 0.0f, 0.0f, 1.0f) : float4(0.0f, 1.0f, 0.0f, 1.0f);
    destination.write(color, uint2(params.sourceOrigin) + tid);
}



kernel void yaagl_fg_resample_depth(
    texture2d<float, access::read> source [[texture(0)]],
    texture2d<float, access::write> destination [[texture(1)]],
    constant YaaglFgParams& params [[buffer(0)]],
    uint2 tid [[thread_position_in_grid]]) {
    if (any(tid >= params.extent)) return;
    uint2 sourcePosition = fg_nearest_depth(source, fg_source_position(tid, params), params);
    destination.write(source.read(sourcePosition), tid);
}