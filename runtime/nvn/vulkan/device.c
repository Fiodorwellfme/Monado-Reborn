// Vulkan device, window, swapchain and presentation (counterpart of the window/present half of metal.m).
#include "../../diag/diag.h"
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../paths.h"
#include "../../settings.h"
#include "vkq.h"  // [XCDE] T-LINUX-THREE
#include "../../ui/menu.h"
#include "vk.h"
#include "temporal.h"
#include "../../render_policy.h"
#include "../../native_intervals.h"
#include "gpu_probe.h"
#include "../../upscaler_policy.h"
#include "../../cache_validation.h"
#include "../../host/atomic_file.h"
#include "../output_scale.h"
#include "../renderer.h"
#include "../../env_cache.h"  // (last: cached getenv)

VkG g_vk;
XcdeGpu *g_vk_adapters;
uint32_t g_vk_adapter_count;
static SDL_Window *window;
static atomic_bool ui_ready;
static VkDebugUtilsMessengerEXT messenger;
#ifdef __linux__
static bool selected_gpu_has_drm;
#endif

// ================================================================== instance / device
static VKAPI_ATTR VkBool32 VKAPI_CALL debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                               const VkDebugUtilsMessengerCallbackDataEXT *d, void *user) {
    (void)type, (void)user;
    if (sev < VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) return VK_FALSE;
    // [XCDE] T151: each distinct message id once (with its first text) and how often it repeats, so one run shows every
    // kind of problem instead of 500 copies of the first one
    static struct { int32_t id; uint64_t n; } seen[512];
    static int nseen;
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lk);
    int i = 0;
    while (i < nseen && seen[i].id != d->messageIdNumber) i++;
    if (i == nseen && nseen < 512) { seen[nseen].id = d->messageIdNumber; seen[nseen].n = 0; nseen++; }
    uint64_t n = i < 512 ? ++seen[i].n : 0;
    pthread_mutex_unlock(&lk);
    static int all = -1;  // [XCDE] spec_lowend_gpu R2: XCDE_VALIDATION_ALL=<n> logs the first n of each id in full
    if (all < 0) all = getenv("XCDE_VALIDATION_ALL") ? atoi(getenv("XCDE_VALIDATION_ALL")) : 0;
    if (n == 1) LOG("[validation] NEW %s: %s\n", d->pMessageIdName ? d->pMessageIdName : "?", d->pMessage);
    else if (n <= (uint64_t)all) LOG("[validation] #%llu %s: %s\n", (unsigned long long)n, d->pMessageIdName ? d->pMessageIdName : "?", d->pMessage);
    else if (n == 100 || n == 10000) LOG("[validation] %s seen %llu times\n", d->pMessageIdName ? d->pMessageIdName : "?", (unsigned long long)n);
    return VK_FALSE;
}

static bool instance_has_ext(const char *name) {
    uint32_t n = 0;
    if (vkEnumerateInstanceExtensionProperties(NULL, &n, NULL) != VK_SUCCESS) return false;
    VkExtensionProperties *p = n ? calloc(n, sizeof *p) : NULL;
    if (n && !p) return false;
    bool found = false;
    if (vkEnumerateInstanceExtensionProperties(NULL, &n, p) == VK_SUCCESS)
        for (uint32_t i = 0; i < n; i++) found |= !strcmp(p[i].extensionName, name);
    free(p);
    return found;
}

