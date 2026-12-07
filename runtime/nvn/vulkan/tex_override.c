// [XCDE] Hash-based HD Texture Override Loader.
#include "tex_override.h"
#include "tex_override_codec.h"
#include "vk.h"
#include "vkq.h"
#include "../tegra.h"
#include "../astc.h"
#include "../../platform.h"
#include "../../settings.h"
#include "../../host/utf8_path.h"
#include "../../platform/dir_utf8.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef struct {
    uint64_t hash;
    char *path;
    bool is_dds;
    TexBackend *alt[2];   // [0] = UNORM/linear, [1] = sRGB
    bool tried[2];
} OverrideEntry;

static OverrideEntry *g_entries;
static uint32_t g_nentries, g_cap;
static uint32_t *g_htab;       // open-addressed: 0 = empty, else 1-based index into g_entries
static uint32_t g_hmask;
static bool g_inited;
static bool g_dump_enabled;
static char g_dump_dir[1024];

// Already-dumped hash set (only allocated when XCDE_TEX_DUMP=1).
static uint64_t *g_dumped;
static uint32_t g_dumped_n, g_dumped_mask;

static const char *mods_base(char *buf, size_t size) {
    return xcde_utf8_getenv("XCDE_MODS_DIR", buf, size) ? buf : "mods";
}

static void htab_rebuild(uint32_t new_cap) {
    uint32_t sz = 64;
    while (sz < new_cap * 2u) sz <<= 1;
    uint32_t *nt = (uint32_t *)calloc(sz, sizeof *nt);
    if (!nt) return;
    uint32_t mask = sz - 1u;
    for (uint32_t i = 0; i < g_nentries; i++) {
        uint64_t h = g_entries[i].hash;
        uint32_t slot = (uint32_t)(h ^ (h >> 32)) & mask;
        while (nt[slot]) slot = (slot + 1u) & mask;
        nt[slot] = i + 1u;
    }
    free(g_htab);
    g_htab = nt;
    g_hmask = mask;
}

static uint32_t htab_find(uint64_t hash) {
    if (!g_htab || !g_nentries) return 0;
    uint32_t slot = (uint32_t)(hash ^ (hash >> 32)) & g_hmask;
    while (g_htab[slot]) {
        uint32_t id = g_htab[slot];
        if (g_entries[id - 1u].hash == hash) return id;
        slot = (slot + 1u) & g_hmask;
    }
    return 0;
}

static void register_override(uint64_t hash, const char *path, bool is_dds, bool same_dir_dds_priority) {
    uint32_t existing = htab_find(hash);
    if (existing) {
        OverrideEntry *e = &g_entries[existing - 1u];
        // Within the same directory, prefer .dds over .png; across mods, later mod always wins.
        if (same_dir_dds_priority && e->is_dds && !is_dds) return;
        char *dup = strdup(path);
        if (!dup) return;
        free(e->path);
        e->path = dup;
        e->is_dds = is_dds;
        return;
    }
    if (g_nentries == g_cap) {
        uint32_t nc = g_cap ? g_cap * 2u : 64u;
        OverrideEntry *ne = (OverrideEntry *)realloc(g_entries, (size_t)nc * sizeof *g_entries);
        if (!ne) return;
        g_entries = ne;
        g_cap = nc;
    }
    char *dup = strdup(path);
    if (!dup) return;
    OverrideEntry *e = &g_entries[g_nentries++];
    memset(e, 0, sizeof *e);
    e->hash = hash;
    e->path = dup;
    e->is_dds = is_dds;
    if (!g_htab || g_nentries * 2u >= g_hmask + 1u) {
        htab_rebuild(g_nentries);
    } else {
        uint32_t slot = (uint32_t)(hash ^ (hash >> 32)) & g_hmask;
        while (g_htab[slot]) slot = (slot + 1u) & g_hmask;
        g_htab[slot] = g_nentries;
    }
}

