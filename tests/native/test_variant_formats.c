// Feed cached layouts to the real pipeline-key conversion without a Vulkan device.
#include <assert.h>
#include "../../runtime/nvn/vulkan/exec.c"

VkG g_vk;
void rt_logf(const char *fmt, ...) { (void)fmt; }

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFormatProperties(
    VkPhysicalDevice device, VkFormat format, VkFormatProperties *props) {
    (void)device;
    *props = (VkFormatProperties){0};
    if (format != VK_FORMAT_R16G16B16_SFLOAT)
        props->bufferFeatures = VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
}

int main(void) {
    // #449: the RX 470 log shows two half-float triples at offsets 16 and 22.
    Variant v = {.k = {.samples = 1, .depth = VK_FORMAT_D24_UNORM_S8_UINT,
        .stencil = VK_FORMAT_D24_UNORM_S8_UINT, .attr_mask = 0x3f,
        .attr_fmt = {106, 83, 90, 90, 37, 109}, .attr_off = {0, 12, 16, 22, 28, 32},
        .stride = {64}, .used_streams = 1}};
    assert(variant_valid(&v));
    PipeKey k = v.k;
    variant_device_formats(&k, VK_FORMAT_D32_SFLOAT_S8_UINT);
    assert(k.depth == VK_FORMAT_D32_SFLOAT_S8_UINT && k.stencil == k.depth);
    assert(k.attr_fmt[2] == VK_FORMAT_R16G16B16A16_SFLOAT && k.attr_fmt[3] == k.attr_fmt[2]);
    assert(k.attr_fmt[0] == VK_FORMAT_R32G32B32_SFLOAT && k.attr_fmt[4] == VK_FORMAT_R8G8B8A8_UNORM);
    assert(k.attr_off[3] == 22 && k.stride[0] == 64);
    assert(v.k.attr_fmt[2] == VK_FORMAT_R16G16B16_SFLOAT);
    // Native D32 must stay D32 on a device that also supports D24.
    variant_device_formats(&k, VK_FORMAT_D24_UNORM_S8_UINT);
    assert(k.depth == VK_FORMAT_D32_SFLOAT_S8_UINT && k.stencil == k.depth);
    v.k.attr_fmt[2] = UINT32_MAX;
    assert(!variant_valid(&v));
    return 0;
}
