#version 460
// MONADO_HDR_COMBINED
// PsychoV35 / scene mapper adapted from RenoDX (https://github.com/clshortfuse/renodx @ 59bd6f6),
// Copyright (C) 2026 Carlos Lopez, MIT license; via NX2navi. See NOTICE.md (HDR tone mapping).

// The runtime appends this HDR entry point to the translated SDR LUT shader.
layout(std140, set = 1, binding = 21) uniform HDRSettings {
    vec4 hdr;
    vec4 hdr_grade; // reserved, saturation, gamma, reserved
};

float cf(uvec4 v, int i) { return uintBitsToFloat(v[i]); }

float neutwo(float x, float peak) {
    return peak * x * inversesqrt(x * x + peak * peak);
}

float max_channel_lut_scale(vec3 color) {
    float m = max(max(abs(color.r), abs(color.g)), abs(color.b));
    return inversesqrt(m * m + 1.0);
}

vec3 lut_extended(vec3 color, float scale, vec3 aux) {
    vec3 scaled = max(color * scale, vec3(0.0));
    float gamma = max(cf(cb3[2], 0), 1e-6);
    vec3 encoded = pow(scaled, vec3(gamma));
    vec3 coord = encoded * cf(cb3[3], 2) + cf(cb3[3], 3);
    vec3 lut_c = texture(t3, coord).rgb;
#ifdef MONADO_HDR_SINGLE_LUT
    vec3 graded_encoded = mix(encoded, lut_c, cf(cb3[2], 3));
#ifdef MONADO_HDR_TITLE_TINT
    if (ltint[0].w > 0.0) {
        float luma = dot(graded_encoded, vec3(0.299, 0.587, 0.114));
        graded_encoded = mix(graded_encoded,
            ltint[0].rgb * pow(luma, ltint[1].w) + ltint[1].rgb * luma, ltint[0].w);
    }
#endif
#else
    vec3 lut_e = texture(t4, coord).rgb;

    float blend_seed = aux.y * 31.875 + aux.x * 0.125 + aux.z * cf(cb1[0], 0);
    float blend = clamp((blend_seed - cf(cb3[1], 0)) * cf(cb3[1], 1), 0.0, 1.0);
    blend = pow(blend, max(cf(cb3[1], 2), 0.0)) * cf(cb3[1], 3);

    vec3 graded_encoded = mix(encoded, mix(lut_c, lut_e, blend), cf(cb3[2], 3));
#endif
    vec3 srgb = max(graded_encoded, vec3(0.0));
    vec3 decoded = mix(pow((srgb + 0.055) / 1.055, vec3(2.4)), srgb / 12.92,
                       lessThanEqual(srgb, vec3(0.04045)));
    return decoded / max(scale, 1e-6);
}

vec3 pq(vec3 nits) {
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    vec3 p = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(m1));
    return pow((c1 + c2 * p) / (1.0 + c3 * p), vec3(m2));
}

// PsychoV35 GLSL adapted from NX2navi.
// Copyright (c) 2025 Carlos Lopez Jr.
// Copyright (C) 2026 Carlos Lopez
// SPDX-License-Identifier: MIT
//
// Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
// documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
// rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all copies or substantial portions of the
// Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
// WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
// COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR

vec3 mulm(mat3 m, vec3 v) { return v * m; }

const mat3 PSY_BT709_TO_LMS = mat3(0.2896057766, 0.6972466442, 0.0763712786,
                                   0.0901837576, 0.7073490257, 0.1122031464,
                                   0.0155287401, 0.0536093073, 0.5097978305);
const mat3 PSY_LMS_TO_BT709 = mat3(4.9676196505, -4.9223795294, 0.3391991812,
                                   -0.6196828788, 2.0517506515, -0.3587439844,
                                   -0.0861520040, -0.0658193830, 1.9889544833);
const vec3 PSY_D65_WHITE_LMS = vec3(1.0632236993, 0.9097359297, 0.5789358779);   // PSY_BT709_TO_LMS of white

// Exact mean on equal-component vectors.
float psy_mean(vec3 v) { return v.x + ((v.y - v.x) + (v.z - v.x)) / 3.0; }

// A residual in white-normalised LMS as the displacement it is in Rec. 709.
vec3 psy_rgb_residual(vec3 normalized_lms) { return mulm(PSY_LMS_TO_BT709, normalized_lms * PSY_D65_WHITE_LMS); }

// The finite response u of one cone in the log domain: log_u, and log_deficit = log(1 - u), kept as logarithms so
// that neither end underflows.
void psy_response_logs(float log_q, float k, float n, out float log_u, out float log_deficit) {
    float latent = log(k) - log(1.0 - k) + n * log_q;
    float correction = log(1.0 + exp(-abs(latent)));
    log_u = min(latent, 0.0) - correction;
    float log_tail = -max(latent, 0.0) - correction;
    log_deficit = latent > 20.0 ? log_tail
                                : log(abs(log_u) < 0.01
                                          ? -log_u * (1.0 + log_u * (0.5 + log_u * (1.0 / 6.0 + log_u / 24.0)))
                                          : 1.0 - exp(log_u));
}

