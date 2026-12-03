#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "nvn/maxwell/shader_analysis.h"

void rt_logf(const char *fmt, ...) { (void)fmt; }

/* Instructions are interleaved with scheduler words at indices 0, 4, ... */
#define PTW UINT64_C(0x70000)
#define EXIT (UINT64_C(0xe30000000000000f) | PTW)
#define MOV(d, value) (UINT64_C(0x0100000000000000) | PTW | ((uint64_t)(value) << 20) | (d))
#define BRA(pr, bytes) (UINT64_C(0xe24000000000000f) | ((uint64_t)(pr) << 16) | ((uint64_t)(bytes) << 20))
#define ALD(d, attr, n) (UINT64_C(0xefd800000000ff00) | PTW | ((uint64_t)((n) - 1) << 47) | ((uint64_t)(attr) << 20) | (d))
#define SETP_LT_Z(a) (UINT64_C(0x5bb103801ff00007) | PTW | ((uint64_t)(a) << 8))
#define TEX(d, a, type) (UINT64_C(0xc038000000000000) | PTW | (UINT64_C(4) << 36) | (UINT64_C(15) << 31) | ((uint64_t)(type) << 29) | ((uint64_t)(a) << 8) | (d))
#define TXQ(d, a, mask) (UINT64_C(0xdf48000000400000) | PTW | (UINT64_C(4) << 36) | ((uint64_t)(mask) << 31) | ((uint64_t)(a) << 8) | (d))
#define FMUL(d, a, b, mode) (UINT64_C(0x5c68000000000000) | PTW | ((uint64_t)(mode) << 44) | ((uint64_t)(b) << 20) | ((a) << 8) | (d))
#define FFMA(d, a, b, c, mode) (UINT64_C(0x5980000000000000) | PTW | ((uint64_t)(mode) << 53) | ((uint64_t)(c) << 39) | ((uint64_t)(b) << 20) | ((a) << 8) | (d))
#define FMUL32I(d, a, imm, mode) (UINT64_C(0x1e00000000000000) | PTW | ((uint64_t)(mode) << 53) | ((uint64_t)(imm) << 20) | ((a) << 8) | (d))
#define FFMA32I(d, a, imm, mode) (UINT64_C(0x0c00000000000000) | PTW | ((uint64_t)(mode) << 53) | ((uint64_t)(imm) << 20) | ((a) << 8) | (d))

static ShaderInfo *translate_fs(const uint64_t *words, size_t count) {
    uint64_t blob[64] = {[15] = 15};
    const ShaderKey key = {.glsl = 1, .vs_out_mask = 1};
    assert(count <= 48);
    memcpy(blob + 16, words, count * sizeof(*words));
    ShaderInfo *info = maxwell_translate((const uint8_t *)blob, (count + 16) * sizeof(*blob), STAGE_FRAGMENT, &key);
    assert(info);
    return info;
}
#define TRANSLATE(words) translate_fs(words, sizeof(words) / sizeof(*(words)))

static void test_structured_branch_cannot_prove_conditional_uv(void) {
    const uint64_t words[] = {0, MOV(2, 0x3f800000), ALD(3, 0x84, 1), SETP_LT_Z(3),
                              0, BRA(0, 8), ALD(2, 0x80, 1), TEX(0, 2, 1), 0, EXIT};
    ShaderInfo *info = TRANSLATE(words);
    assert(info->msl);
    const char *structured = getenv("XCDE_STRUCTURED_CFG");
    if (!structured || atoi(structured))
        assert(strstr(info->msl, "if (!p0)") && !strstr(info->msl, "switch (pc)"));
    else
        assert(strstr(info->msl, "switch (pc)"));
    assert(!shader_own_pixel_mask_from_info(info->tex_uv_source, info->ntex, 1));
    maxwell_free(info);
}

static void test_predication_does_not_destroy_unrelated_provenance(void) {
    const uint64_t words[] = {0, ALD(2, 0x80, 2), SETP_LT_Z(3), MOV(9, 0x3f800000) & ~PTW,
                              0, TEX(0, 2, 1), EXIT};
    ShaderInfo *info = TRANSLATE(words);
    assert(info->msl && strstr(info->msl, "if (p0)"));
    assert(shader_own_pixel_mask_from_info(info->tex_uv_source, info->ntex, 1) == 1);
    maxwell_free(info);
}

static void test_predication_kills_overwritten_uv(void) {
    const uint64_t words[] = {0, ALD(2, 0x80, 2), SETP_LT_Z(3), MOV(2, 0x3f800000) & ~PTW,
                              0, TEX(0, 2, 1), EXIT};
    ShaderInfo *info = TRANSLATE(words);
    assert(info->msl && strstr(info->msl, "if (p0)"));
    assert(!shader_own_pixel_mask_from_info(info->tex_uv_source, info->ntex, 1));
    maxwell_free(info);
}