// LARECOMP_VK_VALIDATION=1: Khronos validation layer (MSYS2 package vulkan-validation-layers)
static void create_instance(void) {
    Uint32 n_sdl = 0;
    const char *const *sdl_ext = SDL_Vulkan_GetInstanceExtensions(&n_sdl);
    const char *ext[32];
    uint32_t n_ext = 0;
    for (Uint32 i = 0; i < n_sdl && n_ext < 28; i++) ext[n_ext++] = sdl_ext[i];
    bool validate = getenv("LARECOMP_VK_VALIDATION") != NULL;
    if (validate && n_ext < 32) ext[n_ext++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    const char *hdr = getenv("XCDE_HDR_OUTPUT");
    if (hdr) g_settings.hdr_enabled = atoi(hdr) != 0;
    g_vk.hdr_requested = g_settings.hdr_enabled && !getenv("XCDE_PRECOMPILING");
    if (instance_has_ext(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME) && n_ext < 32) {
        bool already_enabled = false;
        for (uint32_t i = 0; i < n_ext; i++)
            already_enabled |= !strcmp(ext[i], VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
        if (!already_enabled) ext[n_ext++] = VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME;
        g_vk.hdr_colorspace = true;
    }
    {   // [XCDE] DLSS (dlss.cpp): Streamline's instance extensions
        extern int dlss_instance_exts(const char **out, int max);
        const char *dx[8];
        int nd = dlss_instance_exts(dx, 8);
        for (int i = 0; i < nd && n_ext < 32; i++) {
            bool dup = false;
            for (uint32_t j = 0; j < n_ext; j++) dup |= !strcmp(ext[j], dx[i]);
            if (!dup) ext[n_ext++] = dx[i];
        }
    }
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    uint32_t loader = xcde_vk_loader_version();
    if (loader < VK_API_VERSION_1_2) FATAL("[vk] Vulkan 1.2 loader required\n");
    uint32_t max_api = loader >= VK_MAKE_API_VERSION(0, 1, 4, 0) ? VK_MAKE_API_VERSION(0, 1, 4, 0) :
                       loader >= VK_API_VERSION_1_3 ? VK_API_VERSION_1_3 : VK_API_VERSION_1_2;
    g_vk.loader_api_version = max_api;
    g_vk.api_version = max_api; // instance supports probing all routes; device route is chosen after GPU selection
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "LARecomp",
                             .pEngineName = "LARecomp", .apiVersion = g_vk.api_version};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                               .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext,
                               .enabledLayerCount = validate ? 1 : 0, .ppEnabledLayerNames = layers};
    VkResult r = vkCreateInstance(&ci, NULL, &g_vk.inst);
    if (r != VK_SUCCESS && validate) {
        // Retry without validation, but remove debug-utils by name. DLSS may append its
        // instance extensions after it; decrementing the count drops the last DLSS extension.
        LOG("[vk] validation instance creation failed (%d); retrying without validation\n", r);
        const char *retry_ext[32];
        uint32_t retry_n = 0;
        for (uint32_t i = 0; i < n_ext; i++)
            if (strcmp(ext[i], VK_EXT_DEBUG_UTILS_EXTENSION_NAME) != 0) retry_ext[retry_n++] = ext[i];
        ci.enabledLayerCount = 0;
        ci.enabledExtensionCount = retry_n;
        ci.ppEnabledExtensionNames = retry_ext;
        validate = false;
        r = vkCreateInstance(&ci, NULL, &g_vk.inst);
    }
    if (r != VK_SUCCESS) FATAL("vkCreateInstance: %d (is a Vulkan 1.2+ driver installed?)\n", r);
    if (validate) {
        PFN_vkCreateDebugUtilsMessengerEXT f =
            (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(g_vk.inst, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT mi = {
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
            .pfnUserCallback = debug_cb};
        if (f) f(g_vk.inst, &mi, NULL, &messenger);
    }
}

static bool has_ext(VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return true;
    return false;
}

// Prefer a discrete GPU, but only among devices that can actually run this renderer and
// present to the SDL surface. LARECOMP_GPU=<index> is an explicit override.
static void pick_device(void) {
    free(g_vk_adapters);
    g_vk_adapters = xcde_gpu_enumerate(g_vk.inst, g_vk.surface, &g_vk_adapter_count);
    if (!g_vk_adapters || !g_vk_adapter_count) FATAL("[vk] no Vulkan devices found\n");
    XcdeGpuInfo *infos = calloc(g_vk_adapter_count, sizeof *infos);
    if (!infos) FATAL("[vk] cannot allocate adapter policy list\n");
    for (uint32_t i = 0; i < g_vk_adapter_count; ++i) {
        infos[i] = g_vk_adapters[i].info;
        LOG("[vk] gpu %u: %s uuid=%s vendor=%04x api=%u.%u: %s\n", infos[i].index,
            infos[i].name, infos[i].uuid, infos[i].vendor, VK_API_VERSION_MAJOR(infos[i].api),
            VK_API_VERSION_MINOR(infos[i].api), infos[i].reason);
    }
    bool fallback;
    int best = xcde_gpu_choose(infos, g_vk_adapter_count, getenv("LARECOMP_GPU"),
                               g_settings.gpu_uuid, g_settings.gpu_index, &fallback);
    free(infos);
    if (best < 0) FATAL("[vk] no usable GPU; see per-device capability diagnostics above\n");
    if (fallback) LOG("[vk] requested GPU unavailable/incompatible; falling back to automatic selection\n");
    g_vk.phys = g_vk_adapters[best].phys;
    g_vk.phys_index = g_vk_adapters[best].info.index;
    g_vk.qfam = g_vk_adapters[best].qfam;
    bool route_fallback;
    int route = xcde_vulkan_route(g_vk_adapters[best].info.vulkan_routes,
        10 + (int)VK_API_VERSION_MINOR(g_vk.loader_api_version), g_settings.vulkan_api, &route_fallback);
    if (!route) FATAL("[vk] selected GPU has no usable Vulkan route\n");
    if (route_fallback) LOG("[vk] requested Vulkan route unavailable; using 1.%d\n", route - 10);
    g_vk.api_version = VK_MAKE_API_VERSION(0, 1, route - 10, 0);
    LOG("[vk] active GPU: %s (%s); backend Vulkan %u.%u\n", g_vk_adapters[best].info.name,
        g_vk_adapters[best].info.uuid, VK_API_VERSION_MAJOR(g_vk.api_version), VK_API_VERSION_MINOR(g_vk.api_version));
    vkGetPhysicalDeviceProperties(g_vk.phys, &g_vk.props);
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &g_vk.memory_props);
    g_vk.driver_props = (VkPhysicalDeviceDriverProperties){.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 props2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                          .pNext = &g_vk.driver_props};
    vkGetPhysicalDeviceProperties2(g_vk.phys, &props2);

    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    VkDeviceSize local_bytes = 0, shared_bytes = 0;
    for (uint32_t i = 0; i < mp.memoryHeapCount; i++) {
        bool host_visible = false;
        for (uint32_t t = 0; t < mp.memoryTypeCount; t++)
            if (mp.memoryTypes[t].heapIndex == i && (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
                host_visible = true;
        VkDeviceSize bytes = mp.memoryHeaps[i].size;
        // DEVICE_LOCAL alone does not mean dedicated VRAM: integrated GPUs expose system RAM as a local heap.
        if ((mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && !host_visible) local_bytes += bytes;
        else shared_bytes += bytes;
    }
    const char *vendor = g_vk.props.vendorID == 0x1002 ? "AMD" : g_vk.props.vendorID == 0x10de ? "NVIDIA" :
                         g_vk.props.vendorID == 0x8086 ? "Intel" : "Unknown";
    LOG("[vk] selected %s; vendor=%s (%04x); driver=%u (%s: %s); dedicated-like heaps %.0f MiB, shared/host-visible heaps %.0f MiB%s\n",
        g_vk.props.deviceName, vendor, g_vk.props.vendorID, g_vk.props.driverVersion,
        g_vk.driver_props.driverName, g_vk.driver_props.driverInfo,
        (double)local_bytes / (1024.0 * 1024.0), (double)shared_bytes / (1024.0 * 1024.0),
        g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? " (integrated/shared-memory class)" : "");
    LOG("[vk] using graphics+compute+present queue family %u\n", g_vk.qfam);
}

bool vk_amd_igpu_vendor_driver(void) {
    return g_vk.props.vendorID == 0x1002 && g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU &&
           g_vk.driver_props.driverID != VK_DRIVER_ID_MESA_RADV;
}

// [XCDE] The "Automatic" upscaler (runtime/upscaler_policy.h), once the device exists. A pick whose component does not
// load here falls back: FSR 4 -> FSR 3.1 -> FSR 1 (Windows: AMD's FSR 4 DLL only serves RDNA 4, so RDNA 2/3 and Arc
// end on FSR 3.1 there). Without `verify` (another upscaler was chosen) nothing is loaded: the F1 menu's Automatic entry
// then shows the policy's pick, and the restart it asks for checks it.
static int auto_upscaler(bool verify) {
    extern bool dlss_available(void);
#if defined(__linux__) || defined(_WIN32)
    extern bool fsr4_device_ok, fsr4_fp8_ok;
    extern bool fsr4_available(void);
#else
    const bool fsr4_device_ok = false, fsr4_fp8_ok = false;
#define fsr4_available() false
#endif
    VkDeviceSize vram = 0;
    for (uint32_t i = 0; i < g_vk.memory_props.memoryHeapCount; i++)
        if ((g_vk.memory_props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && g_vk.memory_props.memoryHeaps[i].size > vram)
            vram = g_vk.memory_props.memoryHeaps[i].size;
    XcdeAutoUpscalerGpu gpu = {
        .vendor_id = g_vk.props.vendorID,
        .discrete = g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU,
        .vram_bytes = vram,
        .temporal_ok = g_vk.api_version >= VK_API_VERSION_1_3,
        .dlss = dlss_available(),
        .fsr4_device = fsr4_device_ok,
        .fsr4_fp8 = fsr4_fp8_ok,
    };
    int pick = xcde_auto_upscaler(&gpu);
    const char *why = !gpu.temporal_ok ? "no Vulkan 1.3" : gpu.dlss ? "RTX with DLSS" : !gpu.discrete ? "integrated GPU" :
                      pick == UPSCALE_FSR4_LITE ? (gpu.fsr4_fp8 ? "RDNA 4" : "mid-range or better RDNA 2/3 / Arc") :
                      "low-end or unsupported GPU for FSR 4";
    if (!verify) return pick;
    int got = pick;
    if (got == UPSCALE_FSR4_LITE && !fsr4_available()) got = UPSCALE_FSR3;
    if (got == UPSCALE_FSR3 && !tmp_fsr3_available()) got = UPSCALE_FSR1;
    if (got != pick) LOG("[upscaler] auto: %s unavailable on this device, using %s\n", xcde_upscaler_name(pick), xcde_upscaler_name(got));
    LOG("[upscaler] auto selected %s (%s; %.0f MiB VRAM)\n", xcde_upscaler_name(got), why, (double)vram / (1024.0 * 1024.0));
    return got;
}

static bool g_fault_ext;
// After VK_ERROR_DEVICE_LOST: what the driver says faulted (VK_EXT_device_fault), into the log.
void vk_device_fault_report(void) {
    static int once;
    if (once++ || !g_fault_ext) return;
    PFN_vkGetDeviceFaultInfoEXT get = (PFN_vkGetDeviceFaultInfoEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetDeviceFaultInfoEXT");
    if (!get) return;
    VkDeviceFaultCountsEXT c = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    if (get(g_vk.dev, &c, NULL) != VK_SUCCESS) { LOG("[vk] device fault: no info\n"); return; }
    VkDeviceFaultAddressInfoEXT addr[16];
    VkDeviceFaultVendorInfoEXT vend[16];
    if (c.addressInfoCount > 16) c.addressInfoCount = 16;
    if (c.vendorInfoCount > 16) c.vendorInfoCount = 16;
    c.vendorBinarySize = 0;
    VkDeviceFaultInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT, .pAddressInfos = addr, .pVendorInfos = vend};
    if (get(g_vk.dev, &c, &info) != VK_SUCCESS) { LOG("[vk] device fault: detail query failed\n"); return; }
    LOG("[vk] device fault: %s\n", info.description);
    static const char *const kind[] = {"none", "read invalid", "write invalid", "execute invalid", "ip unknown", "ip invalid", "ip valid"};
    for (uint32_t i = 0; i < c.addressInfoCount; i++)
        LOG("[vk]   address %s %#llx (precision %#llx)\n", addr[i].addressType < 7 ? kind[addr[i].addressType] : "?",
            (unsigned long long)addr[i].reportedAddress, (unsigned long long)addr[i].addressPrecision);
    for (uint32_t i = 0; i < c.vendorInfoCount; i++)
        LOG("[vk]   vendor: %s (code %#llx data %#llx)\n", vend[i].description, (unsigned long long)vend[i].vendorFaultCode,
            (unsigned long long)vend[i].vendorFaultData);
}

// [XCDE] Swapchain calls through Streamline's proxies while DLSS is loaded (dlss.cpp: its manual hooking mode
// intercepts these); otherwise Vulkan's own.
static PFN_vkCreateSwapchainKHR sc_create = vkCreateSwapchainKHR;
static PFN_vkDestroySwapchainKHR sc_destroy = vkDestroySwapchainKHR;
static PFN_vkGetSwapchainImagesKHR sc_images = vkGetSwapchainImagesKHR;
static PFN_vkAcquireNextImageKHR sc_acquire = vkAcquireNextImageKHR;
static PFN_vkQueuePresentKHR sc_present = vkQueuePresentKHR;
static PFN_vkDeviceWaitIdle sc_wait_idle = vkDeviceWaitIdle;
static PFN_vkSetHdrMetadataEXT sc_set_hdr_metadata;
static void sc_proxies(void) {
    extern PFN_vkVoidFunction dlss_proxy(VkDevice dev, const char *name);
    PFN_vkVoidFunction f;
#define PROXY(var, name) if ((f = dlss_proxy(g_vk.dev, name))) var = (void *)f
    PROXY(sc_create, "vkCreateSwapchainKHR"); PROXY(sc_destroy, "vkDestroySwapchainKHR");
    PROXY(sc_images, "vkGetSwapchainImagesKHR"); PROXY(sc_acquire, "vkAcquireNextImageKHR");
    PROXY(sc_present, "vkQueuePresentKHR"); PROXY(sc_wait_idle, "vkDeviceWaitIdle");
    PROXY(sc_set_hdr_metadata, "vkSetHdrMetadataEXT");
#undef PROXY
}

static void create_device(void) {
    uint32_t ne = 0;
    VkResult er = vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, NULL);
    if (er != VK_SUCCESS) FATAL("[vk] enumerate device extensions: %d\n", er);
    VkExtensionProperties *ep = ne ? calloc(ne, sizeof *ep) : NULL;
    if (ne && !ep) FATAL("[vk] out of memory enumerating device extensions\n");
    er = vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, ep);
    if (er != VK_SUCCESS) { free(ep); FATAL("[vk] enumerate device extensions: %d\n", er); }
    const char *ext[64];
    uint32_t n_ext = 0;
    ext[n_ext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    bool legacy = g_vk.api_version < VK_API_VERSION_1_3;
    if (legacy) {
        ext[n_ext++] = VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME;
        ext[n_ext++] = VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME;
    }
    g_vk.custom_border = has_ext(ep, ne, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    if (g_vk.custom_border) ext[n_ext++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
    g_vk.divisor = has_ext(ep, ne, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    if (g_vk.divisor) ext[n_ext++] = VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME;
    // [XCDE] v12: VK_EXT_attachment_feedback_loop_layout (#7): lets a draw sample the attachment it is
    // writing, so resolve_feedback stays on the direct path instead of copying a snapshot per draw.
    g_vk.feedback_loop = has_ext(ep, ne, VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
    if (g_vk.feedback_loop) ext[n_ext++] = VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME;
    g_vk.host_import = has_ext(ep, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME) &&
                       g_settings.gpu_profile != GPU_PROFILE_COMPATIBILITY;  // optional zero-copy guest heap path
    if (g_vk.host_import) ext[n_ext++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
#ifdef __linux__
    // [XCDE] T-LINUX-GTT: import the driver-owned guest heap (exec.c gmem_import_dma) instead of a userptr host import
    selected_gpu_has_drm = has_ext(ep, ne, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
    g_vk.dmabuf_import = has_ext(ep, ne, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) &&
                         has_ext(ep, ne, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    if (g_vk.dmabuf_import) {
        ext[n_ext++] = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
        ext[n_ext++] = VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME;
    }
#endif
    bool fault = has_ext(ep, ne, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);  // device-lost diagnostics (vk_device_fault_report)
    if (fault) ext[n_ext++] = VK_EXT_DEVICE_FAULT_EXTENSION_NAME;
    // [XCDE] the driver's real per-heap usage and budget for VMA (the [mem] report; a 512 MB iGPU carve-out shows how
    // close it runs) - allocation decisions don't change
    bool budget = g_settings.gpu_memory_budget && has_ext(ep, ne, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    { const char *e = getenv("XCDE_VK_BUDGET"); if (e) budget = atoi(e) != 0 && has_ext(ep, ne, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME); }
    if (budget) ext[n_ext++] = VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;
    // [XCDE] T173: vertex fetch past a stream's bound size reads 0 on Maxwell (the game's near-camera fade reads its
    // opacity from a 4-byte stream at stride 4: vertices 1..n must see 0, not the guest memory that follows)
    bool robust2 = has_ext(ep, ne, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
    if (robust2) ext[n_ext++] = VK_EXT_ROBUSTNESS_2_EXTENSION_NAME;
    // [XCDE] T188: graphics pipeline libraries - a new render-state combination is a fast link of prebuilt pieces
    // instead of a whole pipeline compile. Only where the driver says linking is fast. LARECOMP_VK_GPL=0: off.
    bool gpl = has_ext(ep, ne, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) && has_ext(ep, ne, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
    if (g_settings.gpu_gpl == GPU_GPL_OFF || g_settings.gpu_profile == GPU_PROFILE_COMPATIBILITY) gpl = false;
    if (g_settings.gpu_gpl == GPU_GPL_ON) gpl = has_ext(ep, ne, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) &&
                                                     has_ext(ep, ne, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
    { const char *e = getenv("LARECOMP_VK_GPL"); if (e) gpl = atoi(e) != 0 &&
        has_ext(ep, ne, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) && has_ext(ep, ne, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME); }
    // [VEGA-FIX] AMD integrated GPUs (Vega 7 / Ryzen 5000 mobile, Vega 8...): the Windows driver's graphics pipeline
    // libraries crashed or failed while precompiling shaders (the launcher retried and then the game closed). Whole
    // pipelines are used there instead (slower first draws, but stable). XCDE_VK_GPL=1 forces the libraries back on.
    // Not on Mesa RADV (Steam Deck, Linux): a different compiler, and the libraries are what keeps its shaders smooth.
    if (gpl && vk_amd_igpu_vendor_driver()) {
        const char *e = getenv("XCDE_VK_GPL");
        if (g_settings.gpu_gpl != GPU_GPL_ON && !(e && atoi(e))) { gpl = false; LOG("[vk] AMD integrated GPU: pipeline libraries off by conservative default\n"); }
    }
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gplhave = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    if (gpl) {
        VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &gplhave};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);
        VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT gp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 pq = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &gp};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &pq);
        gpl = gplhave.graphicsPipelineLibrary && gp.graphicsPipelineLibraryFastLinking;
        LOG("[vk] graphics pipeline library: feature %d, fast linking %d\n", (int)gplhave.graphicsPipelineLibrary,
            (int)gp.graphicsPipelineLibraryFastLinking);
    }
    if (legacy) gpl = false; // conservative 1.2 path: no optional 1.3 feature chains
    if (gpl) { ext[n_ext++] = VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME; ext[n_ext++] = VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME; }
    g_vk.gpl = gpl;
    bool push_ext = false;
#if defined(__linux__) || defined(_WIN32)
    // [XCDE] Push descriptors (exec.c) + FSR 4.1.2 Vulkan device extensions
    // (Linux: auz466/fsr4up-vk; Windows: AMD FidelityFX SDK 2.4.0 amd_fidelityfx_upscaler_vk.dll).
    if (!legacy && has_ext(ep, ne, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)) {
        ext[n_ext++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
        push_ext = true;
        VkPhysicalDevicePushDescriptorPropertiesKHR pdp = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR};
        VkPhysicalDeviceProperties2 pq = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &pdp};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &pq);
        g_vk.max_push_descriptors = pdp.maxPushDescriptors;
    }
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR fsr4_deriv = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
    bool fsr4_deriv_ext = false;
    if (!legacy) {
        const char *deriv_name = has_ext(ep, ne, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)
            ? VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME
            : has_ext(ep, ne, VK_NV_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)
                ? VK_NV_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME : NULL;
        if (deriv_name) {
            VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &fsr4_deriv};
            vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);
            if (fsr4_deriv.computeDerivativeGroupLinear || fsr4_deriv.computeDerivativeGroupQuads) {
                ext[n_ext++] = deriv_name;
                fsr4_deriv_ext = true;
            }
        }
    }
    bool fsr4_coop_ok = false, fsr4_fp8_feat_ok = false;
#ifdef VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR fsr4_coop = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    if (!legacy && has_ext(ep, ne, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &fsr4_coop};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);
        if (fsr4_coop.cooperativeMatrix) {
            ext[n_ext++] = VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME;
            fsr4_coop_ok = true;
        }
    }
#endif
#ifdef VK_EXT_SHADER_FLOAT8_EXTENSION_NAME
    VkPhysicalDeviceShaderFloat8FeaturesEXT fsr4_fp8_feat = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
    if (!legacy && has_ext(ep, ne, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &fsr4_fp8_feat};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);
        if (fsr4_fp8_feat.shaderFloat8 && fsr4_fp8_feat.shaderFloat8CooperativeMatrix) {
            ext[n_ext++] = VK_EXT_SHADER_FLOAT8_EXTENSION_NAME;
            fsr4_fp8_feat_ok = true;
        }
    }
#endif
#endif
    bool hdr_meta_ext = has_ext(ep, ne, VK_EXT_HDR_METADATA_EXTENSION_NAME);
    if (hdr_meta_ext && n_ext < 64) ext[n_ext++] = VK_EXT_HDR_METADATA_EXTENSION_NAME;
    bool eds3_ext = false;
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3_have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    {
        const char *e = getenv("XCDE_EDS3");
        bool want_eds3 = !e || atoi(e) != 0;
        if (want_eds3 && has_ext(ep, ne, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME)) {
            VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &eds3_have};
            vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);
            if (eds3_have.extendedDynamicState3PolygonMode &&
                eds3_have.extendedDynamicState3ColorBlendEnable &&
                eds3_have.extendedDynamicState3ColorBlendEquation &&
                eds3_have.extendedDynamicState3ColorWriteMask) {
                ext[n_ext++] = VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME;
                eds3_ext = true;
            }
        }
    }

    // features the backend relies on (all present on current desktop drivers)
    VkPhysicalDeviceRobustness2FeaturesEXT r2have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    VkPhysicalDeviceFaultFeaturesEXT ffhave = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    // [XCDE] FSR 3 (temporal.c): its shaders use half floats and, on AMD, wave64 compute where the device has them
    VkPhysicalDeviceVulkan13Features h13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = robust2 ? &r2have : NULL};
    VkPhysicalDeviceSynchronization2Features sync_have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
    VkPhysicalDeviceDynamicRenderingFeatures render_have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES,
                                                            .pNext = &sync_have};
    VkPhysicalDeviceVulkan12Features h12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = legacy ? (void *)&render_have : (void *)&h13};
    VkPhysicalDeviceVulkan11Features h11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &h12};
    VkPhysicalDeviceFeatures2 have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &h11};
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &have);
    if (legacy) {
        h13.dynamicRendering = render_have.dynamicRendering;
        h13.synchronization2 = sync_have.synchronization2;
    }
    g_vk.pipeline_cache_control = !legacy && h13.pipelineCreationCacheControl;
    if (fault) {
        VkPhysicalDeviceFeatures2 fault_have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &ffhave};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &fault_have);
        fault = ffhave.deviceFault == VK_TRUE;
    }
    g_fault_ext = fault;
    // Dynamic rendering and synchronization2 are used throughout this backend, not optional
    // acceleration paths. Fail here with a precise explanation rather than at device creation.
    if (!h13.dynamicRendering || !h13.synchronization2)
        FATAL("[vk] %s lacks required Vulkan 1.3 features (dynamicRendering=%u, synchronization2=%u)\n",
              g_vk.props.deviceName, h13.dynamicRendering, h13.synchronization2);
    if (!h12.timelineSemaphore)
        FATAL("[vk] %s lacks required Vulkan 1.2 timelineSemaphore support\n", g_vk.props.deviceName);
    VkPhysicalDeviceRobustness2FeaturesEXT r2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT,
                                                 .robustBufferAccess2 = r2have.robustBufferAccess2 && have.features.robustBufferAccess};
    g_vk.robust2 = r2.robustBufferAccess2;
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT div_have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc_have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT,
        .pNext = g_vk.divisor ? &div_have : NULL};
    if (g_vk.custom_border || g_vk.divisor) {
        VkPhysicalDeviceFeatures2 ext_have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                              .pNext = g_vk.custom_border ? (void *)&cbc_have : (void *)&div_have};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &ext_have);
        g_vk.custom_border = g_vk.custom_border && cbc_have.customBorderColors;
        g_vk.divisor = g_vk.divisor && div_have.vertexAttributeInstanceRateDivisor;
    }
    if (g_vk.feedback_loop) {  // the extension is not enough: the feature must be supported too, or vkCreateDevice fails
        VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT afl_have = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 afl_q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &afl_have};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &afl_q);
        g_vk.feedback_loop = afl_have.attachmentFeedbackLoopLayout == VK_TRUE;
    }
    LOG("[vk] attachment feedback loop layout: %s\n", g_vk.feedback_loop ? "on (native colour feedback)" : "not available (snapshot copies)");
    // [XCDE] #7: with dynamicRenderingLocalRead a by-region barrier inside rendering makes the previous draw's colour
    // writes visible to this draw's feedback reads without ending the pass; without it the pass is restarted instead.
    VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR local_read = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR};
    if (g_vk.feedback_loop && has_ext(ep, ne, VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 lr_q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &local_read};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &lr_q);
        g_vk.feedback_local_read = local_read.dynamicRenderingLocalRead == VK_TRUE;
        if (g_vk.feedback_local_read) ext[n_ext++] = VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME;
    }
    free(ep);
    LOG("[vk] dynamic rendering local read: %s\n", g_vk.feedback_local_read ? "on" : "not available");
    local_read.pNext = NULL;
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT,
        .extendedDynamicState3PolygonMode = VK_TRUE,
        .extendedDynamicState3ColorBlendEnable = VK_TRUE,
        .extendedDynamicState3ColorBlendEquation = VK_TRUE,
        .extendedDynamicState3ColorWriteMask = VK_TRUE,
        .pNext = g_vk.feedback_local_read ? (void *)&local_read : NULL};
    // [XCDE] v12: attachment feedback loop layout enable (chained only when the device has the extension + feature:
    // chaining a feature struct without support fails vkCreateDevice and the game would not boot)
    VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT afl = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT,
        .attachmentFeedbackLoopLayout = g_vk.feedback_loop ? VK_TRUE : VK_FALSE,
        .pNext = eds3_ext ? (void *)&eds3_en : (g_vk.feedback_local_read ? (void *)&local_read : NULL)};
    void *tail_feat = g_vk.feedback_loop ? (void *)&afl : (eds3_ext ? (void *)&eds3_en : NULL);
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT div = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT,
        .vertexAttributeInstanceRateDivisor = g_vk.divisor ? VK_TRUE : VK_FALSE,
        .vertexAttributeInstanceRateZeroDivisor = VK_FALSE,
        .pNext = tail_feat};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT,
        .customBorderColors = g_vk.custom_border ? VK_TRUE : VK_FALSE,
        .customBorderColorWithoutFormat = g_vk.custom_border && cbc_have.customBorderColorWithoutFormat ? VK_TRUE : VK_FALSE,
        .pNext = g_vk.divisor ? (void *)&div : tail_feat};
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .dynamicRendering = h13.dynamicRendering, .synchronization2 = h13.synchronization2,
                                            .shaderDemoteToHelperInvocation = h13.shaderDemoteToHelperInvocation,
                                            .shaderTerminateInvocation = h13.shaderTerminateInvocation,
                                            .maintenance4 = h13.maintenance4,
                                            .pipelineCreationCacheControl = h13.pipelineCreationCacheControl,  // [XCDE] T188
                                            .subgroupSizeControl = h13.subgroupSizeControl, .computeFullSubgroups = h13.computeFullSubgroups,
                                            .pNext = g_vk.custom_border ? (void *)&cbc : g_vk.divisor ? (void *)&div : tail_feat};
    VkPhysicalDeviceSynchronization2Features sync_enable = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES,
                                                           .synchronization2 = sync_have.synchronization2,
                                                           .pNext = g_vk.custom_border ? (void *)&cbc : g_vk.divisor ? (void *)&div : tail_feat};
    VkPhysicalDeviceDynamicRenderingFeatures render_enable = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES,
                                                             .dynamicRendering = render_have.dynamicRendering, .pNext = &sync_enable};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .timelineSemaphore = h12.timelineSemaphore, .shaderInt8 = h12.shaderInt8,
                                            .drawIndirectCount = h12.drawIndirectCount,
                                            .shaderSampledImageArrayNonUniformIndexing = h12.shaderSampledImageArrayNonUniformIndexing,
                                            .samplerMirrorClampToEdge = h12.samplerMirrorClampToEdge,
                                            .uniformAndStorageBuffer8BitAccess = h12.uniformAndStorageBuffer8BitAccess,
                                            .storageBuffer8BitAccess = h12.storageBuffer8BitAccess,
                                            .scalarBlockLayout = h12.scalarBlockLayout, .shaderFloat16 = h12.shaderFloat16,
                                            .vulkanMemoryModel = h12.vulkanMemoryModel,
                                            .pNext = legacy ? (void *)&render_enable : (void *)&f13,
                                            .samplerFilterMinmax = h12.samplerFilterMinmax};  // [XCDE] NVN reduction filters
    g_vk.minmax = h12.samplerFilterMinmax;
    g_vk.draw_indirect_count = f12.drawIndirectCount == VK_TRUE;
    g_vk.shader_float16 = f12.shaderFloat16 == VK_TRUE;
    maxwell_native_fp16 = g_vk.shader_float16;
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gplf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT,
                                                               .graphicsPipelineLibrary = VK_TRUE, .pNext = &f12};
    VkPhysicalDeviceVulkan11Features f11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
                                            .shaderDrawParameters = h11.shaderDrawParameters,
                                            .storageBuffer16BitAccess = h11.storageBuffer16BitAccess,
                                            .variablePointersStorageBuffer = h11.variablePointersStorageBuffer,
                                            .variablePointers = h11.variablePointers,
                                            .pNext = gpl ? (void *)&gplf : (void *)&f12};
    g_vk.draw_material_indexing = f11.shaderDrawParameters && f12.shaderSampledImageArrayNonUniformIndexing;
    VkPhysicalDeviceFaultFeaturesEXT ff = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT,
                                           .deviceFault = fault ? VK_TRUE : VK_FALSE, .pNext = &f11};
    LOG("[vk] optional features: int8=%u 8bit-buffer=%u scalar-layout=%u float16=%u storage16=%u "
        "demote=%u terminate=%u maintenance4=%u pipeline-cache-control=%u minmax=%u\n",
        f12.shaderInt8, f12.storageBuffer8BitAccess, f12.scalarBlockLayout, f12.shaderFloat16,
        f11.storageBuffer16BitAccess, f13.shaderDemoteToHelperInvocation, f13.shaderTerminateInvocation,
        f13.maintenance4, f13.pipelineCreationCacheControl, f12.samplerFilterMinmax);
    if (g_vk.robust2) { r2.pNext = fault ? (void *)&ff : (void *)&f11; }
    VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                   .pNext = g_vk.robust2 ? (void *)&r2 : fault ? (void *)&ff : (void *)&f11};
    LOG("[vk] robustBufferAccess2: %s\n", g_vk.robust2 ? "on" : "not available");
    VkPhysicalDeviceFeatures *b = &f.features, *h = &have.features;
    b->independentBlend = h->independentBlend;
    b->dualSrcBlend = h->dualSrcBlend;
    b->fillModeNonSolid = h->fillModeNonSolid;
    b->samplerAnisotropy = h->samplerAnisotropy;
    g_vk.sampler_anisotropy = b->samplerAnisotropy;  // [XCDE] texture filtering option
    b->textureCompressionBC = h->textureCompressionBC;
    b->shaderInt64 = h->shaderInt64;
    b->depthBiasClamp = h->depthBiasClamp;
    b->depthClamp = h->depthClamp;
    b->largePoints = h->largePoints;
    b->wideLines = h->wideLines;
    b->imageCubeArray = h->imageCubeArray;
    b->sampleRateShading = h->sampleRateShading;
    b->fragmentStoresAndAtomics = h->fragmentStoresAndAtomics;
    b->shaderStorageImageReadWithoutFormat = h->shaderStorageImageReadWithoutFormat;  // [XCDE] SULD / SUST
    b->shaderStorageImageWriteWithoutFormat = h->shaderStorageImageWriteWithoutFormat;
    b->vertexPipelineStoresAndAtomics = h->vertexPipelineStoresAndAtomics;
    g_vk.vertex_stores = b->vertexPipelineStoresAndAtomics != VK_FALSE;
    b->robustBufferAccess = h->robustBufferAccess;  // guest shaders index cbufs freely: keep OOB reads harmless
    b->shaderClipDistance = h->shaderClipDistance;
    b->geometryShader = h->geometryShader;  // [XCDE] the game's point-sprite geometry shaders
    b->logicOp = h->logicOp;  // [XCDE] T176: ColorState logic ops (the probe-lighting index map ORs its slots)
    g_vk.logic_op = h->logicOp;
    b->multiDrawIndirect = h->multiDrawIndirect;
    b->drawIndirectFirstInstance = h->drawIndirectFirstInstance;
    g_vk.multi_draw_indirect = b->multiDrawIndirect != VK_FALSE;
    g_vk.draw_indirect_first_instance = b->drawIndirectFirstInstance != VK_FALSE;
    {   // [XCDE] memory plan: on low-RAM PCs the guest heap is shared with the GPU in 2 MiB windows bound into one sparse
        // buffer as they come into use (exec.c hw_*), instead of one import that pins all 3.25 GB. Needs sparse residency
        // with strict non-resident reads on the graphics queue and host-pointer import; otherwise the whole-heap import.
        // XCDE_HEAP_WINDOWS=1 / 0 forces it either way. Larger PCs never enable the sparse features.
        const char *e = getenv("XCDE_HEAP_WINDOWS");
        bool want = e ? atoi(e) != 0 : vk_mem_plan()->heap_windows;
        if (want) {
            uint32_t nqf = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nqf, NULL);
            VkQueueFamilyProperties qfp[16];
            if (nqf > 16) nqf = 16;
            vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nqf, qfp);
            bool queue_ok = g_vk.qfam < nqf && (qfp[g_vk.qfam].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT);
            bool ok = g_vk.host_import && h->sparseBinding && h->sparseResidencyBuffer &&
                      g_vk.props.sparseProperties.residencyNonResidentStrict && queue_ok;
            if (ok) {
                b->sparseBinding = VK_TRUE;
                b->sparseResidencyBuffer = VK_TRUE;
                g_vk.sparse_heap = true;
            }
            LOG("[mem] guest heap: %s\n", ok ? "shared with the GPU in windows as it is used (low-RAM plan)"
                : "whole import (windows need host import + sparse residency with strict non-resident reads)");
        }
    }
