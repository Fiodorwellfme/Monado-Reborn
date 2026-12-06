// Present helpers and post-processing passes (SMAA 1x + AMD FSR 1 EASU/RCAS + screenshot capture).
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "vk.h"
// [XCDE] T-LINUX-THREE: the post/present passes used to live in exec.c, whose vkq.h redirection sends every recording
// call through the ordered "vk-record" worker. Split into this unit they went straight to the driver from the render
// thread while that worker was replaying into the same command buffer: the present draw raced it (black game image) and
// the command stream collapsed (free(): invalid size inside vkBeginCommandBuffer). Include it after vk.h, as exec.c does.
#include "vkq.h"
// A unit that records after this one splitting again without the header compiles and renders black: fail at build time.
#if (defined(__linux__) || defined(_WIN32)) && !defined(vkCmdDraw)
#error "runtime/nvn/vulkan/post.c must include vkq.h after vk.h: its recording has to go through the ordered worker"
#endif
#include "temporal.h"
#include "fsr4.h"
#include "../renderer.h"
#include "../../settings.h"
#include "../../ui/menu.h"
#include "../../env_cache.h"  // [XCDE] cached getenv

void vk_watch(VkImage dst, const char *site);
uint64_t renderer_present_count(void);

#include "../../ui/overlay_layout.h"

static VkPipelineLayout present_layout;
static VkDescriptorSetLayout present_set_layout;

static VkPipeline present_pipeline(VkFormat fmt, bool hdr, bool scene_test) {
    static struct { VkFormat f; bool hdr, scene_test; VkPipeline p; } cache[8];
    for (int i = 0; i < 8; i++) if (cache[i].p && cache[i].f == fmt && cache[i].hdr == hdr && cache[i].scene_test == scene_test) return cache[i].p;
    if (!present_layout) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                              .flags = g_vk.cmd_push_descriptor_set ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0,
                                              .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &present_set_layout));
        VkPushConstantRange ranges[] = {
            {VK_SHADER_STAGE_VERTEX_BIT, 0, 32},
            {VK_SHADER_STAGE_FRAGMENT_BIT, 32, 3 * sizeof(float)},
        };
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &present_set_layout, .pushConstantRangeCount = 2, .pPushConstantRanges = ranges};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &present_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("present.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(scene_test ? "present_pq.frag" : hdr ? "present_hdr.frag" : "present.frag"), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = present_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (int i = 0; i < 8; i++) if (!cache[i].p) { cache[i].f = fmt; cache[i].hdr = hdr; cache[i].scene_test = scene_test; cache[i].p = p; break; }
    return p;
}

