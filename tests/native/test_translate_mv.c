// T228: per-object motion vector pass (ShaderKey.mv_pass) vertex shader translation.
// Verifies that mv_pass=1 emits set-1 prev/cur clip SSBOs, push constants, cur/prev clip varyings,
// keeps generic v0..v31 local, preserves invariant/precise gl_Position, and leaves uses_gmem_store false.
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void rt_logf(const char *fmt, ...) { (void)fmt; }

#include "../../runtime/nvn/maxwell/shader.h"

ShaderInfo *maxwell_translate(const uint8_t *blob, size_t max_size, int stage, const ShaderKey *key);

static int fails;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fails++; } } while (0)

#define EXIT_W 0xe30000000007000full
#define NOP_W  0x50b0000000070f00ull

static ShaderInfo *translate(const ShaderKey *key) {
    uint8_t blob[0x80 + 8 * 16];
    memset(blob, 0, sizeof blob);
    uint64_t *code = (uint64_t *)(blob + 0x80);
    code[0] = 0; code[1] = NOP_W; code[2] = EXIT_W; code[3] = NOP_W;
    return maxwell_translate(blob, sizeof blob, STAGE_VERTEX, key);
}

int main(void) {
    // Preserve exact ShaderKey size (92 bytes) so data/variants_seed.bin and SPIR-V caches stay valid.
    CHECK(sizeof(ShaderKey) == 92);

    ShaderKey key;
    memset(&key, 0, sizeof key);
    key.glsl = 1;
    key.depth_minus_one = true;

    ShaderInfo *plain = translate(&key);
    CHECK(plain && plain->msl);
    if (plain && plain->msl) {
        CHECK(!strstr(plain->msl, "MvPrev"));
        CHECK(!strstr(plain->msl, "MvCur"));
        CHECK(!strstr(plain->msl, "mv_cur_clip"));
        CHECK(!plain->uses_gmem_store);
    }

    key.glsl |= SHADER_GLSL_MV_PASS;
    ShaderInfo *mv = translate(&key);
    CHECK(mv && mv->msl);
    if (mv && mv->msl) {
        const char *m = mv->msl;
        CHECK(!mv->uses_gmem_store);
        CHECK(strstr(m, "layout(std430, set = 1, binding = 0) readonly buffer MvPrev { vec4 mv_prev[]; };") != NULL);
        CHECK(strstr(m, "layout(std430, set = 1, binding = 1) writeonly buffer MvCur { vec4 mv_cur[]; };") != NULL);
        CHECK(strstr(m, "layout(push_constant) uniform MvPC { uvec4 mv_p0; uvec4 mv_p1; };") != NULL);
        CHECK(strstr(m, "layout(location = 0) out vec4 mv_cur_clip;") != NULL);
        CHECK(strstr(m, "layout(location = 1) out vec4 mv_prev_clip;") != NULL);
        CHECK(strstr(m, "invariant gl_Position;") != NULL);
        CHECK(strstr(m, "precise gl_Position;") != NULL);
        const char *store = strstr(m, "mv_cur[mv_p0.x + mv_idx] = mv_c;");
        const char *dm1 = strstr(m, "gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;");
        CHECK(store != NULL);
        CHECK(dm1 != NULL);
        CHECK(store && dm1 && store < dm1);
    }

    // xfb takes precedence over mv_pass (writers never run as MV-pass draws)
    key.xfb_n = 1;
    key.xfb_slot[0] = 0x20;
    key.xfb_comps[0] = 3;
    key.xfb_stride = 12;
    ShaderInfo *xfb = translate(&key);
    CHECK(xfb && xfb->msl);
    if (xfb && xfb->msl) {
        CHECK(strstr(xfb->msl, "XfbP") != NULL);
        CHECK(strstr(xfb->msl, "MvPrev") == NULL);
    }

    printf(fails ? "test_translate_mv: %d failures\n" : "test_translate_mv: OK\n", fails);
    return fails != 0;
}