#if defined(__linux__) || defined(_WIN32)
    b->shaderStorageImageExtendedFormats = h->shaderStorageImageExtendedFormats;  // [XCDE] FSR 3 / FSR 4 FP storage images
    b->shaderInt16 = h->shaderInt16;
    if (!legacy) f13.shaderIntegerDotProduct = h13.shaderIntegerDotProduct;
    {
        extern bool fsr4_device_ok;
        extern bool fsr4_fp8_ok;
        bool fsr4_sub32 = false;
        if (!legacy && f13.subgroupSizeControl) {
            VkPhysicalDeviceVulkan13Properties p13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
            VkPhysicalDeviceProperties2 pq = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p13};
            vkGetPhysicalDeviceProperties2(g_vk.phys, &pq);
            fsr4_sub32 = p13.minSubgroupSize <= 32 && p13.maxSubgroupSize >= 32 &&
                         (p13.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0;
        }
        if (fsr4_deriv_ext) { fsr4_deriv.pNext = f.pNext; f.pNext = &fsr4_deriv; }
#ifdef VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME
        if (fsr4_coop_ok) { fsr4_coop.pNext = f.pNext; f.pNext = &fsr4_coop; }
#endif
#ifdef VK_EXT_SHADER_FLOAT8_EXTENSION_NAME
        if (fsr4_fp8_feat_ok) { fsr4_fp8_feat.pNext = f.pNext; f.pNext = &fsr4_fp8_feat; }
#endif
        // FP8 is the default for discrete AMD RDNA 4 GPUs; INT8 (Linux: Lite default) for RDNA 2, RDNA 3, Intel Arc, etc.
        bool fp8_ok = !legacy && g_vk.props.vendorID == 0x1002 &&
                      g_vk.props.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU &&
                      fsr4_coop_ok && fsr4_fp8_feat_ok &&
                      b->shaderInt16 && b->shaderStorageImageWriteWithoutFormat && b->shaderStorageImageExtendedFormats &&
                      f11.storageBuffer16BitAccess && f11.variablePointers && f11.variablePointersStorageBuffer &&
                      f12.shaderFloat16 && f12.shaderInt8 && f12.vulkanMemoryModel && fsr4_sub32;
        bool int8_ok = !legacy && f13.shaderIntegerDotProduct && f12.shaderFloat16 && f12.shaderInt8 &&
                       b->shaderStorageImageWriteWithoutFormat && b->shaderStorageImageExtendedFormats &&
                       fsr4_sub32 && fsr4_deriv.computeDerivativeGroupLinear;
        fsr4_fp8_ok = fp8_ok;
        fsr4_device_ok = fp8_ok || int8_ok;
        LOG("[fsr4] FSR 4.1.2 Vulkan device features: %s (fp8 %d, int8 %d; subgroup32 %d, deriv-linear %d, int8-dot %d, fp16 %d, mem-model %d, var-ptr %d)\n",
            fsr4_device_ok ? "supported" : "unavailable", (int)fp8_ok, (int)int8_ok, (int)fsr4_sub32,
            (int)fsr4_deriv.computeDerivativeGroupLinear, (int)f13.shaderIntegerDotProduct, (int)f12.shaderFloat16,
            (int)f12.vulkanMemoryModel, (int)(f11.variablePointers && f11.variablePointersStorageBuffer));
    }
#endif
    if (!h->shaderInt64) LOG("[vk] warning: no shaderInt64 (64-bit address math in shaders)\n");
    // [XCDE] DLSS (dlss.cpp): Streamline's device extensions, features and queues (after ours, same family)
    uint32_t extra_g = 0, extra_c = 0;
    if (!legacy && g_vk.props.vendorID == 0x10de) {
        extern void dlss_device_requirements(VkInstance inst, VkPhysicalDevice phys, const char **ext, uint32_t *n, uint32_t max,
                                             VkPhysicalDeviceVulkan12Features *f12, VkPhysicalDeviceVulkan13Features *f13,
                                             uint32_t *extra_gfx, uint32_t *extra_compute);
        dlss_device_requirements(g_vk.inst, g_vk.phys, ext, &n_ext, 64, &f12, &f13, &extra_g, &extra_c);
    }
    // Queues: ours (index 0 of qfam), Streamline's after it in the same family, and [XCDE] FSR 3 frame generation's
    // present / image-acquire / async-compute queues (temporal.c), picked as AMD's sample does: each from a family
    // with a queue left (present: graphics + compute + present; acquire: preferably no graphics / compute;
    // compute: preferably compute without graphics). Without them (or with frame generation off) nothing changes.
    float prio[16] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    uint32_t nf = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nf, NULL);
    VkQueueFamilyProperties qp[16];
    if (nf > 16) nf = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nf, qp);
    uint32_t used[16] = {0};
    if (g_vk.qfam >= nf) FATAL("[vk] selected queue family %u is outside the enumerated range %u\n", g_vk.qfam, nf);
    used[g_vk.qfam] = 1 + extra_g + extra_c;
    if (used[g_vk.qfam] > qp[g_vk.qfam].queueCount) used[g_vk.qfam] = qp[g_vk.qfam].queueCount;
    if (used[g_vk.qfam] > 16) used[g_vk.qfam] = 16;  // prio[] has 16 entries; never pass a larger queueCount.
    {
        extern bool tmp_frame_gen_wanted(void);
        uint32_t fam[3] = {UINT32_MAX, UINT32_MAX, UINT32_MAX}, idx[3] = {0};  // present, acquire, compute
        if (tmp_frame_gen_wanted()) {
#define FREE(i) (used[i] < qp[i].queueCount && used[i] < 16)
#define HAS(i, b) ((qp[i].queueFlags & (b)) == (b))
            for (uint32_t i = 0; i < nf && fam[0] == UINT32_MAX; i++) {
                VkBool32 pr = VK_FALSE;
                vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, i, g_vk.surface, &pr);
                if (pr && HAS(i, VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT) && FREE(i)) fam[0] = i, idx[0] = used[i]++;
            }
            for (int pass = 0; pass < 3 && fam[1] == UINT32_MAX; pass++)
                for (uint32_t i = 0; i < nf && fam[1] == UINT32_MAX; i++) {
                    bool ok = pass == 0 ? !(qp[i].queueFlags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_TRANSFER_BIT))
                            : pass == 1 ? !(qp[i].queueFlags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT))
                            : !(qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT);
                    if (ok && FREE(i)) fam[1] = i, idx[1] = used[i]++;
                }
            for (int pass = 0; pass < 2 && fam[2] == UINT32_MAX; pass++)
                for (uint32_t i = 0; i < nf && fam[2] == UINT32_MAX; i++) {
                    bool ok = HAS(i, VK_QUEUE_COMPUTE_BIT) && (pass == 1 || !(qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT));
                    if (ok && FREE(i)) fam[2] = i, idx[2] = used[i]++;
                }
#undef FREE
#undef HAS
            if (fam[0] == UINT32_MAX || fam[1] == UINT32_MAX || fam[2] == UINT32_MAX) {
                LOG("[vk] no free queues for frame generation (present %d acquire %d compute %d): off\n", (int)fam[0], (int)fam[1], (int)fam[2]);
                for (int k = 0; k < 3; k++) if (fam[k] != UINT32_MAX) used[fam[k]]--;
                fam[0] = fam[1] = fam[2] = UINT32_MAX;
            }
        }
        for (int k = 0; k < 3; k++) { g_vk.fg_fam[k] = fam[k]; g_vk.fg_idx[k] = idx[k]; }
    }
    VkDeviceQueueCreateInfo qi[16];
    uint32_t nqi = 0;
    for (uint32_t i = 0; i < nf; i++)
        if (used[i]) qi[nqi++] = (VkDeviceQueueCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = i,
                                                           .queueCount = used[i], .pQueuePriorities = prio};
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f, .queueCreateInfoCount = nqi,
                             .pQueueCreateInfos = qi, .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext};
    VK_CHECK(vkCreateDevice(g_vk.phys, &di, NULL, &g_vk.dev));
    if (!xcde_vk_dispatch_load(&g_vk.dispatch, g_vk.dev, g_vk.api_version, vkGetDeviceProcAddr))
        FATAL("[vk] required core/KHR dispatch entry points missing\n");
    if (push_ext) {
        g_vk.cmd_push_descriptor_set = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(g_vk.dev, "vkCmdPushDescriptorSetKHR");
        g_vk.push_descriptor = g_vk.cmd_push_descriptor_set != NULL && g_vk.max_push_descriptors >= 8;
        LOG("[vk] push descriptors: %s (max %u)\n", g_vk.push_descriptor ? "on" : "off", g_vk.max_push_descriptors);
    }
    if (hdr_meta_ext) {
        sc_set_hdr_metadata = (PFN_vkSetHdrMetadataEXT)vkGetDeviceProcAddr(g_vk.dev, "vkSetHdrMetadataEXT");
        g_vk.hdr_metadata = sc_set_hdr_metadata != NULL;
    }
    if (eds3_ext) {
        g_vk.cmd_set_polygon_mode = (PFN_vkCmdSetPolygonModeEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetPolygonModeEXT");
        g_vk.cmd_set_color_blend_enable = (PFN_vkCmdSetColorBlendEnableEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetColorBlendEnableEXT");
        g_vk.cmd_set_color_blend_equation = (PFN_vkCmdSetColorBlendEquationEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetColorBlendEquationEXT");
        g_vk.cmd_set_color_write_mask = (PFN_vkCmdSetColorWriteMaskEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetColorWriteMaskEXT");
        g_vk.eds3 = g_vk.cmd_set_polygon_mode && g_vk.cmd_set_color_blend_enable &&
                    g_vk.cmd_set_color_blend_equation && g_vk.cmd_set_color_write_mask;
        LOG("[vk] extended dynamic state 3: %s\n", g_vk.eds3 ? "on" : "off");
    }
    vkGetDeviceQueue(g_vk.dev, g_vk.qfam, 0, &g_vk.queue);
    for (int k = 0; k < 3; k++)
        if (g_vk.fg_fam[k] != UINT32_MAX) vkGetDeviceQueue(g_vk.dev, g_vk.fg_fam[k], g_vk.fg_idx[k], &g_vk.fg_queue[k]);
    if (!legacy && g_vk.props.vendorID == 0x10de) {   // [XCDE] DLSS: the device for Streamline; its swapchain proxies
        extern void dlss_device_created(VkInstance inst, VkPhysicalDevice phys, VkDevice dev, uint32_t qfam);
        dlss_device_created(g_vk.inst, g_vk.phys, g_vk.dev, g_vk.qfam);
    }

    VmaAllocatorCreateInfo ai = {.physicalDevice = g_vk.phys, .device = g_vk.dev, .instance = g_vk.inst,
                                 .vulkanApiVersion = g_vk.api_version > VK_API_VERSION_1_3 ? VK_API_VERSION_1_3 : g_vk.api_version,
                                 .flags = budget ? VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT : 0};
    // [XCDE] memory plan test hook: XCDE_VRAM_LIMIT_MB=<n> caps the device-local heaps VMA may use, to exercise the
    // out-of-VRAM fallbacks (system memory spill, cache trims) on a large card. Not a setting.
    VkDeviceSize heap_limit[VK_MAX_MEMORY_HEAPS];
    if (getenv("XCDE_VRAM_LIMIT_MB") && atoll(getenv("XCDE_VRAM_LIMIT_MB")) > 0) {
        VkDeviceSize cap = (VkDeviceSize)atoll(getenv("XCDE_VRAM_LIMIT_MB")) << 20;
        for (uint32_t i = 0; i < g_vk.memory_props.memoryHeapCount; i++)
            heap_limit[i] = (g_vk.memory_props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? cap : VK_WHOLE_SIZE;
        ai.pHeapSizeLimit = heap_limit;
        LOG("[mem] test: device-local heaps limited to %llu MB (XCDE_VRAM_LIMIT_MB)\n", (unsigned long long)(cap >> 20));
    }
    VK_CHECK(vmaCreateAllocator(&ai, &g_vk.vma));
    vk_mem_plan_init();  // [XCDE] size the RAM / VRAM pools for this machine (runtime/memory_policy.h)

    VkSemaphoreTypeCreateInfo st = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = 0};
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
    VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &g_vk.timeline));
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.qfam};
    VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &g_vk.pool));

    // pipeline cache: cache/vk_pipelines.bin (written by vk_pipeline_cache_save)
    // [XCDE] T268: the bound used to be 128 MiB, and the 63 min session of issue #25 serialized 148 MB (141 MiB), so the
    // cache was never written and every start compiled ~7000 pipelines cold again - which also grows the driver's own
    // memory (T246), i.e. the "fps drops the longer I play" part of the report. 192 MiB still bounds an untrusted file.
#define PC_CACHE_MAX (192L * 1024L * 1024L)
    size_t sz = 0;
    void *data = NULL;
    FILE *fp = fopen("cache/vk_pipelines.bin", "rb");
    if (fp) {
        // Treat the cache as untrusted input: a truncated, stale or unexpectedly huge file
        // must never turn into an allocation failure or a NULL fread destination.
        if (fseek(fp, 0, SEEK_END) == 0) {
            long end = ftell(fp);
            if (end > 0 && end <= PC_CACHE_MAX && fseek(fp, 0, SEEK_SET) == 0) {
                sz = (size_t)end;
                data = malloc(sz);
                if (!data || fread(data, 1, sz, fp) != sz) {
                    free(data);
                    data = NULL;
                    sz = 0;
                    LOG("[vk] pipeline cache ignored: allocation/read failed\\n");
                }
            } else {
                LOG("[vk] pipeline cache ignored: invalid size (%ld bytes)\\n", end);
            }
        } else {
            LOG("[vk] pipeline cache ignored: cannot seek\\n");
        }
        fclose(fp);
    }
    if (data && !xcde_pipeline_cache_valid(data, sz, g_vk.props.vendorID, g_vk.props.deviceID, g_vk.props.pipelineCacheUUID)) {
        LOG("[vk] pipeline cache ignored: stale driver/GPU UUID or malformed header\n");
        free(data); data = NULL; sz = 0;
    }
    VkPipelineCacheCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = sz,
                                    .pInitialData = data};
    if (vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache) != VK_SUCCESS) {
        pc.initialDataSize = 0;
        pc.pInitialData = NULL;
        VK_CHECK(vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache));
    }
    free(data);
}

void vk_pipeline_cache_save(void);
static _Atomic int pc_saving;
static void *pc_save_thread(void *arg) {
    (void)arg;
    vk_pipeline_cache_save();
    atomic_store(&pc_saving, 0);
    return NULL;
}
void vk_pipeline_cache_save_async(void) {
    int z = 0;
    if (!atomic_compare_exchange_strong(&pc_saving, &z, 1)) return;  // (one at a time)
    pthread_t t;
    if (pthread_create(&t, NULL, pc_save_thread, NULL) != 0) { atomic_store(&pc_saving, 0); return; }
    pthread_detach(t);
}

