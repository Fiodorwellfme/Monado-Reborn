#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vulkan/char_light.h"

static void test_fogged_variant(void) {
    static const char src[] =
        "void main() {\n"
        "  do {\n"
        "    r2 = as_u((as_f(r40) * as_f(cb3[13][0])));\n"
        "    r1 = as_u((as_f(r40) * as_f(cb3[13][1])));\n"
        "    r45 = as_u((as_f(r40) * as_f(cb3[13][2])));\n"
        "    r41 = as_u(fma(as_f(r20), as_f(r2), as_f(r41)));\n"
        "    r42 = as_u(fma(as_f(r20), as_f(r1), as_f(r42)));\n"
        "    r43 = as_u(fma(as_f(r20), as_f(r45), as_f(r43)));\n"
        "    r27 = as_u((as_f(r41) * as_f(cb3[9][2])));\n"
        "    r26 = as_u((as_f(r42) * as_f(cb3[9][2])));\n"
        "    r3 = as_u((as_f(r43) * as_f(cb3[9][2])));\n"
        "    r27 = as_u((as_f(r27) * as_f(0x3ea2f983u)));\n"
        "  } while (false);\n"
        "}\n";
    int regs[3] = {-1, -1, -1};
    char *patched = xcde_char_light_patch(src, 0.27f, regs);
    assert(patched != NULL);
    assert(regs[0] == 41 && regs[1] == 42 && regs[2] == 43);
    const char *ins = strstr(patched,
        "    r41 = as_u(as_f(r41) * 0.27f);\n"
        "    r42 = as_u(as_f(r42) * 0.27f);\n"
        "    r43 = as_u(as_f(r43) * 0.27f);\n"
        "    r2 = as_u((as_f(r40) * as_f(cb3[13][0])));\n");
    assert(ins != NULL);
    free(patched);
}

static void test_nofog_space_variant_with_pc_comments(void) {
    static const char src[] =
        "void main() {\n"
        "  do {\n"
        "    // pc 14f0: 4c68100c03472200\n"
        "    r0 = as_u((as_f(r34) * as_f(cb3[13][0])));\n"
        "    // pc 14f8: e290000051800000\n"
        "    // pc 1508: 4c68100c03572201\n"
        "    r1 = as_u((as_f(r34) * as_f(cb3[13][1])));\n"
        "    // pc 1510: 4c68100c0367220d\n"
        "    r13 = as_u((as_f(r34) * as_f(cb3[13][2])));\n"
        "    // pc 1518: 59a0128000071625\n"
        "    r37 = as_u(fma(as_f(r22), as_f(r0), as_f(r37)));\n"
        "    // pc 1528: 59a0120000171624\n"
        "    r36 = as_u(fma(as_f(r22), as_f(r1), as_f(r36)));\n"
        "    // pc 1530: 59a0118000d71623\n"
        "    r35 = as_u(fma(as_f(r22), as_f(r13), as_f(r35)));\n"
        "    // pc 1538: 4c68100c02672521\n"
        "    r33 = as_u((as_f(r37) * as_f(cb3[9][2])));\n"
        "    // pc 1548: 4c68100c02672424\n"
        "    r36 = as_u((as_f(r36) * as_f(cb3[9][2])));\n"
        "    // pc 1550: 4c68100c02672303\n"
        "    r3 = as_u((as_f(r35) * as_f(cb3[9][2])));\n"
        "    // pc 1558: 1e23ea2f98372121\n"
        "    r33 = as_u((as_f(r33) * as_f(0x3ea2f983u)));\n"
        "  } while (false);\n"
        "}\n";
    int regs[3] = {-1, -1, -1};
    char *patched = xcde_char_light_patch(src, 0.27f, regs);
    assert(patched != NULL);
    assert(regs[0] == 37 && regs[1] == 36 && regs[2] == 35);
    const char *ins = strstr(patched,
        "    r37 = as_u(as_f(r37) * 0.27f);\n"
        "    r36 = as_u(as_f(r36) * 0.27f);\n"
        "    r35 = as_u(as_f(r35) * 0.27f);\n"
        "    r0 = as_u((as_f(r34) * as_f(cb3[13][0])));\n");
    assert(ins != NULL);
    free(patched);
}

