// In-game overlay menu (Dear ImGui). Open with F1 / Esc, or Minus+Plus (Back+Start) on a controller.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __OBJC__
#import <Metal/Metal.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef union SDL_Event SDL_Event;

// Main (UI) thread: returns true if the event was consumed by the menu (the game must not see it).
bool menu_handle_event(const SDL_Event *e);
bool menu_is_open(void);
bool menu_hud_preview_active(void);
bool menu_hud_preview_live(void);
bool menu_hud_preview_fullscreen(void);
// Render thread: while a setting that changes the picture is hovered or adjusted, the Options overlay turns
// see-through and the presentation draws the game sharp behind it.
bool menu_options_scene_preview(void);
// Any thread: open the Options overlay (the game's own System menu row, runtime/hle/system_exit.c).
void menu_open_request(void);
// Local HUD debugging. The renderer consumes requests at a native frame boundary.
bool menu_hud_debug_begin(void);
bool menu_hud_debug_active(void);
bool menu_hud_debug_advance(uint64_t now_ns, bool *capture);

float menu_hud_preview_scale(void);
uint32_t menu_hud_preview_disabled(void);
bool menu_hud_preview_screen_edges(void);
void menu_hud_preview_hit(uint64_t frame, unsigned group, const float box[4]);
void menu_hud_preview_present(uint64_t frame, float x, float y, float w, float h,
                              const float crop[4], bool flip, bool visible);
// Main thread: apply window requests (fullscreen) made from the menu.
void menu_apply_window_requests(void *sdl_window);
// Brief fading toast banner (screenshots, HUD toggle, etc.), safe to call from any thread.
void menu_toast(const char *msg);
// T258: renderer thread, once per native game frame (not repeated presents / generated frames).
void menu_fps_tick(uint64_t now_ns);
// GitHub #39: renderer thread, each presented frame: the game image's size (the performance overlay shows it).
void menu_frame_info(uint32_t image_w, uint32_t image_h);

#if defined(__APPLE__) && defined(__OBJC__)
// Render thread: draw the overlay into the drawable after the game image (no-op while closed).
void menu_render(id<MTLDevice> dev, id<MTLCommandBuffer> cb, id<MTLTexture> target);
#elif !defined(__APPLE__)
// Render thread, inside the window image's rendering (Vulkan command buffer cmd).
void menu_preload_skin(void);
void menu_render(void *cmd, uint32_t target_w, uint32_t target_h);
#endif

#ifdef __cplusplus
}
#endif