// Scanout shows the bytes the game wrote: sRGB images are read through a UNORM view (no decode), like metal.m.
static VkImageView raw_view(TexBackend *b) {
    VkFormat f = b->format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM
               : b->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : b->format;
    static const VkComponentMapping id = {0};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, f, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// ---- post passes (Video tab "Anti-aliasing" / "Upscaler"): SMAA 1x at the game image's size, then AMD FSR 1 (EASU
// upscale to the image's size in the window, RCAS sharpen) when it is smaller than its place in the window, as
// metal.m does with MetalFX. Each pass draws a fullscreen triangle with the input transfer encoding;
// up to three inputs (bindings 0-2), sampled linear / clamp.
static VkPipelineLayout post_layout;
static VkDescriptorSetLayout post_set_layout;

static VkPipeline post_pipeline(const char *fs, VkFormat fmt) {
    static struct { const char *fs; VkFormat fmt; VkPipeline p; } cache[24];
    const size_t count = sizeof cache / sizeof cache[0];
    for (size_t i = 0; i < count; i++)
        if (cache[i].p && cache[i].fmt == fmt && !strcmp(cache[i].fs, fs)) return cache[i].p;
    if (!post_layout) {
        VkDescriptorSetLayoutBinding b[5];
        for (uint32_t i = 0; i < 5; i++)
            b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                              .flags = g_vk.cmd_push_descriptor_set ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0,
                                              .bindingCount = 5, .pBindings = b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &post_set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &post_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &post_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fs), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = post_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (size_t i = 0; i < count; i++) if (!cache[i].p) {
        cache[i].fs = fs;
        cache[i].fmt = fmt;
        cache[i].p = p;
        break;
    }
    return p;
}

// Post image `i` at w x h (kept until the size or format changes). 0, 1: SMAA edges / weights, 2: SMAA output,
// 3, 4: FSR EASU / RCAS.
static TexBackend *post_image_format(int i, uint32_t w, uint32_t h, VkFormat format) {
    // 7: guest PQ baseline, 8: HDR composite, 9: HUD, 10: additive glow,
    // 11: float LUT output, 12: reconciled scene, 13: alternate field HUD, 14: faded field HUD.
    static TexBackend img[15];
    TexBackend *d = &img[i];
    if (d->image && (d->width != w || d->height != h || d->format != format)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = format, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        vkm_image_must(&ci, &ai, "post-processing target", &d->image, &d->mem, NULL);
        d->format = format; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
        d->cur_layout = VK_IMAGE_LAYOUT_GENERAL;
    }
    return d;
}

static TexBackend *post_image(int i, uint32_t w, uint32_t h) {
    return post_image_format(i, w, h, VK_FORMAT_R8G8B8A8_UNORM);
}

static TexBackend *post_pq_image(int i, uint32_t w, uint32_t h, bool pq) {
    return post_image_format(i, w, h, pq ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM);
}

static VkImageView post_view(TexBackend *d) {
    static const VkComponentMapping id = {0};
    return vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// SMAA's lookup textures (runtime/nvn/smaa_data.c): 0 = area (160 x 560 R8G8), 1 = search (64 x 16 R8), uploaded once.
static VkImageView smaa_lut(int i) {
    static TexBackend t[2];
    TexBackend *d = &t[i];
    if (!d->image) {
        extern const unsigned char *smaa_area_tex(void);
        extern const unsigned char *smaa_search_tex(void);
        uint32_t w = i ? 64 : 160, h = i ? 16 : 560, bpp = i ? 1 : 2;
        VkFormat f = i ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8_UNORM;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        vkm_image_must(&ci, &ai, "SMAA lookup texture", &d->image, &d->mem, NULL);
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        VkCommandBuffer cb = vk_cmd();
        vk_image_init_layout(cb, d->image, d->aspect);
        VkSpan s = vk_transient_copy(i ? smaa_search_tex() : smaa_area_tex(), (uint64_t)w * h * bpp, 16);
        VkBufferImageCopy c = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
        vk_watch(d->image, "post.c:smaa_lut vkCmdCopyBufferToImage"); vkCmdCopyBufferToImage(cb, s.buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    return post_view(d);
}

// [XCDE] Perf: scoped barrier for post-processing passes instead of vk_full_barrier (ALL_COMMANDS -> ALL_COMMANDS).
static void post_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                         VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                         VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
    };
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

static void post_bind_samplers(VkCommandBuffer cb, VkPipelineLayout layout, VkDescriptorSetLayout set_layout,
                               const VkImageView *srcs, int n) {
    VkDescriptorImageInfo ii[5];
    VkWriteDescriptorSet w[5];
    for (int i = 0; i < n; i++) {
        ii[i] = (VkDescriptorImageInfo){vk_default_sampler(true), srcs[i], VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = (uint32_t)i,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .pImageInfo = &ii[i]};
    }
    if (g_vk.cmd_push_descriptor_set) {
        q_vkCmdPushDescriptorSetKHR(g_vk.cmd_push_descriptor_set, cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, (uint32_t)n, w);
        return;
    }
    VkDescriptorSet ds = vk_alloc_set(set_layout);
    for (int i = 0; i < n; i++) w[i].dstSet = ds;
    vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    vk_bind_graphics_sets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &ds, 0, NULL);
}

// One post pass (outside the window image's rendering): srcs (bindings 0..n-1) -> dst, fragment shader `fs`.
// clear: start from zero (SMAA's edge pass only writes edge pixels; its weights / output read them).
static void post_pass(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                      bool clear) {
    VkPipeline pipe = post_pipeline(fs, dst->format);  // (before the rendering begins: created inside it, the NVIDIA driver crashed)
    post_barrier(cb);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = post_view(dst),
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {dst->width, dst->height}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    post_bind_samplers(cb, post_layout, post_set_layout, srcs, n);
    VkViewport vp = {0, 0, (float)dst->width, (float)dst->height, 0, 1};
    VkRect2D sc = {{0, 0}, {dst->width, dst->height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
}

// Snapshot the PQ scene at the LUT pass boundary. The later game UI pass still draws into its usual target;
// vk_hdr_ui_composite scales that late contribution before scanout using the independent UI-nits setting.
static bool hdr_ui_base_valid;
static uint64_t hdr_ui_base_frame = UINT64_MAX;
static uint32_t hdr_ui_base_w, hdr_ui_base_h;
static VkImage hdr_ui_base_source_image;
void vk_hdr_ui_capture_scene(VkCommandBuffer cb, TexBackend *src) {
    hdr_ui_base_valid = false;
    if (!g_vk.hdr_output || !src || !src->image ||
        src->samples != 1 || src->layers != 1 ||
        src->format != VK_FORMAT_R8G8B8A8_UNORM) return;
    TexBackend *base = post_image(7, src->width, src->height);
    vk_tex_transition(cb, src, VK_IMAGE_LAYOUT_GENERAL);
    vk_tex_transition(cb, base, VK_IMAGE_LAYOUT_GENERAL);
    vk_full_barrier(cb);
    VkImageCopy copy = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                        .extent = {src->width, src->height, 1}};
    vkCmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, base->image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    vk_full_barrier(cb);
    hdr_ui_base_frame = renderer_present_count();
    hdr_ui_base_w = src->width;
    hdr_ui_base_h = src->height;
    hdr_ui_base_source_image = src->image;
    hdr_ui_base_valid = true;
    static int last_ui_nits = -1;
    if (last_ui_nits != g_settings.hdr_ui_nits) {
        last_ui_nits = g_settings.hdr_ui_nits;
        LOG("[hdr-ui] captured pre-UI PQ baseline (%ux%u, target %p, UI setting %d nits)\n",
            src->width, src->height, (void *)src->image, last_ui_nits);
    }
}

static TexBackend *hdr_precise_scene;
static VkImage hdr_precise_guest_image;
static uint64_t hdr_precise_frame = UINT64_MAX;

// The menu can request the gameplay image just after the 3D draws stop.
// The pre-UI snapshot survives the late-UI composite consuming its own flag.
TexBackend *vk_hdr_menu_scene(const TexBackend *source, bool allow_previous) {
    if (!g_vk.hdr_output || !source || !source->image ||
        source->image != hdr_ui_base_source_image ||
        source->width != hdr_ui_base_w || source->height != hdr_ui_base_h)
        return NULL;
    uint64_t frame = renderer_present_count();
    if (hdr_ui_base_frame > frame || frame - hdr_ui_base_frame > (allow_previous ? 8u : 0u))
        return NULL;
    if (hdr_precise_frame == hdr_ui_base_frame && hdr_precise_guest_image == source->image)
        return hdr_precise_scene;
    return post_image(7, hdr_ui_base_w, hdr_ui_base_h);
}

bool vk_hdr_precision_supported(void) {
    static int supported = -1;
    if (supported < 0) {
        const char *value = getenv("XCDE_HDR_FLOAT_SCENE");
        VkFormatProperties fp16, rgba8;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_R16G16B16A16_SFLOAT, &fp16);
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_R8G8B8A8_UNORM, &rgba8);
        const VkFormatFeatureFlags blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        const VkFormatFeatureFlags required = blit | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        supported = (!value || atoi(value) != 0) && (fp16.optimalTilingFeatures & required) == required &&
                    (rgba8.optimalTilingFeatures & blit) == blit;
    }
    return supported;
}

static void hdr_blit_scene(VkCommandBuffer cb, TexBackend *src, TexBackend *dst) {
    vk_tex_transition(cb, src, VK_IMAGE_LAYOUT_GENERAL);
    vk_tex_transition(cb, dst, VK_IMAGE_LAYOUT_GENERAL);
    vk_full_barrier(cb);
    VkImageBlit blit = {
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .srcOffsets = {{0, 0, 0}, {src->width, src->height, 1}},
        .dstOffsets = {{0, 0, 0}, {dst->width, dst->height, 1}},
    };
    vkCmdBlitImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL,
                   1, &blit, VK_FILTER_NEAREST);
    vk_full_barrier(cb);
}

TexBackend *vk_hdr_precision_begin(VkCommandBuffer cb, TexBackend *guest, bool preserve) {
    TexBackend *precise = post_pq_image(11, guest->width, guest->height, true);
    // Preserve any pixels rejected by depth or outside the grade draw.
    if (preserve) hdr_blit_scene(cb, guest, precise);
    else vk_tex_transition(cb, precise, VK_IMAGE_LAYOUT_GENERAL);
    return precise;
}