static size_t vk_pipeline_cache_save_impl(bool force) {
    // [XCDE] test runs (hidden window: rtrun.sh / drive_env.sh) read the player's cache but never write it: a test build
    // translates shaders differently, and the last process to exit replaced the file - the player's next start then
    // compiled ~730 pipelines while loading (24 s, 1-2 s freezes; party session's diagnosis). XCDE_SAVE_CACHE=1: save anyway.
    if (!g_vk.pcache) return 0;
    if (!force && getenv("LARECOMP_HIDDEN") && !getenv("XCDE_SAVE_CACHE")) return 0;
    size_t sz = 0;
    if (vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, NULL) != VK_SUCCESS || !sz) return 0;
    if (sz > (size_t)PC_CACHE_MAX) {
        LOG("[vk] pipeline cache not saved: %zu bytes exceeds the %ld MiB safety limit\n", sz, PC_CACHE_MAX / (1024 * 1024));
        return 0;
    }
    void *data = malloc(sz);
    if (!data) {
        LOG("[vk] pipeline cache not saved: out of memory for %zu bytes\n", sz);
        return 0;
    }
    size_t saved = 0;
    if (vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, data) == VK_SUCCESS) {
        mkdir("cache", 0755);
        char tmp[64];  // (per process: test runs and the user's game save the same cache)
        snprintf(tmp, sizeof tmp, "cache/vk_pipelines.bin.%d.tmp", (int)getpid());
        FILE *f = fopen(tmp, "wb");
        if (f) {
            bool ok = fwrite(data, 1, sz, f) == sz;
            if (fclose(f) != 0) ok = false;
            if (ok) {
                if (xcde_atomic_replace(tmp, "cache/vk_pipelines.bin")) saved = sz;
                else remove(tmp);
            } else {
                remove(tmp);
            }
        }
    }
    free(data);
    return saved;
}
void vk_pipeline_cache_save(void) { (void)vk_pipeline_cache_save_impl(false); }
size_t vk_pipeline_cache_save_force(void) { return vk_pipeline_cache_save_impl(true); }

// ================================================================== swapchain
static bool g_vsync_fifo;  // FIFO chosen by the V-Sync option (backend_present's repeat presents)
bool vk_vsync_fifo_active(void) { return g_vsync_fifo; }
float vk_display_hz(void);
static VkPresentModeKHR g_present_mode_cur = VK_PRESENT_MODE_FIFO_KHR;  // (the last one chosen: overlay)
static VkPresentModeKHR present_mode(void) {
    // MAILBOX by default: the game paces itself (vi.c's emulated 60 Hz vsync), and with FIFO every submission
    // queued behind the one waiting for a window image, so the game's fence waits followed the presentation engine:
    // a throttled / captured / busy compositor slowed the whole game (4-21 fps with the GPU mostly idle; mailbox:
    // 60). No tearing. LARECOMP_VK_PRESENT=fifo|immediate|mailbox to choose.
    // [XCDE] V-Sync option (xcde.ini vsync = 1, the default): FIFO whenever the FPS target fits the display's refresh
    // rate (e.g. <= 60 on 60 Hz, <= 120 on 120 Hz, <= 144 on 144 Hz). Above the display refresh or unlimited: mailbox
    // (FIFO would cap it).
    const char *e = getenv("LARECOMP_VK_PRESENT");
    float hz = vk_display_hz();
    int vs_cap = hz > 60.5f ? (int)lroundf(hz) : 60;
    bool vs = !e && g_settings.vsync && g_settings.fps > 0 && g_settings.fps <= vs_cap && !getenv("XCDE_FPS_PERIOD_SCALE") &&
              (!getenv("LARECOMP_HIDDEN") || getenv("XCDE_VSYNC_TEST")) && !diag_deterministic();  // (test runs: as before)
    if (vs) e = "fifo";
    { static int logged; if (!logged++) LOG("[vk] present mode %s%s\n", e ? e : "mailbox", vs ? " (V-Sync option)" : ""); }
    VkPresentModeKHR want = !e || !strcmp(e, "mailbox") ? VK_PRESENT_MODE_MAILBOX_KHR
                          : !strcmp(e, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, NULL);
    VkPresentModeKHR m[16];
    if (n > 16) n = 16;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, m);
    g_vsync_fifo = vs;
    for (uint32_t i = 0; i < n; i++) if (m[i] == want) return g_present_mode_cur = want;
    // [XCDE] Windows AMDVLK does not expose MAILBOX; when V-Sync FIFO was not requested (e.g. fps = unlimited / >60),
    // fall back to IMMEDIATE instead of FIFO so the display refresh rate does not cap the frame rate.
    if (!vs && want == VK_PRESENT_MODE_MAILBOX_KHR) {
        for (uint32_t i = 0; i < n; i++)
            if (m[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) {
                static int logged_fb;
                if (!logged_fb++) LOG("[vk] present mode immediate (mailbox unavailable)\n");
                return g_present_mode_cur = VK_PRESENT_MODE_IMMEDIATE_KHR;
            }
    }
    return g_present_mode_cur = VK_PRESENT_MODE_FIFO_KHR;
}
const char *vk_present_mode_name(void) {  // [XCDE] GitHub #39 (performance overlay)
    switch (g_present_mode_cur) {
    case VK_PRESENT_MODE_FIFO_KHR: return g_vsync_fifo ? "FIFO (V-Sync)" : "FIFO";
    case VK_PRESENT_MODE_MAILBOX_KHR: return "Mailbox";
    case VK_PRESENT_MODE_IMMEDIATE_KHR: return "Immediate";
    default: return "?";
    }
}

// [XCDE] how many times each frame is presented (1: once). FPS 30 with V-Sync on a 60 Hz monitor (the user: frame times
// not flat at 30, flat at 60): the game's limiter aims at 0.997 x 2 refreshes, so its frames drift against the vblanks
// and every few seconds one is shown for 1 or 3 refreshes instead of 2. Presenting each frame refresh / FPS times in
// FIFO shows it for exactly that many refreshes, and the presents themselves hold the game to the display. Only when the
// refresh is a whole multiple of the FPS (within 1 %), and not with frame generation (its swapchain paces itself).
// XCDE_REPEAT_PRESENT=0: off.
// the window's display refresh (Hz; 0: unknown), checked every 2 s (the window may move to another monitor). Render
// thread only (SDL); other threads read vk_display_hz_cached.
static volatile float g_display_hz;
float vk_display_hz_cached(void) { return g_display_hz; }
float vk_display_hz(void) {
    static float hz = -1;
    static uint64_t checked;
    if (!window) return 0;
    if (hz < 0 || SDL_GetTicksNS() - checked > 2000000000ull) {
        checked = SDL_GetTicksNS();
        const SDL_DisplayMode *dm = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
        hz = dm ? dm->refresh_rate : 0;
        g_display_hz = hz;
    }
    return hz;
}

extern int xcde_present_fps(void);
static int repeat_presents(void) {
    static int off = -1;
    if (off < 0) off = getenv("XCDE_REPEAT_PRESENT") && atoi(getenv("XCDE_REPEAT_PRESENT")) == 0;
    extern bool tmp_fg_active(void);
    extern int xcde_present_fps(void);  // (FPS setting, or 30 while a cutscene is held at 30: framepace.c)
    int fps = xcde_present_fps();
    float hz = vk_display_hz();
    if (off || !g_vsync_fifo || tmp_fg_active() || fps <= 0 || !window) return 1;
    if (hz <= 0) return 1;
    float r = hz / (float)fps;
    int n = (int)lroundf(r);
    if (n < 2 || n > 8 || fabsf(r - n) > 0.01f * n) return 1;
    static int logged_fps;
    if (logged_fps != fps) { logged_fps = fps; LOG("[vk] V-Sync at %d fps on a %.2f Hz display: each frame presented %d times\n", fps, hz, n); }
    return n;
}

static uint32_t g_precompile_target_w, g_precompile_target_h;

static int g_hdr_meta_peak, g_hdr_meta_paper;
static VkSwapchainKHR g_hdr_meta_sc;
static void vk_hdr_apply_metadata(void) {
    if (!g_vk.hdr_output || !g_vk.swapchain || !sc_set_hdr_metadata) return;
    int peak = g_settings.hdr_peak_nits > 0 ? g_settings.hdr_peak_nits : 1000;
    int paper = g_settings.hdr_paper_white_nits > 0 ? g_settings.hdr_paper_white_nits : 203;
    if (g_hdr_meta_sc == g_vk.swapchain && g_hdr_meta_peak == peak && g_hdr_meta_paper == paper) return;
    // Rec. 2020 primaries + D65 white point (SMPTE ST 2086 mastering display metadata)
    VkHdrMetadataEXT meta = {
        .sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT,
        .displayPrimaryRed = {0.708f, 0.292f},
        .displayPrimaryGreen = {0.170f, 0.797f},
        .displayPrimaryBlue = {0.131f, 0.046f},
        .whitePoint = {0.3127f, 0.3290f},
        .maxLuminance = (float)peak,
        .minLuminance = 0.001f,
        .maxContentLightLevel = (float)peak,
        .maxFrameAverageLightLevel = (float)paper,
    };
    sc_set_hdr_metadata(g_vk.dev, 1, &g_vk.swapchain, &meta);
    g_hdr_meta_sc = g_vk.swapchain;
    g_hdr_meta_peak = peak;
    g_hdr_meta_paper = paper;
}

static void create_swapchain(void) {
    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, g_vk.surface, &caps));
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    VkExtent2D ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : (VkExtent2D){(uint32_t)w, (uint32_t)h};
    if (!ext.width || !ext.height) return;  // minimised
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, NULL);
    // Read the whole list: RADV on KDE Wayland reports 90 formats, with every HDR10 / ST2084 entry past index 63, so a
    // fixed 64-entry array never saw them and HDR always fell back to SDR.
    VkSurfaceFormatKHR *fmts = nf ? calloc(nf, sizeof *fmts) : NULL;
    if (!fmts) { LOG("[vk] no surface formats (%u)\n", nf); return; }
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, fmts);
    // SDR scanout shows the bytes the game wrote (see the raw views in the present pass): a UNORM swapchain like Metal's
    VkSurfaceFormatKHR sf = fmts[0];
    bool hdr_output = false;
    uint32_t st2084_count = 0;
    if (g_vk.hdr_requested && g_vk.hdr_colorspace) {
        // Prefer 10-bit RGB10A2 (native HDR10), fall back to FP16 with ST2084 if a driver/display exposes only FP16.
        int fp16_idx = -1;
        for (uint32_t i = 0; i < nf; i++) {
            if (fmts[i].colorSpace != VK_COLOR_SPACE_HDR10_ST2084_EXT) continue;
            st2084_count++;
            if (fmts[i].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || fmts[i].format == VK_FORMAT_UNDEFINED) {
                sf = fmts[i];
                if (sf.format == VK_FORMAT_UNDEFINED) sf.format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
                hdr_output = true;
                break;
            }
            if (fp16_idx < 0 && fmts[i].format == VK_FORMAT_R16G16B16A16_SFLOAT) {
                VkFormatProperties fp;
                vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_R16G16B16A16_SFLOAT, &fp);
                if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) fp16_idx = (int)i;
            }
        }
        if (!hdr_output && fp16_idx >= 0) {
            sf = fmts[fp16_idx];
            hdr_output = true;
        }
    }
    if (!hdr_output)
    for (uint32_t i = 0; i < nf; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; break; }
    free(fmts);
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > 8) count = 8;
    VkSwapchainKHR old = g_vk.swapchain;
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = g_vk.surface, .minImageCount = count,
        .imageFormat = sf.format, .imageColorSpace = sf.colorSpace, .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = present_mode(), .clipped = VK_TRUE,
        .oldSwapchain = old};
    // [XCDE] FSR 3 frame generation (GitHub #294): AMD's swapchain wrapper (vkCreateSwapchainFFXAPI) holds one swapchain
    // at a time and refuses to create another while it exists (VK_ERROR_INITIALIZATION_FAILED). Create-then-destroy made
    // every re-creation with frame generation on fatal: the borderless/fullscreen switch, alt-tab, an out-of-date
    // swapchain, the F1 V-Sync toggle - and the fatal exit with AMD's presenter threads still on the queues could leave
    // the process unkillable on NVIDIA. recreate_swapchain() has drained its presents and idled the device, so destroy
    // the old one first and create anew.
    extern bool tmp_fg_active(void);
    if (old && tmp_fg_active()) {
        for (uint32_t i = 0; i < g_vk.sc_count; i++) { vkDestroyImageView(g_vk.dev, g_vk.sc_views[i], NULL); g_vk.sc_views[i] = VK_NULL_HANDLE; }
        g_vk.sc_count = 0;
        sc_destroy(g_vk.dev, old, NULL);
        g_vk.swapchain = VK_NULL_HANDLE;
        old = VK_NULL_HANDLE;
        ci.oldSwapchain = VK_NULL_HANDLE;
    }
    VkResult scr = sc_create(g_vk.dev, &ci, NULL, &g_vk.swapchain);
    if (scr == VK_ERROR_OUT_OF_DEVICE_MEMORY || scr == VK_ERROR_OUT_OF_HOST_MEMORY) {  // [XCDE] memory plan: make room once
        LOG("[mem] swapchain creation failed (%d): freeing memory and retrying\n", scr);
        vk_mem_relieve();
        scr = sc_create(g_vk.dev, &ci, NULL, &g_vk.swapchain);
    }
    VK_CHECK(scr);
    for (uint32_t i = 0; i < g_vk.sc_count; i++) vkDestroyImageView(g_vk.dev, g_vk.sc_views[i], NULL);
    if (old) sc_destroy(g_vk.dev, old, NULL);
    static bool fg_tried;  // [XCDE] FSR 3 frame generation (temporal.c): AMD's swapchain replaces this one, once
    if (!fg_tried) {
        fg_tried = true;
        extern bool tmp_fg_install(VkSwapchainKHR *sc, const VkSwapchainCreateInfoKHR *ci, PFN_vkCreateSwapchainKHR *create,
                                   PFN_vkDestroySwapchainKHR *destroy, PFN_vkGetSwapchainImagesKHR *images,
                                   PFN_vkAcquireNextImageKHR *acquire, PFN_vkQueuePresentKHR *present,
                                   PFN_vkSetHdrMetadataEXT *set_hdr_metadata);
        tmp_fg_install(&g_vk.swapchain, &ci, &sc_create, &sc_destroy, &sc_images, &sc_acquire, &sc_present,
                       &sc_set_hdr_metadata);
    }
    g_vk.sc_format = sf.format;
    g_vk.sc_color_space = sf.colorSpace;
    g_vk.hdr_output = hdr_output;
    if (hdr_output) vk_hdr_apply_metadata();
    if (g_vk.hdr_requested) {
        if (hdr_output) {
            LOG("[hdr] HDR10 output active: surface format %d color space %d, metadata %s, FG %s (%s)\n",
                sf.format, sf.colorSpace, sc_set_hdr_metadata ? "on" : "unavailable",
                tmp_fg_active() ? "on" : "off", g_vk.props.deviceName);
        } else {
            LOG("[hdr] HDR10 surface unavailable; SDR fallback (colorspace ext %d, %u formats, %u ST2084; fmt %d cs %d; %s)\n",
                (int)g_vk.hdr_colorspace, nf, st2084_count, sf.format, sf.colorSpace, g_vk.props.deviceName);
        }
    }
    g_vk.sc_extent = ext;
    // [XCDE] v12: the wide-box UV remap (uvb, translate.c) can only matter when the window is not 16:9.
    // Set here, right after the swapchain is (re)created; shaders compiled earlier keep true by default.
    // [XCDE] Issue #261: offline --precompile creates a hidden 1280x720 window (LARECOMP_HIDDEN skips fullscreen),
    // which would force g_wide_box_possible=false and cause 100% fragment shader cache misses on non-16:9 displays
    // (16:10 laptops, Steam Deck, 21:9/32:9 ultrawides). Use the resolved gameplay target size when precompiling.
    extern _Atomic bool g_wide_box_possible;  // [XCDE] T282 review: written here, read by translating threads
    uint32_t wb_w = ext.width, wb_h = ext.height;
    bool precompiling_wb = getenv("XCDE_PRECOMPILING") != NULL && g_precompile_target_w > 0 && g_precompile_target_h > 0;
    if (precompiling_wb) { wb_w = g_precompile_target_w; wb_h = g_precompile_target_h; }
    g_wide_box_possible = wb_h > 0 && fabs((double)wb_w / (double)wb_h - 16.0 / 9.0) > 0.02;
    LOG("[vk] wide box remap: %s (%s %ux%u)\n", g_wide_box_possible ? "on" : "off",
        precompiling_wb ? "precompile target" : "window", wb_w, wb_h);
    g_vk.sc_count = 0;  // (count first: AMD's frame-generation swapchain fills exactly what it reports)
    sc_images(g_vk.dev, g_vk.swapchain, &g_vk.sc_count, NULL);
    if (g_vk.sc_count > 8) g_vk.sc_count = 8;
    memset(g_vk.sc_images, 0, sizeof g_vk.sc_images);
    VkResult ir = sc_images(g_vk.dev, g_vk.swapchain, &g_vk.sc_count, g_vk.sc_images);
    if (getenv("XCDE_TMP_LOG")) LOG("[vk] swapchain %p: %u images (%d)%c", (void *)g_vk.swapchain, g_vk.sc_count, (int)ir, 10);
    for (uint32_t i = 0; i < g_vk.sc_count; i++) {
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g_vk.sc_images[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = sf.format,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &g_vk.sc_views[i]));
    }
}

static void recreate_swapchain(void) {
    vkq_drain();  // [XCDE] queued recording must finish before idle / reset
    extern void tmp_fg_wait_presents(void);
    tmp_fg_wait_presents();  // [XCDE] GitHub #265: drain FSR 3 FG async presents before device idle / swapchain destroy
    sc_wait_idle(g_vk.dev);
    create_swapchain();
}

