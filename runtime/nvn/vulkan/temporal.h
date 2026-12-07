// [XCDE] Temporal upscaling / anti-aliasing (temporal.c): AMD FSR 3.1 (any GPU) and NVIDIA DLSS (RTX), chosen in
// the launcher (xcde.ini upscaler = fsr3 | dlss, upscale_quality). exec.c finds the game's camera and scene depth and
// jitters the scene draws; at the present the game image is upscaled to the window with motion vectors from the depth
// and the camera's movement.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "vk.h"

typedef struct {
    float view[12], proj[16], viewproj[16];  // rows (clip = dot(row, position)), as the game's constant buffer holds them
    bool ok;
} TmpCamera;

bool tmp_fsr3_available(void);  // the FSR 3.1 component loads on this device (the Automatic upscaler's check)
bool tmp_enabled(void);         // the option is on, a temporal upscaler is usable and this run isn't deterministic
bool tmp_uses_linear_fp16(void);  // true when tmp_upscale inputs/outputs are linear R16G16B16A16_SFLOAT (post.c encodes to sRGB)
float tmp_lod_bias(void);
bool tmp_lod_bias_forced(void);
const char *tmp_overlay_info(uint32_t *render_w, uint32_t *render_h, uint32_t *out_w, uint32_t *out_h);  // GitHub #39: upscaler in use + its input size, or NULL
void tmp_jitter(float j[2]);
void vk_tmp_frame_state(const TmpCamera **cam, uint64_t *frame, TexBackend **depth, const float **jit, bool *dm1);
void tmp_reset_history(void);
void tmp_hud_snapshot(VkCommandBuffer cb, TexBackend *b, bool pq);
bool tmp_hud_started(void);
void tmp_set_velocity(TexBackend *v);  // [XCDE] T215: the game's own velocity buffer this frame (G-buffer, RGB10A2)
void tmp_texture_gone(const TexBackend *b);  // [XCDE] #359: a texture backend is about to be freed (drops game_vel)
void vk_tmp_obj_mv_pass(VkCommandBuffer cb, VkImageView mv_view, TexBackend *depth, uint32_t rw, uint32_t rh,
                        bool have_prev, bool reset);  // [XCDE] T228: per-object motion vectors onto img[1]
VkImageView tmp_hud_scene_view(uint32_t w, uint32_t h, bool pq);  // this frame's image before the HUD (render size) or NULL  // this frame's scene composite is done: the HUD follows (never jittered)  // [XCDE] T213: the presented image before the HUD passes    // the next frame's sub-pixel jitter (render pixels, y down)
// The upscaled image (out_w x out_h) of `color` (render size) or VK_NULL_HANDLE (not this frame: no camera / depth -
// the caller presents as without it). Records into cb, outside any rendering. depth: the scene depth (depth aspect).
VkImageView tmp_upscale(VkCommandBuffer cb, TexBackend *color, VkImageView color_view, TexBackend *depth, const TmpCamera *cam,
                        const float jitter[2], bool depth_minus_one, uint32_t out_w, uint32_t out_h, bool pq);