static void test_reordered_sun_channels(void) {
    static const char src[] =
        "void main() {\n"
        "    r1 = as_u((as_f(r9) * as_f(cb3[13][1])));\n"
        "    r0 = as_u((as_f(r9) * as_f(cb3[13][0])));\n"
        "    r2 = as_u((as_f(r9) * as_f(cb3[13][2])));\n"
        "    r10 = as_u(fma(as_f(r0), as_f(r8), as_f(r10)));\n"
        "    r11 = as_u(fma(as_f(r1), as_f(r8), as_f(r11)));\n"
        "    r12 = as_u(fma(as_f(r2), as_f(r8), as_f(r12)));\n"
        "    r20 = as_u((as_f(r10) * as_f(cb3[9][2])));\n"
        "    r21 = as_u((as_f(r11) * as_f(cb3[9][2])));\n"
        "    r22 = as_u((as_f(r12) * as_f(cb3[9][2])));\n"
        "    r20 = as_u((as_f(r20) * as_f(0x3ea2f983u)));\n"
        "}\n";
    int regs[3] = {-1, -1, -1};
    char *patched = xcde_char_light_patch(src, 0.27f, regs);
    assert(patched != NULL);
    assert(regs[0] == 10 && regs[1] == 11 && regs[2] == 12);
    const char *ins = strstr(patched,
        "    r10 = as_u(as_f(r10) * 0.27f);\n"
        "    r11 = as_u(as_f(r11) * 0.27f);\n"
        "    r12 = as_u(as_f(r12) * 0.27f);\n"
        "    r1 = as_u((as_f(r9) * as_f(cb3[13][1])));\n");
    assert(ins != NULL);
    free(patched);
}

static void test_non_character_and_noop_untouched(void) {
    static const char env_src[] =
        "void main() {\n"
        "    r5 = as_u((as_f(r24) * as_f(cb3[13][0])));\n"
        "    r6 = as_u((as_f(r24) * as_f(cb3[13][1])));\n"
        "    r7 = as_u((as_f(r24) * as_f(cb3[13][2])));\n"
        "    r10 = as_u(fma(as_f(r20), as_f(r5), as_f(r10)));\n"
        "    r11 = as_u(fma(as_f(r20), as_f(r6), as_f(r11)));\n"
        "    r12 = as_u(fma(as_f(r20), as_f(r7), as_f(r12)));\n"
        "    r10 = as_u((as_f(r10) * as_f(0x3ea2f983u)));\n"
        "}\n";
    assert(xcde_char_light_patch(env_src, 0.27f, NULL) == NULL);

    static const char rim_only[] =
        "void main() {\n"
        "    r0 = as_u((as_f(r31) * as_f(cb3[13][0])));\n"
        "    r9 = as_u((as_f(r31) * as_f(cb3[13][1])));\n"
        "    r31 = as_u((as_f(r31) * as_f(cb3[13][2])));\n"
        "    r0 = as_u(fma(as_f(r0), as_f(cb3[31][0]), as_f(r1)));\n"
        "    r2 = as_u((as_f(r2) * as_f(cb3[9][2])));\n"
        "    r3 = as_u((as_f(r3) * as_f(0x3ea2f983u)));\n"
        "}\n";
    assert(xcde_char_light_patch(rim_only, 0.27f, NULL) == NULL);
    assert(xcde_char_light_patch(rim_only, 1.0f, NULL) == NULL);
    assert(xcde_char_light_patch(rim_only, 0.0f, NULL) == NULL);
}

int main(void) {
    test_fogged_variant();
    test_nofog_space_variant_with_pc_comments();
    test_reordered_sun_channels();
    test_non_character_and_noop_untouched();
    printf("test_char_light: OK\n");
    return 0;
}
