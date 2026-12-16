#pragma once

#include <algorithm>
#include <cmath>
#include <memory>
#include <zlib.h>

extern "C" {
#include "../services/game_files.h"
extern const char *g_romfs_dir;
void rt_logf(const char *, ...);
uint8_t *xcde_decode_ui_rgba(const uint8_t *, size_t, int, int, int);
bool xcde_decode_ui_r8(const uint8_t *, size_t, int, int, uint8_t *);
}

namespace overlay_romfs {
using Bytes = std::vector<uint8_t>;
// The game font's atlas is a distance field: coverage = (value - edge) * slope per atlas texel, clamped.
constexpr int glyph_edge = 112, glyph_slope = 9;
struct Record {
    unsigned code = 0, width = 0, height = 0, top = 0, advance = 0;
    Bytes pixels;
    // Glyphs from the game font: its distance-field cell and where `pixels` was cropped from it, so the skin can
    // render the glyph again at the window's pixel size (overlay_skin.h overlay_glyph_pixels).
    Bytes field;
    unsigned field_width = 0, field_height = 0, field_left = 0, field_top = 0;
};
static uint32_t word(const Bytes &bytes, size_t at) {
    if (at > bytes.size() || bytes.size() - at < 4) return 0;
    return uint32_t(bytes[at]) | uint32_t(bytes[at + 1]) << 8 |
           uint32_t(bytes[at + 2]) << 16 | uint32_t(bytes[at + 3]) << 24;
}
static Bytes read(const char *relative) {
    char path[4096];
    if (!g_romfs_dir || snprintf(path, sizeof path, "%s/menu/%s", g_romfs_dir, relative) >= int(sizeof path))
        return {};
    GfSource source;
    if (!gf_source(path, &source) || source.size < 4 || source.size > 16u * 1024 * 1024) return {};
    Bytes file(source.size);
    if (gf_pread(&source, file.data(), file.size(), 0) != int64_t(file.size())) return {};
    if (memcmp(file.data(), "xbc1", 4)) return file;
    if (file.size() < 48) return {};
    const uint32_t size = word(file, 8), compressed = word(file, 12);
    if (!size || size > 16u * 1024 * 1024 || compressed > file.size() - 48) return {};
    Bytes data(size);
    uLongf decoded = size;
    if (uncompress(data.data(), &decoded, file.data() + 48, compressed) != Z_OK || decoded != size) return {};
    return data;
}
static Record texture(const Bytes &data, unsigned index) {
    if (data.size() < 40 || (memcmp(data.data(), "LAHD", 4) && memcmp(data.data(), "LAGP", 4))) return {};
    const size_t table = word(data, 36);
    if (table > data.size() - 8 || index >= word(data, table + 4)) return {};
    const uint64_t item = uint64_t(table) + word(data, table) + 12ull * index;
    if (item + 12 > data.size()) return {};
    const uint64_t start = uint64_t(table) + word(data, item + 4), size = word(data, item + 8);
    if (size < 40 || start + size > data.size()) return {};
    const size_t footer = start + size - 40;
    if (memcmp(data.data() + footer + 36, "LBIM", 4)) return {};
    Record result;
    result.width = word(data, footer + 8);
    result.height = word(data, footer + 12);
    if (result.width > 4096 || result.height > 4096) return {};
    const std::unique_ptr<uint8_t, decltype(&free)> pixels(
        xcde_decode_ui_rgba(data.data() + start, size - 40, result.width, result.height, word(data, footer + 24)), &free);
    if (!pixels) return {};
    result.pixels.assign(pixels.get(), pixels.get() + 4ull * result.width * result.height);
    return result;
}
static Record crop(const Record &src, unsigned x, unsigned y, unsigned width, unsigned height) {
    if (!width || !height || x > src.width || y > src.height || width > src.width - x || height > src.height - y) return {};
    Record out;
    out.width = width;
    out.height = height;
    out.pixels.resize(4ull * width * height);
    for (unsigned row = 0; row < height; ++row)
        memcpy(out.pixels.data() + 4ull * row * width,
               src.pixels.data() + 4ull * ((y + row) * src.width + x), 4ull * width);
    return out;
}
// Optional samples, ordered from PreviewMap. Missing art must not disable the skin.
static std::vector<Record> load_preview_art() {
    struct Source { const char *name; unsigned index, x, y, w, h; };
    static constexpr Source sources[] = {
        {"mnu013_cont01", 5, 0, 0, 0, 0},          // Map terrain sample
        {"mnu013_cont01", 2, 0, 0, 0, 0},          // Minimap rim
        {"mnu013_cont01", 9, 0, 0, 0, 0},          // Moon next to location caption
        {"icon_target_hud", 0, 400, 16, 64, 64},   // World marker tile
        {"icon_en_type", 0, 0, 0, 48, 40},        // Enemy detection icon
        {"mnu058_cont01", 2, 0, 0, 0, 0},        // Interaction prompt plate
        {"mnu002_cont01", 26, 0, 0, 0, 0},         // Autosave emblem
        {"mnu026_cont01", 201, 0, 0, 0, 0},       // Chance plate glow
        {"mnu024_cont01", 2, 34, 2, 94, 22},         // Warning stripes
        {"mnu028_cont01", 0, 0, 0, 0, 0},         // Vision card
        {"mnu021_cont01", 3, 0, 0, 0, 0},         // Enemy banner
        {"icon_enhance", 0, 0, 0, 56, 56},        // Status-effect tile
        {"icon_enhance", 0, 0, 112, 56, 56},      // Status-effect tile
        {"icon_battlefont", 0, 144, 0, 72, 88},    // Original damage digit 1
        {"icon_battlefont", 0, 216, 0, 72, 88},    // Original damage digit 2
        {"icon_battlefont", 0, 648, 0, 72, 88},    // Original damage digit 8
        {"icon_battlefont", 0, 72, 0, 72, 88},     // Original damage digit 0
        {"icon_button_hud", 0, 240, 0, 48, 48},    // Y command glyph
        {"icon_button_hud", 0, 288, 0, 48, 48},    // A interaction glyph
        {"icon_button_hud", 0, 192, 48, 48, 48},
        {"icon_button_hud", 0, 240, 48, 48, 48},
        {"icon_button_hud", 0, 288, 48, 48, 48},
        {"icon_button_hud", 0, 336, 48, 48, 48},
        {"icon_button_hud", 0, 192, 144, 48, 48},
        {"mnu002_cont01", 15, 0, 0, 0, 0},
        {"mnu002_cont01", 27, 0, 0, 0, 0},
        {"mnu058_cont01", 0, 0, 0, 0, 0},
        {"mnu008_cont02", 0, 0, 6, 40, 50},
        {"mnu008_gauge01", 0, 0, 0, 0, 0},
        {"mnu008_gauge01", 1, 0, 0, 0, 0},
        {"mnu008_gauge01", 2, 0, 0, 0, 0},
        {"mnu008_1a", 5, 36, 34, 20, 1},
        {"mnu008_1a", 7, 32, 34, 20, 1},
        {"mnu008_1a", 5, 75, 7, 1, 20},
        {"mnu008_1a", 6, 75, 29, 1, 20},
        {"mnu008_1a", 4, 0, 0, 0, 0},
        {"mnu008_1a", 5, 36, 7, 20, 20},
        {"mnu008_1a", 6, 36, 29, 20, 20},
        {"mnu008_1a", 7, 32, 7, 20, 20},
        {"mnu008_1a", 8, 32, 29, 20, 20},
        {"mnu025_cont01", 2, 0, 0, 0, 0},
        {"mnu025_cont01", 3, 0, 0, 0, 0},
        {"mnu025_cont01", 4, 0, 0, 0, 0},
        {"mnu024_cont01", 3, 14, 25, 114, 25},
        {"mnu021_cont01", 330, 0, 0, 0, 0},
        {"mnu026_cont01", 25, 4, 4, 68, 68},
        {"mnu026_cont01", 33, 0, 0, 0, 0},
        {"mnu026_cont01", 21, 0, 7, 80, 67},
        {"mnu026_cont01", 10, 0, 6, 64, 50},
        {"icon_arts", 0, 2289, 40, 64, 76},
        {"icon_arts", 0, 1484, 60, 73, 40},
        {"icon_arts", 0, 1660, 44, 41, 72},
        {"mnu026_cont01", 13, 18, 18, 68, 68},
        {"icon_arts", 0, 1816, 56, 52, 54},
        {"icon_arts", 0, 40, 210, 80, 66},
        {"icon_arts", 0, 2124, 60, 73, 40},
        {"mnu016_cont01", 7, 0, 0, 0, 0},
        {"mnu003_cont01", 1, 0, 0, 0, 0},
        {"mnu015_cont01", 1, 0, 0, 0, 0},
        {"mnu015_cont01", 5, 0, 0, 0, 0},
        {"mnu005_cont01", 4, 0, 0, 0, 0},
        {"mnu005_cont01", 1, 0, 0, 0, 0},
        {"mnu020_cont01", 4, 0, 0, 0, 0},
        {"mnu020_cont01", 7, 0, 0, 0, 0},
        {"icon_face", 0, 272, 0, 136, 120},
        {"icon_face", 0, 272, 120, 136, 120},
        {"icon_face", 0, 272, 480, 136, 120},
        {"mnu022_cont01", 85, 16, 16, 164, 35},
        {"mnu022_cont01", 82, 0, 0, 0, 0},
        {"mnu022_cont01", 83, 0, 0, 0, 0},
        {"mnu022_cont01", 2, 0, 0, 0, 0},
        {"mnu023_cont01", 100, 0, 0, 0, 0},
        {"mnu023_img02", 0, 0, 2, 40, 4},
        {"mnu023_img01", 0, 0, 0, 0, 0},
        {"mnu023_cont01", 115, 0, 0, 0, 0},
        {"mnu023_cont01", 116, 0, 0, 0, 0},
        {"icon_enhance", 0, 56, 56, 56, 56},
        {"icon_enhance", 0, 392, 0, 56, 56},
        {"icon_enhance", 0, 112, 224, 56, 56},
        {"icon_enhance", 0, 56, 224, 56, 56},
        {"mnu003_cont01", 9, 0, 0, 0, 0},
        {"icon_relation", 0, 110, 4, 22, 22},
        {"icon_face_s", 0, 0, 0, 64, 64},
        {"icon_face_s", 0, 256, 0, 64, 64},
        {"mnu005_cont02", 3, 0, 0, 0, 0},
        {"mnu055_cont01", 51, 0, 0, 0, 0},
        {"mnu005_cont01", 2, 0, 0, 0, 0},
        {"mnu053_cont01", 1, 0, 0, 0, 0},
        {"mnu024_cont01", 0, 0, 0, 0, 0},
        {"mnu028_cont01", 3, 0, 0, 0, 0},
        {"mnu028_cont01", 30, 0, 0, 0, 0},
        {"mnu028_cont01", 31, 0, 0, 0, 0},
        {"mnu028_cont01", 54, 0, 0, 0, 0},
        {"mnu028_cont01", 60, 0, 0, 0, 0},
        {"mnu028_cont01", 70, 0, 0, 0, 0},
        {"icon_face_vision", 0, 0, 176, 264, 88},
        {"icon_face_vision", 0, 264, 0, 264, 88},
        {"mnu028_cont01", 171, 0, 0, 0, 0},
        {"mnu026_cont01", 43, 12, 12, 56, 56},
        {"mnu026_cont01", 44, 12, 12, 56, 56},
        {"icon_arts", 0, 1164, 1329, 65, 63},
        {"common_cursor_arrow", 0, 0, 0, 0, 0},
    };
    static_assert(IM_ARRAYSIZE(sources) == SubtitleFaces - OverlayArtCount);
    std::vector<Record> result;
    result.reserve(IM_ARRAYSIZE(sources));
    const char *last_name = "";
    unsigned last_index = 0;
    Record image;
    for (const Source &source : sources) {
        if (strcmp(last_name, source.name) || last_index != source.index) {
            char path[96];
            snprintf(path, sizeof path, "image/%s.wilay", source.name);
            image = texture(read(path), source.index);
            last_name = source.name;
            last_index = source.index;
        }
        result.push_back(source.w && image.width && !image.pixels.empty()
            ? crop(image, source.x, source.y, source.w, source.h) : image);
        if (result.back().pixels.empty()) result.back() = {};
    }
    // The guest minimap clips and colors its terrain before drawing the rim.
    const Record mask = texture(read("image/mnu013_cont01.wilay"), 1);
    Record &map = result.front();
    if (!map.pixels.empty() && !mask.pixels.empty()) {
        for (unsigned y = 0; y < map.height; ++y) {
            for (unsigned x = 0; x < map.width; ++x) {
                uint8_t *pixel = &map.pixels[4ull * (y * map.width + x)];
                const unsigned mx = x * mask.width / map.width;
                const unsigned my = y * mask.height / map.height;
                const unsigned terrain = pixel[0] * 38u / 255u;
                pixel[0] = 77 + terrain;
                pixel[1] = 66 + terrain;
                pixel[2] = 59 + terrain / 2;
                pixel[3] = mask.pixels[4ull * (my * mask.width + mx) + 3];
            }
        }
    }
    // Keep the native plate geometry, including the white dividers. Darken
    // the colored fill beyond the first partial segment.
    Record &gauge = result[PreviewGauge - OverlayArtCount];
    for (unsigned y = 0; y < gauge.height; ++y) {
        const unsigned fill_edge = 67 - y / 4;
        for (unsigned x = fill_edge; x < gauge.width; ++x) {
            uint8_t *pixel = gauge.pixels.data() + 4ull * (y * gauge.width + x);
            const unsigned chroma = pixel[2] > pixel[0] ? pixel[2] - pixel[0] : 0;
            const unsigned fill = std::min(169u, chroma);
            constexpr unsigned empty_color[] = {54, 89, 93};
            for (unsigned channel = 0; channel < 3; ++channel)
                pixel[channel] = (pixel[channel] * (169 - fill) + empty_color[channel] * fill) / 169;
        }
    }
    if (voice_subtitles_available()) {
        const Record faces = texture(read("image/icon_face_s.wilay"), 0);
        for (unsigned i = 0; i < 22; ++i)
            result.push_back(crop(faces, i % 9 * 64, i / 9 * 64, 64, 64));
    } else {
        result.resize(SubtitleCards - OverlayArtCount);
    }
    const Record portrait_mask = texture(read("image/mnu003_cont01.wilay"), 7);
    if (!portrait_mask.pixels.empty()) {
        auto mask_face = [&](Record &portrait) {
            for (unsigned y = 0; y < portrait.height; ++y) {
                for (unsigned x = 0; x < portrait.width; ++x) {
                    const unsigned mx = x * portrait_mask.width / portrait.width;
                    const unsigned my = y * portrait_mask.height / portrait.height;
                    auto &alpha = portrait.pixels[4ull * (y * portrait.width + x) + 3];
                    alpha = alpha * portrait_mask.pixels[4ull * (my * portrait_mask.width + mx) + 3] / 255;
                }
            }
        };
        mask_face(result[PreviewAffinityShulk - OverlayArtCount]);
        mask_face(result[PreviewAffinitySharla - OverlayArtCount]);
        for (unsigned art = SubtitleFaces; art < SubtitleCards; ++art)
            mask_face(result[art - OverlayArtCount]);
    }
    // Bake the ring over the face so their overlap is faded only once.
    const Record &ring = result[PreviewAffinityRing - OverlayArtCount];
    for (unsigned art = SubtitleFaces; art < SubtitleCards && !ring.pixels.empty(); ++art) {
        Record &portrait = result[art - OverlayArtCount];
        if (portrait.pixels.empty()) continue;
        const auto face = portrait.pixels;
        const unsigned width = portrait.width, height = portrait.height;
        for (unsigned y = 0; y < height; ++y) {
            for (unsigned x = 0; x < width; ++x) {
                auto *out = &portrait.pixels[4ull * (y * width + x)];
                const auto *edge = &ring.pixels[4ull * (y * ring.height / height * ring.width +
                                                      x * ring.width / width)];
                const auto *inside = x >= 2 && x < width - 2 && y >= 2 && y < height - 2
                    ? &face[4ull * ((y - 2) * height / (height - 4) * width +
                                    (x - 2) * width / (width - 4))] : nullptr;
                const unsigned face_alpha = inside ? inside[3] * (255 - edge[3]) : 0;
                const unsigned ring_alpha = edge[3] * 255;
                const unsigned total_alpha = face_alpha + ring_alpha;
                if (total_alpha) {
                    for (unsigned channel = 0; channel < 3; ++channel) {
                        const unsigned face_color = inside ? inside[channel] * face_alpha : 0;
                        out[channel] = (edge[channel] * ring_alpha + face_color) / total_alpha;
                    }
                }
                out[3] = (total_alpha + 127) / 255;
            }
        }
    }
    if (voice_subtitles_available()) {
        const Record plate = result[PreviewToast - OverlayArtCount];
        for (unsigned art = SubtitleFaces; art < SubtitleCards; ++art) {
            const Record &face = result[art - OverlayArtCount];
            if (plate.width != 344 || plate.height != 88 || face.width != 64 || face.height != 64) {
                result.emplace_back();
                continue;
            }

            // Inset the composited 64 px badge in the plate at its 32 px
            // layout size. Both colors then share one texture sample and fade.
            Record card = plate;
            for (unsigned y = 0; y < 32; ++y) {
                for (unsigned x = 0; x < 32; ++x) {
                    const auto *badge = &face.pixels[4ull * (y * 2 * face.width + x * 2)];
                    auto *dst = &card.pixels[4ull * ((22 + y) * plate.width + 291 + x)];
                    const unsigned badge_alpha = badge[3] * 255;
                    const unsigned plate_alpha = dst[3] * (255 - badge[3]);
                    const unsigned combined = badge_alpha + plate_alpha;
                    if (!combined) continue;
                    for (unsigned c = 0; c < 3; ++c)
                        dst[c] = (badge[c] * badge_alpha + dst[c] * plate_alpha) / combined;
                    dst[3] = (combined + 127) / 255;
                }
            }
            result.push_back(std::move(card));
        }
    } else {
        result.resize(OverlayArtWithPreviewCount - OverlayArtCount);
    }
    Record &stripes = result[PreviewWarning - OverlayArtCount];
    for (unsigned y = 0; y < stripes.height; ++y) {
        for (unsigned x = 0; x < stripes.width; ++x) {
            auto &alpha = stripes.pixels[4ull * (y * stripes.width + x) + 3];
            constexpr unsigned opacity[] = {255, 218, 112, 42};
            alpha = alpha * opacity[x / 24] / 255;
        }
    }
    return result;
}

struct Box { unsigned left, top, right, bottom; };
static Box bounds(const Bytes &pixels, unsigned width, unsigned height, unsigned channels) {
    Box box{width, height, 0, 0};
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x)
            if (pixels[(y * width + x) * channels + channels - 1]) {
                box.left = std::min(box.left, x); box.top = std::min(box.top, y);
                box.right = std::max(box.right, x + 1); box.bottom = std::max(box.bottom, y + 1);
            }
    return box;
}
static Bytes resize(const Bytes &input, int sw, int sh, int dw, int dh) {
    Bytes out(dw * dh);
    for (int y = 0; y < dh; ++y)
        for (int x = 0; x < dw; ++x) {
            const float sx = std::clamp((x + .5f) * sw / dw - .5f, 0.f, float(sw - 1));
            const float sy = std::clamp((y + .5f) * sh / dh - .5f, 0.f, float(sh - 1));
            const int l = int(sx), t = int(sy), r = std::min(l + 1, sw - 1), b = std::min(t + 1, sh - 1);
            const float a = input[t * sw + l] + (input[t * sw + r] - input[t * sw + l]) * (sx - l);
            const float c = input[b * sw + l] + (input[b * sw + r] - input[b * sw + l]) * (sx - l);
            out[y * dw + x] = uint8_t(std::lround(a + (c - a) * (sy - t)));
        }
    return out;
}
static bool load_art(std::vector<Record> &records) {
    struct Source { const char *name; std::initializer_list<unsigned> indices; };
    const Source sprites[] = {
        {"common_window_b", {0,1,2,3,4,5,6,7,8}}, {"common_window_menu", {7,4}},
        {"common_change_button", {0,1,2}}, {"common_present_button", {0,1,2}},
        {"common_scrollbar_hr_base", {0,1,2}}, {"common_scrollbar_hr_body", {0,1,2}},
        {"common_window_sub_under", {0}}, {"mnu030_cont03", {1}},
        {"common_window_menu", {0}}, {"common_menu_brown", {0}}, {"icon_button_hud", {0}},
    };
    for (const Source &source : sprites) {
        char name[96];
        snprintf(name, sizeof name, "image/%s.wilay", source.name);
        const Bytes data = read(name);
        for (unsigned index : source.indices) {
            Record image = texture(data, index);
            if (image.pixels.empty()) return false;
            if (records.size() == SwordBanner) {
                const Box b = bounds(image.pixels, image.width, image.height, 4);
                if (b.right <= b.left || b.bottom <= b.top) return false;
                image = crop(image, b.left, b.top, b.right - b.left, b.bottom - b.top);
            }
            if (records.size() == BackIcon) image = crop(image, 336, 0, 48, 48);
            if (records.size() == Divider) image = crop(image, 0, 5, image.width, 3);
            if (image.pixels.empty()) return false;
            records.push_back(std::move(image));
        }
    }
    const Record &icon = records[BackIcon], &strip = records[ButtonCenter], &tab = records[MenuSelected];
    if (strip.height < 4 || tab.width <= 55 || tab.height <= 20) return false;
    const Box b = bounds(icon.pixels, icon.width, icon.height, 4);
    if (b.right <= b.left || b.bottom <= b.top) return false;
    const Record shape = crop(icon, b.left, b.top, b.right - b.left, b.bottom - b.top);
    Bytes alpha;
    for (size_t i = 3; i < shape.pixels.size(); i += 4) alpha.push_back(shape.pixels[i]);
    const Bytes outline = resize(alpha, shape.width, shape.height, 32, 32);
    const Bytes inset = resize(outline, 32, 32, 28, 28);
    Record neutral, green;
    neutral.width = green.width = neutral.height = green.height = 32;
    neutral.pixels.resize(32 * 32 * 4);
    green.pixels.resize(neutral.pixels.size());
    const uint8_t *center = &strip.pixels[4 * ((strip.height / 2) * strip.width + strip.width / 2)];
    const uint8_t *edge = &strip.pixels[4 * (3 * strip.width + strip.width / 2)];
    const uint8_t *active = &tab.pixels[4 * (20 * tab.width + 55)];
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x) {
            const int pos = 4 * (y * 32 + x);
            const int weight = x >= 2 && x < 30 && y >= 2 && y < 30 ? inset[(y - 2) * 28 + x - 2] : 0;
            for (int c = 0; c < 3; ++c) {
                neutral.pixels[pos + c] = (center[c] * weight + edge[c] * (255 - weight) + 127) / 255;
                green.pixels[pos + c] = active[c];
            }
            neutral.pixels[pos + 3] = green.pixels[pos + 3] = outline[y * 32 + x];
        }
    records.push_back(std::move(neutral));
    records.push_back(std::move(green));
    return records.size() == OptionsTitleShadow;
}

