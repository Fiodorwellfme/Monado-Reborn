// [XCDE] Rotated-disk PCF soft-shadow filtering for 2D / 2DArray shadow lookups.
// Emitted only in fragment shaders that perform 2D shadow compares (uses_soft_shadow).
// rscale[1 + slot].w carries the live filter radius in shadow-map texels:
//   <= 0.0 : Original (single hardware tap, bit-identical)
//   (0, 2] : Soft PCF (9-tap IGN-rotated Vogel disk)
//   > 2.0  : Ultra Soft (16-tap IGN-rotated Vogel disk)
#pragma once

static const char soft_shadow_glsl[] =
    "float rshadow_ign(vec2 p) {\n"
    "  return fract(52.9829189f * fract(dot(p, vec2(0.06711056f, 0.00583715f))));\n"
    "}\n"
    "float rshadow2d(sampler2DShadow t, vec3 p, float rad) {\n"
    "  if (rad <= 0.0f) return texture(t, p);\n"
    "  vec2 inv = 1.0f / vec2(textureSize(t, 0));\n"
    "  float ang = rshadow_ign(gl_FragCoord.xy) * 6.2831853f;\n"
    "  int taps = rad > 2.0f ? 16 : 9;\n"
    "  float sum = 0.0f;\n"
    "  for (int i = 0; i < taps; i++) {\n"
    "    float r = sqrt((float(i) + 0.5f) / float(taps)) * rad;\n"
    "    float th = float(i) * 2.39996323f + ang;\n"
    "    vec2 off = vec2(cos(th), sin(th)) * r * inv;\n"
    "    sum += texture(t, vec3(p.xy + off, p.z));\n"
    "  }\n"
    "  return sum / float(taps);\n"
    "}\n"
    "float rshadow2d_lod(sampler2DShadow t, vec3 p, float lod, float rad) {\n"
    "  if (rad <= 0.0f) return textureLod(t, p, lod);\n"
    "  vec2 inv = 1.0f / vec2(textureSize(t, 0));\n"
    "  float ang = rshadow_ign(gl_FragCoord.xy) * 6.2831853f;\n"
    "  int taps = rad > 2.0f ? 16 : 9;\n"
    "  float sum = 0.0f;\n"
    "  for (int i = 0; i < taps; i++) {\n"
    "    float r = sqrt((float(i) + 0.5f) / float(taps)) * rad;\n"
    "    float th = float(i) * 2.39996323f + ang;\n"
    "    vec2 off = vec2(cos(th), sin(th)) * r * inv;\n"
    "    sum += textureLod(t, vec3(p.xy + off, p.z), lod);\n"
    "  }\n"
    "  return sum / float(taps);\n"
    "}\n"
    "float rshadow2d_arr(sampler2DArrayShadow t, vec4 p, float rad) {\n"
    "  if (rad <= 0.0f) return texture(t, p);\n"
    "  vec2 inv = 1.0f / vec2(textureSize(t, 0).xy);\n"
    "  float ang = rshadow_ign(gl_FragCoord.xy) * 6.2831853f;\n"
    "  int taps = rad > 2.0f ? 16 : 9;\n"
    "  float sum = 0.0f;\n"
    "  for (int i = 0; i < taps; i++) {\n"
    "    float r = sqrt((float(i) + 0.5f) / float(taps)) * rad;\n"
    "    float th = float(i) * 2.39996323f + ang;\n"
    "    vec2 off = vec2(cos(th), sin(th)) * r * inv;\n"
    "    sum += texture(t, vec4(p.xy + off, p.z, p.w));\n"
    "  }\n"
    "  return sum / float(taps);\n"
    "}\n";