// ================================================================== frames (start screen and game)
// Acquire semaphores rotate per frame in flight; a slot is reused once the submission that waited on it is done.
// [XCDE] GitHub #265: present-done semaphores rotate across a deeper ring (DONE_SEMS) rather than per swapchain image
// index: under FSR 3 frame generation + MAILBOX at high FPS, gameQueue can finish and re-acquire an image before AMD's
// async presentQueue finishes waiting on that image's previous done_sem (re-signaling a pending binary semaphore wedges
// the NVIDIA Vulkan driver in kernel mode).
#define FRAMES 3
#define DONE_SEMS 16
static VkSemaphore acquire_sem[FRAMES], done_sem[DONE_SEMS];
static uint64_t slot_seq[FRAMES];
static int slot, done_slot;

static VkSemaphore binary_semaphore(void) {
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore s;
    VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &s));
    return s;
}

static void image_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = from, .newLayout = to, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}

typedef struct { uint32_t image; VkSemaphore acquired; bool ok; } Frame;
static Frame cur_frame;

// Acquire the next window image and begin rendering into it (cleared to `clear`). Returns false when there is
// nothing to draw into (minimised window).
static volatile bool sc_dirty;  // [XCDE] the F1 menu changed V-Sync: a new swapchain with the new present mode
void vk_request_swapchain_recreate(void) { sc_dirty = true; }
bool vk_frame_begin(const float clear[4]) {
    cur_frame.ok = false;
    {   // [XCDE] live FPS option (F1): crossing the display refresh changes the V-Sync present mode
        static int band = -1;
        float hz = vk_display_hz();
        int vs_cap = hz > 60.5f ? (int)lroundf(hz) : 60;
        int b = g_settings.fps > 0 && g_settings.fps <= vs_cap;
        if (band >= 0 && b != band && g_settings.vsync) sc_dirty = true;
        band = b;
    }
    if (sc_dirty && g_vk.swapchain) { sc_dirty = false; recreate_swapchain(); }
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (!w || !h) return false;  // minimised
    if (!g_vk.swapchain || (uint32_t)w != g_vk.sc_extent.width || (uint32_t)h != g_vk.sc_extent.height) recreate_swapchain();
    if (!g_vk.swapchain) return false;
    static int trace = -1;
    if (trace < 0) trace = getenv("LARECOMP_VK_TRACE") != NULL;
    if (trace) LOG("[vk] frame begin %dx%d (swapchain %ux%u)\n", w, h, g_vk.sc_extent.width, g_vk.sc_extent.height);
    slot = (slot + 1) % FRAMES;
    if (!acquire_sem[slot]) acquire_sem[slot] = binary_semaphore();
    vk_wait_seq(slot_seq[slot]);
    extern void vk_rq_at(const char *where);
    extern const char *volatile g_rq_where;
    const char *was_at = g_rq_where;
    vk_rq_at("acquiring a swapchain image");
    VkResult r = sc_acquire(g_vk.dev, g_vk.swapchain, UINT64_MAX, acquire_sem[slot], VK_NULL_HANDLE, &cur_frame.image);
    vk_rq_at(was_at);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        recreate_swapchain();
        r = sc_acquire(g_vk.dev, g_vk.swapchain, UINT64_MAX, acquire_sem[slot], VK_NULL_HANDLE, &cur_frame.image);
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { LOG("[vk] acquire failed: %d\n", r); return false; }
    cur_frame.acquired = acquire_sem[slot];
    slot_seq[slot] = vk_pending_seq();
    VkCommandBuffer cb = vk_cmd();
    { extern float vk_frame_clear[4]; for (int i = 0; i < 4; i++) vk_frame_clear[i] = clear[i]; }  // (exec.c: the HUD-less copy)
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = g_vk.sc_views[cur_frame.image],
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                    .clearValue.color.float32 = {clear[0], clear[1], clear[2], clear[3]}};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    cur_frame.ok = true;
    return true;
}

// Passes of their own between vk_frame_begin and vk_frame_end (exec.c post passes): end the window image's
// rendering, and begin it again keeping what was drawn.
void vk_frame_suspend(void) {
    if (cur_frame.ok) vkCmdEndRendering(vk_cmd());
}
void vk_frame_resume(void) {
    if (!cur_frame.ok) return;
    VkCommandBuffer cb = vk_cmd();
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = g_vk.sc_views[cur_frame.image],
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
}

VkExtent2D vk_frame_extent(void) { return g_vk.sc_extent; }
void *vk_frame_cmd(void) { return (void *)vk_cmd(); }

static void save_window_image(VkCommandBuffer cb, VkSpan *out) {
    uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
    uint64_t bpp = g_vk.sc_format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
    *out = vk_readback((uint64_t)w * h * bpp);
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy rg = {.bufferOffset = out->off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out->buf, 1, &rg);
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

static bool g_repeat_present_active;
static float pq_to_nits(float v) {
    const float m1 = 0.1593017578125f, m2 = 78.84375f, c1 = 0.8359375f, c2 = 18.8515625f, c3 = 18.6875f;
    float p = powf(fmaxf(v, 0.0f), 1.0f / m2);
    float d = c2 - c3 * p;
    return d > 0.0f ? 10000.0f * powf(fmaxf(p - c1, 0.0f) / d, 1.0f / m1) : 10000.0f;
}
static uint8_t sdr_byte(float v) {
    v = fminf(fmaxf(v, 0.0f), 1.0f);
    float e = v <= 0.0031308f ? 12.92f * v : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
    return (uint8_t)lrintf(e * 255.0f);
}
static float f16_to_f32(uint16_t h) {
    uint32_t s = (uint32_t)(h & 0x8000u) << 16, e = (h >> 10) & 31u, m = h & 1023u;
    if (!e) { float d = (float)m * 5.9604644775390625e-8f; return s ? -d : d; }
    uint32_t f = e == 31u ? (s | 0x7F800000u | (m << 13)) : (s | ((e + 112u) << 23) | (m << 13));
    float r; memcpy(&r, &f, 4); return r;
}
static void hdr10_fp16_readback_to_sdr(uint8_t *px, uint64_t count) {
    const uint16_t *src = (const uint16_t *)px;
    for (uint64_t i = 0; i < count; i++) {
        float r = pq_to_nits(f16_to_f32(src[i * 4 + 0])) / 203.0f;
        float g = pq_to_nits(f16_to_f32(src[i * 4 + 1])) / 203.0f;
        float b = pq_to_nits(f16_to_f32(src[i * 4 + 2])) / 203.0f;
        px[i * 4 + 0] = sdr_byte(r);
        px[i * 4 + 1] = sdr_byte(g);
        px[i * 4 + 2] = sdr_byte(b);
        px[i * 4 + 3] = 255;
    }
}
static void hdr10_readback_to_sdr(uint8_t *px, uint64_t count) {
    uint32_t *packed = (uint32_t *)px;
    for (uint64_t i = 0; i < count; i++) {
        uint32_t w = packed[i];
        float r = pq_to_nits((w & 1023u) / 1023.0f);
        float g = pq_to_nits(((w >> 10) & 1023u) / 1023.0f);
        float b = pq_to_nits(((w >> 20) & 1023u) / 1023.0f);
        float rr = (1.660491f * r - 0.587641f * g - 0.072850f * b) / 203.0f;
        float gg = (-0.124550f * r + 1.132900f * g - 0.008349f * b) / 203.0f;
        float bb = (-0.018151f * r - 0.100579f * g + 1.118730f * b) / 203.0f;
        px[i * 4 + 0] = sdr_byte(rr);
        px[i * 4 + 1] = sdr_byte(gg);
        px[i * 4 + 2] = sdr_byte(bb);
        px[i * 4 + 3] = 255;
    }
}

// End rendering into the window image and present it. shot_path: also save the window image as PNG.
void vk_frame_end(const char *shot_path) {
    if (!cur_frame.ok) return;
    VkCommandBuffer cb = vk_cmd();
    vkCmdEndRendering(cb);
    // T252: present may recreate the swapchain. Readback dimensions/format belong to this image.
    uint32_t shot_w = g_vk.sc_extent.width, shot_h = g_vk.sc_extent.height;
    VkFormat shot_format = g_vk.sc_format;
    VkSpan shot = {0};
    extern bool diag_flicker_wanted(void);
    bool hash_it = diag_hash_wanted() || diag_flicker_wanted();  // [XCDE] T029: per-frame hash of the window image (+ T173 flicker check)
    if (shot_path || hash_it) save_window_image(cb, &shot);
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    uint32_t img = cur_frame.image;
    int ds = done_slot;
    done_slot = (done_slot + 1) % DONE_SEMS;
    if (!done_sem[ds]) done_sem[ds] = binary_semaphore();
    uint64_t seq = vk_pending_seq();
    vk_submit_extra(cur_frame.acquired, done_sem[ds], VK_NULL_HANDLE);
    if (!g_repeat_present_active) {
        extern void xcde_present_pace_wait(void);
        xcde_present_pace_wait();
    }
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &done_sem[ds],
                           .swapchainCount = 1, .pSwapchains = &g_vk.swapchain, .pImageIndices = &img};
    extern void vk_rq_at(const char *where);
    extern const char *volatile g_rq_where;
    const char *was_pr = g_rq_where;
    vk_rq_at("vkQueuePresentKHR");
    VkResult r = sc_present(g_vk.queue, &pi);
    vk_rq_at(was_pr);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) recreate_swapchain();
    cur_frame.ok = false;
    if (shot_path || hash_it) {
        vk_wait_seq(seq);
        uint32_t w = shot_w, h = shot_h;
        uint8_t *px = shot.ptr;
        if (shot_format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) {
            hdr10_readback_to_sdr(px, (uint64_t)w * h);
        } else if (shot_format == VK_FORMAT_R16G16B16A16_SFLOAT) {
            hdr10_fp16_readback_to_sdr(px, (uint64_t)w * h);
        } else {
            bool bgr = shot_format == VK_FORMAT_B8G8R8A8_UNORM || shot_format == VK_FORMAT_B8G8R8A8_SRGB;
            for (uint64_t i = 0; bgr && i < (uint64_t)w * h; i++) { uint8_t t = px[i * 4]; px[i * 4] = px[i * 4 + 2]; px[i * 4 + 2] = t; }
            for (uint64_t i = 0; i < (uint64_t)w * h; i++) px[i * 4 + 3] = 255;
        }
        if (diag_hash_wanted()) diag_frame_hash(diag_frame() + 1, px, w, h);
        { extern void diag_flicker_check(uint64_t, const uint8_t *, uint32_t, uint32_t, void (*)(const char *, const uint8_t *, uint32_t, uint32_t));
          if (diag_flicker_wanted()) diag_flicker_check(diag_frame() + 1, px, w, h, vk_save_png); }
        if (shot_path) vk_save_png(shot_path, px, w, h);
    }
}

void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    SDL_Surface *s = SDL_CreateSurfaceFrom((int)w, (int)h, SDL_PIXELFORMAT_ABGR8888, (void *)rgba, (int)w * 4);
    if (!s || !SDL_SavePNG(s, path)) LOG("[vk] saving %s failed: %s\n", path, SDL_GetError());
    else LOG("[vk] saved %s (%ux%u)\n", path, w, h);
    SDL_DestroySurface(s);
}

// ================================================================== game presentation (metal.m backend_present)
// Draws the game's image into the window with the widescreen crop, then the overlay menu.
extern void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8],
                            unsigned fsr_w, unsigned fsr_h);
void renderer_submit(void);
void renderer_set_scale(float sx, float sy);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);

static uint64_t frames, total_frames, g_frame_counter;
uint64_t renderer_present_count(void) { return total_frames; }

// Renderer frame numbers, before the corresponding present increments the counter.
static uint64_t hdr_input_pair_start = UINT64_MAX;
int vk_hdr_input_pair_mode(void) {
    if (total_frames == hdr_input_pair_start && hdr_input_pair_start != UINT64_MAX) return 1;
    if (hdr_input_pair_start != UINT64_MAX && total_frames == hdr_input_pair_start + 1) return 0;
    return -1;
}

uint64_t vk_frame_counter(void) { return g_frame_counter; }
static float g_shot_crop[4] = {0, 0, 1, 1};
static double last_fps_time;
static NvnTexture *g_last_presented;

// T265: the guest confirms a perspective camera before subsequent frames use reshaped targets.
static atomic_bool aspect_probe, aspect_camera_seen;
static _Atomic float aspect_for_render;

// [XCDE] GitHub #24: camera slot 0 is the field camera, but the character menus render their 3D previews into other
// slots (1..): with slot-0-only widening their 16:9 projection drew into the widened targets and the model was
// stretched horizontally. Every perspective camera is now widened; the guest aspect still decides (only a 16:9
// camera is widened, so cutscenes' 2.35:1 cameras and the portrait renders' 0.35:1 cameras stay original).
uint32_t vk_scene_aspect(uint32_t original, uint32_t camera) {
    float guest_aspect;
    memcpy(&guest_aspect, &original, sizeof guest_aspect);
    bool pers169 = fabsf(guest_aspect - 16.0f / 9.0f) < 0.01f;
    if (atomic_load(&aspect_probe) && !pers169) {
        // [XCDE] V9 diagnostic: a 16:9-aspect hook reached with an aspect that is not 16:9 (a cutscene or view camera) -
        // it is not widened. Logged when the (camera, aspect) pair changes, at most 60 times.
        static uint64_t last_key = ~0ull;
        static int logged;
        uint64_t key = ((uint64_t)camera << 32) | (uint32_t)lroundf(guest_aspect * 1000.0f);
        if (key != last_key && logged++ < 60) {
            last_key = key;
            LOG("[aspect-hook] camera slot %u with aspect %.4f is not widened (16:9 cameras only)\n", camera, guest_aspect);
        }
    }
    if (!pers169 || !atomic_load(&aspect_probe)) return original;
    extern bool xcde_movie_playing(void);
    if (xcde_movie_playing()) return original;
    if (camera != 0) {
        // One line per widened non-field camera, when it appears: verification of the #24 fix in last_game.log.
        static uint64_t last_wide_key = ~0ull;
        static int wide_logged;
        uint64_t key = (uint64_t)camera << 32 | (uint32_t)lroundf(guest_aspect * 1000.0f);
        if (key != last_wide_key && wide_logged++ < 60) {
            last_wide_key = key;
            LOG("[aspect-hook] widening camera slot %u (aspect %.4f, was slot-0-only)\n", camera, guest_aspect);
        }
    }
    atomic_store(&aspect_camera_seen, true);
    float aspect = atomic_load(&aspect_for_render);
    if (aspect > 0) memcpy(&original, &aspect, sizeof original);
    return original;
}

float vk_scene_aspect_ratio(void) {
    float a = atomic_load(&aspect_for_render);
    return a > 0.0f ? a : (16.0f / 9.0f);
}

const float *vk_shot_crop(void) { return g_shot_crop; }

void backend_present(NvnTexture *t);
void backend_represent(void) {
    if (g_last_presented) backend_present(g_last_presented);
    else SDL_Delay(16);
}

// [XCDE] diagnostics: XCDE_DUP_CHECK=1 - a 64x36 thumbnail of every presented game image (GPU blit + readback, read
// back 3 frames later), compared with the previous one: "[dup]" every 120 frames = how many frames repeated the last
// image exactly (cutscenes at FPS 60 that animate at 30 show every other frame repeated). Costs ~nothing, no stalls.
static void dup_check(TexBackend *b) {
    static int on = -1;
    if (on < 0) on = getenv("XCDE_DUP_CHECK") != NULL;
    if (!on || !b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    enum { W = 64, H = 36, N = 4 };
    static VkImage img; static VmaAllocation img_mem;
    static VkBuffer buf[N]; static VmaAllocation buf_mem[N]; static uint8_t *ptr[N]; static uint64_t seq[N];
    static uint8_t last[W * H * 4];
    static int slot, nframes, ndup, have_last;
    static char pat[121];
    VkCommandBuffer cb = vk_cmd();
    if (!img) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                                .extent = {W, H, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &img, &img_mem, NULL) != VK_SUCCESS) { on = 0; return; }
        vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
        for (int i = 0; i < N; i++) {
            VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = W * H * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            VmaAllocationCreateInfo bai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                           .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
            VmaAllocationInfo info;
            if (vmaCreateBuffer(g_vk.vma, &bi, &bai, &buf[i], &buf_mem[i], &info) != VK_SUCCESS) { on = 0; return; }
            ptr[i] = info.pMappedData;
        }
    }
    // the oldest slot: its copy has finished by now (or wait for it)
    int s = slot % N;
    if (seq[s]) {
        if (vk_completed_seq() < seq[s]) vk_wait_seq(seq[s]);
        vmaInvalidateAllocation(g_vk.vma, buf_mem[s], 0, VK_WHOLE_SIZE);
        if (have_last) {
            int d = 0;
            for (int i = 0; i < W * H * 4; i++) d += abs((int)ptr[s][i] - (int)last[i]);
            bool dup = d < W * H / 4;  // (mean difference < 1/16 level: noise-free repeat; the dithering of distant
            ndup += dup;               //  objects alone changes a few thumbnail texels)
            pat[nframes % 120] = d == 0 ? '=' : dup ? '-' : '.';
            { static long lo = -2, hi; if (lo == -2) { const char *e = getenv("XCDE_DUP_VALUES"); lo = e ? atol(e) : -1; hi = lo + 90; }
              if (lo >= 0 && nframes >= lo && nframes < hi) LOG("[dupv] %d %d\n", nframes, d); }
            if (++nframes % 120 == 0) { pat[120] = 0; LOG("[dup] %d of 120 frames repeated the previous image: %s\n", ndup, pat); ndup = 0; }
        }
        memcpy(last, ptr[s], sizeof last);
        have_last = 1;
    }
    vk_full_barrier(cb);
    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)b->width, (int32_t)(b->height * 55 / 100), 1}},  // (top 55 %: no dialogue box)
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {W, H, 1}}};
    vkCmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, H, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, buf[s], 1, &c);
    vk_full_barrier(cb);
    seq[s] = vk_pending_seq();
    slot++;
}

