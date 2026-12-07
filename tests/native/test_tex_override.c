// [XCDE] Unit tests for Hash-based HD Texture Override Loader codecs (FNV-1a, filename parser, DDS DX9/DX10, PNG).
#define TEX_OVERRIDE_NO_VULKAN
#include "../../runtime/nvn/vulkan/tex_override_codec.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_fnv_and_filenames(void) {
    const uint8_t sample[] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};
    uint64_t h1 = tex_override_fnv64(sample, sizeof sample);
    uint64_t h2 = tex_override_fnv64(sample, sizeof sample);
    assert(h1 == h2 && h1 != 0);

    uint64_t parsed = 0;
    bool is_dds = false;
    assert(tex_override_parse_filename("0123456789abcdef.dds", &parsed, &is_dds));
    assert(parsed == 0x0123456789abcdefull && is_dds);

    assert(tex_override_parse_filename("FEDCBA9876543210_shulk_face.PNG", &parsed, &is_dds));
    assert(parsed == 0xfedcba9876543210ull && !is_dds);

    assert(tex_override_parse_filename("aabbccddeeff0011-terrain.DDS", &parsed, &is_dds));
    assert(parsed == 0xaabbccddeeff0011ull && is_dds);

    assert(!tex_override_parse_filename("0123456789abcde.dds", &parsed, &is_dds));     // 15 hex chars
    assert(!tex_override_parse_filename("0123456789abcdef.jpg", &parsed, &is_dds));    // unsupported ext
    assert(!tex_override_parse_filename("0123456789abcdefX.dds", &parsed, &is_dds));   // bad separator
    assert(!tex_override_parse_filename("zzzzzzzzzzzzzzzz.png", &parsed, &is_dds));   // non-hex
}

static void test_dds_dx10_bc7_mipchain(void) {
    // 8x8 BC7_UNORM_SRGB with 4 mips: 8x8 (64B) + 4x4 (16B) + 2x2 (16B) + 1x1 (16B) = 112B.
    uint8_t buf[148 + 112];
    memset(buf, 0xab, sizeof buf);
    tex_override_write_dds_dx10_header(buf, 8, 8, 4, 99 /* DXGI_FORMAT_BC7_UNORM_SRGB */, 64);

    TexOverrideDdsInfo info;
    assert(tex_override_parse_dds(buf, sizeof buf, &info));
    assert(info.width == 8 && info.height == 8);
    assert(info.mip_count == 4);
    assert(info.block_w == 4 && info.block_h == 4 && info.bytes_per_block == 16);
    assert(info.vk_unorm == VK_FORMAT_BC7_UNORM_BLOCK);
    assert(info.vk_srgb == VK_FORMAT_BC7_SRGB_BLOCK);
    assert(info.file_is_srgb);
    assert(info.data_offset == 148 && info.total_data_bytes == 112);

    // Truncated after mip 1 -> should gracefully clamp to 2 valid mips.
    assert(tex_override_parse_dds(buf, 148 + 64 + 16, &info));
    assert(info.mip_count == 2 && info.total_data_bytes == 80);

    // Truncated before mip 0 completes -> rejected.
    assert(!tex_override_parse_dds(buf, 148 + 32, &info));
}

static void test_dds_dx9_dxt1_and_rgba8(void) {
    // DX9 DXT1 4x4 (8 bytes)
    uint8_t dxt1[128 + 8];
    memset(dxt1, 0, sizeof dxt1);
    memcpy(dxt1, "DDS ", 4);
    tex_wr32_le(dxt1 + 4, 124);
    tex_wr32_le(dxt1 + 12, 4);
    tex_wr32_le(dxt1 + 16, 4);
    tex_wr32_le(dxt1 + 28, 1);
    tex_wr32_le(dxt1 + 76, 32);
    tex_wr32_le(dxt1 + 80, 0x4u);
    memcpy(dxt1 + 84, "DXT1", 4);

    TexOverrideDdsInfo info;
    assert(tex_override_parse_dds(dxt1, sizeof dxt1, &info));
    assert(info.vk_unorm == VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
    assert(info.vk_srgb == VK_FORMAT_BC1_RGBA_SRGB_BLOCK);
    assert(info.data_offset == 128 && info.total_data_bytes == 8);

    // Uncompressed RGBA8 2x2 (16 bytes)
    uint8_t rgba[128 + 16];
    memset(rgba, 0, sizeof rgba);
    memcpy(rgba, "DDS ", 4);
    tex_wr32_le(rgba + 4, 124);
    tex_wr32_le(rgba + 12, 2);
    tex_wr32_le(rgba + 16, 2);
    tex_wr32_le(rgba + 76, 32);
    tex_wr32_le(rgba + 80, 0x41u); // DDPF_RGB | DDPF_ALPHAPIXELS
    tex_wr32_le(rgba + 88, 32);
    tex_wr32_le(rgba + 92, 0x000000ffu);
    tex_wr32_le(rgba + 96, 0x0000ff00u);
    tex_wr32_le(rgba + 100, 0x00ff0000u);
    tex_wr32_le(rgba + 104, 0xff000000u);

    assert(tex_override_parse_dds(rgba, sizeof rgba, &info));
    assert(info.vk_unorm == VK_FORMAT_R8G8B8A8_UNORM);
    assert(info.block_w == 1 && info.bytes_per_block == 4 && info.total_data_bytes == 16);
}

static void test_png_roundtrip(void) {
    const uint32_t w = 7, h = 5;
    uint8_t src[7 * 5 * 4];
    for (uint32_t i = 0; i < sizeof src; i++) src[i] = (uint8_t)((i * 37u + 13u) & 0xffu);

    size_t png_len = 0;
    uint8_t *png = tex_override_encode_png(src, w, h, &png_len);
    assert(png && png_len > 33);

    uint32_t dw = 0, dh = 0;
    uint8_t *dec = tex_override_decode_png(png, png_len, &dw, &dh);
    assert(dec && dw == w && dh == h);
    assert(memcmp(src, dec, sizeof src) == 0);

    free(dec);
    free(png);
}

int main(void) {
    test_fnv_and_filenames();
    test_dds_dx10_bc7_mipchain();
    test_dds_dx9_dxt1_and_rgba8();
    test_png_roundtrip();
    puts("test_tex_override: OK");
    return 0;
}
