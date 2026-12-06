// [XCDE] GitHub #366: Dynamic button prompts based on active input device.
// Matches loaded vanilla Switch button prompt textures (.wilay LAHD/LAGP) by mip-0 hash and swaps
// their sampled Vulkan image view live between Keyboard/Mouse (kbicons), Switch, Xbox, and PlayStation.
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct TexBackend TexBackend;

// Called once per frame on the render thread: detects input-device, setting, or key-binding changes
// and invalidates the texture view memo (vk_view_gen++) so prompts swap on the very next draw.
void vk_prompt_poll(void);

// Called on texture upload (upload_texture_): returns 1-based prompt entry ID if (w, h, mem[0..total))
// matches a known vanilla button prompt texture, or 0 otherwise. Fast-rejected by dimensions.
uint16_t vk_prompt_match(uint32_t w, uint32_t h, const uint8_t *mem, uint64_t total);

// Returns the alternate TexBackend for `b` under the current active prompt mode, or NULL to use `b`
// directly (vanilla Switch or no replacement available for the active mode).
TexBackend *vk_prompt_backend(const TexBackend *b);

// Releases all cached alternate prompt images/views on in-place reboot (vk_textures_reset).
void vk_prompt_reset(void);
