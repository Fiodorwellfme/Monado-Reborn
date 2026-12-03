#include <assert.h>
#include <stdio.h>
#include "nvn/vulkan/shader_analysis.h"

static void test_clip_varying_direct_and_prescaled(void) {
    const char *vs_direct =
        "#version 460\n"
        "void main() {\n"
        "  do {\n"
        "    r0 = as_u(a0[0]);\n"
        "    r1 = as_u(a0[1]);\n"
        "    r2 = as_u(a0[2]);\n"
        "    r10 = as_u(fma(as_f(r0), as_f(cb3[3][0]), as_f(cb3[3][3])));\n"
        "    r11 = as_u(fma(as_f(r1), as_f(cb3[4][1]), as_f(cb3[4][3])));\n"
        "    r12 = as_u(fma(as_f(r2), as_f(cb3[5][2]), as_f(cb3[5][3])));\n"
        "    r13 = as_u(fma(as_f(r2), as_f(cb3[6][2]), as_f(cb3[6][3])));\n"
        "    gl_Position[0] = as_f(r10);\n"
        "    gl_Position[1] = as_f(r11);\n"
        "    gl_Position[2] = as_f(r12);\n"
        "    gl_Position[3] = as_f(r13);\n"
        "    r20 = r10;\n"
        "    v7[0] = as_f(r20);\n"
        "    v7[1] = as_f(r11);\n"
        "    v7[2] = as_f(r12);\n"
        "    v7[3] = as_f(r13);\n"
        "    v1[0] = as_f(r0);\n"
        "    v1[1] = as_f(r1);\n"
        "    v1[3] = as_f(r13);\n"
        "  } while (false);\n"
        "}\n";
    uint32_t m = shader_clip_varying_mask(vs_direct);
    assert(m == (1u << 7));

    const char *vs_prescaled =
        "#version 460\n"
        "void main() {\n"
        "  do {\n"
        "    r10 = as_u(fma(as_f(r0), as_f(cb3[3][0]), as_f(cb3[3][3])));\n"
        "    r11 = as_u(fma(as_f(r1), as_f(cb3[4][1]), as_f(cb3[4][3])));\n"
        "    r13 = as_u(fma(as_f(r2), as_f(cb3[6][2]), as_f(cb3[6][3])));\n"
        "    gl_Position[0] = as_f(r10);\n"
        "    gl_Position[1] = as_f(r11);\n"
        "    gl_Position[3] = as_f(r13);\n"
        "    r30 = as_u(as_f(r13) * as_f(0x3f000000u));\n"
        "    r31 = as_u(fma(as_f(r10), as_f(0x3f000000u), as_f(r30)));\n"
        "    r32 = as_u(fma(as_f(r11), as_f(0xbf000000u), as_f(r30)));\n"
        "    v5[0] = as_f(r31);\n"
        "    v5[1] = as_f(r32);\n"
        "    v5[3] = as_f(r13);\n"
        "  } while (false);\n"
        "}\n";
    assert(shader_clip_varying_mask(vs_prescaled) == (1u << 5));
}

