#version 450
// Android port: Qualcomm Snapdragon Game Super Resolution 2 (SGSR 2), 2-pass fragment
// Convert pass for NVN2 OP_DLSS (gfx_vk_exec_copies.inc dlss_eval).
//
// Copyright (c) 2024, Qualcomm Innovation Center, Inc. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause
// Upstream: SnapdragonGameStudios/snapdragon-gsr, sgsr/v2/include/glsl_2_pass_fs/sgsr2_convert.fs
// Adapted to Vulkan 1.1 push constants, subrectangle origins, runtime depth-inversion
// (DLSS_F_DEPTH_INVERTED), NVN2 full-screen motion vectors, and reactive/bias mask.

layout(location = 0) out vec4 MotionDepthClipAlphaBuffer;

layout(set = 0, binding = 0) uniform sampler2D InputDepth;
layout(set = 0, binding = 1) uniform sampler2D InputVelocity;
layout(set = 0, binding = 2) uniform sampler2D InputBias;

layout(push_constant) uniform ConvertParams {
    vec4 inRect;    // (dep_bx, dep_by, iw, ih)
    vec4 mvRect;    // (mv_bx, mv_by, mv_sx, mv_sy)
    vec4 auxRect;   // (bias_bx, bias_by, 1.0/dep_tex_w, 1.0/dep_tex_h)
    vec4 outMeta;   // (ow, oh, cameraFovAngleHor, 0.0)
    uvec4 flags;    // x: bits (2=depth_inv, 4=mv_lowres, 8=has_bias, 16=has_depth, 32=has_motion)
} p;