void vk_hdr_precision_end(VkCommandBuffer cb, TexBackend *precise, TexBackend *guest) {
    // Keep guest samplers and later guest blending on the original image.
    hdr_blit_scene(cb, precise, guest);
    vk_hdr_ui_capture_scene(cb, guest);
    hdr_precise_scene = precise;
    hdr_precise_guest_image = guest->image;
    hdr_precise_frame = renderer_present_count();
    static bool noted;
    if (!noted) {
        noted = true;
        LOG("[hdr] preserving LUT output in RGBA16F through presentation\n");
    }
}

static bool hdr_precision_matches(const TexBackend *guest) {
    return hdr_precise_frame == renderer_present_count() && hdr_precise_guest_image == guest->image &&
           hdr_ui_base_valid && hdr_ui_base_frame == hdr_precise_frame &&
           hdr_ui_base_source_image == guest->image && hdr_ui_base_w == guest->width &&
           hdr_ui_base_h == guest->height;
}

static TexBackend *hdr_restore_precision(VkCommandBuffer cb, TexBackend *guest) {
    if (!hdr_precision_matches(guest)) return guest;
    extern void vk_frame_suspend(void);
    extern void vk_frame_resume(void);
    vk_frame_suspend();
    TexBackend *base = post_image(7, guest->width, guest->height);
    TexBackend *out = post_pq_image(12, guest->width, guest->height, true);
    vk_tex_transition(cb, guest, VK_IMAGE_LAYOUT_GENERAL);
    VkImageView views[3] = {post_view(guest), post_view(base), post_view(hdr_precise_scene)};
    const float pc[8] = {0};
    post_pass(cb, "hdr_restore.frag", views, 3, out, pc, false);
    post_barrier(cb);
    vk_frame_resume();
    return out;
}

static TexBackend *hdr_ui_composite(VkCommandBuffer cb, TexBackend *final_image, TexBackend *scene) {
    if (!hdr_ui_base_valid || hdr_ui_base_frame != renderer_present_count() || !final_image) {
        hdr_ui_base_valid = false;
        return NULL;
    }
    if (final_image->image != hdr_ui_base_source_image || final_image->width != hdr_ui_base_w ||
        final_image->height != hdr_ui_base_h || final_image->format != VK_FORMAT_R8G8B8A8_UNORM) {
        static bool noted;
        if (!noted) {
            noted = true;
            LOG("[hdr-ui] UI composite skipped: present image %p %ux%u fmt %d, baseline %p %ux%u\n",
                (void *)final_image->image, final_image->width, final_image->height, final_image->format,
                (void *)hdr_ui_base_source_image, hdr_ui_base_w, hdr_ui_base_h);
        }
        hdr_ui_base_valid = false;
        return NULL;
    }
    if (g_settings.hdr_ui_nits == 203 && g_settings.hdr_gamma_percent == 100) { hdr_ui_base_valid = false; return NULL; }
    // The swapchain rendering instance is active here. The compositor needs
    // its own rendering instance, just like the other offscreen post passes.
    extern void vk_frame_suspend(void);
    extern void vk_frame_resume(void);
    vk_frame_suspend();
    TexBackend *base = post_image(7, final_image->width, final_image->height);
    TexBackend *out = post_pq_image(8, final_image->width, final_image->height, vk_hdr_precision_supported());
    vk_tex_transition(cb, final_image, VK_IMAGE_LAYOUT_GENERAL);
    vk_tex_transition(cb, base, VK_IMAGE_LAYOUT_GENERAL);
    vk_tex_transition(cb, out, VK_IMAGE_LAYOUT_GENERAL);
    VkImageView srcs[3] = {post_view(base), post_view(final_image), post_view(scene)};
    float pc[8] = {(float)g_settings.hdr_ui_nits, g_settings.hdr_gamma_percent / 100.0f};
    post_pass(cb, "hdr_ui.frag", srcs, 3, out, pc, false);
    post_barrier(cb);  // scene_test presents this result directly, without post_process's trailing barrier
    vk_frame_resume();
    hdr_ui_base_valid = false;
    static int last_ui_nits = -1;
    if (last_ui_nits != g_settings.hdr_ui_nits) {
        last_ui_nits = g_settings.hdr_ui_nits;
        LOG("[hdr-ui] UI contribution scaled to %d nits (203-nit reference)\n", last_ui_nits);
    }
    return out;
}

static VkImage hdr_scene_image;
static uint64_t hdr_scene_frame = UINT64_MAX;
static uint64_t hdr_lut_seen_frame = UINT64_MAX;

static uint64_t hdr_frontend_backdrop_frame = UINT64_MAX;
static VkImage hdr_frontend_backdrop_image;
static bool hdr_frontend_portraits;
static uint64_t hdr_menu_weight_frame = UINT64_MAX;
static VkImage hdr_menu_weight_scene;
static TexBackend *hdr_menu_weight_texture;
static float hdr_menu_weight;
static bool hdr_menu_weight_backdrop;
static uint64_t hdr_menu_solid_frame = UINT64_MAX;
static VkImage hdr_menu_solid_scene;

static uint64_t hdr_field_draw_frame = UINT64_MAX;

static VkImage hdr_field_draw_scene;
static VkImage hdr_field_draw_layer;

TexBackend *vk_hdr_hud_layer(TexBackend *scene);

void vk_hdr_note_field_draw(TexBackend *scene) {
    TexBackend *layer = vk_hdr_hud_layer(scene);
    if (!layer) return;
    hdr_field_draw_frame = renderer_present_count();
    hdr_field_draw_scene = scene->image;
    hdr_field_draw_layer = layer->image;
}

static bool hdr_field_drawn(const TexBackend *scene, uint64_t frame) {
    return hdr_field_draw_frame == frame && hdr_field_draw_scene == scene->image;
}

bool vk_hdr_menu_has_solid_backdrop(const TexBackend *scene) {
    return scene && hdr_menu_solid_frame == renderer_present_count() &&
           hdr_menu_solid_scene == scene->image;
}

void vk_hdr_note_menu_weight(TexBackend *scene, TexBackend *mask, float blur_opacity, bool backdrop) {
    hdr_menu_weight_frame = renderer_present_count();
    hdr_menu_weight_scene = scene->image;
    hdr_menu_weight_texture = mask;
    hdr_menu_weight = blur_opacity;
    hdr_menu_weight_backdrop = backdrop;
    if (backdrop) {
        hdr_menu_solid_frame = hdr_menu_weight_frame;
        hdr_menu_solid_scene = scene->image;
    }
}

