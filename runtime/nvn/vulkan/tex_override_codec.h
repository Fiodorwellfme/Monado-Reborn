// [XCDE] Hash-based HD Texture Override Loader: canonical FNV-1a hashing,
// filename hash parsing, DDS (DX9/DX10 BC1-BC7/RGBA8) parser/writer, and
// lightweight zlib-backed PNG decoder/writer.
// Pure C, header-only so native unit tests can exercise all codecs directly.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#ifndef TEX_OVERRIDE_NO_VULKAN
#include <vulkan/vulkan.h>
#else
// Minimal VkFormat constants for headless codec tests without Vulkan headers.
typedef uint32_t VkFormat;
enum {
    VK_FORMAT_UNDEFINED = 0,
    VK_FORMAT_R8G8B8A8_UNORM = 37,
    VK_FORMAT_R8G8B8A8_SRGB = 43,
    VK_FORMAT_B8G8R8A8_UNORM = 44,
    VK_FORMAT_B8G8R8A8_SRGB = 50,
    VK_FORMAT_BC1_RGBA_UNORM_BLOCK = 133,
    VK_FORMAT_BC1_RGBA_SRGB_BLOCK = 134,
    VK_FORMAT_BC2_UNORM_BLOCK = 135,
    VK_FORMAT_BC2_SRGB_BLOCK = 136,
    VK_FORMAT_BC3_UNORM_BLOCK = 137,
    VK_FORMAT_BC3_SRGB_BLOCK = 138,
    VK_FORMAT_BC4_UNORM_BLOCK = 139,
    VK_FORMAT_BC4_SNORM_BLOCK = 140,
    VK_FORMAT_BC5_UNORM_BLOCK = 141,
    VK_FORMAT_BC5_SNORM_BLOCK = 142,
    VK_FORMAT_BC6H_UFLOAT_BLOCK = 143,
    VK_FORMAT_BC6H_SFLOAT_BLOCK = 144,
    VK_FORMAT_BC7_UNORM_BLOCK = 145,
    VK_FORMAT_BC7_SRGB_BLOCK = 146,
};
#endif

// Canonical, CPU-independent 64-bit FNV-1a hash (matches prompt_swap.c).
static inline uint64_t tex_override_fnv64(const uint8_t *p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

static inline int tex_override_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static inline bool tex_override_strieq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
        char cb = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (ca != cb) return false;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

// Parse "<16-hex>[_<label>].dds" or "<16-hex>[_<label>].png" (case-insensitive).
// Returns true on match, writing hash and is_dds (true=.dds, false=.png).
static inline bool tex_override_parse_filename(const char *name, uint64_t *out_hash, bool *out_is_dds) {
    if (!name || !out_hash || !out_is_dds) return false;
    uint64_t h = 0;
    for (int i = 0; i < 16; i++) {
        int v = tex_override_hex_nibble(name[i]);
        if (v < 0) return false;
        h = (h << 4) | (uint64_t)v;
    }
    // Character after 16 hex digits must be '.', '_', or '-'.
    char sep = name[16];
    if (sep != '.' && sep != '_' && sep != '-') return false;
    const char *dot = strrchr(name + 16, '.');
    if (!dot) return false;
    bool is_dds = false;
    if (tex_override_strieq(dot, ".dds")) is_dds = true;
    else if (tex_override_strieq(dot, ".png")) is_dds = false;
    else return false;
    *out_hash = h;
    *out_is_dds = is_dds;
    return true;
}

// ================================================================== DDS parser
static inline uint32_t tex_rd32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint32_t tex_rd32_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void tex_wr32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void tex_wr32_be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xffu);
    p[1] = (uint8_t)((v >> 16) & 0xffu);
    p[2] = (uint8_t)((v >> 8) & 0xffu);
    p[3] = (uint8_t)(v & 0xffu);
}

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t mip_count;
    uint32_t block_w;
    uint32_t block_h;
    uint32_t bytes_per_block;
    VkFormat vk_unorm;
    VkFormat vk_srgb;
    bool file_is_srgb;
    size_t data_offset;
    size_t total_data_bytes;
} TexOverrideDdsInfo;

