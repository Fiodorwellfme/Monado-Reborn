// [XCDE] The Automatic upscaler policy (runtime/upscaler_policy.h): which GPU classes get DLSS, FSR 4, FSR 3.1, FSR 1.
#include <assert.h>
#include <stdio.h>
#include "../../runtime/upscaler_policy.h"

#define GIB (1ull << 30)
static int pick(uint32_t vendor, bool discrete, uint64_t vram, bool dlss, bool fsr4, bool fp8) {
    XcdeAutoUpscalerGpu g = {vendor, discrete, vram, true, dlss, fsr4, fp8};
    return xcde_auto_upscaler(&g);
}

int main(void) {
    // NVIDIA: DLSS on RTX with the runtime; otherwise FSR 3.1 (FSR 4 is not offered to NVIDIA)
    assert(pick(0x10de, true, 12 * GIB, true, true, false) == UPSCALE_DLSS);
    assert(pick(0x10de, true, 6 * GIB, false, true, false) == UPSCALE_FSR3);
    // AMD RDNA 4 discrete (FP8): FSR 4 whatever the VRAM
    assert(pick(0x1002, true, 16 * GIB, false, true, true) == UPSCALE_FSR4_LITE);
    assert(pick(0x1002, true, 6 * GIB, false, true, true) == UPSCALE_FSR4_LITE);
    // AMD RDNA 2/3 discrete: FSR 4 Lite from 8 GB cards up (they report a little under 8 GiB), FSR 3.1 below
    assert(pick(0x1002, true, 16 * GIB - 64 * (1ull << 20), false, true, false) == UPSCALE_FSR4_LITE);  // RX 6900 XT
    assert(pick(0x1002, true, 8176ull << 20, false, true, false) == UPSCALE_FSR4_LITE);                 // RX 6600 / 7600
    assert(pick(0x1002, true, 4 * GIB, false, true, false) == UPSCALE_FSR3);                            // RX 6500 XT
    // Intel Arc: A580 / A750 / A770 / B580 on FSR 4 Lite, A310 / A380 on FSR 3.1
    assert(pick(0x8086, true, 8 * GIB, false, true, false) == UPSCALE_FSR4_LITE);
    assert(pick(0x8086, true, 12 * GIB, false, true, false) == UPSCALE_FSR4_LITE);
    assert(pick(0x8086, true, 6 * GIB, false, true, false) == UPSCALE_FSR3);
    // without the FSR 4 device features (RDNA 1, older): FSR 3.1
    assert(pick(0x1002, true, 8 * GIB, false, false, false) == UPSCALE_FSR3);
    // integrated GPUs (APUs, Steam Deck, Intel Xe), even with FSR 4 features and a big shared heap: FSR 3.1
    assert(pick(0x1002, false, 16 * GIB, false, true, false) == UPSCALE_FSR3);
    assert(pick(0x1002, false, 16 * GIB, false, true, true) == UPSCALE_FSR3);
    assert(pick(0x8086, false, 16 * GIB, false, true, false) == UPSCALE_FSR3);
    // no temporal upscaler on this device (Vulkan 1.2): FSR 1, even on RTX
    XcdeAutoUpscalerGpu old = {0x10de, true, 8 * GIB, false, true, true, false};
    assert(xcde_auto_upscaler(&old) == UPSCALE_FSR1);
    puts("test_upscaler_policy: ok");
    return 0;
}