void vk_hdr_note_frontend_backdrop(TexBackend *scene, bool portraits) {
    hdr_frontend_portraits = portraits;
    hdr_frontend_backdrop_frame = renderer_present_count();
    hdr_frontend_backdrop_image = scene->image;
}

bool vk_hdr_frontend_backdrop(const TexBackend *scene) {
    return scene && hdr_frontend_backdrop_image == scene->image &&
           hdr_frontend_backdrop_frame == renderer_present_count();
}

bool vk_hdr_scene_is_pq(const TexBackend *scene) {
    return scene && g_vk.hdr_output && hdr_scene_image == scene->image &&
           hdr_scene_frame == renderer_present_count();
}



// Keep late HUD draws on a transparent attachment associated with this scene image.
static uint64_t hdr_hud_frame = UINT64_MAX;
static VkImage hdr_hud_scene;
static TexBackend *hdr_hud_layer;
static bool hdr_hud_is_tip;
static TexBackend *hdr_field_hud;
static unsigned hdr_hud_slot;
static unsigned hdr_field_hud_slot;
static uint64_t hdr_field_hud_frame = UINT64_MAX;
static uint64_t hdr_glow_frame = UINT64_MAX;
static VkImage hdr_glow_scene;
static TexBackend *hdr_glow_layer;

TexBackend *vk_hdr_hud_layer(TexBackend *scene) {
    return scene && scene->image == hdr_hud_scene &&
           hdr_hud_frame == renderer_present_count() ? hdr_hud_layer : NULL;
}

bool vk_hdr_tip_layer(TexBackend *scene) {
    return vk_hdr_hud_layer(scene) && hdr_hud_is_tip;
}

bool vk_hdr_layer_ready(TexBackend *src) {
    extern bool xcde_movie_playing(void);
    return g_vk.hdr_output && src && src->image &&
           (vk_hdr_scene_is_pq(src) || vk_hdr_frontend_backdrop(src)) &&
           src->samples == 1 && src->layers == 1 &&
           src->format == VK_FORMAT_R8G8B8A8_UNORM && !xcde_movie_playing();
}

static void hdr_clear_layer(VkCommandBuffer cb, TexBackend *layer) {
    vk_tex_transition(cb, layer, VK_IMAGE_LAYOUT_GENERAL);
    vk_full_barrier(cb);
    VkClearColorValue transparent = {0};
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, layer->image, VK_IMAGE_LAYOUT_GENERAL, &transparent, 1, &range);
    vk_full_barrier(cb);
}

static TexBackend *hdr_chance_layer(TexBackend *scene) {
    return scene && hdr_glow_scene == scene->image &&
           hdr_glow_frame == renderer_present_count() ? hdr_glow_layer : NULL;
}

TexBackend *vk_hdr_chance_begin(VkCommandBuffer cb, TexBackend *scene) {
    TexBackend *layer = hdr_chance_layer(scene);
    if (layer) return layer;
    layer = post_image(10, scene->width, scene->height);
    hdr_clear_layer(cb, layer);
    hdr_glow_layer = layer;
    hdr_glow_scene = scene->image;
    hdr_glow_frame = renderer_present_count();
    return layer;
}

bool vk_hdr_float_hud_supported(void) {
    if (!vk_hdr_precision_supported()) return false;
    VkFormatProperties fp16;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_R16G16B16A16_SFLOAT, &fp16);
    return (fp16.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0;
}

void vk_hdr_layer_begin(VkCommandBuffer cb, TexBackend *src, bool tip) {
    if (!vk_hdr_layer_ready(src) ||
        (vk_hdr_hud_layer(src) && (!tip || hdr_hud_is_tip))) return;
    bool float_hud = vk_hdr_frontend_backdrop(src) && hdr_frontend_portraits &&
                     vk_hdr_float_hud_supported();
    // Keep the last presented field HUD available for the menu handoff.
    hdr_hud_slot = hdr_field_hud && hdr_field_hud_slot == 9 ? 13 : 9;
    TexBackend *layer = post_pq_image(hdr_hud_slot, src->width, src->height, float_hud);
    hdr_clear_layer(cb, layer);
    hdr_hud_layer = layer;
    hdr_hud_is_tip = tip;
    hdr_hud_scene = src->image;
    hdr_hud_frame = renderer_present_count();
}

static uint64_t hdr_field_split_frame = UINT64_MAX;
static VkImage hdr_field_split_scene;

bool vk_hdr_field_split(const TexBackend *scene) {
    return scene && hdr_field_split_frame == renderer_present_count() &&
           hdr_field_split_scene == scene->image;
}

// A backdrop draw consumes the field layer. Keep subsequent menu draws on a
// fresh layer so the guest backdrop weight only affects the outgoing HUD.
void vk_hdr_split_menu_hud(VkCommandBuffer cb, TexBackend *scene, bool system_menu) {
    TexBackend *field = vk_hdr_hud_layer(scene);
    if (!field || (hdr_hud_is_tip && !system_menu) || !hdr_field_drawn(scene, renderer_present_count())) return;
    hdr_hud_slot = hdr_hud_slot == 9 ? 13 : 9;
    bool float_hud = hdr_frontend_portraits && vk_hdr_float_hud_supported();
    hdr_hud_layer = post_pq_image(hdr_hud_slot, scene->width, scene->height, float_hud);
    // This slot previously held the last gameplay image. The current field
    // image is newer and remains available throughout the menu.
    hdr_field_hud = field;
    hdr_field_hud_slot = hdr_hud_slot == 9 ? 13 : 9;
    hdr_field_hud_frame = renderer_present_count();
    hdr_field_split_frame = hdr_field_hud_frame;
    hdr_field_split_scene = scene->image;
    hdr_clear_layer(cb, hdr_hud_layer);
}

static TexBackend *hdr_system_faded_field;
static uint64_t hdr_system_faded_frame = UINT64_MAX;
static VkImage hdr_system_faded_scene;
static float hdr_system_faded_amount;