void main() {
    uint fl = p.flags.x;
    bool depth_inv  = (fl & 2u) != 0u;
    bool mv_lowres  = (fl & 4u) != 0u;
    bool has_bias   = (fl & 8u) != 0u;
    bool has_depth  = (fl & 16u) != 0u;
    bool has_motion = (fl & 32u) != 0u;

    ivec2 in_max = max(ivec2(p.inRect.zw) - 1, ivec2(0));
    ivec2 pos = clamp(ivec2(floor(gl_FragCoord.xy)), ivec2(0), in_max);

    float depthclip = 0.0;
    ivec2 best_off = ivec2(0);

    if (has_depth) {
        vec2 dep_rcp = p.auxRect.zw;
        vec2 dep_lo = (p.inRect.xy + 0.5) * dep_rcp;
        vec2 dep_hi = (p.inRect.xy + p.inRect.zw - 0.5) * dep_rcp;
        vec2 gatherCoord = (p.inRect.xy + gl_FragCoord.xy - 0.5) * dep_rcp;

        vec4 btmLeft  = textureGather(InputDepth, clamp(gatherCoord, dep_lo, dep_hi), 0);
        vec4 btmRight = textureGather(InputDepth, clamp(gatherCoord + vec2(dep_rcp.x * 2.0, 0.0), dep_lo, dep_hi), 0);
        vec4 topLeft  = textureGather(InputDepth, clamp(gatherCoord + vec2(0.0, dep_rcp.y * 2.0), dep_lo, dep_hi), 0);
        vec4 topRight = textureGather(InputDepth, clamp(gatherCoord + vec2(dep_rcp.x * 2.0, dep_rcp.y * 2.0), dep_lo, dep_hi), 0);

        float nearC, btmLeft4, btmRight4, topLeft4, topRight4;
        if (depth_inv) {
            nearC     = max(max(max(btmLeft.z, btmRight.w), topLeft.y), topRight.x);
            btmLeft4  = max(max(max(btmLeft.y, btmLeft.x), btmLeft.z), btmLeft.w);
            btmRight4 = max(max(max(btmRight.y, btmRight.x), btmRight.z), btmRight.w);
            topLeft4  = max(max(max(topLeft.y, topLeft.x), topLeft.z), topLeft.w);
            topRight4 = max(max(max(topRight.y, topRight.x), topRight.z), topRight.w);
        } else {
            nearC     = min(min(min(btmLeft.z, btmRight.w), topLeft.y), topRight.x);
            btmLeft4  = min(min(min(btmLeft.y, btmLeft.x), btmLeft.z), btmLeft.w);
            btmRight4 = min(min(min(btmRight.y, btmRight.x), btmRight.z), btmRight.w);
            topLeft4  = min(min(min(topLeft.y, topLeft.x), topLeft.z), topLeft.w);
            topRight4 = min(min(min(topRight.y, topRight.x), topRight.z), topRight.w);
        }

        // Depth discontinuity factor (SGSR 2 Convert pass; inverted depth per SGSR 2 README)
        bool not_sky = depth_inv ? (nearC > 1.0e-5) : (nearC < 1.0 - 1.0e-5);
        if (not_sky) {
            float Ksep = 1.37e-5;
            float Kfov = p.outMeta.z;
            float diag = length(p.inRect.zw);
            float Depthsep = Ksep * Kfov * diag * (depth_inv ? nearC : (1.0 - nearC));
            const float EPSILON = 1.19e-7;
            float Wdepth = 0.0;
            Wdepth += clamp(Depthsep / (abs(nearC - btmLeft4)  + EPSILON), 0.0, 1.0);
            Wdepth += clamp(Depthsep / (abs(nearC - btmRight4) + EPSILON), 0.0, 1.0);
            Wdepth += clamp(Depthsep / (abs(nearC - topLeft4)  + EPSILON), 0.0, 1.0);
            Wdepth += clamp(Depthsep / (abs(nearC - topRight4) + EPSILON), 0.0, 1.0);
            depthclip = clamp(1.0 - Wdepth * 0.25, 0.0, 1.0);
        }

        // Dilate motion vector to nearest depth in 3x3 neighborhood using already-gathered taps
        // btmLeft at (x, y) gathers: w=(x-1,y-1), z=(x,y-1), y=(x,y), x=(x-1,y)
        float best_d = btmLeft.y;
        float d;
        d = btmLeft.x;  if (depth_inv ? (d > best_d) : (d < best_d)) { best_d = d; best_off = ivec2(-1,  0); }
        d = btmLeft.z;  if (depth_inv ? (d > best_d) : (d < best_d)) { best_d = d; best_off = ivec2( 0, -1); }
        d = btmLeft.w;  if (depth_inv ? (d > best_d) : (d < best_d)) { best_d = d; best_off = ivec2(-1, -1); }
        d = btmRight.x; if (depth_inv ? (d > best_d) : (d < best_d)) { best_d = d; best_off = ivec2( 1,  0); }
        d = btmRight.w; if (depth_inv ? (d > best_d) : (d < best_d)) { best_d = d; best_off = ivec2( 1, -1); }
        d = topLeft.z;  if (depth_inv ? (d > best_d) : (d < best_d)) { best_d = d; best_off = ivec2( 0,  1); }
        d = topLeft.w;  if (depth_inv ? (d > best_d) : (d < best_d)) { best_d = d; best_off = ivec2(-1,  1); }
        d = topRight.w; if (depth_inv ? (d > best_d) : (d < best_d)) { best_d = d; best_off = ivec2( 1,  1); }
    }

    vec2 motion = vec2(0.0);
    if (has_motion) {
        ivec2 mv_base = ivec2(p.mvRect.xy);
        ivec2 mv_tc;
        vec2 mv_res;
        if (mv_lowres) {
            mv_tc = clamp(pos + best_off, ivec2(0), in_max);
            mv_res = p.inRect.zw;
        } else {
            ivec2 out_max = max(ivec2(p.outMeta.xy) - 1, ivec2(0));
            vec2 scale_io = p.outMeta.xy / max(p.inRect.zw, vec2(1.0));
            mv_tc = clamp(ivec2(floor((vec2(pos + best_off) + 0.5) * scale_io)), ivec2(0), out_max);
            mv_res = p.outMeta.xy;
        }
        vec2 raw_mv = texelFetch(InputVelocity, mv_base + mv_tc, 0).xy;
        if (isnan(raw_mv.x) || isnan(raw_mv.y) || isinf(raw_mv.x) || isinf(raw_mv.y)) raw_mv = vec2(0.0);
        // Convert NVN2 motion (prev_uv = curr_uv + raw_mv * mv_scale / mv_res) to SGSR 2 NDC motion (-2 * delta_uv)
        vec2 delta_uv = (raw_mv * p.mvRect.zw) / max(mv_res, vec2(1.0));
        motion = -2.0 * delta_uv;
    }

    float bias = 0.0;
    if (has_bias) {
        ivec2 bias_base = ivec2(p.auxRect.xy);
        bias = clamp(texelFetch(InputBias, bias_base + pos, 0).r, 0.0, 1.0);
    }

    MotionDepthClipAlphaBuffer = vec4(motion, depthclip, bias);
}