static inline size_t tex_override_dds_mip_size(uint32_t w, uint32_t h, uint32_t bw, uint32_t bh, uint32_t bpb) {
    uint32_t wb = (w + bw - 1u) / bw;
    uint32_t hb = (h + bh - 1u) / bh;
    return (size_t)wb * (size_t)hb * (size_t)bpb;
}

static inline bool tex_override_dxgi_info(uint32_t dxgi, TexOverrideDdsInfo *out) {
    switch (dxgi) {
    case 28: // DXGI_FORMAT_R8G8B8A8_UNORM
    case 29: // DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
        out->block_w = 1; out->block_h = 1; out->bytes_per_block = 4;
        out->vk_unorm = VK_FORMAT_R8G8B8A8_UNORM; out->vk_srgb = VK_FORMAT_R8G8B8A8_SRGB;
        out->file_is_srgb = (dxgi == 29);
        return true;
    case 87: // DXGI_FORMAT_B8G8R8A8_UNORM
    case 91: // DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
        out->block_w = 1; out->block_h = 1; out->bytes_per_block = 4;
        out->vk_unorm = VK_FORMAT_B8G8R8A8_UNORM; out->vk_srgb = VK_FORMAT_B8G8R8A8_SRGB;
        out->file_is_srgb = (dxgi == 91);
        return true;
    case 71: // DXGI_FORMAT_BC1_UNORM
    case 72: // DXGI_FORMAT_BC1_UNORM_SRGB
        out->block_w = 4; out->block_h = 4; out->bytes_per_block = 8;
        out->vk_unorm = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; out->vk_srgb = VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
        out->file_is_srgb = (dxgi == 72);
        return true;
    case 74: // DXGI_FORMAT_BC2_UNORM
    case 75: // DXGI_FORMAT_BC2_UNORM_SRGB
        out->block_w = 4; out->block_h = 4; out->bytes_per_block = 16;
        out->vk_unorm = VK_FORMAT_BC2_UNORM_BLOCK; out->vk_srgb = VK_FORMAT_BC2_SRGB_BLOCK;
        out->file_is_srgb = (dxgi == 75);
        return true;
    case 77: // DXGI_FORMAT_BC3_UNORM
    case 78: // DXGI_FORMAT_BC3_UNORM_SRGB
        out->block_w = 4; out->block_h = 4; out->bytes_per_block = 16;
        out->vk_unorm = VK_FORMAT_BC3_UNORM_BLOCK; out->vk_srgb = VK_FORMAT_BC3_SRGB_BLOCK;
        out->file_is_srgb = (dxgi == 78);
        return true;
    case 80: // DXGI_FORMAT_BC4_UNORM
        out->block_w = 4; out->block_h = 4; out->bytes_per_block = 8;
        out->vk_unorm = VK_FORMAT_BC4_UNORM_BLOCK; out->vk_srgb = VK_FORMAT_BC4_UNORM_BLOCK;
        out->file_is_srgb = false;
        return true;
    case 81: // DXGI_FORMAT_BC4_SNORM
        out->block_w = 4; out->block_h = 4; out->bytes_per_block = 8;
        out->vk_unorm = VK_FORMAT_BC4_SNORM_BLOCK; out->vk_srgb = VK_FORMAT_BC4_SNORM_BLOCK;
        out->file_is_srgb = false;
        return true;
    case 83: // DXGI_FORMAT_BC5_UNORM
        out->block_w = 4; out->block_h = 4; out->bytes_per_block = 16;
        out->vk_unorm = VK_FORMAT_BC5_UNORM_BLOCK; out->vk_srgb = VK_FORMAT_BC5_UNORM_BLOCK;
        out->file_is_srgb = false;
        return true;
    case 84: // DXGI_FORMAT_BC5_SNORM
        out->block_w = 4; out->block_h = 4; out->bytes_per_block = 16;
        out->vk_unorm = VK_FORMAT_BC5_SNORM_BLOCK; out->vk_srgb = VK_FORMAT_BC5_SNORM_BLOCK;
        out->file_is_srgb = false;
        return true;
    case 95: // DXGI_FORMAT_BC6H_UF16
        out->block_w = 4; out->block_h = 4; out->bytes_per_block = 16;
        out->vk_unorm = VK_FORMAT_BC6H_UFLOAT_BLOCK; out->vk_srgb = VK_FORMAT_BC6H_UFLOAT_BLOCK;
        out->file_is_srgb = false;
        return true;
    case 96: // DXGI_FORMAT_BC6H_SF16
        out->block_w = 4; out->block_h = 4; out->bytes_per_block = 16;
        out->vk_unorm = VK_FORMAT_BC6H_SFLOAT_BLOCK; out->vk_srgb = VK_FORMAT_BC6H_SFLOAT_BLOCK;
        out->file_is_srgb = false;
        return true;
    case 98: // DXGI_FORMAT_BC7_UNORM
    case 99: // DXGI_FORMAT_BC7_UNORM_SRGB
        out->block_w = 4; out->block_h = 4; out->bytes_per_block = 16;
        out->vk_unorm = VK_FORMAT_BC7_UNORM_BLOCK; out->vk_srgb = VK_FORMAT_BC7_SRGB_BLOCK;
        out->file_is_srgb = (dxgi == 99);
        return true;
    default:
        return false;
    }
}