// Resolve the outgoing HUD at the backdrop draw. The System Menu can issue
// a second zero-opacity feedback draw on the same target later in the frame.
void vk_hdr_resolve_system_field(VkCommandBuffer cb, TexBackend *scene,
                                 TexBackend *mask, float blur_opacity) {
    uint64_t frame = renderer_present_count();
    if (!mask || !mask->image || !hdr_field_hud || hdr_field_hud == vk_hdr_hud_layer(scene) ||
        hdr_field_hud->width != scene->width || hdr_field_hud->height != scene->height ||
        hdr_field_hud_frame > frame || frame - hdr_field_hud_frame > 16)
        return;
    if (hdr_system_faded_frame == frame && hdr_system_faded_scene == scene->image &&
        hdr_system_faded_amount >= blur_opacity)
        return;
    if (blur_opacity <= 0.0f && hdr_menu_solid_frame == frame && hdr_menu_solid_scene == scene->image) {
        // The fullscreen replacement completed entry. A trailing no-op draw
        // must not restore the outgoing field HUD over the blurred image.
        hdr_system_faded_field = NULL;
        hdr_system_faded_frame = frame;
        hdr_system_faded_scene = scene->image;
        hdr_system_faded_amount = 0.0f;
        return;
    }
    TexBackend *faded = post_image_format(14, scene->width, scene->height, hdr_field_hud->format);
    vk_tex_transition(cb, mask, VK_IMAGE_LAYOUT_GENERAL);
    VkImageView sources[2] = {post_view(hdr_field_hud), post_view(mask)};
    float pc[8] = {blur_opacity};
    post_pass(cb, "hdr_field_fade.frag", sources, 2, faded, pc, false);
    post_barrier(cb);
    hdr_system_faded_field = faded;
    hdr_system_faded_frame = frame;
    hdr_system_faded_scene = scene->image;
    hdr_system_faded_amount = blur_opacity;
}

static TexBackend *hdr_tip_composite(VkCommandBuffer cb, TexBackend *guest, TexBackend *scene, bool pq_background) {
    TexBackend *layer = vk_hdr_hud_layer(guest);
    if (!layer || !g_vk.hdr_output) return NULL;
    uint64_t frame = renderer_present_count();
    bool menu = vk_hdr_frontend_backdrop(guest);
    TexBackend *field = NULL;
    TexBackend *mask = NULL;
    float field_weight = 0.0f;
    // Field draws can follow the first blur. If the field batch is already
    // on the HUD being presented, blending its retained copy would repeat it.
    bool live_field = menu && hdr_field_drawn(guest, frame) &&
                      hdr_field_draw_layer == layer->image;
    bool resolved_field = menu && !live_field && hdr_system_faded_frame == frame &&
                          hdr_system_faded_scene == guest->image;
    bool field_available = hdr_field_hud && hdr_field_hud != layer &&
        hdr_field_hud->width == layer->width && hdr_field_hud->height == layer->height &&
        hdr_field_hud_frame <= frame && frame - hdr_field_hud_frame <= 16;
    bool trailing_noop = hdr_menu_solid_frame == frame && hdr_menu_solid_scene == guest->image &&
                         hdr_menu_weight <= 0.0f;
    if (resolved_field) {
        field = hdr_system_faded_field;
    } else if (menu && !live_field && hdr_menu_weight_frame == frame && hdr_menu_weight_scene == guest->image &&
               !hdr_menu_weight_backdrop && !trailing_noop && field_available) {
        mask = hdr_menu_weight_texture;
        if (mask && mask->image) {
            field = hdr_field_hud;
            field_weight = hdr_menu_weight;
        }
    } else if (!menu && pq_background && !hdr_hud_is_tip && hdr_field_drawn(guest, frame)) {
        hdr_field_hud = layer;
        hdr_field_hud_slot = hdr_hud_slot;
        hdr_field_hud_frame = frame;
    }
    extern void vk_frame_suspend(void);
    extern void vk_frame_resume(void);
    vk_frame_suspend();
    TexBackend *out = post_pq_image(8, scene->width, scene->height, vk_hdr_precision_supported());
    vk_tex_transition(cb, scene, VK_IMAGE_LAYOUT_GENERAL);
    TexBackend *glow = hdr_chance_layer(guest);
    if (field && mask) vk_tex_transition(cb, mask, VK_IMAGE_LAYOUT_GENERAL);
    VkImageView srcs[5] = {post_view(scene), post_view(layer), post_view(glow ? glow : layer),
                          post_view(field ? field : layer), post_view(field && mask ? mask : layer)};
    float pc[8] = {(float)g_settings.hdr_ui_nits, glow ? 1.0f : 0.0f,
                   pq_background ? 0.0f : (float)g_settings.hdr_paper_white_nits,
                   g_settings.hdr_gamma_percent / 100.0f, field_weight, field ? 1.0f : 0.0f, resolved_field ? 1.0f : 0.0f};
    post_pass(cb, "hdr_tip.frag", srcs, 5, out, pc, false);
    post_barrier(cb);
    vk_frame_resume();
    return out;
}