static int cmp_str_ptr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void scan_dir(const char *dir_path, int depth) {
    if (depth > 4) return;
    XcdeDir *d = xcde_opendir(dir_path);
    if (!d) return;

    char **names = NULL;
    size_t n = 0, cap = 0;
    XcdeDirent *ent;
    while ((ent = xcde_readdir(d))) {
        if (ent->d_name[0] == '.') continue;
        if (n == cap) {
            size_t nc = cap ? cap * 2 : 32;
            char **nn = (char **)realloc(names, nc * sizeof *names);
            if (!nn) break;
            names = nn;
            cap = nc;
        }
        names[n++] = strdup(ent->d_name);
    }
    xcde_closedir(d);
    if (!n) { free(names); return; }
    qsort(names, n, sizeof *names, cmp_str_ptr);

    for (size_t i = 0; i < n; i++) {
        char full[1400];
        if (snprintf(full, sizeof full, "%s/%s", dir_path, names[i]) >= (int)sizeof full) continue;
        struct stat st;
        if (xcde_utf8_stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            scan_dir(full, depth + 1);
        } else if (S_ISREG(st.st_mode)) {
            uint64_t hash = 0;
            bool is_dds = false;
            if (tex_override_parse_filename(names[i], &hash, &is_dds))
                register_override(hash, full, is_dds, true);
        }
    }
    for (size_t i = 0; i < n; i++) free(names[i]);
    free(names);
}

static void mkdir_parents(const char *path) {
    char tmp[1024];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof tmp) return;
    memcpy(tmp, path, n + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char c = *p;
            *p = '\0';
            xcde_utf8_mkdir(tmp);
            *p = c;
        }
    }
    xcde_utf8_mkdir(tmp);
}

static void tex_override_init(void) {
    if (g_inited) return;
    g_inited = true;

    const char *dump_env = getenv("XCDE_TEX_DUMP");
    if (dump_env && atoi(dump_env) != 0) {
        g_dump_enabled = true;
        if (!xcde_utf8_getenv("XCDE_TEX_DUMP_DIR", g_dump_dir, sizeof g_dump_dir))
            snprintf(g_dump_dir, sizeof g_dump_dir, "dump/textures");
        mkdir_parents(g_dump_dir);
        LOG("[tex-override] texture dumping enabled -> %s\n", g_dump_dir);
    }

    const char *disable_env = getenv("XCDE_NO_TEX_OVERRIDES");
    if (disable_env && atoi(disable_env) != 0) return;
    if (getenv("XCDE_NO_MODS")) return;

    // 1. Optional explicit override directory (useful for pack testing).
    char env_dir[1024];
    if (xcde_utf8_getenv("XCDE_TEX_OVERRIDE_DIR", env_dir, sizeof env_dir))
        scan_dir(env_dir, 0);

    // 2. Shared mods/textures/ directory.
    char mb[1024], shared_dir[1200];
    const char *mods = mods_base(mb, sizeof mb);
    snprintf(shared_dir, sizeof shared_dir, "%s/textures", mods);
    scan_dir(shared_dir, 0);

    // 3. Enabled mod packs: mods/<mod>/textures/ in sorted order (matches romfs_virtual.c).
    XcdeDir *md = xcde_opendir(mods);
    if (md) {
        char **mod_names = NULL;
        size_t nm = 0, cm = 0;
        XcdeDirent *ent;
        while ((ent = xcde_readdir(md))) {
            if (ent->d_name[0] == '.' || !strcmp(ent->d_name, "textures")) continue;
            if (!settings_mod_enabled(ent->d_name)) continue;
            if (nm == cm) {
                size_t nc = cm ? cm * 2 : 16;
                char **nn = (char **)realloc(mod_names, nc * sizeof *mod_names);
                if (!nn) break;
                mod_names = nn;
                cm = nc;
            }
            mod_names[nm++] = strdup(ent->d_name);
        }
        xcde_closedir(md);
        if (nm) {
            qsort(mod_names, nm, sizeof *mod_names, cmp_str_ptr);
            for (size_t i = 0; i < nm; i++) {
                char mod_tex[1400];
                if (snprintf(mod_tex, sizeof mod_tex, "%s/%s/textures", mods, mod_names[i]) < (int)sizeof mod_tex)
                    scan_dir(mod_tex, 0);
                free(mod_names[i]);
            }
        }
        free(mod_names);
    }

    if (g_nentries)
        LOG("[tex-override] indexed %u HD texture overrides\n", g_nentries);
}

