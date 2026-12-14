#version 450
// Android port: Qualcomm Snapdragon Game Super Resolution 2 (SGSR 2), 2-pass fragment
// Upscale pass for NVN2 OP_DLSS (gfx_vk_exec_copies.inc dlss_eval).
//
// Copyright (c) 2024, Qualcomm Innovation Center, Inc. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause
// Upstream: SnapdragonGameStudios/snapdragon-gsr, sgsr/v2/include/glsl_2_pass_fs/sgsr2_upscale.fs
// Adapted to Vulkan 1.1 push constants, MRT history output (eliminating an extra copy pass),
// HDR-safe reversible tone compression for FP16 stability, reactive/bias mask, and alpha preservation.

precision mediump float;
precision highp int;

float FastLanczos(float base) {
    float y = base - 1.0;
    float y2 = y * y;
    float y_temp = 0.75 * y + y2;
    return y_temp * y2;
}

float luma_y(vec3 c) {
    return 0.25 * c.r + 0.5 * c.g + 0.25 * c.b;
}

vec3 sanitize_hdr(highp vec3 c) {
    highp vec3 z = vec3(isnan(c.r) || isinf(c.r) ? 0.0 : c.r,
                        isnan(c.g) || isinf(c.g) ? 0.0 : c.g,
                        isnan(c.b) || isinf(c.b) ? 0.0 : c.b);
    return vec3(clamp(z, vec3(0.0), vec3(65000.0)));
}

vec3 tm_hdr(highp vec3 c, highp float pre_exp) {
    highp vec3 e = vec3(sanitize_hdr(c)) * pre_exp;
    highp float l = 0.25 * e.r + 0.5 * e.g + 0.25 * e.b;
    return vec3(e / (1.0 + l));
}

highp vec3 untm_hdr(vec3 c, highp float inv_pre_exp) {
    highp vec3 e = max(vec3(c), vec3(0.0));
    highp float l = 0.25 * e.r + 0.5 * e.g + 0.25 * e.b;
    return (e / max(1.0 - l, 1.0e-4)) * inv_pre_exp;
}

layout(location = 0) out mediump vec4 outColor;
layout(location = 1) out mediump vec4 outHist;

layout(set = 0, binding = 0) uniform mediump sampler2D PrevOutput;
layout(set = 0, binding = 1) uniform mediump sampler2D MotionDepthClipAlphaBuffer;
layout(set = 0, binding = 2) uniform mediump sampler2D InputColor;

layout(push_constant) uniform UpscaleParams {
    highp vec4 inRect;      // (col_bx, col_by, iw, ih)
    highp vec4 outRect;     // (out_bx, out_by, ow, oh)
    highp vec4 rcpSizes;    // (1.0/iw, 1.0/ih, 1.0/hist_w, 1.0/hist_h)
    highp vec4 jitterScale; // (jx, jy, scaleRatio.x, scaleRatio.y)
    highp vec4 blendMeta;   // (minLerpContribution, reset, pre_exposure, spatial_only)
} p;

