// clang -Iruntime tests/native/test_foliage_distance.c runtime/hle/foliage_distance.c -lm
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "../../runtime/hle/foliage_distance.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#if defined(__linux__)
#include "../../runtime/grass_lod.h"
#include "../../runtime/rt.h"
#include <sys/mman.h>
#endif
// [XCDE] T275: runtime/log.c is not linked into this focused test.
void rt_logf(const char *fmt, ...) { (void)fmt; }

#if defined(__linux__)
static uint32_t float_bits(float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

static void test_resident_cutoffs(void) {
    const uint64_t collection = HEAP_BASE;
    void *memory = mmap((void *)collection, 0x10000, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(memory == (void *)collection);
    uint64_t header = collection + 0x200;
    uint64_t descriptors = collection + 0x300;
    uint64_t bounds = collection + 0x400;
    uint64_t heads = collection + 0x500;
    uint64_t first_cell = collection + 0x600;
    const float authored[] = {120.f, 250.f, 90.f, 8000.f};
    const float effective[] = {120.f, 50.f, 90.f, 8000.f};
    const uint8_t types[] = {2, 3, 3, 2};
    const uint8_t variants[] = {255, 0, 1, 255};
    const unsigned groups = sizeof authored / sizeof authored[0];
    ST64(collection, header);
    ST64(collection + 8, descriptors);
    ST64(collection + 0xc0, bounds);
    ST64(collection + 0x158, heads);
    ST32(header, groups);
    for (unsigned group = 0; group < groups; ++group) {
        uint64_t descriptor = descriptors + 12 * group;
        uint64_t cell = first_cell + 0x100 * group;
        ST8(descriptor + 1, types[group]);
        ST8(descriptor + 5, variants[group]);
        ST32(descriptor + 8, float_bits(authored[group]));
        ST64(heads + 8 * group, cell);
        ST32(cell + 0x10, float_bits(xcde_foliage_far_scaled(0.f, effective[group], 3.f)));
        ST64(cell + 0x28, cell + 0x60);  // second resident cell retains its native zero cutoff
    }

    Cpu cpu = {0};
    cpu.x[0] = collection;
    xcde_foliage_set_preset(GRASS_ULTRA);
    xcde_foliage_begin();
    const int presets[] = {GRASS_10X, GRASS_ULTRA, GRASS_10X};
    for (unsigned i = 0; i < sizeof presets / sizeof presets[0]; ++i) {
        cpu.x[1] = 0;
        xcde_foliage_set_preset(presets[i]);
        xcde_foliage_begin();
        xcde_foliage_refresh_selection(&cpu);
        assert(cpu.x[1] == 1);
        for (unsigned group = 0; group < groups; ++group) {
            uint64_t cell = first_cell + 0x100 * group;
            float expected = xcde_foliage_far_scaled(0.f, effective[group], grass_lod_scale(presets[i]));
            assert(LD32(cell + 0x10) == float_bits(expected));
            assert(LD32(cell + 0x70) == 0);
            assert(LD64(cell + 0x28) == cell + 0x60);
        }
    }
    assert(munmap(memory, 0x10000) == 0);
}
#endif

int main(void) {
    assert(xcde_foliage_far_scaled(0, 50, .5f) == 25);
    assert(xcde_foliage_far_scaled(0, 80, .5f) == 40);
    assert(xcde_foliage_far_scaled(0, 30, .5f) == 15);
    assert(xcde_foliage_far_scaled(0, 20, .25f) == 20);
    assert(xcde_foliage_far_scaled(2, 20, 1.5f) == 29);
    assert(xcde_foliage_far_scaled(2, 80, 1.5f) == 119);
    assert(xcde_foliage_far_scaled(0, 80, 1.5f) == 120);
    assert(xcde_foliage_far_scaled(0, 80, XCDE_FOLIAGE_DEFAULT_SCALE) == 136);
    assert(xcde_foliage_far_scaled(0, 50, XCDE_FOLIAGE_DEFAULT_SCALE) == 85);
    assert(xcde_foliage_far_scaled(0, 30, XCDE_FOLIAGE_DEFAULT_SCALE) == 51);
    assert(fabsf(xcde_foliage_far_scaled(2, 80, XCDE_FOLIAGE_DEFAULT_SCALE) - 134.6f) < .001f);
    assert(xcde_foliage_far_scaled(0,500,2.2f)==1100);
    assert(xcde_foliage_far_scaled(0,500,3)==1500);
    assert(xcde_foliage_far_scaled(0,500,4)==2000);
    assert(xcde_foliage_far_scaled(0,500,6)==3000);
    assert(xcde_foliage_far_scaled(7000, 8000, 1.5f) == 8000);
    assert(xcde_foliage_far_scaled(0, 0, 1.5f) == 0);
    assert(xcde_foliage_far_scaled(80, 20, 1.5f) == 20);
    assert(xcde_foliage_far_scaled(-1, 20, 1.5f) == 20);
    assert(xcde_foliage_far_scaled(0, 20, NAN) == 20);
    assert(xcde_foliage_far_scaled(0, 20, 21) == 20);
    assert(isnan(xcde_foliage_far_scaled(0, NAN, 1.5f)));
    assert(isinf(xcde_foliage_far_scaled(0, INFINITY, 1.5f)));
    for (int i = 1; i <= 500; ++i) {
        float far = i;
        assert(xcde_foliage_far_scaled(0, far, .5f) == far * .5f);
        assert(xcde_foliage_far_scaled(0, far, 1) == far);
        float expected = far * 1.5f;
        assert(xcde_foliage_far_scaled(0, far, 1.5f) == expected);
        const float scales[] = {1.f, 1.5f, 2.f, 2.2f, 3.f, 4.f, 5.f, 6.f, 7.f, 8.f, 9.f, 10.f};
        for (unsigned s = 0; s < sizeof scales / sizeof scales[0]; ++s) {
            float radius = xcde_foliage_far_scaled(0, far, scales[s]);
            assert(radius >= far && radius <= XCDE_FOLIAGE_MAX_RADIUS);
            /* Actual guest clear rounds bits down to bytes, then allocates
             * one more 32-byte block; include its five-layer worst case. */
            unsigned side = 2 * (unsigned)(radius / 5) + 1;
            unsigned clear_bytes = ((side * side * 5) / 256 + 1) * 32;
            assert(clear_bytes <= XCDE_FOLIAGE_BITMAP_BYTES);
            side = 2 * (unsigned)(radius / 5) + 1;
            assert(((side * side) / 256 + 1) * 32 <= XCDE_FOLIAGE_BITMAP_BYTES);
        }
    }
    assert(xcde_foliage_pool_layout(1) == XCDE_FOLIAGE_BITMAP_BYTES);
    assert(xcde_foliage_pool_layout(5) == XCDE_FOLIAGE_POOL_BYTES);
    assert(xcde_foliage_pool_layout(4) == xcde_foliage_pool_layout(1) + xcde_foliage_pool_layout(5));
    assert(xcde_foliage_pool_layout(2) == xcde_foliage_pool_layout(4) + XCDE_FOLIAGE_METADATA_BYTES);
    assert(xcde_foliage_pool_layout(3) == xcde_foliage_pool_layout(2) + 0x1e00);
    assert(xcde_foliage_pool_layout(0) == xcde_foliage_pool_layout(3) + 0x1c20);
    {
        // Bank-pressure step-down lowers the effective scale; a new preset clears it.
        xcde_foliage_set_preset(12);  // 10x
        assert(xcde_foliage_requested_scale() == 10.f);
        assert(xcde_foliage_step_down("test"));
        assert(xcde_foliage_requested_scale() == 9.f);
        assert(xcde_foliage_cap_scale(3.f, "test"));
        assert(xcde_foliage_requested_scale() == 3.f);
        assert(!xcde_foliage_cap_scale(5.f, "test"));  // a cap only lowers
        xcde_foliage_set_preset(12);
        assert(xcde_foliage_requested_scale() == 10.f);
        xcde_foliage_set_preset(13);  // retired 20x
        assert(xcde_foliage_requested_scale() == 10.f);
        xcde_foliage_set_preset(1);  // Original 1x: nothing lower than 1x
        assert(!xcde_foliage_step_down("test"));
        assert(xcde_foliage_requested_scale() == 1.f);
        xcde_foliage_set_preset(2);
    }
    {
        // Native b.le: a NaN distance on the last plane counts as visible.
        extern bool xcde_foliage_sphere_visible(uint64_t, uint64_t, uint32_t);
        float planes[48] = {0}, inside[3] = {0, 0, 0}, nan_pos[3] = {NAN, 0, 0};
        for (unsigned i = 0; i < 5; ++i) planes[4 + 8 * i] = 1.f;  // normal (1,0,0), bias 0
        float one = 1.f;
        uint32_t r;
        memcpy(&r, &one, sizeof r);
        assert(xcde_foliage_sphere_visible((uint64_t)(uintptr_t)planes, (uint64_t)(uintptr_t)inside, r));
        assert(xcde_foliage_sphere_visible((uint64_t)(uintptr_t)planes, (uint64_t)(uintptr_t)nan_pos, r));
        float outside[3] = {5.f, 0, 0};
        assert(!xcde_foliage_sphere_visible((uint64_t)(uintptr_t)planes, (uint64_t)(uintptr_t)outside, r));
    }
#if defined(__linux__)
    test_resident_cutoffs();
#endif
    puts("foliage distance: range, fallback and reference checks passed");
}