// ================================================================== texture dumper
static bool dumped_mark(uint64_t hash) {
    if (hash == 0) hash = 1; // avoid empty sentinel
    if (!g_dumped || g_dumped_n * 2u >= g_dumped_mask + 1u) {
        uint32_t nsz = g_dumped ? (g_dumped_mask + 1u) * 2u : 1024u;
        uint64_t *nt = (uint64_t *)calloc(nsz, sizeof *nt);
        if (!nt) return false;
        uint32_t nm = nsz - 1u;
        if (g_dumped) {
            for (uint32_t i = 0; i <= g_dumped_mask; i++) {
                if (!g_dumped[i]) continue;
                uint32_t s = (uint32_t)(g_dumped[i] ^ (g_dumped[i] >> 32)) & nm;
                while (nt[s]) s = (s + 1u) & nm;
                nt[s] = g_dumped[i];
            }
            free(g_dumped);
        }
        g_dumped = nt;
        g_dumped_mask = nm;
    }
    uint32_t s = (uint32_t)(hash ^ (hash >> 32)) & g_dumped_mask;
    while (g_dumped[s]) {
        if (g_dumped[s] == hash) return false; // already dumped
        s = (s + 1u) & g_dumped_mask;
    }
    g_dumped[s] = hash;
    g_dumped_n++;
    return true;
}

static uint32_t nvn_format_to_dxgi(uint32_t fmt) {
    switch (fmt) {
    case 0x25: return 28; // RGBA8_UNORM
    case 0x38: case 0x37: return 29; // RGBA8_SRGB
    case 0x99: case 0x98: return 87; // BGRA8_UNORM
    case 0x9B: case 0x9A: return 91; // BGRA8_SRGB
    case 0x41: case 0x42: return 71; // BC1_UNORM
    case 0x45: case 0x46: return 72; // BC1_SRGB
    case 0x43: return 74; // BC2_UNORM
    case 0x47: return 75; // BC2_SRGB
    case 0x44: return 77; // BC3_UNORM
    case 0x48: return 78; // BC3_SRGB
    case 0x49: return 80; // BC4_UNORM
    case 0x4A: return 81; // BC4_SNORM
    case 0x4B: return 83; // BC5_UNORM
    case 0x4C: return 84; // BC5_SNORM
    case 0x50: return 95; // BC6H_UF16
    case 0x4F: return 96; // BC6H_SF16
    case 0x4D: return 98; // BC7_UNORM
    case 0x4E: return 99; // BC7_SRGB
    default: return 0;
    }
}

static void dump_texture(const NvnTexture *t, const TexBackend *b, const uint8_t *mem, uint64_t hash) {
    if (!dumped_mark(hash)) return;
    LevelLayout l = tegra_level(&t->layout, 0);
    if (!l.w || !l.h || !l.wb || !l.hb) return;

    char path[1400];
    if (b->astc_bw) {
        size_t blk_sz = (size_t)l.wb * l.hb * 16;
        size_t rgba_sz = (size_t)l.w * l.h * 4;
        uint8_t *blk = (uint8_t *)malloc(blk_sz);
        uint8_t *rgba = (uint8_t *)malloc(rgba_sz);
        if (blk && rgba) {
            tegra_deswizzle(mem, blk, l.wb, l.hb, 1, 16, l.block_height_log2, l.block_depth_log2);
            astc_decode_ldr(blk, l.w, l.h, b->astc_bw, b->astc_bh, b->astc_srgb, rgba);
            size_t plen = 0;
            uint8_t *png = tex_override_encode_png(rgba, l.w, l.h, &plen);
            if (png) {
                snprintf(path, sizeof path, "%s/%016llx_%ux%u_fmt%02x.png",
                         g_dump_dir, (unsigned long long)hash, l.w, l.h, t->format);
                FILE *f = xcde_utf8_fopen(path, "wb");
                if (f) { fwrite(png, 1, plen, f); fclose(f); }
                free(png);
            }
        }
        free(blk);
        free(rgba);
        return;
    }

    uint32_t dxgi = nvn_format_to_dxgi(t->format);
    if (!dxgi || !t->layout.fmt) return;
    uint32_t bpb = t->layout.fmt->bpb;
    size_t lin_sz = (size_t)l.wb * l.hb * bpb;
    uint8_t *lin = (uint8_t *)malloc(lin_sz);
    if (!lin) return;
    tegra_deswizzle(mem, lin, l.wb, l.hb, 1, bpb, l.block_height_log2, l.block_depth_log2);

    if (dxgi == 28 || dxgi == 29) {
        size_t plen = 0;
        uint8_t *png = tex_override_encode_png(lin, l.w, l.h, &plen);
        if (png) {
            snprintf(path, sizeof path, "%s/%016llx_%ux%u_fmt%02x.png",
                     g_dump_dir, (unsigned long long)hash, l.w, l.h, t->format);
            FILE *f = xcde_utf8_fopen(path, "wb");
            if (f) { fwrite(png, 1, plen, f); fclose(f); }
            free(png);
        }
    } else {
        uint8_t hdr[148];
        tex_override_write_dds_dx10_header(hdr, l.w, l.h, 1, dxgi, (uint32_t)lin_sz);
        snprintf(path, sizeof path, "%s/%016llx_%ux%u_fmt%02x.dds",
                 g_dump_dir, (unsigned long long)hash, l.w, l.h, t->format);
        FILE *f = xcde_utf8_fopen(path, "wb");
        if (f) {
            fwrite(hdr, 1, sizeof hdr, f);
            fwrite(lin, 1, lin_sz, f);
            fclose(f);
        }
    }
    free(lin);
}