static float smooth(float value) {
    const float t = std::clamp(value, 0.f, 1.f);
    return t * t * (3.f - 2.f * t);
}
struct Glyph { Bytes samples; int left = 0, advance = 0; };
static bool title_layers(const std::array<Glyph, 128> &glyphs, int cw, int ch, int reduction,
                         std::vector<Record> &records) {
    // The coverage curves from the two vanilla Options title draws.
    std::array<uint8_t, 256> face{}, shadow{};
    for (unsigned i = 0; i < face.size(); ++i) {
        const float ramp = smooth((i / 255.f - .4f) / .175f);
        face[i] = std::lround(255 * std::min(1.f, 3 * ramp));
        shadow[i] = std::lround(255 * std::min(1.f, ramp + smooth(2 * i / 255.f)));
    }
    Bytes o = glyphs['O'].samples;
    if (o.empty()) return false;
    for (uint8_t &v : o) v = face[v];
    const Box source = bounds(o, cw, ch, 1);
    if (source.bottom <= source.top) return false;
    const float scale = 44.f / (source.bottom - source.top);
    const int w = std::lround(cw * scale), h = std::lround(ch * scale);
    if (w < 1 || h < 1 || w > 128 || h > 128) return false;
    o = resize(glyphs['O'].samples, cw, ch, w, h);
    for (uint8_t &v : o) v = face[v];
    const int top = 22 - int(bounds(o, w, h, 1).top);
    if (top + h <= 0 || top + h > 128) return false;
    for (const char *label : {"Monado Options", "Opciones de Monado", "HUD Scaling", "Escala del HUD"}) {
        float pen = 15.f;
        int available = 0;
        std::vector<std::pair<int, Bytes>> tiles;
        for (const char *c = label; *c; ++c) {
            const Glyph &glyph = glyphs[unsigned(*c)];
            if (glyph.samples.empty()) return false;
            if (*c != ' ') {
                const int x = std::lround(pen - glyph.left * scale);
                available = std::max(available, x + w);
                tiles.emplace_back(x, resize(glyph.samples, cw, ch, w, h));
            }
            pen += (glyph.advance - reduction) * scale;
        }
        if (available < 1 || available > 1024) return false;
        for (int layer = 0; layer < 2; ++layer) {
            const auto &lut = layer ? face : shadow;
            const uint8_t color[] = {uint8_t(layer ? 252 : 62), uint8_t(layer ? 252 : 51), uint8_t(layer ? 252 : 45)};
            Record title;
            title.width = available;
            title.height = top + h;
            title.pixels.resize(4ull * title.width * title.height);
            for (size_t i = 0; i < title.pixels.size(); i += 4) memcpy(&title.pixels[i], color, 3);
            for (const auto &tile : tiles)
                for (int y = std::max(0, -top); y < h; ++y)
                    for (int x = std::max(0, -tile.first); x < w; ++x) {
                        auto &dst = title.pixels[4 * ((y + top) * available + tile.first + x) + 3];
                        const int a = lut[tile.second[y * w + x]];
                        dst = a + (dst * (255 - a) + 127) / 255;
                    }
            records.push_back(std::move(title));
        }
    }
    return records.size() == OverlayArtCount;
}
static std::vector<Record> load(bool mincho = false) {
    std::vector<Record> records;
    if (!mincho && !load_art(records)) return {};
    const char *standard = voice_subtitles_available() ? voice_subtitle_standard_font() : "font/standard.wifnt";
    const Bytes font = read(mincho ? "font/mincho.wifnt" : standard);
    if (font.size() < 64 || memcmp(font.data(), "LAFT", 4)) return {};
    const size_t info = word(font, 12), settings = word(font, 44);
    const unsigned count = word(font, 20), reduction = word(font, 48);
    const size_t image = word(font, 36), length = word(font, 40);
    if (uint64_t(info) + 4ull * count > font.size() || settings + 24 > font.size() ||
        length < 40 || uint64_t(image) + length > font.size() || reduction > 64) return {};
    const size_t footer = image + length - 40;
    if (memcmp(font.data() + footer + 36, "LBIM", 4) || word(font, footer + 24) != 1) return {};
    const unsigned w = word(font, settings), h = word(font, settings + 4);
    const unsigned cw = word(font, settings + 8) + 1, ch = word(font, settings + 12) + 1;
    const unsigned cols = word(font, settings + 16);
    if (!w || !h || w > 4096 || h > 4096 || !cw || !ch || cw > 64 || ch > 64 ||
        !cols || cols > w / cw || w != word(font, footer + 8) || h != word(font, footer + 12)) return {};
    Bytes atlas(w * h);
    if (!xcde_decode_ui_r8(font.data() + image, length - 40, w, h, atlas.data())) return {};
    std::array<Glyph, 128> ascii;
    std::vector<Record> letters;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned metric = word(font, info + 4 * i), code = metric & 65535;
        if (mincho && (code < 32 || code > 126)) continue;
        if (!(code >= 32 && code <= 255) && code != 0x2013 && code != 0x2014 && code != 0x2019 &&
            code != 0x2026 && code != 0x2190 && code != 0x2192 && !voice_subtitles_uses_glyph(code)) continue;
        const unsigned x = i % cols * cw, y = i / cols * ch;
        const unsigned left = metric >> 16 & 255, advance = metric >> 24;
        const unsigned span = std::max(advance, 1u);
        if (y + ch > h || x + cw > w || x + left + span > w || advance > 64) return {};
        if (!mincho && code < ascii.size()) {
            auto &glyph = ascii[code];
            glyph.left = left;
            glyph.advance = advance;
            glyph.samples.resize(cw * ch);
            for (unsigned row = 0; row < ch; ++row)
                memcpy(glyph.samples.data() + row * cw, atlas.data() + (y + row) * w + x, cw);
        }
        Bytes mask(span * ch);
        for (unsigned row = 0; row < ch; ++row)
            for (unsigned col = 0; col < span; ++col)
                mask[row * span + col] = std::clamp((int(atlas[(y + row) * w + x + left + col]) - glyph_edge) * glyph_slope, 0, 255);
        const Box box = bounds(mask, span, ch, 1);
        Record letter;
        letter.code = code;
        if (box.right > box.left && box.bottom > box.top) {
            letter.width = box.right - box.left;
            letter.height = box.bottom - box.top;
            letter.top = box.top;
            letter.advance = letter.width + std::max(1, 7 - int(reduction));
            letter.pixels.resize(letter.width * letter.height);
            for (unsigned row = 0; row < letter.height; ++row)
                memcpy(letter.pixels.data() + row * letter.width,
                       mask.data() + (box.top + row) * span + box.left, letter.width);
            letter.field.resize(span * ch);
            for (unsigned row = 0; row < ch; ++row)
                memcpy(letter.field.data() + row * span, atlas.data() + (y + row) * w + x + left, span);
            letter.field_width = span;
            letter.field_height = ch;
            letter.field_left = box.left;
            letter.field_top = box.top;
        } else {
            letter.width = letter.height = 1;
            letter.advance = std::max(1, int(advance) - int(reduction));
            letter.pixels = {0};
        }
        letters.push_back(std::move(letter));
    }
    if (letters.empty() || (!mincho && !title_layers(ascii, cw, ch, reduction, records))) return {};
    for (Record &letter : letters) records.push_back(std::move(letter));
    return records;
}
} // namespace overlay_romfs