static void test_txq_uses_depth_at_requested_3d_mip(void) {
    const uint64_t words[] = {0, MOV(7, 2), TXQ(0, 7, 4), TEX(4, 8, 2), 0, EXIT};
    ShaderInfo *info = TRANSLATE(words);
    assert(info->msl && strstr(info->msl, "sampler3D t0;"));
    assert(strstr(info->msl, "return textureSize(t0, l).z;"));
    assert(strstr(info->msl, "uint lv = r7;") && strstr(info->msl, "uint(tdepth0(int(lv)))"));
    assert(strstr(info->msl, "r0 = q[2];"));
    maxwell_free(info);
}

static void test_fmz_bypasses_arithmetic_for_zero_multiplicand(void) {
    const uint64_t words[] = {0, MOV(5, 0x80000000), MOV(6, 0x7f800000), FMUL(0, 5, 6, 2),
                              0, FFMA(1, 5, 6, 7, 2), FMUL32I(2, 5, 0x7f800000, 2), FFMA32I(3, 5, 0x7f800000, 2),
                              0, FMUL(4, 5, 6, 0), EXIT};
    ShaderInfo *info = TRANSLATE(words);
    assert(info->msl);
    assert(strstr(info->msl, "? 0.0f : (as_f(r5) * as_f(r6))"));
    assert(strstr(info->msl, "? as_f(r7) : fma(as_f(r5), as_f(r6), as_f(r7))"));
    assert(strstr(info->msl, "? 0.0f : (as_f(r5) * as_f(0x7f800000u))"));
    assert(strstr(info->msl, "? as_f(r3) : fma(as_f(r5), as_f(0x7f800000u), as_f(r3))"));
    assert(strstr(info->msl, "r4 = as_u((as_f(r5) * as_f(r6)));"));
    maxwell_free(info);
}

static void check_exit_false_keeps_write(const uint64_t *words, size_t count) {
    ShaderInfo *info = translate_fs(words, count);
    assert(info->msl);
    const char *body = strstr(info->msl, "void main()");
    const char *write = body ? strstr(body, "r0 = 0x11223344u;") : NULL;
    const char *exit_stmt = body ? strstr(body, "break;") : NULL;
    assert(write && exit_stmt && write < exit_stmt);
    maxwell_free(info);
}

static void test_exit_false_keeps_following_instructions(void) {
    const uint64_t straight[] = {0, EXIT & ~UINT64_C(15), MOV(0, 0x11223344), EXIT};
    const uint64_t branchy[] = {0, EXIT & ~UINT64_C(15), MOV(0, 0x11223344), BRA(7, 0), 0, EXIT};
    check_exit_false_keeps_write(straight, sizeof straight / sizeof *straight);
    check_exit_false_keeps_write(branchy, sizeof branchy / sizeof *branchy);
}

static void test_exit_unimplemented_condition_is_rejected(void) {
    const uint64_t words[] = {0, (EXIT & ~UINT64_C(15)) | 2, MOV(0, 0x11223344), EXIT};
    ShaderInfo *info = TRANSLATE(words);
    assert(!info->msl && strstr(info->error, "EXIT condition"));
    maxwell_free(info);
}

static void test_f2i_nan_safe_and_ldg128_span_bound(void) {
    // F2I.U32 (sgn=0) uses IEEE-754 nclamp; F2I.S32 (sgn=1) guards NaN -> 0u and uses nclamp.
    const uint64_t f2i_u32 = UINT64_C(0x5cb0000000000000) | PTW | (UINT64_C(2) << 8) | (UINT64_C(5) << 20) | 1;
    const uint64_t f2i_s32 = UINT64_C(0x5cb0000000000000) | PTW | (UINT64_C(1) << 12) | (UINT64_C(2) << 8) | (UINT64_C(5) << 20) | 2;
    // LDG.E.128 r4, [r6] (size=6 -> nw=4 words, wide=1)
    const uint64_t ldg128 = UINT64_C(0xeed0000000000000) | PTW | (UINT64_C(6) << 48) | (UINT64_C(1) << 45) | (UINT64_C(6) << 8) | 4;
    const uint64_t words[] = {0, f2i_u32, f2i_s32, ldg128, 0, EXIT};
    maxwell_gmem_size = 0x100000ull;
    ShaderInfo *info = TRANSLATE(words);
    assert(info->msl);
    assert(strstr(info->msl, "uint(nclamp(roundEven(as_f(r5)), 0.0f, 4294967040.0f))"));
    assert(strstr(info->msl, "(isnan(as_f(r5)) ? 0u : uint(int(nclamp(roundEven(as_f(r5)), -2147483648.0f, 2147483520.0f))))"));
    // Multi-word LDG.128 must bound ga < gmem_size - 12 (0xffff4) so all 4 words stay in range.
    assert(strstr(info->msl, "ga < 0xffff4ul"));
    maxwell_free(info);
}

int main(void) {
    test_structured_branch_cannot_prove_conditional_uv();
    test_predication_does_not_destroy_unrelated_provenance();
    test_predication_kills_overwritten_uv();
    test_txq_uses_depth_at_requested_3d_mip();
    test_fmz_bypasses_arithmetic_for_zero_multiplicand();
    test_exit_false_keeps_following_instructions();
    test_exit_unimplemented_condition_is_rejected();
    test_f2i_nan_safe_and_ldg128_span_bound();
    puts("maxwell_translate: ok");
    return 0;
}
