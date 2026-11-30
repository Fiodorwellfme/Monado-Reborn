// [XCDE] T-WATER-BLOOM: dense, energy-normalized reconstruction for XCDE's four-corner bloom filter (guest
// fragment program 0887965a4681061d, exec.c bloom_tent_src). Keeps its authored UV radius and tint interface.
#pragma once

// [XCDE] T284: Fixed Enhanced Bloom tuning. Each value is a multiplier of the shader's base radius.
static const float enhanced_bloom_blur_radius = 3.0f;       // 300%
static const float enhanced_bloom_vertical_spread = 0.5f;   // 50%
static const float enhanced_bloom_horizontal_spread = 0.5f; // 50%
static const float enhanced_bloom_combine_spread = 2.0f;     // 200%
static const char monado_bloom_tent_glsl[] =
    "#version 460\n"
    "layout(location=0) in vec4 v0;\n"
    "layout(location=0) out vec4 c0;\n"
    "layout(set=1,binding=3,std140) uniform CB3 { uvec4 cb3[16]; };\n"
    "layout(std140,set=1,binding=18) uniform RScale { vec4 rscale[130]; };\n"
    "layout(set=1,binding=32) uniform sampler2D t0;\n"
    "void main() {\n"
    " vec2 uv=v0.xy, d=abs(uintBitsToFloat(cb3[1].zw))*rscale[129].y;\n"
    " d *= rscale[129].xw;\n"
    " vec3 c=4.0*texture(t0,uv).rgb;\n"
    " c+=2.0*(texture(t0,uv+vec2(d.x,0)).rgb+texture(t0,uv-vec2(d.x,0)).rgb\n"
    "        +texture(t0,uv+vec2(0,d.y)).rgb+texture(t0,uv-vec2(0,d.y)).rgb);\n"
    " c+=texture(t0,uv+d).rgb+texture(t0,uv-d).rgb\n"
    "   +texture(t0,uv+vec2(d.x,-d.y)).rgb+texture(t0,uv+vec2(-d.x,d.y)).rgb;\n"
    " c0=vec4(c*(1.0/16.0),1.0);\n"
    "}\n";

// [XCDE] Overlapping 13-tap downsample (Jimenez, SIGGRAPH 2014).
// A virtual tap on Original's grid integrates a small footprint on the physical texture.
static const char monado_bloom_downsample_glsl[] =
    "  if (rscale[129].x != 0.0) {\n"
    "    vec2 center = uvb(v0.xy, rscale[65]);\n"
    "    vec2 physical = vec2(textureSize(t0, 0));\n"
    "    vec2 reference = rscale[129].yw;\n"
    "    if (all(greaterThan(reference, vec2(0.0)))) {\n"
    "      vec4 box = rscale[65];\n"
    "      if (box.x != 0.0 || box.y != 0.0) reference /= max(box.xy, vec2(0.0001));\n"
    "      reference = min(reference, physical);\n"
    "    } else reference = physical;\n"
    "    vec2 d = 1.0 / reference;\n"
    "    vec2 e = 2.0 * d;\n"
    "    vec2 ratio = physical / reference;\n"
    "    ivec2 samples = clamp(ivec2(ceil((ratio - 0.01) / 1.5)), ivec2(1), ivec2(8));\n"
    "    vec2 step_uv = d / vec2(samples);\n"
    "    vec3 c = vec3(0.0);\n"
    "    for (int y = 0; y < samples.y; ++y) for (int x = 0; x < samples.x; ++x) {\n"
    "      vec2 uv = center + (vec2(x, y) + 0.5) * step_uv - 0.5 * d;\n"
    "      c += 4.0 * texture(t0, uv).rgb;\n"
    "      c += 4.0 * (texture(t0, uv + d).rgb + texture(t0, uv - d).rgb\n"
    "                + texture(t0, uv + vec2(d.x, -d.y)).rgb + texture(t0, uv + vec2(-d.x, d.y)).rgb);\n"
    "      c += 2.0 * (texture(t0, uv + vec2(e.x, 0)).rgb + texture(t0, uv - vec2(e.x, 0)).rgb\n"
    "                + texture(t0, uv + vec2(0, e.y)).rgb + texture(t0, uv - vec2(0, e.y)).rgb);\n"
    "      c += texture(t0, uv + e).rgb + texture(t0, uv - e).rgb\n"
    "         + texture(t0, uv + vec2(e.x, -e.y)).rgb + texture(t0, uv + vec2(-e.x, e.y)).rgb;\n"
    "    }\n"
    "    float gain = 0.0;\n"
    "    for (int i = 1; i <= 5; ++i) gain += uintBitsToFloat(cb3[i].z);\n"
    "    c0 = vec4(c * (gain / (32.0 * float(samples.x * samples.y))), 1.0);\n"
    "    return;\n"
    "  }\n"
    "  if (rscale[129].w > 0.0 && (rscale[129].w != 1.0 || rscale[129].y != 1.0)) {\n"
    "    vec3 color = vec3(0.0);\n"
    "    for (int i = 1; i <= 5; ++i) {\n"
    "      vec3 tap = uintBitsToFloat(cb3[i].xyz);\n"
    "      vec2 uv = v0.xy + tap.xy * rscale[129].yw;\n"
    "      color += texture(t0, uvb(uv, rscale[65])).rgb * tap.z;\n"
    "    }\n"
    "    c0 = vec4(color, 1.0);\n"
    "    return;\n"
    "  }\n";