static void test_own_pixel_feedback(void) {
    const char *fs_projected =
        "#version 460\n"
        "uniform sampler2D t0;\n"
        "uniform sampler2D t5;\n"
        "uniform sampler2D t7;\n"
        "uniform sampler2D t8;\n"
        "void main() {\n"
        "  do {\n"
        "    r1 = as_u(v7[3]);\n"
        "    r2 = as_u(1.0f / as_f(r1));\n"
        "    r3 = as_u(v7[0]);\n"
        "    r4 = as_u(v7[1]);\n"
        "    r5 = as_u(as_f(r3) * as_f(r2));\n"
        "    r6 = as_u(as_f(r4) * as_f(r2));\n"
        "    r7 = as_u(fma(as_f(r5), as_f(0x3f000000u), as_f(0x3f000000u)));\n"
        "    r8 = as_u(fma(as_f(r6), as_f(0xbf000000u), as_f(0x3f000000u)));\n"
        "    vec4 a = texture(t5, vec2(as_f(r7), as_f(r8)));\n"
        "    vec4 b = textureLod(t7, vec2(as_f(r7), as_f(r8)), as_f(0x00000000u));\n"
        "    r20 = as_u(v1[0]);\n"
        "    r21 = as_u(as_f(r7) + as_f(r20));\n"
        "    vec4 c = texture(t8, vec2(as_f(r21), as_f(r8)));\n"
        "    vec4 d = texture(t0, vec2(as_f(r20), as_f(r20)));\n"
        "  } while (false);\n"
        "}\n";
    uint8_t uv[64];
    shader_fs_tex_uv_sources(fs_projected, uv);
    assert(uv[5] == TEX_UV_VARYING_BASE + 7);
    assert(uv[7] == TEX_UV_VARYING_BASE + 7);
    assert(uv[8] == TEX_UV_CONFLICT);
    assert(uv[0] == TEX_UV_CONFLICT);  // vec2(v1[0], v1[0]): not (X, Y)
    uint64_t mask = shader_own_pixel_mask_from_info(uv, 16, 1u << 7);
    assert((mask & (1ull << 5)) != 0);
    assert((mask & (1ull << 7)) != 0);
    assert((mask & (1ull << 8)) == 0);  // distorted by v1[0]
    assert((mask & (1ull << 0)) == 0);  // v1 is not a clip varying

    const char *fs_fragcoord =
        "#version 460\n"
        "uniform sampler2D t2;\n"
        "uniform sampler2D t3;\n"
        "uniform sampler2D t4;\n"
        "void main() {\n"
        "  do {\n"
        "    r0 = as_u((gl_FragCoord[0] - rscale[0][2]) / rscale[0][0]);\n"
        "    r1 = as_u((gl_FragCoord[1] - rscale[0][3]) / rscale[0][1]);\n"
        "    r2 = as_u(as_f(r0) * as_f(cb1[0][0]));\n"
        "    r3 = as_u(as_f(r1) * as_f(cb1[0][1]));\n"
        "    vec4 s0 = texture(t2, vec2(as_f(r2), as_f(r3)));\n"
        "    r4 = uint(int(as_f(r0)));\n"
        "    r5 = uint(int(as_f(r1)));\n"
        "    vec4 s1 = texelFetch(t3, ivec2(rscf(uint2(r4, r5), rscale[4], rscale[0], gl_FragCoord.xy)), 0);\n"
        "    r6 = as_u(as_f(r2) + as_f(0x3d4ccccdu));\n"  // +0.05f (large blur offset)
        "    vec4 s2 = texture(t4, vec2(as_f(r6), as_f(r3)));\n"
        "  } while (false);\n"
        "}\n";
    uint8_t fuv[64];
    shader_fs_tex_uv_sources(fs_fragcoord, fuv);
    assert(fuv[2] == TEX_UV_FRAGCOORD);
    assert(fuv[3] == TEX_UV_FRAGCOORD);
    assert(fuv[4] == TEX_UV_CONFLICT);
    uint64_t fmask = shader_own_pixel_mask_from_info(fuv, 16, 0);
    assert((fmask & (1ull << 2)) != 0);
    assert((fmask & (1ull << 3)) != 0);
    assert((fmask & (1ull << 4)) == 0);  // large constant offset rejected
}