void main() {
    float Biasmax_viewportXScale = p.jitterScale.z;
    float scalefactor = p.jitterScale.w;
    highp float pre_exp = max(p.blendMeta.z, 1.0e-4);
    highp float inv_pre_exp = 1.0 / pre_exp;

    highp vec2 Hruv = (gl_FragCoord.xy - p.outRect.xy) / p.outRect.zw;

    highp vec2 Jitteruv;
    Jitteruv.x = clamp(Hruv.x + (p.jitterScale.x * p.rcpSizes.x), 0.0, 1.0);
    Jitteruv.y = clamp(Hruv.y + (p.jitterScale.y * p.rcpSizes.y), 0.0, 1.0);

    highp ivec2 in_max = max(ivec2(p.inRect.zw) - 1, ivec2(0));
    highp ivec2 col_base = ivec2(p.inRect.xy);
    highp ivec2 InputPos = clamp(ivec2(Jitteruv * p.inRect.zw), ivec2(0), in_max);

    highp vec4 mda = textureLod(MotionDepthClipAlphaBuffer, Jitteruv, 0.0);
    highp vec2 Motion = mda.xy;
    float depthfactor = mda.z;
    float reactive = mda.w;

    highp vec2 rawPrevUV = -0.5 * Motion + Hruv;
    float oob = (rawPrevUV.x < 0.0 || rawPrevUV.x > 1.0 || rawPrevUV.y < 0.0 || rawPrevUV.y > 1.0) ? 1.0 : 0.0;
    highp vec2 PrevUV = clamp(rawPrevUV, 0.0, 1.0);
    highp vec2 uv_lo = (p.outRect.xy + 0.5) * p.rcpSizes.zw;
    highp vec2 uv_hi = (p.outRect.xy + p.outRect.zw - 0.5) * p.rcpSizes.zw;
    highp vec2 HistUV = clamp((p.outRect.xy + PrevUV * p.outRect.zw) * p.rcpSizes.zw, uv_lo, uv_hi);

    vec3 HistoryColor = tm_hdr(textureLod(PrevOutput, HistUV, 0.0).xyz, pre_exp);

    // Upsample and compute weighted variance box (SGSR 2 5-tap cross kernel)
    vec4 Upsampledcw = vec4(0.0);
    float biasmax = Biasmax_viewportXScale;
    float biasmin = max(1.0, 0.3 + 0.3 * biasmax);
    float biasfactor = 0.25 * depthfactor;
    float kernelbias = mix(biasmax, biasmin, biasfactor);
    float motion_viewport_len = length(Motion * p.outRect.zw);
    float curvebias = mix(-2.0, -3.0, clamp(motion_viewport_len * 0.02, 0.0, 1.0));

    vec3 rectboxcenter = vec3(0.0);
    vec3 rectboxvar = vec3(0.0);
    float rectboxweight = 0.0;
    highp vec2 srcpos = vec2(InputPos) + vec2(0.5) - p.jitterScale.xy;

    kernelbias *= 0.5;
    float kernelbias2 = kernelbias * kernelbias;
    vec2 srcpos_srcOutputPos = vec2(srcpos - Hruv * p.inRect.zw);
    vec3 rectboxmin;
    vec3 rectboxmax;

    {
        highp vec3 raw = texelFetch(InputColor, col_base + clamp(InputPos + ivec2(0, 1), ivec2(0), in_max), 0).xyz;
        vec3 samplecolor = tm_hdr(raw, pre_exp);
        vec2 baseoffset = srcpos_srcOutputPos + vec2(0.0, 1.0);
        float baseoffset_dot = dot(baseoffset, baseoffset);
        float base = clamp(baseoffset_dot * kernelbias2, 0.0, 1.0);
        float weight = FastLanczos(base);
        Upsampledcw += vec4(samplecolor * weight, weight);
        float boxweight = exp(baseoffset_dot * curvebias);
        rectboxmin = samplecolor;
        rectboxmax = samplecolor;
        vec3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += (samplecolor * wsample);
        rectboxweight += boxweight;
    }
    {
        highp vec3 raw = texelFetch(InputColor, col_base + clamp(InputPos + ivec2(1, 0), ivec2(0), in_max), 0).xyz;
        vec3 samplecolor = tm_hdr(raw, pre_exp);
        vec2 baseoffset = srcpos_srcOutputPos + vec2(1.0, 0.0);
        float baseoffset_dot = dot(baseoffset, baseoffset);
        float base = clamp(baseoffset_dot * kernelbias2, 0.0, 1.0);
        float weight = FastLanczos(base);
        Upsampledcw += vec4(samplecolor * weight, weight);
        float boxweight = exp(baseoffset_dot * curvebias);
        rectboxmin = min(rectboxmin, samplecolor);
        rectboxmax = max(rectboxmax, samplecolor);
        vec3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += (samplecolor * wsample);
        rectboxweight += boxweight;
    }
    {
        highp vec3 raw = texelFetch(InputColor, col_base + clamp(InputPos + ivec2(-1, 0), ivec2(0), in_max), 0).xyz;
        vec3 samplecolor = tm_hdr(raw, pre_exp);
        vec2 baseoffset = srcpos_srcOutputPos + vec2(-1.0, 0.0);
        float baseoffset_dot = dot(baseoffset, baseoffset);
        float base = clamp(baseoffset_dot * kernelbias2, 0.0, 1.0);
        float weight = FastLanczos(base);
        Upsampledcw += vec4(samplecolor * weight, weight);
        float boxweight = exp(baseoffset_dot * curvebias);
        rectboxmin = min(rectboxmin, samplecolor);
        rectboxmax = max(rectboxmax, samplecolor);
        vec3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += (samplecolor * wsample);
        rectboxweight += boxweight;
    }
    highp vec4 centerRaw = texelFetch(InputColor, col_base + InputPos, 0);
    {
        vec3 samplecolor = tm_hdr(centerRaw.xyz, pre_exp);
        vec2 baseoffset = srcpos_srcOutputPos;
        float baseoffset_dot = dot(baseoffset, baseoffset);
        float base = clamp(baseoffset_dot * kernelbias2, 0.0, 1.0);
        float weight = FastLanczos(base);
        Upsampledcw += vec4(samplecolor * weight, weight);
        float boxweight = exp(baseoffset_dot * curvebias);
        rectboxmin = min(rectboxmin, samplecolor);
        rectboxmax = max(rectboxmax, samplecolor);
        vec3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += (samplecolor * wsample);
        rectboxweight += boxweight;
    }
    {
        highp vec3 raw = texelFetch(InputColor, col_base + clamp(InputPos + ivec2(0, -1), ivec2(0), in_max), 0).xyz;
        vec3 samplecolor = tm_hdr(raw, pre_exp);
        vec2 baseoffset = srcpos_srcOutputPos + vec2(0.0, -1.0);
        float baseoffset_dot = dot(baseoffset, baseoffset);
        float base = clamp(baseoffset_dot * kernelbias2, 0.0, 1.0);
        float weight = FastLanczos(base);
        Upsampledcw += vec4(samplecolor * weight, weight);
        float boxweight = exp(baseoffset_dot * curvebias);
        rectboxmin = min(rectboxmin, samplecolor);
        rectboxmax = max(rectboxmax, samplecolor);
        vec3 wsample = samplecolor * boxweight;
        rectboxcenter += wsample;
        rectboxvar += (samplecolor * wsample);
        rectboxweight += boxweight;
    }

    const float EPSILON = 1.192e-7;
    rectboxweight = 1.0 / max(rectboxweight, EPSILON);
    rectboxcenter *= rectboxweight;
    rectboxvar *= rectboxweight;
    rectboxvar = sqrt(max(rectboxvar - rectboxcenter * rectboxcenter, vec3(0.0)));

    Upsampledcw.xyz = (Upsampledcw.w > 1.0e-4)
        ? clamp(Upsampledcw.xyz / Upsampledcw.w, rectboxmin - vec3(0.075), rectboxmax + vec3(0.075))
        : rectboxcenter;
    Upsampledcw.w = max(Upsampledcw.w, 0.0) * (1.0 / 3.0);

    float baseupdate = 1.0 - depthfactor;
    baseupdate = min(baseupdate, mix(baseupdate, Upsampledcw.w * 10.0, clamp(10.0 * motion_viewport_len, 0.0, 1.0)));
    baseupdate = min(baseupdate, mix(baseupdate, Upsampledcw.w, clamp(motion_viewport_len * 0.05, 0.0, 1.0)));
    float basealpha = baseupdate;

    float boxscale = max(depthfactor, clamp(motion_viewport_len * 0.05, 0.0, 1.0));
    float boxsize = mix(scalefactor, 1.0, boxscale);
    vec3 sboxvar = rectboxvar * boxsize;
    vec3 boxmin = rectboxcenter - sboxvar;
    vec3 boxmax = rectboxcenter + sboxvar;
    rectboxmax = min(rectboxmax, boxmax);
    rectboxmin = max(rectboxmin, boxmin);

    vec3 clampedcolor = clamp(HistoryColor, rectboxmin, rectboxmax);
    float startLerpValue = p.blendMeta.x;
    if ((abs(mda.x) + abs(mda.y)) > 1.0e-6 || reactive > 0.01) startLerpValue = 0.0;
    float lerpcontribution = (any(greaterThan(rectboxmin, HistoryColor)) || any(greaterThan(HistoryColor, rectboxmax))) ? startLerpValue : 1.0;

    HistoryColor = mix(clampedcolor, HistoryColor, clamp(lerpcontribution, 0.0, 1.0));
    float basemin = min(basealpha, 0.1);
    basealpha = mix(basemin, basealpha, clamp(lerpcontribution, 0.0, 1.0));

    // Blend color (reset on scene cut, OOB reprojection, reactive mask, or spatial-only mode)
    float alphasum = max(EPSILON, basealpha + Upsampledcw.w);
    float reset_eff = clamp(p.blendMeta.y + oob + reactive, 0.0, 1.0);
    float alpha = clamp(Upsampledcw.w / alphasum + reset_eff, 0.0, 1.0);

    vec3 blended_tm = mix(HistoryColor, Upsampledcw.xyz, alpha);
    highp vec3 final_lin = untm_hdr(blended_tm, inv_pre_exp);
    mediump vec4 res = vec4(final_lin, centerRaw.a);
    outColor = res;
    outHist  = res;
}
