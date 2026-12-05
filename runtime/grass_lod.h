#pragma once
#include <math.h>
#include <string.h>

enum {
    GRASS_LOW, GRASS_ORIGINAL, GRASS_HIGH, GRASS_VERY_HIGH, GRASS_ULTRA,
    GRASS_RETIRED_EXTREME, GRASS_4X, GRASS_5X, GRASS_6X, GRASS_7X,
    GRASS_8X, GRASS_9X, GRASS_10X, GRASS_RETIRED_20X, GRASS_PRESET_COUNT
};
#define GRASS_DEFAULT GRASS_HIGH

static const char *const grass_lod_labels[GRASS_PRESET_COUNT] = {
    "Low (0.5x)", "Original (1x)", "High (1.7x)", "Very High (2.2x)", "Ultra (3x)",
    "Ultra (3x)", "4x", "5x", "6x", "7x", "8x", "9x", "10x", "10x"
};
static const char *const grass_lod_labels_es[GRASS_PRESET_COUNT] = {
    "Baja (0.5x)", "Original (1x)", "Alta (1.7x)", "Muy alta (2.2x)", "Ultra (3x)",
    "Ultra (3x)", "4x", "5x", "6x", "7x", "8x", "9x", "10x", "10x"
};
static const char *const grass_lod_ini[GRASS_PRESET_COUNT] = {
    "low", "original", "high", "very_high", "ultra",
    "extreme", "4x", "5x", "6x", "7x", "8x", "9x", "10x", "20x"
};
/* Retired slots keep their index and ini name so old files still load; the UIs skip them. 20x drew distant
 * grass black and filled the world instance banks on its first pass, so it loads as 10x. */
static inline int grass_lod_retired(int preset) {
    return preset == GRASS_RETIRED_EXTREME || preset == GRASS_RETIRED_20X;
}
static inline int grass_lod_valid(int preset) {
    if (preset == GRASS_RETIRED_EXTREME) return GRASS_ULTRA; // retired 6x persisted index
    if (preset == GRASS_RETIRED_20X) return GRASS_10X;
    return preset >= 0 && preset < GRASS_PRESET_COUNT ? preset : GRASS_DEFAULT;
}
static inline int grass_lod_parse(const char *value) {
    for (int i = 0; i < GRASS_PRESET_COUNT; ++i)
        if (!strcmp(value, grass_lod_ini[i])) return grass_lod_valid(i);
    return GRASS_DEFAULT;
}
static inline float grass_lod_scale(int preset) {
    static const float values[GRASS_PRESET_COUNT] = {.5f, 1.f, 1.7f, 2.2f, 3.f, 3.f, 4.f, 5.f, 6.f, 7.f, 8.f, 9.f, 10.f, 10.f};
    return values[grass_lod_valid(preset)];
}
/* A legacy numeric diagnostic override can be outside the named presets. */
static inline int grass_lod_from_scale(float scale) {
    for (int i = 0; i < GRASS_PRESET_COUNT; ++i)
        if (fabsf(scale - grass_lod_scale(i)) < .00001f) return i;
    return -1;
}
/* Original keeps High's nearby shading without selecting more geometry.
 * Low reduces visibility while retaining the game's authored shading range. */
static inline float grass_lod_shading_scale(float visibility_scale) {
    int preset = grass_lod_from_scale(visibility_scale);
    if (preset == GRASS_ORIGINAL) return grass_lod_scale(GRASS_HIGH);
    if (preset == GRASS_LOW) return 1.f;
    return visibility_scale;
}