// The view the present samples: the game image, or its anti-aliased / upscaled version. ow x oh: the whole image's
// reconstruction size. The present draw scales its crop into the viewport.
static VkImageView fg_scene;  // [XCDE] this frame's upscaled scene before the HUD composite (frame generation's HUD-less copy)
float vk_frame_clear[4];       // (device.c: the window image's clear colour this frame)
static VkImageView post_process(VkCommandBuffer cb, TexBackend *b, double ow_d, double oh_d, bool fixed_fsr, bool pq) {
    VkImageView v = raw_view(b);
    fg_scene = VK_NULL_HANDLE;
    bool smaa = g_settings.antialias == AA_SMAA;
    uint32_t ow = (uint32_t)lround(ow_d), oh = (uint32_t)lround(oh_d);
    if (ow > 16384) ow = 16384;
    if (oh > 16384) oh = 16384;
    bool fsr4 = g_settings.upscaler == UPSCALE_FSR4_LITE;
    bool fsr4_size_ok = !fsr4 || fsr4_supports_output(ow, oh);
    bool tmp_on = fsr4_size_ok && tmp_enabled();
    bool fsr = (g_settings.upscaler == UPSCALE_FSR1 ||
                (!tmp_on && (g_settings.upscaler == UPSCALE_FSR3 || fixed_fsr || !fsr4_size_ok))) &&
               (ow > b->width + 1 || oh > b->height + 1);  // Spatial fallback only when it can upscale.
    bool upscaled = false;  // [XCDE] v12 #29: v is already at the output size (the SMAA below then runs at ow x oh)
    // [XCDE] v12 #29: XCDE_SMAA_AFTER_UPSCALE=0 restores the behaviour before the change (no SMAA under FSR 3 / DLSS,
    // SMAA at the render resolution under FSR 1), so a tester can A/B without rebuilding.
    static int smaa_after = -1;
    if (smaa_after < 0) { const char *e = getenv("XCDE_SMAA_AFTER_UPSCALE"); smaa_after = e ? atoi(e) != 0 : 1; }
    extern void vk_frame_suspend(void);
    extern void vk_frame_resume(void);
    if (tmp_on) {  // [XCDE] FSR 3 / DLSS (temporal.c); without this frame's camera: FSR 1 as the upscaler
        const TmpCamera *tmp_cam = NULL;
        uint64_t tmp_frame = ~0ull;
        TexBackend *tmp_depth = NULL;
        const float *tmp_jit = NULL;
        bool tmp_dm1 = true;
        vk_tmp_frame_state(&tmp_cam, &tmp_frame, &tmp_depth, &tmp_jit, &tmp_dm1);
        bool cam = tmp_cam->ok && tmp_frame == renderer_present_count() && tmp_depth;
        vk_frame_suspend();
        vk_tex_transition(cb, b, VK_IMAGE_LAYOUT_GENERAL);
        if (cam && tmp_depth) vk_tex_transition(cb, tmp_depth, VK_IMAGE_LAYOUT_GENERAL);
        VkImageView t = tmp_upscale(cb, b, v, cam ? tmp_depth : NULL, cam ? tmp_cam : NULL, tmp_jit, tmp_dm1, ow, oh, pq);
        extern VkImageView tmp_fg_hudless_target(void);
        VkImageView scene = t ? tmp_hud_scene_view(b->width, b->height, pq) : VK_NULL_HANDLE;
        bool fuse_srgb = false;
        bool need_srgb = t && (pq || tmp_uses_linear_fp16());
        fuse_srgb = need_srgb && scene && !tmp_fg_hudless_target();
        if (need_srgb && !fuse_srgb) {  // [XCDE] linear -> sRGB
            vk_gp_mark(cb, "post: tmp_srgb %ux%u", ow, oh);
            TexBackend *encoded = post_pq_image(6, ow, oh, pq && vk_hdr_precision_supported());
            float pe[8] = {1.0f / ow, 1.0f / oh, pq ? 1.0f : 0.0f};
            post_pass(cb, "tmp_srgb.frag", &t, 1, encoded, pe, false);
            t = post_view(encoded);
        }
        if (scene) {  // [XCDE] T213: the upscaled scene + what the HUD passes added (render size, bilinear)
            vk_gp_mark(cb, "post: tmp_hud %ux%u", ow, oh);
            fg_scene = t;
            TexBackend *hud = post_pq_image(5, ow, oh, pq && vk_hdr_precision_supported());
            // [XCDE] GitHub #103: b.x = XCDE_TMP_HUD_OLD (tmp_hud.frag: the composite before #103)
            static int hud_old = -1;
            if (hud_old < 0) { const char *e = getenv("XCDE_TMP_HUD_OLD"); hud_old = e && *e && *e != '0'; }
            float ph[8] = {1.0f / ow, 1.0f / oh, 1.0f / b->width, 1.0f / b->height, (float)hud_old, fuse_srgb ? (pq ? 2.0f : 1.0f) : 0.0f};
            VkImageView hi[3] = {t, v, scene};
            post_pass(cb, "tmp_hud.frag", hi, 3, hud, ph, false);
            t = post_view(hud);
        }
        if ((need_srgb && !fuse_srgb) || scene) post_barrier(cb);
        vk_frame_resume();
        // [XCDE] v12 #29: the SMAA runs AFTER the upscaler (with FSR 3 / DLSS the early return made the SMAA block dead
        // code: toggling it changed nothing). The upscaled view is kept and the SMAA blends it at the output size.
        // fg_scene was taken before the HUD composite and is untouched: frame generation keeps drawing the scaled
        // scene without SMAA (it interpolates, it does not re-antialias).
        if (t && smaa_after) {
            v = t;
            fsr = false;      // (already scaled)
            upscaled = true;
        } else if (t) {
            return t;         // (XCDE_SMAA_AFTER_UPSCALE=0: the behaviour before this change)
        } else {
            smaa = false;
            fsr = ow > b->width + 1 || oh > b->height + 1;
        }
    }
    bool down = !tmp_on && !fsr && (b->width > ow + 1 || b->height > oh + 1);
    if (!smaa && !fsr && !down) {
        if (b->cur_layout != VK_IMAGE_LAYOUT_GENERAL) {
            vk_frame_suspend();
            vk_tex_transition(cb, b, VK_IMAGE_LAYOUT_GENERAL);
            vk_frame_resume();
        }
        return v;
    }
    vk_frame_suspend();
    vk_tex_transition(cb, b, VK_IMAGE_LAYOUT_GENERAL);
    if (down) {  // [XCDE] SSAA / supersampled downsample: separable Lanczos-2 with anti-ringing
        uint32_t cw = b->width, ch = b->height;
        bool hpq = pq && vk_hdr_precision_supported();
        vk_gp_mark(cb, "post: ssaa_down %ux%u -> %ux%u", cw, ch, ow, oh);
        if (cw > ow + 1) {
            TexBackend *h = post_pq_image(3, ow, ch, hpq);
            float ph[8] = {1.0f, 0.0f, (float)cw / (float)ow, 0.0f, (float)cw, (float)ch, (float)ow, (float)ch};
            post_pass(cb, "ssaa_down.frag", &v, 1, h, ph, false);
            v = post_view(h);
            cw = ow;
        }
        if (ch > oh + 1) {
            TexBackend *vd = post_pq_image(4, cw, oh, hpq);
            float pv[8] = {0.0f, 1.0f, (float)ch / (float)oh, 0.0f, (float)cw, (float)ch, (float)cw, (float)oh};
            post_pass(cb, "ssaa_down.frag", &v, 1, vd, pv, false);
            v = post_view(vd);
            ch = oh;
        }
        upscaled = true;
    }
    if (fsr) {
        vk_gp_mark(cb, "post: fsr1_easu %ux%u -> %ux%u", b->width, b->height, ow, oh);
        float iw = (float)b->width, ih = (float)b->height;
        TexBackend *e = post_pq_image(3, ow, oh, pq && vk_hdr_precision_supported()), *r = post_pq_image(4, ow, oh, pq && vk_hdr_precision_supported());
        float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
        VkImageView ei[3] = {v};
        post_pass(cb, "easu.frag", ei, 1, e, pe, false);
        v = post_view(e);
        float sharp = xcde_sharpness(&g_settings);  // [XCDE] RCAS strength (default 0.9 = the previous 0.2 stops); 0 = off
        if (sharp > 0.0f) {
            vk_gp_mark(cb, "post: fsr1_rcas %ux%u", ow, oh);
            float pr[8] = {exp2f(-(2.0f - 2.0f * sharp)), 0, 0, 0, (float)ow, (float)oh};
            VkImageView ri_[3] = {v};
            post_pass(cb, "rcas.frag", ri_, 1, r, pr, false);
            v = post_view(r);
        }
        upscaled = true;  // [XCDE] v12 #29: the SMAA below then runs at the output size, after the RCAS sharpening
    }
    // [XCDE] v12 #29: the SMAA moved AFTER the upscaler: at the render resolution it only saw the stairs that exist
    // there and the RCAS / upscaler rebuilt the hard edge right after it. Over the upscaled image (issue #29) it
    // blends the edges at the size they are shown at.
    if (smaa) {  // SMAA 1x: luma edges -> blending weights -> neighbourhood blending
        uint32_t sw = upscaled ? ow : b->width, sh = upscaled ? oh : b->height;
        vk_gp_mark(cb, "post: smaa %ux%u", sw, sh);
        float w = (float)sw, h = (float)sh;
        float m[8] = {1.0f / w, 1.0f / h, w, h};
        TexBackend *edges = post_image(0, sw, sh), *weights = post_image(1, sw, sh);
        TexBackend *out = post_pq_image(2, sw, sh, pq && vk_hdr_precision_supported());
        VkImageView in[3] = {v};
        post_pass(cb, "smaa_edge.frag", in, 1, edges, m, true);
        VkImageView wi[3] = {post_view(edges), smaa_lut(0), smaa_lut(1)};
        post_pass(cb, "smaa_weight.frag", wi, 3, weights, m, true);
        VkImageView bi[3] = {v, post_view(weights)};
        post_pass(cb, "smaa_blend.frag", bi, 2, out, m, false);
        v = post_view(out);
    }
    post_barrier(cb);
    vk_frame_resume();
    {
        static uint32_t piw, pih, pow_, poh;
        static int psm = -1, pfs = -1, pdn = -1, pup = -1;
        if (b->width != piw || b->height != pih || ow != pow_ || oh != poh || smaa != psm || fsr != pfs || down != pdn || (upscaled ? 1 : 0) != pup)
            LOG("[post] %ux%u -> %s%s%ux%u\n", b->width, b->height, fsr ? "fsr1 " : down ? "ssaa " : upscaled ? "upscaled " : "",
                smaa ? "smaa " : "", ow, oh);  // [XCDE] v12 #29: the order is the chain: upscaler/downsample first, SMAA after it
        piw = b->width; pih = b->height; pow_ = ow; poh = oh; psm = smaa; pfs = fsr; pdn = down; pup = upscaled ? 1 : 0;
    }
    return v;
}