// Enhanced uses an overlapping reconstruction even when the guest uses four corners.
static const char monado_bloom_guest_radius_glsl[] =
    "  if (rscale[129].z != 0.0) {\n"
    "    vec2 uv = uvb(v0.xy, rscale[65]);\n"
    "    vec2 d = abs(uintBitsToFloat(cb3[1].zw)) * rscale[129].y;\n"
    "    d *= rscale[129].xw;\n"
    "    if (rscale[65].x != 0.0 || rscale[65].y != 0.0) d *= rscale[65].xy;\n"
    "    vec3 c = 4.0 * texture(t0, uv).rgb;\n"
    "    c += 2.0 * (texture(t0, uv + vec2(d.x, 0)).rgb + texture(t0, uv - vec2(d.x, 0)).rgb\n"
    "              + texture(t0, uv + vec2(0, d.y)).rgb + texture(t0, uv - vec2(0, d.y)).rgb);\n"
    "    c += texture(t0, uv + d).rgb + texture(t0, uv - d).rgb\n"
    "       + texture(t0, uv + vec2(d.x, -d.y)).rgb + texture(t0, uv + vec2(-d.x, d.y)).rgb;\n"
    "    c0 = vec4(c * (1.0 / 16.0), 1.0);\n"
    "    return;\n"
    "  }\n";

// The combine shader samples four corners at each level before reconstructing the halo.
static const char monado_bloom_combine_function_glsl[] =
    "vec4 bloom_level_tent(sampler2D image, vec2 uv, vec2 d, vec4 box) {\n"
    "    uv = uvb(uv, box);\n"
    // The tent has half the per-axis variance of the original four corners.
    "    d *= (1.41421356237 * rscale[129].z) * rscale[129].xw;\n"
    "    if (box.x != 0.0 || box.y != 0.0) d *= box.xy;\n"
    "    vec4 c = 4.0 * texture(image, uv);\n"
    "    c += 2.0 * (texture(image, uv + vec2(d.x, 0)) + texture(image, uv - vec2(d.x, 0))\n"
    "              + texture(image, uv + vec2(0, d.y)) + texture(image, uv - vec2(0, d.y)));\n"
    "    c += texture(image, uv + d) + texture(image, uv - d)\n"
    "       + texture(image, uv + vec2(d.x, -d.y)) + texture(image, uv + vec2(-d.x, d.y));\n"
    "    return c * (1.0 / 16.0);\n"
    "}\n";

static const char monado_bloom_combine_setup_glsl[] =
    "  vec4 bloom_levels[4];\n"
    "  if (rscale[129].z != 0.0) {\n"
    "    bloom_levels[0] = bloom_level_tent(t0, v0.xy, uintBitsToFloat(cb3[1].zw), rscale[65]);\n"
    "    bloom_levels[1] = bloom_level_tent(t1, v0.xy, uintBitsToFloat(cb3[2].zw), rscale[66]);\n"
    "    bloom_levels[2] = bloom_level_tent(t2, v0.xy, uintBitsToFloat(cb3[3].zw), rscale[67]);\n"
    "    bloom_levels[3] = bloom_level_tent(t3, v0.xy, uintBitsToFloat(cb3[4].zw), rscale[68]);\n"
    "  }\n";