// ================================================================== matching & upload
uint32_t vk_tex_override_match(const NvnTexture *t, const TexBackend *b, const uint8_t *mem, uint64_t mip0_size) {
    if (!g_inited) tex_override_init();
    if ((!g_nentries && !g_dump_enabled) || !mem || mip0_size == 0) return 0;
    uint64_t h = tex_override_fnv64(mem, (size_t)mip0_size);
    if (g_dump_enabled) dump_texture(t, b, mem, h);
    if (!g_nentries) return 0;
    return htab_find(h);
}

static uint8_t *read_file_bytes(const char *path, size_t *out_len) {
    FILE *f = xcde_utf8_fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0 || sz > (256l << 20) || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

static uint32_t calc_mip_levels(uint32_t w, uint32_t h) {
    uint32_t m = w > h ? w : h;
    uint32_t lv = 1;
    while (m > 1) { m >>= 1; lv++; }
    return lv;
}

static TexBackend *upload_dds_override(const uint8_t *buf, size_t len, bool want_srgb) {
    TexOverrideDdsInfo info;
    if (!tex_override_parse_dds(buf, len, &info)) return NULL;
    VkFormat vf = want_srgb ? info.vk_srgb : info.vk_unorm;
    VkImageCreateFlags flags = (info.vk_unorm != info.vk_srgb) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;

    TexBackend *alt = (TexBackend *)calloc(1, sizeof *alt);
    if (!alt) return NULL;
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = flags,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = vf,
        .extent = {info.width, info.height, 1},
        .mipLevels = info.mip_count,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &alt->image, &alt->mem, NULL) != VK_SUCCESS) {
        free(alt);
        return NULL;
    }
    alt->format = vf;
    alt->base_type = VK_IMAGE_VIEW_TYPE_2D;
    alt->width = info.width;
    alt->height = info.height;
    alt->depth = 1;
    alt->layers = 1;
    alt->levels = info.mip_count;
    alt->samples = 1;
    alt->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    alt->uploaded = true;
    alt->gpu_owned = true;
    alt->sx = 1.0f;
    alt->sy = 1.0f;

    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, alt->image, VK_IMAGE_ASPECT_COLOR_BIT);
    alt->cur_layout = VK_IMAGE_LAYOUT_GENERAL;

    size_t src_off = info.data_offset;
    uint32_t mw = info.width, mh = info.height;
    for (uint32_t lv = 0; lv < info.mip_count; lv++) {
        uint32_t wb = (mw + info.block_w - 1u) / info.block_w;
        uint32_t hb = (mh + info.block_h - 1u) / info.block_h;
        size_t msz = (size_t)wb * hb * info.bytes_per_block;
        VkSpan s = vk_transient(msz, 16);
        memcpy(s.ptr, buf + src_off, msz);
        VkBufferImageCopy rg = {
            .bufferOffset = s.off,
            .bufferRowLength = wb * info.block_w,
            .bufferImageHeight = hb * info.block_h,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, 1},
            .imageExtent = {mw, mh, 1},
        };
        vkCmdCopyBufferToImage(cb, s.buf, alt->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
        src_off += msz;
        mw = mw > 1 ? mw >> 1 : 1;
        mh = mh > 1 ? mh >> 1 : 1;
    }

    VkImageLayout final_layout = vk_optimal_layouts_on() ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    vk_tex_transition(cb, alt, final_layout);
    vk_full_barrier(cb);
    return alt;
}