// Only a draw with the HDR LUT override marks its output as PQ. A menu
// using the alternate SDR LUT must pass through the SDR-to-HDR shader.

void vk_hdr_note_scene(TexBackend *target, bool pq) {
    if (pq) {
        hdr_scene_image = target->image;
        hdr_scene_frame = renderer_present_count();
        hdr_lut_seen_frame = hdr_scene_frame;
    } else if (target->image == hdr_scene_image) {
        hdr_scene_frame = UINT64_MAX;
    }
}

static uint64_t hdr_frontend_frame = UINT64_MAX;
static VkImage hdr_frontend_image;

void vk_hdr_note_frontend(TexBackend *target) {
    hdr_frontend_frame = renderer_present_count();
    hdr_frontend_image = target->image;
}

static bool rp_scene_pq;
static float rp_sdr_map[3];
static VkImageView rp_src;
static VkViewport rp_vp;
static float rp_pv[8];
static uint64_t rp_frame;

static void present_composite(VkCommandBuffer cb, VkImageView src, VkViewport scene,
                              const float pv[8], const float sdr_map[3], bool pq, uint64_t frame) {
    const bool preview = menu_hud_preview_live();
    const bool options = menu_is_open() && !preview;
    // Options over a visual setting: the scene is drawn sharp in its own place, as in play (menu_vk.cpp fades the menu).
    const bool show_scene = !options || menu_options_scene_preview();
    const VkViewport full = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    const VkPipeline pipeline = present_pipeline(g_vk.sc_format, g_vk.hdr_output, pq);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    post_bind_samplers(cb, present_layout, present_set_layout, &src, 1);
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pv);
    const bool fullscreen = preview && menu_hud_preview_fullscreen();
    if (((preview && !fullscreen) || options) && scene.width > 0 && scene.height > 0) {
        // Cover the window with the scene's own aspect ratio (cropped, never stretched) under the blur.
        const float cover = fmaxf(full.width / scene.width, full.height / scene.height);
        const VkViewport backdrop_vp = {(full.width - scene.width * cover) * .5f, (full.height - scene.height * cover) * .5f,
                                        scene.width * cover, scene.height * cover, 0, 1};
        const float backdrop[] = {sdr_map[0], sdr_map[1], .0024f};
        vkCmdSetViewport(cb, 0, 1, &backdrop_vp);
        vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 32, sizeof backdrop, backdrop);
        vkCmdDraw(cb, 3, 1, 0, 0);
    }
    if (preview) {
        const float scale = overlay_pixel_scale(full.width, full.height);
        if (!fullscreen) {
            const float left = OVERLAY_PREVIEW_LEFT * scale, top = OVERLAY_PREVIEW_TOP * scale;
            const float available_w = full.width - left - OVERLAY_PREVIEW_RIGHT * scale;
            const float available_h = full.height - top - OVERLAY_PREVIEW_BOTTOM * scale;
            const float fit = fminf(available_w / scene.width, available_h / scene.height);
            scene.width *= fit;
            scene.height *= fit;
            scene.x = left + (available_w - scene.width) * .5f;
            scene.y = top + (available_h - scene.height) * .5f;
        }
        menu_hud_preview_present(frame, scene.x / scale, scene.y / scale, scene.width / scale,
                                 scene.height / scale, pv + 4, pv[0] > .5f, true);
    }
    if (show_scene) {
        vkCmdSetViewport(cb, 0, 1, &scene);
        vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 32, 3 * sizeof(float), sdr_map);
        vkCmdDraw(cb, 3, 1, 0, 0);
    }
    vkCmdSetViewport(cb, 0, 1, &full);
}