static void test_rigid_cull_attr(void) {
    const char *vs_rigid_a4 =
        "#version 460\n"
        "void main() {\n"
        "  do {\n"
        "    r0 = as_u(a0[0]);\n"
        "    r1 = as_u(a0[1]);\n"
        "    r2 = as_u(a0[2]);\n"
        "    r10 = as_u(a4[0]); r11 = as_u(a4[1]); r12 = as_u(a4[2]); r13 = as_u(a4[3]);\n"
        "    r14 = as_u(a5[0]); r15 = as_u(a5[1]); r16 = as_u(a5[2]); r17 = as_u(a5[3]);\n"
        "    r18 = as_u(a6[0]); r19 = as_u(a6[1]); r20 = as_u(a6[2]); r21 = as_u(a6[3]);\n"
        "    r30 = as_u(fma(as_f(r0), as_f(r10), as_f(r13)));\n"
        "    r30 = as_u(fma(as_f(r1), as_f(r11), as_f(r30)));\n"
        "    r30 = as_u(fma(as_f(r2), as_f(r12), as_f(r30)));\n"
        "    r31 = as_u(fma(as_f(r0), as_f(r14), as_f(r17)));\n"
        "    r31 = as_u(fma(as_f(r1), as_f(r15), as_f(r31)));\n"
        "    r31 = as_u(fma(as_f(r2), as_f(r16), as_f(r31)));\n"
        "    r32 = as_u(fma(as_f(r0), as_f(r18), as_f(r21)));\n"
        "    r32 = as_u(fma(as_f(r1), as_f(r19), as_f(r32)));\n"
        "    r32 = as_u(fma(as_f(r2), as_f(r20), as_f(r32)));\n"
        "    r40 = as_u(fma(as_f(r30), as_f(cb3[3][0]), as_f(cb3[3][3])));\n"
        "    r40 = as_u(fma(as_f(r31), as_f(cb3[3][1]), as_f(r40)));\n"
        "    r40 = as_u(fma(as_f(r32), as_f(cb3[3][2]), as_f(r40)));\n"
        "    r41 = as_u(fma(as_f(r30), as_f(cb3[4][0]), as_f(cb3[4][3])));\n"
        "    r41 = as_u(fma(as_f(r31), as_f(cb3[4][1]), as_f(r41)));\n"
        "    r41 = as_u(fma(as_f(r32), as_f(cb3[4][2]), as_f(r41)));\n"
        "    r42 = as_u(fma(as_f(r30), as_f(cb3[5][0]), as_f(cb3[5][3])));\n"
        "    r42 = as_u(fma(as_f(r31), as_f(cb3[5][1]), as_f(r42)));\n"
        "    r42 = as_u(fma(as_f(r32), as_f(cb3[5][2]), as_f(r42)));\n"
        "    r43 = as_u(fma(as_f(r30), as_f(cb3[6][0]), as_f(cb3[6][3])));\n"
        "    r43 = as_u(fma(as_f(r31), as_f(cb3[6][1]), as_f(r43)));\n"
        "    r43 = as_u(fma(as_f(r32), as_f(cb3[6][2]), as_f(r43)));\n"
        "    gl_Position[0] = as_f(r40);\n"
        "    gl_Position[1] = as_f(r41);\n"
        "    gl_Position[2] = as_f(r42);\n"
        "    gl_Position[3] = as_f(r43);\n"
        "    v0[0] = as_f(a1[0]);\n"
        "    v1[0] = as_f(a2[0]);\n"
        "  } while (false);\n"
        "}\n";
    uint8_t row = 0;
    assert(shader_rigid_cull_attr(vs_rigid_a4, &row) == 4 && row == 3);

    // Wind sway added to world.x must reject rigid culling.
    const char *vs_wind =
        "#version 460\n"
        "void main() {\n"
        "  do {\n"
        "    r0 = as_u(a0[0]); r1 = as_u(a0[1]); r2 = as_u(a0[2]);\n"
        "    r30 = as_u(fma(as_f(r0), as_f(a2[0]), as_f(a2[3])));\n"
        "    r30 = as_u(fma(as_f(r1), as_f(a2[1]), as_f(r30)));\n"
        "    r30 = as_u(fma(as_f(r2), as_f(a2[2]), as_f(r30)));\n"
        "    r30 = as_u(as_f(r30) + as_f(cb1[0][0]));\n"  // wind displacement
        "    r40 = as_u(fma(as_f(r30), as_f(cb3[3][0]), as_f(cb3[3][3])));\n"
        "    gl_Position[0] = as_f(r40);\n"
        "  } while (false);\n"
        "}\n";
    assert(shader_rigid_cull_attr(vs_wind, &row) == 0);
}