static inline bool tex_override_parse_dds(const uint8_t *buf, size_t len, TexOverrideDdsInfo *out) {
    if (!buf || !out || len < 128) return false;
    if (memcmp(buf, "DDS ", 4) != 0) return false;
    if (tex_rd32_le(buf + 4) != 124) return false;
    memset(out, 0, sizeof *out);

    uint32_t height = tex_rd32_le(buf + 12);
    uint32_t width = tex_rd32_le(buf + 16);
    uint32_t mips = tex_rd32_le(buf + 28);
    if (width == 0 || height == 0 || width > 16384 || height > 16384) return false;
    if (mips == 0) mips = 1;
    if (mips > 16) mips = 16;

    uint32_t pf_size = tex_rd32_le(buf + 76);
    if (pf_size != 32) return false;
    uint32_t pf_flags = tex_rd32_le(buf + 80);
    const uint8_t *fourcc = buf + 84;
    uint32_t rgb_bits = tex_rd32_le(buf + 88);
    uint32_t rmask = tex_rd32_le(buf + 92);
    uint32_t gmask = tex_rd32_le(buf + 96);
    uint32_t bmask = tex_rd32_le(buf + 100);
    uint32_t amask = tex_rd32_le(buf + 104);

    size_t data_off = 128;
    if (pf_flags & 0x4u /* DDPF_FOURCC */) {
        if (!memcmp(fourcc, "DX10", 4)) {
            if (len < 148) return false;
            uint32_t dxgi = tex_rd32_le(buf + 128);
            uint32_t dim = tex_rd32_le(buf + 132);
            uint32_t array_sz = tex_rd32_le(buf + 140);
            if (dim != 3 /* D3D10_RESOURCE_DIMENSION_TEXTURE2D */) return false;
            if (array_sz > 1) return false;
            if (!tex_override_dxgi_info(dxgi, out)) return false;
            data_off = 148;
        } else if (!memcmp(fourcc, "DXT1", 4)) {
            tex_override_dxgi_info(71, out);
        } else if (!memcmp(fourcc, "DXT3", 4)) {
            tex_override_dxgi_info(74, out);
        } else if (!memcmp(fourcc, "DXT5", 4)) {
            tex_override_dxgi_info(77, out);
        } else if (!memcmp(fourcc, "ATI1", 4) || !memcmp(fourcc, "BC4U", 4)) {
            tex_override_dxgi_info(80, out);
        } else if (!memcmp(fourcc, "BC4S", 4)) {
            tex_override_dxgi_info(81, out);
        } else if (!memcmp(fourcc, "ATI2", 4) || !memcmp(fourcc, "BC5U", 4)) {
            tex_override_dxgi_info(83, out);
        } else if (!memcmp(fourcc, "BC5S", 4)) {
            tex_override_dxgi_info(84, out);
        } else {
            return false;
        }
    } else if ((pf_flags & 0x40u /* DDPF_RGB */) && rgb_bits == 32) {
        if (rmask == 0x000000ffu && gmask == 0x0000ff00u && bmask == 0x00ff0000u &&
            (amask == 0xff000000u || amask == 0)) {
            tex_override_dxgi_info(28, out);
        } else if (rmask == 0x00ff0000u && gmask == 0x0000ff00u && bmask == 0x000000ffu &&
                   (amask == 0xff000000u || amask == 0)) {
            tex_override_dxgi_info(87, out);
        } else {
            return false;
        }
    } else {
        return false;
    }

    // Validate mip chain fits inside file; clamp mip_count if trailing mips are absent.
    uint32_t valid_mips = 0;
    size_t total = 0;
    uint32_t mw = width, mh = height;
    for (uint32_t lv = 0; lv < mips; lv++) {
        size_t msz = tex_override_dds_mip_size(mw, mh, out->block_w, out->block_h, out->bytes_per_block);
        if (data_off + total + msz > len) break;
        total += msz;
        valid_mips++;
        if (mw == 1 && mh == 1) break;
        mw = mw > 1 ? mw >> 1 : 1;
        mh = mh > 1 ? mh >> 1 : 1;
    }
    if (valid_mips == 0) return false;

    out->width = width;
    out->height = height;
    out->mip_count = valid_mips;
    out->data_offset = data_off;
    out->total_data_bytes = total;
    return true;
}