// [XCDE] T224 diagnostics: a video of real-time play without the capture stalls of XCDE_SHOTS (animation steps, frame
// pacing, flicker): every presented game image, scaled to 480x270 on the GPU and read back 3 frames later (no stall),
// appended to build/rec.raw (RGBA; XCDE_REC_SIZE, XCDE_REC_OUT) with each frame's number and present time (ns) in build/rec.txt.
// F10 starts / stops it (at most 1200 frames a recording, each one overwrites the last), or XCDE_REC=<from>:<to>
// (presented frames).
// [XCDE] T240 XCDE_REC_SCAN=<dir>[:<threshold=40>[:<block px=40>]]: the recorder's frames are not written but searched
// as they come (tools/media/flicker_scan.py in the game, for tours of hours): a block of the image that differs from both the
// frame k before and k after (k = 1, 2, 3, 4, 6, 8) much more than those two differ from each other - an area wrong for
// a few frames that comes back. Each hit is logged ("[flicker]") and saved as <dir>/flicker_<frame>.ppm (before, the
// frame, after side by side). Camera cuts don't count (before and after differ too).
enum { SCAN_RING = 17 };
static void scan_frame(const uint8_t *px, uint32_t W, uint32_t H, uint64_t fno) {
    static char dir[400];
    static float thr = 40;
    static uint32_t B = 40, bw, bh;
    static uint8_t *ring[SCAN_RING];
    static float *lum[SCAN_RING];
    static uint64_t num[SCAN_RING], n, last_hit;
    static int nhits;
    if (!bw) {
        const char *e = getenv("XCDE_REC_SCAN");
        const char *c = strchr(e[0] && e[1] == ':' ? e + 2 : e, ':');  // (past a drive letter: E:/...)
        snprintf(dir, sizeof dir, "%.*s", c ? (int)(c - e) : (int)strlen(e), e);
        if (c) { thr = strtof(c + 1, (char **)&c); if (*c == ':') B = (uint32_t)atoi(c + 1); }
        if (B < 8) B = 8;
        bw = W / B, bh = H / B;
        for (int i = 0; i < SCAN_RING; i++) ring[i] = malloc((size_t)W * H * 4), lum[i] = calloc(bw * bh, sizeof(float));
        LOG("[flicker] scanning %ux%u frames, %ux%u px blocks, threshold %.0f, hits in %s\n", W, H, B, B, thr, dir);
    }
    int s = (int)(n % SCAN_RING);
    memcpy(ring[s], px, (size_t)W * H * 4);
    num[s] = fno;
    float *L = lum[s];
    for (uint32_t by = 0; by < bh; by++)
        for (uint32_t bx = 0; bx < bw; bx++) {
            uint32_t sum = 0;
            for (uint32_t y = by * B; y < by * B + B; y += 2) {
                const uint8_t *p = px + ((size_t)y * W + bx * B) * 4;
                for (uint32_t x = 0; x < B; x += 2, p += 8) sum += p[0] * 77u + p[1] * 150u + p[2] * 29u;
            }
            L[by * bw + bx] = sum / 256.0f / ((B / 2) * (B / 2));
        }
    n++;
    if (n < SCAN_RING) return;
    // the frame 8 back (all its windows have their after frame now)
    static const int ks[] = {1, 2, 3, 4, 6, 8};
    uint64_t mi = n - 1 - 8;
    float best = 0;
    int bk = 0;
    uint32_t bb = 0;
    for (int ki = 0; ki < 6; ki++) {
        int k = ks[ki];
        const float *a = lum[(mi - k) % SCAN_RING], *m = lum[mi % SCAN_RING], *b = lum[(mi + k) % SCAN_RING];
        for (uint32_t i = 0; i < bw * bh; i++) {
            float da = fabsf(m[i] - a[i]), db = fabsf(m[i] - b[i]);
            float sc = (da < db ? da : db) - fabsf(a[i] - b[i]) * 2;
            if (sc > best) best = sc, bk = k, bb = i;
        }
    }
    uint64_t f = num[mi % SCAN_RING];
    if (best <= thr || (last_hit && f - last_hit <= 8)) return;
    last_hit = f;
    // tools/media/flicker_view.py's tests, so that only the hits worth a look are saved: "calm" - the whole before and after
    // images nearly the same (in fast action and flashes they match by chance: a fault there can't be told from an
    // effect); "back" - the block's pixels come back as they were (before and after alike pixel by pixel, the frame
    // unlike both). XCDE_REC_SCAN_ALL=1 saves every hit.
    const float *la = lum[(mi - bk) % SCAN_RING], *lb = lum[(mi + bk) % SCAN_RING];
    float calm = 0;
    for (uint32_t i = 0; i < bw * bh; i++) calm += fabsf(la[i] - lb[i]);
    calm /= bw * bh;
    const uint8_t *im[3] = {ring[(mi - bk) % SCAN_RING], ring[mi % SCAN_RING], ring[(mi + bk) % SCAN_RING]};
    double dab = 0, dma = 0, dmb = 0, mm = 0, ma = 0;
    for (uint32_t y = (bb / bw) * B; y < (bb / bw) * B + B; y++)
        for (uint32_t x = (bb % bw) * B; x < (bb % bw) * B + B; x++) {
            size_t o = ((size_t)y * W + x) * 4;
            int ya = im[0][o] * 77 + im[0][o + 1] * 150 + im[0][o + 2] * 29, ym = im[1][o] * 77 + im[1][o + 1] * 150 + im[1][o + 2] * 29,
                yb = im[2][o] * 77 + im[2][o + 1] * 150 + im[2][o + 2] * 29;
            dab += abs(ya - yb), dma += abs(ym - ya), dmb += abs(ym - yb), mm += ym, ma += ya + yb;
        }
    bool back = dab < 0.35 * (dma < dmb ? dma : dmb), dark = mm < ma / 2 - 20.0 * 256 * B * B;
    LOG("[flicker] frame %llu: block %u,%u (px %u,%u), %d-frame window, strength %.0f%s%s%s\n", (unsigned long long)f, bb % bw, bb / bw,
        (bb % bw) * B, (bb / bw) * B, bk, best, calm < 6 ? " calm" : "", back ? " back" : "", dark ? " dark" : "");
    static int all = -1;
    if (all < 0) all = getenv("XCDE_REC_SCAN_ALL") != NULL;
    if (!all && !(calm < 6 && back)) return;
    if (nhits++ >= 3000) return;
    char path[512];
    snprintf(path, sizeof path, "%s/flicker_%08llu.ppm", dir, (unsigned long long)f);
    FILE *fp = fopen(path, "wb");
    if (!fp) return;
    fprintf(fp, "P6\n%u %u\n255\n", W * 3, H);
    uint8_t *rowb = malloc((size_t)W * 9);
    for (uint32_t y = 0; y < H; y++) {
        for (int j = 0; j < 3; j++)
            for (uint32_t x = 0; x < W; x++) memcpy(rowb + ((size_t)j * W + x) * 3, im[j] + ((size_t)y * W + x) * 4, 3);
        fwrite(rowb, 1, (size_t)W * 9, fp);
    }
    free(rowb);
    fclose(fp);
}

static volatile int g_rec_key;  // (F10: 1 start, 2 stop)
void vk_rec_toggle(void) { g_rec_key = g_rec_key == 1 || g_rec_key == 3 ? 2 : 1; }
static void rec_frame(TexBackend *b) {
    static int on = -1;
    static long from, to;
    static int scan = -1;
    if (on < 0) { const char *e = getenv("XCDE_REC"); on = e && sscanf(e, "%ld:%ld", &from, &to) == 2 && to > from; if (!on) from = to = -1; on = 1; }
    if (scan < 0 && (scan = getenv("XCDE_REC_SCAN") != NULL) && from < 0) from = 0, to = 0x7fffffffL;
    if (g_rec_key == 1) { from = (long)total_frames; to = from + 1200; g_rec_key = 3; LOG("[rec] recording from frame %ld (F10 stops)\n", from); }
    if (g_rec_key == 2) { to = (long)total_frames; g_rec_key = 0; LOG("[rec] stopped at frame %ld\n", to); }
    if (!on || !b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    if (from < 0) return;
    enum { N = 4 };
    static uint32_t W = 0, H = 0;  // XCDE_REC_SIZE=<w>x<h> (default 480x270; 1280x720 for glitch hunting)
    if (!W) { const char *e = getenv("XCDE_REC_SIZE"); if (!e || sscanf(e, "%ux%u", &W, &H) != 2 || !W || !H) W = 480, H = 270; }
    static VkImage img; static VmaAllocation img_mem;
    static VkBuffer buf[N]; static VmaAllocation buf_mem[N]; static uint8_t *ptr[N]; static uint64_t seq[N], when[N], fno[N];
    static int slot;
    static FILE *raw, *txt;
    long f = (long)total_frames;
    VkCommandBuffer cb = vk_cmd();
    if (!img) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                                .extent = {W, H, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &img, &img_mem, NULL) != VK_SUCCESS) { on = 0; return; }
        vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
        for (int i = 0; i < N; i++) {
            VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = W * H * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            VmaAllocationCreateInfo bai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                           .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
            VmaAllocationInfo info;
            if (vmaCreateBuffer(g_vk.vma, &bi, &bai, &buf[i], &buf_mem[i], &info) != VK_SUCCESS) { on = 0; return; }
            ptr[i] = info.pMappedData;
        }
    }
    if (!scan && (long)total_frames == from && seq[slot % N] == 0) {  // (a new recording: new files)
        if (raw) fclose(raw);
        if (txt) fclose(txt);
        char rp[512], tp[512];  // XCDE_REC_OUT=<path without extension> (default build/rec): .raw and .txt
        const char *o = getenv("XCDE_REC_OUT");
        snprintf(rp, sizeof rp, "%s.raw", o ? o : "build/rec");
        snprintf(tp, sizeof tp, "%s.txt", o ? o : "build/rec");
        raw = fopen(rp, "wb");
        txt = fopen(tp, "w");
        if (!raw || !txt) { from = to = -1; return; }
    }
    if (!raw && !scan) return;
    int s = slot % N;
    if (seq[s]) {  // the oldest slot's copy: done by now (or wait for it), written out
        if (vk_completed_seq() < seq[s]) vk_wait_seq(seq[s]);
        vmaInvalidateAllocation(g_vk.vma, buf_mem[s], 0, VK_WHOLE_SIZE);
        if (scan) scan_frame(ptr[s], W, H, fno[s]);
        else fwrite(ptr[s], 1, W * H * 4, raw), fprintf(txt, "%llu %llu\n", (unsigned long long)fno[s], (unsigned long long)when[s]);
        seq[s] = 0;
    }
    if (f >= to && g_rec_key == 3) { g_rec_key = 0; LOG("[rec] 1200 frames recorded\n"); }
    if (f < from || f >= to) {
        if (f >= to && raw) { fflush(raw); fflush(txt); }
        return;
    }
    vk_full_barrier(cb);
    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)b->width, (int32_t)b->height, 1}},
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {W, H, 1}}};
    vkCmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, H, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, buf[s], 1, &c);
    vk_full_barrier(cb);
    seq[s] = vk_pending_seq();
    when[s] = plat_now_ns();
    fno[s] = (uint64_t)f;
    slot++;
}

// Local-only frame debugger. Re-present the cached cutout so ImGui stays
// responsive while the guest renderer waits at a frame boundary.
bool g_hud_debug_dump;
static void hud_debug_wait(const float black[4]) {
    if (menu_hud_debug_begin() || !menu_hud_debug_active()) return;
    extern bool g_debug_frame;
    extern void vk_present_redraw(VkCommandBuffer cb);
    diag_watchdog_set_paused(true);
    while (menu_hud_debug_active()) {
        bool capture;
        if (menu_hud_debug_advance(SDL_GetTicksNS(), &capture)) {
            if (capture) {
                g_debug_frame = g_hud_debug_dump = true;
                LOG("[hud debug] capturing frame %llu\n", (unsigned long long)total_frames);
            }
            break;
        }
        if (vk_frame_begin(black)) {
            vk_present_redraw(vk_cmd());
            vkq_drain();
            menu_render((void *)vk_cmd(), g_vk.sc_extent.width, g_vk.sc_extent.height);
            g_repeat_present_active = true;
            vk_frame_end(NULL);
            g_repeat_present_active = false;
        }
        SDL_Delay(8);
    }
    diag_watchdog_set_paused(false);
}

