// [XCDE] T-WATER-BLOOM: dense, energy-normalized reconstruction for XCDE's four-corner bloom filter (guest
// fragment program 0887965a4681061d, exec.c bloom_tent_src). Keeps its authored UV radius and tint interface.
#pragma once
static const char monado_bloom_tent_glsl[] =
    "#version 460\n"
    "layout(location=0) in vec4 v0;\n"
    "layout(location=0) out vec4 c0;\n"
    "layout(set=1,binding=3,std140) uniform CB3 { uvec4 cb3[16]; };\n"
    "layout(set=1,binding=32) uniform sampler2D t0;\n"
    "void main() {\n"
    " vec2 uv=v0.xy, d=abs(uintBitsToFloat(cb3[1].zw));\n"
    " vec3 c=4.0*texture(t0,uv).rgb;\n"
    " c+=2.0*(texture(t0,uv+vec2(d.x,0)).rgb+texture(t0,uv-vec2(d.x,0)).rgb\n"
    "        +texture(t0,uv+vec2(0,d.y)).rgb+texture(t0,uv-vec2(0,d.y)).rgb);\n"
    " c+=texture(t0,uv+d).rgb+texture(t0,uv-d).rgb\n"
    "   +texture(t0,uv+vec2(d.x,-d.y)).rgb+texture(t0,uv+vec2(-d.x,d.y)).rgb;\n"
    " c0=vec4(c*(1.0/16.0),1.0);\n"
    "}\n";

// [XCDE] T283: Overlapping 13-tap downsample (Jimenez, SIGGRAPH 2014). The weights
// sum to one. Sample spacing follows the physical source texture.
static const char monado_bloom_downsample_glsl[] =
    "  if (rscale[129].x != 0.0) {\n"
    "    vec2 uv = uvb(v0.xy, rscale[65]);\n"
    "    vec2 d = 1.0 / vec2(textureSize(t0, 0));\n"
    "    vec3 c = 4.0 * texture(t0, uv).rgb;\n"
    "    c += 4.0 * (texture(t0, uv + d).rgb + texture(t0, uv - d).rgb\n"
    "              + texture(t0, uv + vec2(d.x, -d.y)).rgb + texture(t0, uv + vec2(-d.x, d.y)).rgb);\n"
    "    vec2 e = 2.0 * d;\n"
    "    c += 2.0 * (texture(t0, uv + vec2(e.x, 0)).rgb + texture(t0, uv - vec2(e.x, 0)).rgb\n"
    "              + texture(t0, uv + vec2(0, e.y)).rgb + texture(t0, uv - vec2(0, e.y)).rgb);\n"
    "    c += texture(t0, uv + e).rgb + texture(t0, uv - e).rgb\n"
    "       + texture(t0, uv + vec2(e.x, -e.y)).rgb + texture(t0, uv + vec2(-e.x, e.y)).rgb;\n"
    "    float gain = 0.0;\n"
    "    for (int i = 1; i <= 5; ++i) gain += uintBitsToFloat(cb3[i].z);\n"
    "    c0 = vec4(c * (gain / 32.0), 1.0);\n"
    "    return;\n"
    "  }\n";