// Extended linear Rec. 709 in, relative to reference white; the same out, inside Rec. 709 and below peak.
// Anchor the curve at 18% scene grey. The game LUTs provide the grade.
vec3 psycho35(vec3 bt709, float peak, float anchor_out_gray) {
    vec3 input_lms = mulm(PSY_BT709_TO_LMS, bt709);
    vec3 anchor_in = mulm(PSY_BT709_TO_LMS, vec3(0.18));
    vec3 anchor_out = mulm(PSY_BT709_TO_LMS, vec3(anchor_out_gray));
    vec3 source_ratio = input_lms / anchor_in;
    vec3 anchor_power = anchor_out / (PSY_D65_WHITE_LMS * peak);
    vec3 input_exponent = 1.0 / (1.0 - anchor_power);
    if (all(equal(source_ratio, vec3(0.0)))) return vec3(0.0);
    // the exposure factored out: source_ratio = drive * ratio, the largest component of ratio 1
    float drive = max(abs(source_ratio.x), max(abs(source_ratio.y), abs(source_ratio.z)));
    vec3 ratio = source_ratio / drive;
    vec3 log_ratio = log(vec3(ratio.x != 0.0 ? ratio.x : 1.0, ratio.y != 0.0 ? ratio.y : 1.0, ratio.z != 0.0 ? ratio.z : 1.0));
    vec3 response, deficit;
    for (int i = 0; i < 3; ++i) {
        if (ratio[i] == 0.0) {
            response[i] = 0.0;
            deficit[i] = 1.0;
        } else {
            float log_u, log_deficit;
            psy_response_logs(log_ratio[i] + log(drive), anchor_power[i], input_exponent[i], log_u, log_deficit);
            response[i] = exp(log_u);
            deficit[i] = exp(log_deficit);
        }
    }
    float response_mean = psy_mean(response);
    vec3 response_residual = response_mean > 0.5 ? psy_mean(deficit) - deficit : response - response_mean;
    // normalise before squaring: the length can underflow where the vector itself does not
    float residual_scale = max(abs(response_residual.x), max(abs(response_residual.y), abs(response_residual.z)));
    vec3 scaled_residual = residual_scale > 0.0 ? response_residual / residual_scale : vec3(0.0);
    float scaled_radius = length(scaled_residual);
    float radius = residual_scale * scaled_radius;
    vec3 direction = scaled_radius > 0.0 ? scaled_residual / scaled_radius : vec3(0.0);
    // the chroma's direction half way to the source's
    vec3 source = ratio - psy_mean(ratio);
    float source_radius = length(source);
    if (source_radius > 0.0 && radius > 0.0) {
        vec3 midpoint_direction = source / source_radius + direction;
        float midpoint_length = length(midpoint_direction);
        if (midpoint_length > 0.0) direction = midpoint_direction / midpoint_length;
    }
    float mean = peak * response_mean, headroom = peak * psy_mean(deficit);
    vec3 residual = peak * radius * direction;
    if (all(equal(residual, vec3(0.0)))) return vec3(mean);   // neutral: nothing to fit
    // the exact fit: the chroma scaled until the nearest face of the cube 0..peak is touched
    vec3 displacement = psy_rgb_residual(residual);
    float scale = 1.0;
    for (int channel = 0; channel < 3; ++channel) {
        if (displacement[channel] > 0.0) scale = min(scale, headroom / displacement[channel]);
        else if (displacement[channel] < 0.0) scale = min(scale, mean / -displacement[channel]);
    }
    return mean + psy_rgb_residual(residual * scale);
}

void main() {
    if (hdr.w < 0.0) {
        monado_sdr_main();
        return;
    }
    vec2 uv = v0.xy;
    vec3 scene = texture(t1, uv).rgb;
    float exposure = 1.0 / max(texture(t0, vec2(0.0)).r, 1e-6);
    vec3 exposed = max(scene * exposure, vec3(0.0));
    vec3 aux = texture(t2, uv).rgb;
#ifdef MONADO_HDR_SINGLE_LUT
    // Preserve the single-LUT grade's depth output for the draws that follow.
    float depth_seed = fma(aux.z, cf(cb1[0], 0), -aux.y * 63.75 - aux.x * 0.25);
    gl_FragDepth = fma(depth_seed, cf(cb3[2], 1), cf(cb3[2], 2)) * (1.0 / -depth_seed);
#endif

    float scale = max_channel_lut_scale(exposed);
    vec3 extended = lut_extended(exposed, scale, aux);
    if (hdr_grade.y != 1.0) {
        // Adjust saturation in linear Rec.709 at constant luminance.
        float luma = dot(extended, vec3(0.2126, 0.7152, 0.0722));
        vec3 chroma = luma > 0.0 ? (extended / luma - 1.0) * hdr_grade.y : vec3(0.0);
        // Keep channels nonnegative without clipping individual channels or shifting luma.
        float min_chroma = min(chroma.r, min(chroma.g, chroma.b));
        extended = max(luma * (1.0 + chroma / max(1.0, -min_chroma)), vec3(0.0));
    }

    // Both curves use the same diffuse white, peak and BT.2020/PQ output.
    float paper_white_nits = max(hdr.x, 1.0);
    float peak_ratio = max(hdr.y, paper_white_nits) / paper_white_nits;
    vec3 mapped = vec3(neutwo(max(extended.r, 0.0), peak_ratio),
                       neutwo(max(extended.g, 0.0), peak_ratio),
                       neutwo(max(extended.b, 0.0), peak_ratio));
    if (hdr.w >= 1.0)
        mapped = psycho35(max(extended, vec3(0.0)), peak_ratio, neutwo(0.18, peak_ratio));
    vec3 rec2020 = mat3(
        0.6274040, 0.0690970, 0.0163916,
        0.3292820, 0.9195400, 0.0880132,
        0.0433136, 0.0113612, 0.8955950) * mapped;
    // Apply the same luminance gamma as the SDR comparison below paper white.
    float luma = dot(rec2020, vec3(0.2627, 0.6780, 0.0593));
    if (hdr_grade.z > 0.0 && hdr_grade.z != 1.0 && luma > 0.0 && luma < 1.0)
        rec2020 *= pow(luma, hdr_grade.z - 1.0);
    c0 = vec4(pq(max(rec2020, vec3(0.0)) * paper_white_nits), 1.0);
}