void backend_present(NvnTexture *t) {
    // T260: a repeat may consume only unused budget, never delay an already-late native frame.
    static uint64_t native_cycle_start;
    uint64_t native_now=SDL_GetTicksNS();
    if (!native_cycle_start || native_now-native_cycle_start>250000000ull) native_cycle_start=native_now;
    {   // [XCDE] T240 XCDE_TRACE_PRESENT=<from>:<to>: each presented frame's texture and the draws since the last present
        // (a frame shown out of order: was the image drawn that frame, or an older one presented again?)
        static long tf = -1, tt;
        static uint64_t last_draws;
        extern uint64_t vk_draws_total(void);
        if (tf < 0) { tf = 0; if (!getenv("XCDE_TRACE_PRESENT") || sscanf(getenv("XCDE_TRACE_PRESENT"), "%ld:%ld", &tf, &tt) != 2) tf = tt = 0; }
        uint64_t dn = vk_draws_total();
        if ((long)total_frames >= tf && (long)total_frames <= tt && tt)
            LOG("[present] frame %llu: texture %p (%ux%u), %llu draws since the last present\n", (unsigned long long)total_frames, (void *)t,
                t ? t->width : 0, t ? t->height : 0, (unsigned long long)(dn - last_draws));
        last_draws = dn;
        static uint64_t wa, wn;  // (XCDE_WATCH_MEM: the watched range's first words at each traced present)
        static int wi;
        if (!wi) { wi = 1; const char *e = getenv("XCDE_WATCH_MEM"); if (e) sscanf(e, "%llx:%llx", (unsigned long long *)&wa, (unsigned long long *)&wn); }
        if (wn && (long)total_frames >= tf && (long)total_frames <= tt && tt) {
            const float *w = (const float *)(uintptr_t)wa;
            LOG("[watchmem] present %llu: %g %g %g %g%c", (unsigned long long)total_frames, w[0], w[1], w[2], w[3], 10);
        }
    }
    {   // [XCDE] T240 test: XCDE_TEST_HITCH=<from>:<to>:<ms> - every presented frame in between takes <ms> longer (a hitch
        // without a pipeline wait: does the game's own response to a long frame darken hair as a build wait did?)
        static long hf = -1, ht, hms;
        if (hf < 0) { hf = 0; if (!getenv("XCDE_TEST_HITCH") || sscanf(getenv("XCDE_TEST_HITCH"), "%ld:%ld:%ld", &hf, &ht, &hms) != 3) hf = ht = 0; }
        if (ht && (long)total_frames >= hf && (long)total_frames <= ht) SDL_Delay((uint32_t)hms);
    }
    {   // [XCDE] T240: a loading frame waits for the shader / pipeline build work (exec.c vk_prewarm_hold)
        extern uint64_t vk_draws_total(void);
        extern void vk_prewarm_hold(uint64_t frame_draws);
        static uint64_t last;
        uint64_t dn = vk_draws_total();
        vk_prewarm_hold(dn - last);
        last = dn;
    }
    g_last_presented = t;
    TexBackend *b = vk_tex(t, true);
    b->presented = true;
    vk_end_pass();
    dup_check(b);
    rec_frame(b);
    {   // [XCDE] "[hitch]": a frame over 25 ms and twice the recent average since the last present - what the render worker waited for in it (draws
        // waiting for pipelines; pipelines made from the disk cache / linked from libraries / compiled whole, count +
        // time on the build threads; bytes uploaded). At most 300 lines a run; XCDE_LOG_HITCH=0: off.
        static int on = -1, n;
        static uint64_t last, prev[9];
        if (on < 0) { const char *e = getenv("XCDE_LOG_HITCH"); on = !(e && *e == '0'); }
        extern void vk_hitch_counters(uint64_t c[9]);
        uint64_t now = SDL_GetTicksNS(), c[9];
        vk_hitch_counters(c);
        static double avg = 16.7e6;  // (recent frame time: a hitch = over twice it, and over 25 ms)
        uint64_t dt = last ? now - last : 0;
        if (last && dt > 25000000 && dt > 1.35 * avg && total_frames > 300) {  // (XCDE_HITCH_SAMPLE=1: what the CPU did in it)
            extern void diag_hitch_sample(double ms);
            diag_hitch_sample(dt / 1e6);
        }
        if (on && last && dt > 25000000 && dt > 2 * avg && n < 300 && total_frames > 300) {
            n++;
            LOG("[hitch] frame %llu: %.1f ms | draws waited %.1f ms (%llu) | pipelines cached %llu (%.1f ms) linked %llu (%.1f ms) whole %llu (%.1f ms) | upload %.1f MB\n",
                (unsigned long long)total_frames, (now - last) / 1e6, (c[0] - prev[0]) / 1e6, (unsigned long long)(c[1] - prev[1]),
                (unsigned long long)(c[3] - prev[3]), (c[2] - prev[2]) / 1e6, (unsigned long long)(c[5] - prev[5]), (c[4] - prev[4]) / 1e6,
                (unsigned long long)(c[7] - prev[7]), (c[6] - prev[6]) / 1e6, (c[8] - prev[8]) / 1048576.0);
        }
        if (dt && dt < 200000000) avg = avg * 0.95 + dt * 0.05;
        last = now;
        memcpy(prev, c, sizeof prev);
    }
    static const float black[4] = {0, 0, 0, 1};
    uint64_t t0 = SDL_GetTicksNS();
    // [XCDE] perf: a hidden deterministic run (tests) only draws into the window when that frame is captured or hashed.
    // Windows composes even a hidden window's presents at the monitor's refresh: every test run was capped at exactly
    // 60 fps wall-clock (measured: 145-150 fps in light scenes without the present, frame 6400 vs 3022 after 58 s).
    static int headless = -1;
    if (headless < 0) headless = getenv("LARECOMP_HIDDEN") && diag_deterministic() && !getenv("XCDE_PRESENT_ALWAYS");
    static long win_shot = -1;
    if (win_shot < 0) win_shot = getenv("LARECOMP_WINDOW_SHOT") ? atol(getenv("LARECOMP_WINDOW_SHOT")) : 0;
    bool shot = win_shot && (long)total_frames + 1 == win_shot;
    { extern void xcde_graphics_debug_frame(uint64_t); xcde_graphics_debug_frame(total_frames + 1); }  // [XCDE] XCDE_GRAPHICS_LIVE
    const char *xshot = diag_shot_path(total_frames + 1);
    int pair_mode = vk_hdr_input_pair_mode();
    char pair_shot[128];
    if (pair_mode >= 0) {
        snprintf(pair_shot, sizeof pair_shot, "build/float_input_%llu_%s_%s.png",
                 (unsigned long long)total_frames, g_vk.hdr_output ? "hdr" : "sdr",
                 pair_mode ? "fp16" : "packed");
        xshot = pair_shot;
    }
    extern bool diag_flicker_wanted(void);
    bool want_window = !headless || shot || xshot || diag_hash_wanted() || diag_flicker_wanted();
    bool have = want_window && vk_frame_begin(black);
    uint64_t nd = SDL_GetTicksNS() - t0;
    if (nd > 30000000) {
        static int warned;
        if (warned++ < 20) LOG("[vk] acquire blocked %llums\n", (unsigned long long)(nd / 1000000));
    }
    double vx = 0, vy = 0, vw = 0, vh = 0;  // the game image's placement in the window
    float crop[4] = {0, 0, 1, 1};           // uv origin and size
    bool aspect_changed = false;
    unsigned fsr_w = 0, fsr_h = 0;
    static unsigned previous_fsr_w, previous_fsr_h;
    if (have || !want_window) {  // (headless frames still advance the scale state as a presented one would)
        double dw = g_vk.sc_extent.width, dh = g_vk.sc_extent.height;
        double ratio = dw / dh;
        bool probe = g_settings.aspect == ASPECT_UNLOCKED && ratio >= 4.0 / 3.0 - 0.005 &&
                     ratio <= 48.0 / 9.0 + 0.005 && fabs(ratio / (16.0 / 9.0) - 1.0) > 0.005 &&
                     !getenv("LARECOMP_NO_SCALE");
        bool was_probing = atomic_load(&aspect_probe);
        // [XCDE] V9: the main camera is not updated on every frame in the character menus, the map and similar screens, so
        // "camera seen this frame" flipped true/false from one frame to the next. Each flip switched the render targets
        // between the window's shape and 16:9 (reallocating them: strong flicker, purple frames) and reset the temporal
        // history. The decision is now held for SCENE_HOLD_NS after the last frame the camera was seen; a movie or a
        // window that is no longer a widened shape release it at once.
        static uint64_t scene_seen_ns;
        const uint64_t SCENE_HOLD_NS = 1500000000ull;
        extern bool xcde_movie_playing(void);
        uint64_t tnow = SDL_GetTicksNS();
        bool cam_seen = atomic_exchange(&aspect_camera_seen, false);
        if (cam_seen) scene_seen_ns = tnow;
        bool movie = xcde_movie_playing();
        if (movie || !(probe || was_probing)) scene_seen_ns = 0;
        bool scene = (probe || was_probing) && (cam_seen || (scene_seen_ns && tnow - scene_seen_ns < SCENE_HOLD_NS));
        {   // [XCDE] V9: why the image is (not) widened, logged whenever it changes (last_game.log, "[aspect-state]")
            static int dbg_key = -1;
            int key = (probe ? 1 : 0) | (scene ? 2 : 0) | (movie ? 4 : 0) | (g_settings.aspect == ASPECT_UNLOCKED ? 8 : 0);
            if (key != dbg_key) {
                dbg_key = key;
                LOG("[aspect-state] setting=%s probe=%d scene=%d movie=%d window=%.0fx%.0f (probe needs setting=unlocked and 4:3..48:9)\n",
                    g_settings.aspect == ASPECT_UNLOCKED ? "unlocked" : "original", probe, scene, movie, dw, dh);
            }
        }
        float old_aspect = atomic_load(&aspect_for_render);
        OutScale os;
        output_scale(dw, dh, probe && scene, SDL_GetTicksNS() / 1e9, vk_native_gpu_ms(), &os);
        double sx = os.sx, sy = os.sy, shape = os.shape;
        vx = os.vx, vy = os.vy, vw = os.vw, vh = os.vh;
        fsr_w = os.fsr_w;
        fsr_h = os.fsr_h;
        float next_aspect = probe && scene && shape != 1.0 ? (float)(shape * (16.0 / 9.0)) : 0;
        aspect_changed = old_aspect != next_aspect;
        if (aspect_changed) {
            // This image was rendered before the next scale took effect. Use its previous shape
            // for both the fixed FSR target and the presentation rectangle.
            if (fsr_w && previous_fsr_w) {
                fsr_w = previous_fsr_w;
                fsr_h = previous_fsr_h;
            }
            double rendered_aspect = old_aspect > 0 ? old_aspect : 16.0 / 9.0;
            vw = fmin(dw, dh * rendered_aspect);
            vh = vw / rendered_aspect;
            vx = (dw - vw) * 0.5;
            vy = (dh - vh) * 0.5;
            LOG("[aspect] next scene aspect %.4f (0 = original)\n", next_aspect);
        }
        previous_fsr_w = os.fsr_w;
        previous_fsr_h = os.fsr_h;
        renderer_set_scale((float)sx, (float)sy);
        if (aspect_changed) atomic_store(&aspect_for_render, next_aspect);
        if (probe != was_probing) atomic_store(&aspect_probe, probe);
        memcpy(g_shot_crop, crop, sizeof crop);
    }
    if (have) {
        VkCommandBuffer cb = vk_cmd();
        float pv[8] = {renderer_origin_lower_left() ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
        {   // [XCDE] V9: the game image is never stretched to a rectangle of another shape. When the window changes (resize,
            // another monitor) the targets are re-created one frame later than the placement is decided; for those frames
            // the image is fitted by its own aspect (bars) instead of filling the window.
            double ia = b && b->height ? (double)b->width / (double)b->height : 0.0;
            if (ia > 0.0 && vw > 0.0 && vh > 0.0 && fabs((vw / vh) / ia - 1.0) > 0.02) {
                static int fit_logged;
                if (!aspect_changed && fit_logged++ < 20)
                    LOG("[aspect-fit] presented image %ux%u does not match the placement %.0fx%.0f: fitted with bars\n",
                        (unsigned)b->width, (unsigned)b->height, vw, vh);
                double fw = fmin(vw, vh * ia), fh = fw / ia;
                vx += (vw - fw) * 0.5;
                vy += (vh - fh) * 0.5;
                vw = fw;
                vh = fh;
            }
        }
        vk_present_draw(cb, b, (float)vx, (float)vy, (float)vw, (float)vh, pv, fsr_w, fsr_h);
        static long menu_at = -1;
        if (menu_at < 0) menu_at = getenv("LARECOMP_MENU_AT") ? atol(getenv("LARECOMP_MENU_AT")) : 0;
        if (menu_at && (long)total_frames + 1 == menu_at) { extern void menu_test_open(void); menu_test_open(); }
        if (b) menu_frame_info(b->width, b->height);  // [XCDE] GitHub #39: the game image size, for the overlay
        menu_fps_tick(SDL_GetTicksNS()); // once per native frame, outside repeat/FG paths
        vkq_drain();  // [XCDE] ImGui records directly into this command buffer
        vk_gp_mark(cb, "post: imgui");
        menu_render((void *)cb, g_vk.sc_extent.width, g_vk.sc_extent.height);
        vk_gp_mark(cb, "(frame end)");
        vk_frame_end(shot && pair_mode < 0 ? "build/window.png" : xshot);
        {   // XCDE_PRESENT_STATS=1: game frame intervals (first present of each), every 120 frames
            static int on = -1;
            if (on < 0) on = getenv("XCDE_PRESENT_STATS") != NULL;
            static uint64_t lastp, mn = ~0ull, mx, sum, cnt, n17, n33, n50;
            uint64_t now = SDL_GetTicksNS();
            if (on && lastp) {
                uint64_t d = now - lastp;
                if (d < mn) mn = d;
                if (d > mx) mx = d;
                sum += d; cnt++;
                n17 += d < 25000000; n33 += d >= 25000000 && d < 41700000; n50 += d >= 41700000;
                if (cnt == 120) {
                    LOG("[present] 120 frames: min %.1f avg %.1f max %.1f ms | <25 ms %llu, 25-42 %llu, >42 %llu\n", mn / 1e6, sum / 1e6 / cnt,
                        mx / 1e6, (unsigned long long)n17, (unsigned long long)n33, (unsigned long long)n50);
                    mn = ~0ull; mx = sum = cnt = n17 = n33 = n50 = 0;
                }
            }
            lastp = now;
        }
        for (int k = repeat_presents(); k > 1; k--) {
            if (!xcde_repeat_has_budget(native_cycle_start, SDL_GetTicksNS(), xcde_present_fps(), vk_display_hz())) break;  // (see repeat_presents)
            extern void vk_present_redraw(VkCommandBuffer cb);
            if (!vk_frame_begin(black)) break;
            vk_present_redraw(vk_cmd());
            vkq_drain();
            menu_render((void *)vk_cmd(), g_vk.sc_extent.width, g_vk.sc_extent.height);
            g_repeat_present_active = true;
            vk_frame_end(NULL);
            g_repeat_present_active = false;
        }
        extern void vk_gmem_check(uint64_t frame);
        vk_gmem_check(total_frames + 1);
        if (shot && getenv("LARECOMP_EXIT_AFTER_SHOT")) { fflush(stderr); _exit(0); }
    } else {
        renderer_submit();
    }
    {   // [XCDE] post-present per-frame maintenance (prewarm drain, incremental pipeline eviction/reap)
        extern void vk_frame_maintenance(void);
        vk_frame_maintenance();
    }
    extern void vk_prof_frame(uint64_t frame, uint64_t present_ns);
    // Complete all presents of the old frame before changing its output encoding.
    bool hdr_requested = g_settings.hdr_enabled && !getenv("XCDE_PRECOMPILING");
    bool previous_hdr_output = g_vk.hdr_output;
    if (hdr_requested != g_vk.hdr_requested) {
        g_vk.hdr_requested = hdr_requested;
        recreate_swapchain();
    } else if (g_vk.hdr_output) {
        vk_hdr_apply_metadata();
    }
    if (aspect_changed || previous_hdr_output != g_vk.hdr_output) tmp_reset_history();
    vk_prof_frame(total_frames, SDL_GetTicksNS() - t0);
    xcde_native_interval(total_frames,SDL_GetTicksNS(),g_vk.props.deviceName,g_vk.props.driverVersion,xshot!=NULL || shot);
    vk_metrics_frame(total_frames, SDL_GetTicksNS(), SDL_GetTicksNS()-t0);
    native_cycle_start=SDL_GetTicksNS();
    frames++;
    total_frames++;
    extern void xcde_foliage_replay_presented(uint64_t frame);
    xcde_foliage_replay_presented(total_frames);
    g_frame_counter++;
    extern void vk_prompt_poll(void);
    vk_prompt_poll();  // [XCDE] GitHub #366: dynamic button prompts based on active input device
    diag_frame_tick(total_frames);
    extern void vk_pace_frame(void);
    vk_pace_frame();  // (exec.c: the game's 30 fps mode when frames don't fit 60)
    extern void input_frame(uint64_t frame);
    input_frame(total_frames);
    static long slow_ms = -1;
    if (slow_ms < 0) slow_ms = getenv("LARECOMP_SLOW_FRAME_MS") ? atol(getenv("LARECOMP_SLOW_FRAME_MS")) : 0;
    static long slow_until = -1;  // LARECOMP_SLOW_FRAME_UNTIL=<frame>: the stall ends there (frame pacing recovery tests)
    if (slow_until < 0) slow_until = getenv("LARECOMP_SLOW_FRAME_UNTIL") ? atol(getenv("LARECOMP_SLOW_FRAME_UNTIL")) : 0;
    if (slow_ms > 0 && total_frames > 2600 && (!slow_until || (long)total_frames < slow_until)) SDL_Delay((Uint32)slow_ms);
    extern void fnprof_frame(uint64_t frame);
    fnprof_frame(total_frames);
    extern void vk_level_change_check(void);
    vk_level_change_check();
    {   // [XCDE] the game's temporal AA, live: off for xcde.ini taa = 0 and while a temporal upscaler does the AA
        extern bool tmp_jitter_active(void);
        extern void xcde_graphics_taa_off(bool off);
        xcde_graphics_taa_off(g_settings.taa_off || tmp_jitter_active());
    }
    static long shot_every = -1;
    if (shot_every < 0) { const char *e = getenv("LARECOMP_SCREENSHOT_EVERY"); shot_every = e ? atol(e) : 0; }
    extern bool g_debug_frame;
    static long debug_at = -1;
    if (debug_at < 0) { const char *e = getenv("LARECOMP_DEBUG_FRAME"); debug_at = e ? atol(e) : 0; }
    extern volatile int g_debug_frame_request;
    if (g_debug_frame_request) {
        g_debug_frame_request = 0;
        const char *pair = getenv("XCDE_HDR_FLOAT_INPUT_AB");
        if (pair && atoi(pair) != 0) {
            extern volatile int g_hdr_raw_frame_request;
            g_hdr_raw_frame_request = 0;
            if (vk_hdr_input_pair_mode() < 0 &&
                (hdr_input_pair_start == UINT64_MAX || total_frames > hdr_input_pair_start + 1)) {
                hdr_input_pair_start = total_frames + 1;
                LOG("[float-input A/B] queued consecutive frames %llu (FP16), %llu (packed)\n",
                    (unsigned long long)hdr_input_pair_start,
                    (unsigned long long)(hdr_input_pair_start + 1));
            }
        } else debug_at = (long)total_frames + 1;
    }
    if (pair_mode != vk_hdr_input_pair_mode()) {
        extern void vk_hdr_input_refresh_format(void);
        vk_hdr_input_refresh_format();
    }
    // LARECOMP_DEBUG_FRAMES=<n> (with LARECOMP_DEBUG_FRAME / F9): dump n consecutive frames (build/pass_<frame>_NNN.png)
    static long debug_n = -1;
    if (debug_n < 0) { const char *e = getenv("LARECOMP_DEBUG_FRAMES"); debug_n = e && atol(e) > 1 ? atol(e) : 1; }
    g_hud_debug_dump = false;
    g_debug_frame = debug_at && total_frames >= (uint64_t)debug_at && total_frames < (uint64_t)debug_at + (uint64_t)debug_n;
    {   // LARECOMP_GPUPROF_AT=<frame>[,<frame>...]: GPU time per pass of those frames ("[gpuprof]" in the log)
        extern bool g_gpuprof_frame;
        extern void vk_gpuprof_report(uint64_t frame);
        if (g_gpuprof_frame) { g_gpuprof_frame = false; vk_gpuprof_report(total_frames - 1); }
        extern volatile int g_gpuprof_request;  // F12 hotkey (hle/input.c): profile the next frame
        if (g_gpuprof_request) {
            g_gpuprof_request = 0;
            g_gpuprof_frame = true;
            LOG("[gpuprof] F12: profiling frame %llu\n", (unsigned long long)total_frames);
        }
        const char *e = getenv("LARECOMP_GPUPROF_AT");
        for (const char *p = e; p && *p;) {
            long at = strtol(p, (char **)&p, 10);
            if (at == (long)total_frames) { g_gpuprof_frame = true; break; }
            if (*p == ',') p++; else break;
        }
        {   // [GPUPROF-SLOW] XCDE_GPUPROF_SLOW=1: after 4 frames over 1 s in a row, the next frames (at most 4 a run) are profiled as above
            static int on = -1, done, run;
            static double prev_t;
            if (on < 0) on = getenv("XCDE_GPUPROF_SLOW") != NULL;
            double t = SDL_GetTicks() / 1000.0;
            if (prev_t > 0 && t - prev_t > 1.0) run++; else run = 0;  // (loading hitches are single frames: it waits for 4 slow frames in a row)
            if (on && run >= 4 && done < 4 && !g_gpuprof_frame) { done++; g_gpuprof_frame = true; }
            prev_t = t;
        }
    }
    if (g_debug_frame) LOG("===== debug frame %llu =====\n", (unsigned long long)total_frames);
    {   // LARECOMP_SHOT_AT=<frame>,<frame>,... (ascending): the game image at those frames -> build/frames/frame_N.png
        static const char *next;
        static int init;
        if (!init) { init = 1; next = getenv("LARECOMP_SHOT_AT"); if (next) mkdir("build/frames", 0755); }
        while (next && *next) {
            long at = strtol(next, (char **)&next, 10);
            if ((long)total_frames < at) { while (next > getenv("LARECOMP_SHOT_AT") && next[-1] != ',') next--; break; }
            if ((long)total_frames == at) {
                char path[256];
                snprintf(path, sizeof path, "build/frames/frame_%05llu.png", (unsigned long long)total_frames);
                renderer_save_texture_tex(b, path);
            }
            if (*next == ',') next++;
        }
    }
    static long shot_from = -1;
    if (shot_from < 0) { const char *e = getenv("LARECOMP_SCREENSHOT_FROM"); shot_from = e ? atol(e) : 0; }
    if (shot_every && total_frames % shot_every == 0 && (long)total_frames >= shot_from) {
        char path[256];
        if (shot_from) mkdir("build/frames", 0755);
        snprintf(path, sizeof path, shot_from ? "build/frames/frame_%05llu.png" : "build/frame_%05llu.png",
                 (unsigned long long)total_frames);
        renderer_save_texture_tex(b, path);
        // a series (SCREENSHOT_FROM) runs on until LARECOMP_WINDOW_SHOT exits
        if (getenv("LARECOMP_EXIT_AFTER_SHOT") && !shot_from) { fflush(stderr); _exit(0); }
    }
    {   // [XCDE] user screenshot hotkey (default F12 -> screenshots/xcde_YYYYMMDD_HHMMSS.png)
        extern bool vk_consume_user_screenshot(void);
        if (vk_consume_user_screenshot()) {
            extern void menu_toast(const char *msg);
            mkdir("screenshots", 0755);
            time_t now_t = time(NULL);
            struct tm tm_buf;
#ifdef _WIN32
            localtime_s(&tm_buf, &now_t);
#else
            localtime_r(&now_t, &tm_buf);
#endif
            static time_t last_sec;
            static int seq;
            if (now_t == last_sec) seq++; else { last_sec = now_t; seq = 0; }
            char path[256], stamp[32];
            strftime(stamp, sizeof stamp, "%Y%m%d_%H%M%S", &tm_buf);
            if (seq) snprintf(path, sizeof path, "screenshots/xcde_%s_%d.png", stamp, seq);
            else snprintf(path, sizeof path, "screenshots/xcde_%s.png", stamp);
            renderer_save_texture_tex(b, path);
            char note[300];
            snprintf(note, sizeof note, g_settings.ui_lang ? "Screenshot saved: %s" : "Captura guardada: %s", path);
            menu_toast(note);
        }
    }
    double now = SDL_GetTicks() / 1000.0;
    static double fps_iv = -1, prev_present, max_gap;
    if (fps_iv < 0) fps_iv = getenv("LARECOMP_FPS_INTERVAL") ? atof(getenv("LARECOMP_FPS_INTERVAL")) : 2.0;
    if (prev_present > 0 && now - prev_present > max_gap) max_gap = now - prev_present;
    prev_present = now;
    if (now - last_fps_time >= fps_iv) {
        if (last_fps_time > 0)
            LOG("[vk] t=%.1f frame %llu %.1f fps max %.0fms (%s)\n", now, (unsigned long long)total_frames,
                frames / (now - last_fps_time), max_gap * 1000.0, renderer_stats());
        if (g_settings.show_fps && last_fps_time > 0 && window) {  // [XCDE] launcher option: frame rate in the title bar
            char title[128];
            snprintf(title, sizeof title, "Xenoblade Chronicles: Definitive Edition (Recomp) - %.0f fps", frames / (now - last_fps_time));
            SDL_SetWindowTitle(window, title);
        }
        {   // [XCDE] the pipeline cache is also written every 2 minutes, not only at a clean exit: a crash or a killed
            // process used to lose every pipeline built in the session (the next start compiled them all again)
            // [XCDE] on a thread of its own, and only when pipelines were made since: serializing + writing the 100+ MB
            // cache on the render thread was a ~100 ms freeze every 2 minutes (user: "it still stutters"; [hitch] log
            // with nothing else in those frames)
            static double last_pc_save;
            static uint64_t made_at_save;
            if (!last_pc_save) last_pc_save = now;
            if (now - last_pc_save >= 120) {
                last_pc_save = now;
                extern void vk_hitch_counters(uint64_t c[9]);
                uint64_t c[9];
                vk_hitch_counters(c);
                uint64_t made = c[3] + c[5] + c[7];
                if (made != made_at_save) { made_at_save = made; vk_pipeline_cache_save_async(); }
            }
        }
        max_gap = 0;
        frames = 0;
        last_fps_time = now;
    }
    hud_debug_wait(black);
}

// ================================================================== UI thread
void vk_exec_init(void);
void vk_shaders_init(void);

// exit() from any thread: let the GPU finish, keep the pipeline cache, then end the process without the DLL
// teardown (driver / validation-layer threads can stall it for minutes while the game's threads still run).
// [XCDE] GitHub #216: this is the only exit path, and it MUST stay registered before anything else that atexit()s
// (handlers run in reverse order of registration, so this one runs last and the game's threads are still rendering
// frames when it starts). Do not register a handler that unloads a vendor SDK (Streamline/DLSS, NGX): dlss.cpp used to
// atexit its shutdown, which then ran before this one and released the plugins while the render thread was inside
// dlss_evaluate -- an execute fault in the unloaded code (tests/unit/test_vk_source_contracts.py pins this).
// [XCDE] GitHub #265: if the GPU or render worker is wedged (e.g. hung inside vkQueuePresentKHR), vkq_drain /
// sc_wait_idle would block forever and prevent window close from ever reaching plat_terminate(). Bound the wait.
static void *exit_watchdog_thread(void *p) {
    (void)p;
    SDL_Delay(3000);
    fflush(stdout);
    fflush(stderr);
#if defined(_WIN32) || defined(__linux__)
    plat_terminate();
#endif
    return NULL;
}

static void quick_exit_handler(void) {
    static int trace = -1;
    if (trace < 0) trace = getenv("LARECOMP_VK_TRACE") != NULL;
    extern bool backend_is_stalled(void);
    if (g_vk.dev && !backend_is_stalled()) {
        pthread_t wt;
        if (!pthread_create(&wt, NULL, exit_watchdog_thread, NULL)) pthread_detach(wt);
        if (trace) LOG("[vk] exit: waiting for the GPU\n");
        vkq_drain();
        sc_wait_idle(g_vk.dev);
        if (trace) LOG("[vk] exit: saving the pipeline cache\n");
        for (int i = 0; i < 500 && atomic_load(&pc_saving); i++) SDL_Delay(10);  // (a periodic save still writing)
        vk_pipeline_cache_save();
    } else if (g_vk.dev) {
        LOG("[vk] exit: render worker stalled, terminating immediately\n");
    }
    if (trace) LOG("[vk] exit: terminating\n");
    fflush(stdout);
    fflush(stderr);
#if defined(_WIN32) || defined(__linux__)
    plat_terminate();
#endif
}

// [XCDE] Pick the native 1:1 physical-pixel fullscreen display mode (avoiding scaled logical modes from
// SDL_GetDesktopDisplayMode on HiDPI / Wayland fractional scaling, which would make exclusive fullscreen blurry).
const SDL_DisplayMode *xcde_pick_exclusive_mode(SDL_Window *win, SDL_DisplayMode *out) {
    if (!win || !out) return NULL;
    SDL_DisplayID did = SDL_GetDisplayForWindow(win);
    if (!did) return NULL;
    const SDL_DisplayMode *desk = SDL_GetDesktopDisplayMode(did);
    int n = 0;
    SDL_DisplayMode **modes = SDL_GetFullscreenDisplayModes(did, &n);
    const SDL_DisplayMode *best = NULL;
    int64_t best_area = -1;
    bool best_1x = false;
    float best_hz = -1.0f;
    for (int i = 0; modes && i < n; i++) {
        const SDL_DisplayMode *m = modes[i];
        if (!m) continue;
        float pd = m->pixel_density > 0.0f ? m->pixel_density : 1.0f;
        int64_t pw = (int64_t)llroundf(m->w * pd);
        int64_t ph = (int64_t)llroundf(m->h * pd);
        int64_t area = pw * ph;
        bool is_1x = fabsf(pd - 1.0f) < 0.01f;
        bool better = false;
        if (area > best_area) better = true;
        else if (area == best_area && is_1x != best_1x) better = is_1x;
        else if (area == best_area && is_1x == best_1x && m->refresh_rate > best_hz) better = true;
        if (better) { best = m; best_area = area; best_1x = is_1x; best_hz = m->refresh_rate; }
    }
    if (best) {
        *out = *best;
        SDL_free(modes);
        LOG("[window] exclusive fullscreen mode: %dx%d (density %.2f) @ %.2f Hz\n",
            out->w, out->h, out->pixel_density, out->refresh_rate);
        return out;
    }
    SDL_free(modes);
    if (desk) { *out = *desk; return out; }
    return NULL;
}

void ui_window_init(void) {
    if (window) return;
    atexit(quick_exit_handler);
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    settings_load();
    rt_window_icon_hints();
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) FATAL("SDL_Init: %s\n", SDL_GetError());
    int win_w = g_window_w, win_h = g_window_h;  // [XCDE] xcde.ini
    if (getenv("LARECOMP_WINDOW")) sscanf(getenv("LARECOMP_WINDOW"), "%dx%d", &win_w, &win_h);
    SDL_WindowFlags wflags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (getenv("LARECOMP_HIDDEN")) wflags |= SDL_WINDOW_HIDDEN;
    {   // scripted test runs (user input ignored: runtime/hle/input.c input_user_blocked) open without taking the
        // keyboard focus from whatever the player is doing
        const char *v = getenv("LARECOMP_NO_USER_INPUT");
        bool scripted = v ? atoi(v) != 0 : (getenv("LARECOMP_INPUT") || getenv("LARECOMP_DOORJUMP_TEST") || getenv("LARECOMP_PLACE") ||
                                            getenv("LARECOMP_HOST_INPUT") || getenv("LARECOMP_BIND_TEST"));
        if (scripted) SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
    }
    if (!getenv("XCDE_PRECOMPILING")) menu_preload_skin();  // (the shader precompile's hidden window has no menu)
    window = SDL_CreateWindow("Xenoblade Chronicles: Definitive Edition (Recomp)", win_w, win_h, wflags);
    if (!window) FATAL("SDL_CreateWindow: %s\n", SDL_GetError());
    rt_window_icon(window);
    // [XCDE] preferred monitor placement
    if (g_settings.display_index >= 0 && !getenv("LARECOMP_HIDDEN")) {
        int ndisp = 0;
        SDL_DisplayID *disps = SDL_GetDisplays(&ndisp);
        if (disps && g_settings.display_index < ndisp) {
            SDL_Rect r;
            if (SDL_GetDisplayBounds(disps[g_settings.display_index], &r)) {
                int x = r.x + (r.w - win_w) / 2, y = r.y + (r.h - win_h) / 2;
                SDL_SetWindowPosition(window, x, y);
            }
        }
        SDL_free(disps);
    }
    // the Fullscreen setting applies from the start screen on (not only once the game runs); test windows stay windows
    // [XCDE] Steam Deck Game Mode (gamescope): a window there is only ever scaled to fit the screen, so the default
    // 1280x720 one showed as 16:9 with bars on the Deck's 16:10 panel. Under gamescope the game always goes fullscreen
    // (its output size: 1280x800 on the Deck, which "Automatic" aspect then fills), without changing the saved setting
    // that Desktop Mode shares. XCDE_GAMESCOPE_FULLSCREEN=0 keeps the window.
    bool gamescope_fs = false;
#ifdef __linux__
    {
        const char *e = getenv("XCDE_GAMESCOPE_FULLSCREEN");
        gamescope_fs = getenv("GAMESCOPE_WAYLAND_DISPLAY") && !(e && *e == '0');
    }
#endif
    // [XCDE] T279: RecompLauncher's Big Picture mode (a controller on the couch): Play there sets
    // RECOMPLAUNCHER_MODE=bigpicture, and the game opens fullscreen the same way, the saved setting untouched, so the
    // desktop keeps the player's window.
    const char *rl_mode = getenv("RECOMPLAUNCHER_MODE");
    bool bigpicture_fs = rl_mode && !strcmp(rl_mode, "bigpicture");
    bool forced_fs = gamescope_fs || bigpicture_fs;
    if ((g_settings.fullscreen || forced_fs) && !getenv("LARECOMP_WINDOW") && !getenv("LARECOMP_HIDDEN")) {
        if (gamescope_fs && !g_settings.fullscreen) LOG("[window] gamescope session: fullscreen\n");
        if (bigpicture_fs && !g_settings.fullscreen) LOG("[window] RecompLauncher Big Picture: fullscreen\n");
        if (g_settings.fullscreen_mode == FULLSCREEN_EXCLUSIVE) {
            SDL_DisplayMode dm;
            SDL_SetWindowFullscreenMode(window, xcde_pick_exclusive_mode(window, &dm));
        } else {
            SDL_SetWindowFullscreenMode(window, NULL);
        }
        SDL_SetWindowFullscreen(window, true);
    }
    bool precompiling = getenv("XCDE_PRECOMPILING") != NULL;
    if (precompiling) {
        g_precompile_target_w = win_w > 0 ? (uint32_t)win_w : 1280u;
        g_precompile_target_h = win_h > 0 ? (uint32_t)win_h : 720u;
        if ((g_settings.fullscreen || forced_fs) && !getenv("LARECOMP_WINDOW")) {
            SDL_DisplayID disp = 0;
            if (g_settings.display_index >= 0) {
                int ndisp = 0;
                SDL_DisplayID *disps = SDL_GetDisplays(&ndisp);
                if (disps && g_settings.display_index < ndisp) disp = disps[g_settings.display_index];
                SDL_free(disps);
            }
            if (!disp) disp = SDL_GetDisplayForWindow(window);
            if (!disp) disp = SDL_GetPrimaryDisplay();
            const SDL_DisplayMode *dm = disp ? SDL_GetDesktopDisplayMode(disp) : NULL;
            if (dm && dm->w > 0 && dm->h > 0) {
                g_precompile_target_w = (uint32_t)dm->w;
                g_precompile_target_h = (uint32_t)dm->h;
            }
        }
    }
    if (!precompiling) {  // [XCDE] DLSS: Streamline must be loaded before the Vulkan instance (dlss.cpp); skip during offline --precompile
        extern bool dlss_init_early(void);
        dlss_init_early();
    }
    create_instance();
    if (!SDL_Vulkan_CreateSurface(window, g_vk.inst, NULL, &g_vk.surface)) FATAL("SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
    pick_device();
    if (!precompiling) {
        extern void dlss_validate_adapter(VkPhysicalDevice phys, uint32_t api, uint32_t qfam);
        dlss_validate_adapter(g_vk.phys, g_vk.api_version, g_vk.qfam);
    }
    create_device();
    if (!precompiling) {
        extern bool dlss_create_surface(void *window, VkInstance instance, VkPhysicalDevice phys,
                                        uint32_t qfam, VkSurfaceKHR *surface);
        VkSurfaceKHR hooked_surface;
        if (dlss_create_surface(window, g_vk.inst, g_vk.phys, g_vk.qfam, &hooked_surface)) {
            SDL_Vulkan_DestroySurface(g_vk.inst, g_vk.surface, NULL);
            g_vk.surface = hooked_surface;
            sc_proxies();
        }
        g_upscaler_auto_choice = auto_upscaler(g_settings.upscaler_auto);
        if (g_settings.upscaler_auto) {
            g_settings.upscaler = g_upscaler_auto_choice;
        } else if (g_settings.upscaler == UPSCALE_DLSS) {
            extern bool dlss_available(void);
            if (!dlss_available()) g_settings.upscaler = UPSCALE_FSR1;
            LOG("[upscaler] DLSS requested: %s\n", dlss_available() ? "DLSS SR" : "unavailable, FSR 1 spatial");
        }
    }
    create_swapchain();
    vk_exec_init();
    vk_shaders_init();
}

#ifdef __linux__
void ui_prepare_guest_heap(void) {
    const char *setting = getenv("XCDE_GPU_BO");
    if ((setting && !strcmp(setting, "0")) ||
        g_settings.gpu_profile == GPU_PROFILE_COMPATIBILITY || getenv("LARECOMP_VK_NO_GMEM"))
        return;

    ui_window_init();
    if (g_vk.sparse_heap) {  // [XCDE] memory plan: the heap in windows (exec.c hw_*), as udmabufs of a memfd heap
        g_vk.sparse_udmabuf = g_vk.dmabuf_import && plat_gpu_heap_prepare_windows();
        return;
    }
    if (g_settings.gpu_profile == GPU_PROFILE_COMPATIBILITY || !g_vk.dmabuf_import ||
        !selected_gpu_has_drm || g_vk.props.vendorID != 0x1002)
        return;

    VkPhysicalDeviceDrmPropertiesEXT drm = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &drm};
    vkGetPhysicalDeviceProperties2(g_vk.phys, &props);
    if (!drm.hasRender || !plat_gpu_heap_prepare((unsigned)drm.renderMajor, (unsigned)drm.renderMinor))
        return;

    extern bool vk_guest_heap_import(void);
    if (!vk_guest_heap_import()) {
        LOG("[vk] selected GPU could not import its driver-owned heap; using anonymous guest memory\n");
        plat_gpu_heap_discard();
    }
}
#endif