static void test_structured_branches(void) {
    // An unrelated structured if/else block must not destroy own-pixel UV provenance,
    // while a branch that overwrites a UV register must still kill it.
    const char *fs_branched =
        "#version 460\n"
        "uniform sampler2D t5;\n"
        "uniform sampler2D t6;\n"
        "void main() {\n"
        "  do {\n"
        "    if (p0) {\n"
        "      r20 = 0x3f800000u;\n"
        "    } else {\n"
        "      r20 = 0u;\n"
        "    }\n"
        "    r1 = as_u(v7[3]);\n"
        "    r2 = as_u(1.0f / as_f(r1));\n"
        "    r3 = as_u(v7[0]);\n"
        "    r4 = as_u(v7[1]);\n"
        "    r5 = as_u(as_f(r3) * as_f(r2));\n"
        "    r6 = as_u(as_f(r4) * as_f(r2));\n"
        "    r7 = as_u(fma(as_f(r5), as_f(0x3f000000u), as_f(0x3f000000u)));\n"
        "    r8 = as_u(fma(as_f(r6), as_f(0xbf000000u), as_f(0x3f000000u)));\n"
        "    if (p1) {\n"
        "      r21 = r20;\n"
        "      vec4 a = texture(t5, vec2(as_f(r7), as_f(r8)));\n"
        "    }\n"
        "    if (!p2) {\n"
        "      r7 = 0x3f000000u;\n"
        "    }\n"
        "    vec4 b = texture(t6, vec2(as_f(r7), as_f(r8)));\n"
        "  } while (false);\n"
        "}\n";
    uint8_t uv[64];
    shader_fs_tex_uv_sources(fs_branched, uv);
    assert(uv[5] == TEX_UV_VARYING_BASE + 7);
    assert(uv[6] == TEX_UV_CONFLICT);
    uint64_t mask = shader_own_pixel_mask_from_info(uv, 16, 1u << 7);
    assert((mask & (1ull << 5)) != 0);
    assert((mask & (1ull << 6)) == 0);

    // Same for VS clip-varying analysis with an unrelated structured if/else.
    const char *vs_branched =
        "#version 460\n"
        "void main() {\n"
        "  do {\n"
        "    if (p0) {\n"
        "      r30 = 0x3f800000u;\n"
        "    } else {\n"
        "      r30 = 0u;\n"
        "    }\n"
        "    r10 = as_u(fma(as_f(r0), as_f(cb3[3][0]), as_f(cb3[3][3])));\n"
        "    r11 = as_u(fma(as_f(r1), as_f(cb3[4][1]), as_f(cb3[4][3])));\n"
        "    r13 = as_u(fma(as_f(r2), as_f(cb3[6][2]), as_f(cb3[6][3])));\n"
        "    gl_Position[0] = as_f(r10);\n"
        "    gl_Position[1] = as_f(r11);\n"
        "    gl_Position[3] = as_f(r13);\n"
        "    v7[0] = as_f(r10);\n"
        "    v7[1] = as_f(r11);\n"
        "    v7[3] = as_f(r13);\n"
        "    if (p1) {\n"
        "      v8[0] = as_f(r10);\n"
        "      v8[1] = as_f(r11);\n"
        "      v8[3] = as_f(r13);\n"
        "    }\n"
        "  } while (false);\n"
        "}\n";
    assert(shader_clip_varying_mask(vs_branched) == (1u << 7));
}

int main(void) {
    test_clip_varying_direct_and_prescaled();
    test_own_pixel_feedback();
    test_rigid_cull_attr();
    test_structured_branches();
    puts("shader_analysis: ok");
    return 0;
}
