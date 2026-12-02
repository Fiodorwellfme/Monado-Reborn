// [XCDE] What the "Automatic" upscaler picks for the selected GPU (runtime/nvn/vulkan/device.c applies it once the
// device exists, then falls back step by step when a component does not load: FSR 4 -> FSR 3 -> FSR 1).
//   DLSS        an NVIDIA RTX GPU with a working DLSS runtime
//   FSR 4       discrete AMD RDNA 4 (FP8), and discrete AMD RDNA 2 / RDNA 3 and Intel Arc (FSR 4 Lite INT8) from the
//               mid range up (dedicated VRAM >= XCDE_AUTO_FSR4_MIN_VRAM)
//   FSR 3.1     integrated GPUs (APUs, Steam Deck, Intel Xe), low-end discrete cards, everything else
//   FSR 1       no temporal upscaler on this device (Vulkan below 1.3)
#pragma once
#include "settings.h"
#include <stdbool.h>
#include <stdint.h>

// 8 GB cards report a little under 8 GiB of VRAM (RX 6600 / 7600, Arc A580 / A750); 4 and 6 GB cards (RX 6400 / 6500,
// Arc A310 / A380) stay on FSR 3, where the INT8 network costs too much of the frame.
#define XCDE_AUTO_FSR4_MIN_VRAM (7ull << 30)

typedef struct {
    uint32_t vendor_id;     // VkPhysicalDeviceProperties::vendorID
    bool discrete;          // VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
    uint64_t vram_bytes;    // largest DEVICE_LOCAL heap (with Resizable BAR it is host-visible too)
    bool temporal_ok;       // the device can run the temporal upscalers at all (Vulkan 1.3)
    bool dlss;              // DLSS runtime loaded and the GPU supports it
    bool fsr4_device;       // the device has the FSR 4 FP8 or INT8 features (device.c)
    bool fsr4_fp8;          // FP8 path: discrete RDNA 4
} XcdeAutoUpscalerGpu;

static inline int xcde_auto_upscaler(const XcdeAutoUpscalerGpu *g) {
    if (!g->temporal_ok) return UPSCALE_FSR1;
    if (g->dlss) return UPSCALE_DLSS;
    if (!g->discrete) return UPSCALE_FSR3;
    if (g->fsr4_device && g->vendor_id == 0x1002 && g->fsr4_fp8) return UPSCALE_FSR4_LITE;
    if (g->fsr4_device && (g->vendor_id == 0x1002 || g->vendor_id == 0x8086) && g->vram_bytes >= XCDE_AUTO_FSR4_MIN_VRAM)
        return UPSCALE_FSR4_LITE;
    return UPSCALE_FSR3;
}

static inline const char *xcde_upscaler_name(int upscaler) {
    return upscaler == UPSCALE_DLSS ? "DLSS SR" : upscaler == UPSCALE_FSR4_LITE ? "FSR 4" :
           upscaler == UPSCALE_FSR3 ? "FSR 3.1" : upscaler == UPSCALE_FSR1 ? "FSR 1 spatial" : "bilinear";
}