// Write a DX10 DDS header (148 bytes) for texture dumping.
static inline void tex_override_write_dds_dx10_header(uint8_t hdr[148], uint32_t w, uint32_t h,
                                                      uint32_t mips, uint32_t dxgi_fmt, uint32_t pitch_or_lin) {
    memset(hdr, 0, 148);
    memcpy(hdr, "DDS ", 4);
    tex_wr32_le(hdr + 4, 124);
    tex_wr32_le(hdr + 8, 0x1u | 0x2u | 0x4u | 0x1000u | (mips > 1 ? 0x20000u : 0u));
    tex_wr32_le(hdr + 12, h);
    tex_wr32_le(hdr + 16, w);
    tex_wr32_le(hdr + 20, pitch_or_lin);
    tex_wr32_le(hdr + 28, mips ? mips : 1);
    tex_wr32_le(hdr + 76, 32);
    tex_wr32_le(hdr + 80, 0x4u); // DDPF_FOURCC
    memcpy(hdr + 84, "DX10", 4);
    tex_wr32_le(hdr + 108, 0x1000u | (mips > 1 ? 0x400008u : 0u));
    tex_wr32_le(hdr + 128, dxgi_fmt);
    tex_wr32_le(hdr + 132, 3); // D3D10_RESOURCE_DIMENSION_TEXTURE2D
    tex_wr32_le(hdr + 140, 1); // arraySize
}

// ================================================================== PNG decoder (zlib-backed)
static inline uint8_t tex_png_paeth(int a, int b, int c) {
    int p = a + b - c;
    int pa = p >= a ? p - a : a - p;
    int pb = p >= b ? p - b : b - p;
    int pc = p >= c ? p - c : c - p;
    if (pa <= pb && pa <= pc) return (uint8_t)a;
    if (pb <= pc) return (uint8_t)b;
    return (uint8_t)c;
}