// Inside the window image's rendering (device.c vk_frame_begin): the game image into (vx, vy, vw, vh).
void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8],
                     unsigned fsr_w, unsigned fsr_h) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    bool scene_test = vk_hdr_scene_is_pq(b);
    extern bool xcde_movie_playing(void);
    bool movie = xcde_movie_playing();
    bool split_frontend = false;
    bool frontend = g_vk.hdr_output && !scene_test && !movie &&
                    hdr_frontend_frame == renderer_present_count() && hdr_frontend_image == b->image;
    if (scene_test && !movie) {
        TexBackend *scene = hdr_restore_precision(cb, b);
        TexBackend *ui_adjusted = hdr_tip_composite(cb, b, scene, true);
        if (!ui_adjusted) ui_adjusted = hdr_ui_composite(cb, b, scene);
        b = ui_adjusted ? ui_adjusted : scene;
    } else if (g_vk.hdr_output && !movie && vk_hdr_frontend_backdrop(b)) {
        TexBackend *composite = hdr_tip_composite(cb, b, b, false);
        if (composite) {
            b = composite;
            scene_test = split_frontend = true;
            frontend = false;
        }
    }
    float sdr_map[] = {frontend ? (float)g_settings.hdr_ui_nits : 203.0f,
                       frontend ? g_settings.hdr_gamma_percent / 100.0f : 1.0f, 0.0f};
    if (g_vk.hdr_output) {
        static int last_mode = -1;
        static const char *const sources[] = {
            "native PQ", "SDR fallback (no native HDR LUT draw)",
            "SDR fallback (native HDR frame overridden)",
            "SDR fallback (presented image differs from HDR LUT target)",
            "SDR front end (UI brightness)",
            "front-end backdrop and separate HDR HUD",
        };
        uint64_t frame = renderer_present_count();
        int mode = split_frontend ? 5 : frontend ? 4 : scene_test ? 0 : hdr_lut_seen_frame != frame ? 1 : hdr_scene_frame != frame ? 2 : 3;
        if (last_mode != mode) {
            last_mode = mode;
            LOG("[hdr] present source: %s\n", sources[mode]);
        }
    }

    double ow = fsr_w ? fsr_w : (pv[6] > 0 ? vw / pv[6] : vw);
    double oh = fsr_h ? fsr_h : (pv[7] > 0 ? vh / pv[7] : vh);
    VkImageView src = post_process(cb, b, ow, oh, fsr_w != 0, scene_test);
    vk_gp_mark(cb, "post: present %ux%u", g_vk.sc_extent.width, g_vk.sc_extent.height);
    VkPipeline p = present_pipeline(g_vk.sc_format, g_vk.hdr_output, scene_test);
    {   // [XCDE] FSR 3 frame generation: the same frame without the HUD, drawn the same way (temporal_fg.inc). Without a
        // HUD-less scene this frame (menus, no snapshot) the full image: no HUD is told apart, as before.
        extern VkImageView tmp_fg_hudless_target(void);
        extern void vk_frame_suspend(void);
        extern void vk_frame_resume(void);
        VkImageView hl = tmp_fg_hudless_target();
        if (hl) {
            vk_frame_suspend();
            VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = hl, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                            .clearValue.color.float32 = {vk_frame_clear[0], vk_frame_clear[1], vk_frame_clear[2], vk_frame_clear[3]}};
            VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                                  .colorAttachmentCount = 1, .pColorAttachments = &ca};
            vkCmdBeginRendering(cb, &ri);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
            VkImageView hsrc = fg_scene ? fg_scene : src;
            post_bind_samplers(cb, present_layout, present_set_layout, &hsrc, 1);
            VkViewport hvp = {vx, vy, vw, vh, 0, 1};
            VkRect2D hsc = {{0, 0}, g_vk.sc_extent};
            vkCmdSetViewport(cb, 0, 1, &hvp);
            vkCmdSetScissor(cb, 0, 1, &hsc);
            vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pv);
            vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 32, sizeof sdr_map, sdr_map);
            vkCmdDraw(cb, 3, 1, 0, 0);
            vkCmdEndRendering(cb);
            post_barrier(cb);
            vk_frame_resume();
        }
    }
    rp_scene_pq = scene_test;
    memcpy(rp_sdr_map, sdr_map, sizeof rp_sdr_map);
    rp_src = src;
    rp_vp = (VkViewport){vx, vy, vw, vh, 0, 1};
    memcpy(rp_pv, pv, sizeof rp_pv);
    rp_frame = renderer_present_count();
    present_composite(cb, rp_src, rp_vp, rp_pv, rp_sdr_map, rp_scene_pq, rp_frame);
}

// Repeat the last scene without advancing temporal history.
void vk_present_redraw(VkCommandBuffer cb) {
    if (rp_src)
        present_composite(cb, rp_src, rp_vp, rp_pv, rp_sdr_map, g_vk.hdr_output && rp_scene_pq, rp_frame);
}

// Screenshot of a game texture (presented crop applied to build/frame_* shots), via the present shader into RGBA8.
void renderer_save_texture_tex(TexBackend *b, const char *path) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) {  // [XCDE] say why nothing is saved
        LOG("[vk] screenshot %s skipped: %s\n", path, !b ? "no texture" : !b->image ? "no image" : "not a color image");
        return;
    }
    extern const float *vk_shot_crop(void);
    float crop[4] = {0, 0, 1, 1};
    if (strstr(path, "frame_")) memcpy(crop, vk_shot_crop(), sizeof crop);
    uint32_t w = (uint32_t)(b->width * crop[2]), h = (uint32_t)(b->height * crop[3]);
    if (!w || !h) return;
    vk_end_pass();
    vk_tex_transition(vk_cmd(), b, VK_IMAGE_LAYOUT_GENERAL);
    VkImage img;
    VmaAllocation mem;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    vkm_image_must(&ci, &ai, "screenshot target", &img, &mem, NULL);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                 .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView tv;
    VK_CHECK(vkCreateImageView(g_vk.dev, &vci, NULL, &tv));
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = tv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkPipeline p = present_pipeline(VK_FORMAT_R8G8B8A8_UNORM, false, false);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    VkImageView sv = raw_view(b);
    post_bind_samplers(cb, present_layout, present_set_layout, &sv, 1);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pv[8] = {renderer_origin_lower_left() && !strstr(path, "window") ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pv);
    const float original_color[] = {203.f, 1.f, 0.f};
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 32, sizeof original_color, original_color);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * 4);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    if (path[0] == '#') {  // [XCDE] T119: "#<label>": log a hash of the image instead of saving it (XCDE_PASS_HASH)
        uint64_t hv = 0xcbf29ce484222325ull;
        for (uint64_t i = 0; i < (uint64_t)w * h * 4; i++) hv = (hv ^ ((const uint8_t *)out.ptr)[i]) * 0x100000001b3ull;
        LOG("[passhash] %s %016llx\n", path + 1, (unsigned long long)hv);
    } else
        vk_save_png(path, out.ptr, w, h);
    vkDestroyImageView(g_vk.dev, tv, NULL);
    vmaDestroyImage(g_vk.vma, img, mem);
}