SDL_Window *ui_window(void) { return window; }

void backend_init(void) {
    while (!atomic_load(&ui_ready)) SDL_Delay(1);
    LOG("[vk] %s, swapchain %ux%u\n", g_vk.props.deviceName, g_vk.sc_extent.width, g_vk.sc_extent.height);
}

// ---- in-place reboot (runtime/main.c teardown; main thread, guest threads stopped)
void backend_reset(void) {
    if (!g_vk.dev) return;
    vkq_drain();  // [XCDE] queued recording must finish before idle / reset
    sc_wait_idle(g_vk.dev);
    extern void dlss_reset(void);
    dlss_reset();
    extern void vk_textures_reset(void);
    extern void vk_exec_reset(void);
    vk_textures_reset();
    vk_exec_reset();
    g_last_presented = NULL;
}
void backend_guest_memory_reset(void) {}  // (exec.c re-imports the heap on first use)
void backend_clear_window(void) {
    static const float black[4] = {0, 0, 0, 1};
    if (g_vk.dev && vk_frame_begin(black)) vk_frame_end(NULL);
}

static _Atomic bool g_win_focused = true;
bool xcde_window_focused(void) { return atomic_load(&g_win_focused); }

static _Atomic bool g_user_shot_req;
void vk_request_user_screenshot(void) { atomic_store(&g_user_shot_req, true); }
bool vk_consume_user_screenshot(void) { return atomic_exchange(&g_user_shot_req, false); }

int ui_run(void) {
    ui_window_init();
    atomic_store(&ui_ready, true);
    for (;;) {
        SDL_Event e;
        while (SDL_WaitEventTimeout(&e, 16)) {
            if (e.type == SDL_EVENT_QUIT) {
                LOG("window closed\n");
                exit(0);
            }
            if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED) atomic_store(&g_win_focused, true);
            else if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST) atomic_store(&g_win_focused, false);
            if (e.type == SDL_EVENT_AUDIO_DEVICE_ADDED || e.type == SDL_EVENT_AUDIO_DEVICE_REMOVED ||
                e.type == SDL_EVENT_AUDIO_DEVICE_FORMAT_CHANGED) {
                extern void audio_notify_device_change(void);  // [XCDE] live 5.1/stereo hot-swap (runtime/services/audio.c)
                audio_notify_device_change();
            }
            extern bool input_user_blocked(const SDL_Event *e);
            if (input_user_blocked(&e)) continue;  // scripted test runs: the real keyboard / mouse / pads do nothing (as metal.m)
            input_cursor_event(&e);  // cursor switching also applies while the F1 menu consumes input
            if (menu_handle_event(&e)) continue;
            input_handle_event(&e);
        }
        input_rumble_apply();  // [XCDE][RUMBLE] every <= 16 ms: applies offered vibration to the gamepad
        menu_apply_window_requests(window);
    }
}