static TexBackend *upload_png_override(const uint8_t *buf, size_t len, bool want_srgb) {
    uint32_t w = 0, h = 0;
    uint8_t *rgba = tex_override_decode_png(buf, len, &w, &h);
    if (!rgba) return NULL;

    VkFormat vf = want_srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, vf, &fp);
    bool can_blit = (fp.optimalTilingFeatures & (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)) ==
                    (VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT);
    uint32_t mips = can_blit ? calc_mip_levels(w, h) : 1;

    TexBackend *alt = (TexBackend *)calloc(1, sizeof *alt);
    if (!alt) { free(rgba); return NULL; }
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = vf,
        .extent = {w, h, 1},
        .mipLevels = mips,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 (mips > 1 ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0),
    };
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &alt->image, &alt->mem, NULL) != VK_SUCCESS) {
        free(rgba);
        free(alt);
        return NULL;
    }
    alt->format = vf;
    alt->base_type = VK_IMAGE_VIEW_TYPE_2D;
    alt->width = w;
    alt->height = h;
    alt->depth = 1;
    alt->layers = 1;
    alt->levels = mips;
    alt->samples = 1;
    alt->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    alt->uploaded = true;
    alt->gpu_owned = true;
    alt->sx = 1.0f;
    alt->sy = 1.0f;

    size_t sz = (size_t)w * h * 4;
    VkSpan s = vk_transient(sz, 16);
    memcpy(s.ptr, rgba, sz);
    free(rgba);

    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, alt->image, VK_IMAGE_ASPECT_COLOR_BIT);
    alt->cur_layout = VK_IMAGE_LAYOUT_GENERAL;
    VkBufferImageCopy rg = {
        .bufferOffset = s.off,
        .bufferRowLength = w,
        .bufferImageHeight = h,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {w, h, 1},
    };
    vkCmdCopyBufferToImage(cb, s.buf, alt->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);

    // Generate mip chain on GPU via linear blits (image stays in GENERAL until final transition).
    int32_t sw = (int32_t)w, sh = (int32_t)h;
    for (uint32_t lv = 1; lv < mips; lv++) {
        VkImageMemoryBarrier2 bar = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = alt->image,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, lv - 1u, 1, 0, 1},
        };
        VkDependencyInfo di = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .imageMemoryBarrierCount = 1,
            .pImageMemoryBarriers = &bar,
        };
        vkCmdPipelineBarrier2(cb, &di);

        int32_t dw = sw > 1 ? sw >> 1 : 1;
        int32_t dh = sh > 1 ? sh >> 1 : 1;
        VkImageBlit blit = {
            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv - 1u, 0, 1},
            .srcOffsets = {{0, 0, 0}, {sw, sh, 1}},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, 1},
            .dstOffsets = {{0, 0, 0}, {dw, dh, 1}},
        };
        vkCmdBlitImage(cb, alt->image, VK_IMAGE_LAYOUT_GENERAL, alt->image, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_LINEAR);
        sw = dw;
        sh = dh;
    }

    VkImageLayout final_layout = vk_optimal_layouts_on() ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    vk_tex_transition(cb, alt, final_layout);
    vk_full_barrier(cb);
    return alt;
}

TexBackend *vk_tex_override_backend(const TexBackend *b, bool want_srgb) {
    if (!b || !b->override_id) return NULL;
    uint32_t idx = b->override_id - 1u;
    if (idx >= g_nentries) return NULL;
    OverrideEntry *e = &g_entries[idx];
    int s = want_srgb ? 1 : 0;
    if (!e->alt[s] && !e->tried[s]) {
        e->tried[s] = true;
        size_t len = 0;
        uint8_t *buf = read_file_bytes(e->path, &len);
        if (buf) {
            e->alt[s] = e->is_dds ? upload_dds_override(buf, len, want_srgb)
                                  : upload_png_override(buf, len, want_srgb);
            free(buf);
            if (e->alt[s])
                LOG("[tex-override] loaded %016llx (%ux%u, %u mips, %s) <- %s\n",
                    (unsigned long long)e->hash, e->alt[s]->width, e->alt[s]->height,
                    e->alt[s]->levels, want_srgb ? "sRGB" : "UNORM", e->path);
            else
                LOG("[tex-override] failed to load %s\n", e->path);
        }
    }
    return e->alt[s];
}

static void release_alt_backend(TexBackend *alt) {
    if (!alt) return;
    vk_views_forget(alt);
    if (alt->image) vk_defer_image(alt->image, alt->mem);
    free(alt);
}

void vk_tex_override_reset(void) {
    for (uint32_t i = 0; i < g_nentries; i++) {
        for (int s = 0; s < 2; s++) {
            release_alt_backend(g_entries[i].alt[s]);
            g_entries[i].alt[s] = NULL;
            g_entries[i].tried[s] = false;
        }
    }
    free(g_dumped);
    g_dumped = NULL;
    g_dumped_n = 0;
    g_dumped_mask = 0;
}