// Decode a non-interlaced 8-bit PNG into newly allocated RGBA8 buffer (caller frees).
static inline uint8_t *tex_override_decode_png(const uint8_t *buf, size_t len, uint32_t *out_w, uint32_t *out_h) {
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (!buf || !out_w || !out_h || len < 33 || memcmp(buf, sig, 8) != 0) return NULL;

    uint32_t w = 0, h = 0;
    uint8_t bit_depth = 0, color_type = 0, interlace = 0;
    bool have_ihdr = false;
    uint8_t palette[256 * 3];
    uint8_t pal_alpha[256];
    memset(palette, 0, sizeof palette);
    memset(pal_alpha, 255, sizeof pal_alpha);
    uint32_t pal_entries = 0;

    uint8_t *idat = NULL;
    size_t idat_len = 0, idat_cap = 0;

    size_t pos = 8;
    while (pos + 12 <= len) {
        uint32_t clen = tex_rd32_be(buf + pos);
        const uint8_t *ctype = buf + pos + 4;
        if (pos + 12 + (size_t)clen > len) { free(idat); return NULL; }
        const uint8_t *cdata = buf + pos + 8;

        if (!memcmp(ctype, "IHDR", 4)) {
            if (clen < 13) { free(idat); return NULL; }
            w = tex_rd32_be(cdata);
            h = tex_rd32_be(cdata + 4);
            bit_depth = cdata[8];
            color_type = cdata[9];
            uint8_t comp = cdata[10], filt = cdata[11];
            interlace = cdata[12];
            if (w == 0 || h == 0 || w > 16384 || h > 16384 || comp != 0 || filt != 0 || interlace != 0) {
                free(idat);
                return NULL;
            }
            if (bit_depth != 8) { free(idat); return NULL; }
            have_ihdr = true;
        } else if (!memcmp(ctype, "PLTE", 4)) {
            pal_entries = clen / 3;
            if (pal_entries > 256) pal_entries = 256;
            memcpy(palette, cdata, pal_entries * 3);
        } else if (!memcmp(ctype, "tRNS", 4)) {
            uint32_t n = clen < 256 ? clen : 256;
            memcpy(pal_alpha, cdata, n);
        } else if (!memcmp(ctype, "IDAT", 4)) {
            if (idat_len + clen > idat_cap) {
                size_t nc = idat_cap ? idat_cap * 2 : 65536;
                while (nc < idat_len + clen) nc *= 2;
                uint8_t *ni = (uint8_t *)realloc(idat, nc);
                if (!ni) { free(idat); return NULL; }
                idat = ni;
                idat_cap = nc;
            }
            memcpy(idat + idat_len, cdata, clen);
            idat_len += clen;
        } else if (!memcmp(ctype, "IEND", 4)) {
            break;
        }
        pos += 12 + (size_t)clen;
    }

    if (!have_ihdr || !idat || idat_len == 0) { free(idat); return NULL; }
    uint32_t bpp = 0;
    switch (color_type) {
    case 0: bpp = 1; break; // Gray
    case 2: bpp = 3; break; // RGB
    case 3: bpp = 1; break; // Indexed
    case 4: bpp = 2; break; // Gray+Alpha
    case 6: bpp = 4; break; // RGBA
    default: free(idat); return NULL;
    }

    size_t stride = (size_t)w * bpp;
    size_t raw_sz = (size_t)h * (1 + stride);
    uint8_t *raw = (uint8_t *)malloc(raw_sz);
    if (!raw) { free(idat); return NULL; }

    uLongf dst_len = (uLongf)raw_sz;
    int zr = uncompress(raw, &dst_len, idat, (uLong)idat_len);
    free(idat);
    if (zr != Z_OK || dst_len != raw_sz) { free(raw); return NULL; }

    // Unfilter scanlines in-place.
    uint8_t *prev = NULL;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *row = raw + (size_t)y * (1 + stride);
        uint8_t f = row[0];
        uint8_t *cur = row + 1;
        switch (f) {
        case 0: break;
        case 1: // Sub
            for (size_t i = bpp; i < stride; i++) cur[i] = (uint8_t)(cur[i] + cur[i - bpp]);
            break;
        case 2: // Up
            if (prev) for (size_t i = 0; i < stride; i++) cur[i] = (uint8_t)(cur[i] + prev[i]);
            break;
        case 3: // Average
            for (size_t i = 0; i < stride; i++) {
                int a = i >= bpp ? cur[i - bpp] : 0;
                int b = prev ? prev[i] : 0;
                cur[i] = (uint8_t)(cur[i] + ((a + b) >> 1));
            }
            break;
        case 4: // Paeth
            for (size_t i = 0; i < stride; i++) {
                int a = i >= bpp ? cur[i - bpp] : 0;
                int b = prev ? prev[i] : 0;
                int c = (prev && i >= bpp) ? prev[i - bpp] : 0;
                cur[i] = (uint8_t)(cur[i] + tex_png_paeth(a, b, c));
            }
            break;
        default:
            free(raw);
            return NULL;
        }
        prev = cur;
    }

    uint8_t *rgba = (uint8_t *)malloc((size_t)w * h * 4);
    if (!rgba) { free(raw); return NULL; }
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *src = raw + (size_t)y * (1 + stride) + 1;
        uint8_t *dst = rgba + (size_t)y * w * 4;
        if (color_type == 6) {
            memcpy(dst, src, (size_t)w * 4);
        } else if (color_type == 2) {
            for (uint32_t x = 0; x < w; x++) {
                dst[x * 4 + 0] = src[x * 3 + 0];
                dst[x * 4 + 1] = src[x * 3 + 1];
                dst[x * 4 + 2] = src[x * 3 + 2];
                dst[x * 4 + 3] = 255;
            }
        } else if (color_type == 4) {
            for (uint32_t x = 0; x < w; x++) {
                uint8_t g = src[x * 2 + 0];
                dst[x * 4 + 0] = g; dst[x * 4 + 1] = g; dst[x * 4 + 2] = g;
                dst[x * 4 + 3] = src[x * 2 + 1];
            }
        } else if (color_type == 0) {
            for (uint32_t x = 0; x < w; x++) {
                uint8_t g = src[x];
                dst[x * 4 + 0] = g; dst[x * 4 + 1] = g; dst[x * 4 + 2] = g; dst[x * 4 + 3] = 255;
            }
        } else if (color_type == 3) {
            for (uint32_t x = 0; x < w; x++) {
                uint8_t idx = src[x];
                dst[x * 4 + 0] = palette[idx * 3 + 0];
                dst[x * 4 + 1] = palette[idx * 3 + 1];
                dst[x * 4 + 2] = palette[idx * 3 + 2];
                dst[x * 4 + 3] = pal_alpha[idx];
            }
        }
    }
    free(raw);
    *out_w = w;
    *out_h = h;
    return rgba;
}

