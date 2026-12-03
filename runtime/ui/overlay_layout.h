#pragma once

// A common logical canvas keeps artwork, input and the HUD preview aligned.
#define OVERLAY_RAIL_WIDTH 360.f
#define OVERLAY_PREVIEW_TOP 204.f
#define OVERLAY_PREVIEW_BOTTOM 110.f
#define OVERLAY_PREVIEW_LEFT (OVERLAY_RAIL_WIDTH + 56.f)
#define OVERLAY_PREVIEW_RIGHT 28.f

static inline float overlay_pixel_scale(float width, float height) {
    const float x = width / 1280.f, y = height / 720.f;
    return x < y ? x : y;
}
