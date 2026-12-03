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
    if (result.width > 1024 || result.height > 1024) return {};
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
static std::vector<Record> load() {
    std::vector<Record> records;
    if (!load_art(records)) return {};
    const Bytes font = read("font/standard.wifnt");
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
        if (!(code >= 32 && code <= 255) && code != 0x2013 && code != 0x2014 && code != 0x2019 &&
            code != 0x2026 && code != 0x2190 && code != 0x2192) continue;
        const unsigned x = i % cols * cw, y = i / cols * ch;
        const unsigned left = metric >> 16 & 255, advance = metric >> 24;
        const unsigned span = std::max(advance, 1u);
        if (y + ch > h || x + cw > w || x + left + span > w || advance > 64) return {};
        if (code < ascii.size()) {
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
    if (letters.empty() || !title_layers(ascii, cw, ch, reduction, records)) return {};
    for (Record &letter : letters) records.push_back(std::move(letter));
    return records;
}
} // namespace overlay_romfs