// Encode RGBA8 pixels into a valid PNG buffer (caller frees). Used by texture dumper & tests.
static inline uint8_t *tex_override_encode_png(const uint8_t *rgba, uint32_t w, uint32_t h, size_t *out_len) {
    if (!rgba || !w || !h || !out_len) return NULL;
    size_t row_sz = 1 + (size_t)w * 4;
    size_t raw_sz = row_sz * h;
    uint8_t *raw = (uint8_t *)malloc(raw_sz);
    if (!raw) return NULL;
    for (uint32_t y = 0; y < h; y++) {
        raw[(size_t)y * row_sz] = 0; // Filter None
        memcpy(raw + (size_t)y * row_sz + 1, rgba + (size_t)y * w * 4, (size_t)w * 4);
    }
    uLongf zlen = compressBound((uLong)raw_sz);
    uint8_t *zbuf = (uint8_t *)malloc(zlen);
    if (!zbuf) { free(raw); return NULL; }
    int zr = compress2(zbuf, &zlen, raw, (uLong)raw_sz, 1);
    free(raw);
    if (zr != Z_OK) { free(zbuf); return NULL; }

    size_t total = 8 + (12 + 13) + (12 + (size_t)zlen) + 12;
    uint8_t *out = (uint8_t *)malloc(total);
    if (!out) { free(zbuf); return NULL; }
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    size_t off = 0;
    memcpy(out + off, sig, 8); off += 8;

    // IHDR
    tex_wr32_be(out + off, 13); off += 4;
    memcpy(out + off, "IHDR", 4);
    tex_wr32_be(out + off + 4, w);
    tex_wr32_be(out + off + 8, h);
    out[off + 12] = 8; // bit depth
    out[off + 13] = 6; // RGBA
    out[off + 14] = 0; out[off + 15] = 0; out[off + 16] = 0;
    uint32_t crc = (uint32_t)crc32(0, out + off, 4 + 13);
    off += 4 + 13;
    tex_wr32_be(out + off, crc); off += 4;

    // IDAT
    tex_wr32_be(out + off, (uint32_t)zlen); off += 4;
    memcpy(out + off, "IDAT", 4);
    memcpy(out + off + 4, zbuf, zlen);
    crc = (uint32_t)crc32(0, out + off, (uInt)(4 + zlen));
    off += 4 + (size_t)zlen;
    tex_wr32_be(out + off, crc); off += 4;
    free(zbuf);

    // IEND
    tex_wr32_be(out + off, 0); off += 4;
    memcpy(out + off, "IEND", 4);
    crc = (uint32_t)crc32(0, out + off, 4);
    off += 4;
    tex_wr32_be(out + off, crc); off += 4;

    *out_len = off;
    return out;
}
