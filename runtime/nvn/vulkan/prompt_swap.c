// [XCDE] GitHub #366: Dynamic button prompts based on active input device.
//
// When button_icons = auto (the default), the virtual romfs serves the vanilla Switch .wilay prompt
// files so their Tegra block-linear mip-0 bytes enter guest memory unchanged. On upload, textures.c
// tags matching TexBackends with a 1-based prompt_id. At view/bind time, vk_prompt_backend() returns
// a lazily uploaded companion TexBackend for the active input device:
//   - Keyboard/Mouse (!input_using_gamepad()): drawn by kbicons_make() from live key bindings
//   - Xbox controller (input_pad_family() == 1): mods/icons_xbox/romfs/... if installed, else Switch
//   - PlayStation controller (input_pad_family() == 2): mods/icons_playstation/romfs/... if installed, else Switch
//   - Nintendo / other controller: vanilla Switch (the game's own TexBackend, zero extra upload)
// Switching devices simply bumps vk_view_gen++, invalidating exec.c's per-frame texture view memo.
#include "prompt_swap.h"
#include "vk.h"
#include "vkq.h"
#include "../tegra.h"
#include "../../input_bind.h"
#include "../../platform.h"
#include "../../settings.h"
#include "../../host/utf8_path.h"
#include "../../platform/dir_utf8.h"
#include "../../services/game_files.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <zlib.h>

extern uint32_t vk_view_gen;
extern int input_pad_family(void);

typedef struct { const char *file; int tex; } KbIconTarget;
extern int kbicons_targets(KbIconTarget *out, int max);
extern uint8_t *kbicons_make_style(const char *path, int style, uint64_t *len);
extern uint64_t kbicons_bind_hash(void);
extern uint64_t kbicons_pad_bind_hash(void);

enum {
    PROMPT_MODE_SWITCH = 0,
    PROMPT_MODE_KEYBOARD = 1,
    PROMPT_MODE_XBOX = 2,
    PROMPT_MODE_PLAYSTATION = 3,
    PROMPT_MODE_COUNT = 4
};

typedef struct {
    char rel_path[128];         // e.g. "menu/image/icon_button_hud.wilay"
    int tex_idx;                // texture index inside LAHD / LAGP table
    uint32_t width, height;     // base texture dimensions
    uint32_t base_mibl_fmt;     // base mibl format (37/68/77/...)
    uint64_t base_mip0_size;    // mip 0 byte size in Tegra block-linear layout
    uint64_t base_mip0_hash;    // 64-bit FNV-1a hash of base mip 0 bytes
    bool has_kb;
    bool has_xbox_mod;
    bool has_ps_mod;
    bool has_xbox_gen;
    bool has_ps_gen;
    TexBackend *alt[PROMPT_MODE_COUNT][2];  // [mode][srgb]
    bool alt_tried[PROMPT_MODE_COUNT][2];
} PromptEntry;

static PromptEntry *g_entries;
static int g_nentries, g_cap;
static bool g_inited;
static int g_active_mode = -1;
static uint64_t g_last_kb_hash;
static uint64_t g_last_pad_hash;

// Compact dimension filter: 99.9% of textures reject in a few comparisons without hashing.
static uint32_t g_dims[64];  // packed (w << 16) | h
static int g_ndims;

static uint64_t fnv64(const uint8_t *p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

static bool mibl_fmt_info(uint32_t fmt, uint32_t *bw, uint32_t *bh, uint32_t *bpb, VkFormat *vk_unorm, VkFormat *vk_srgb) {
    switch (fmt) {
    case 37: /* 0x25 RGBA8 UNORM */
    case 56: /* 0x38 RGBA8 SRGB */
        *bw = 1; *bh = 1; *bpb = 4;
        *vk_unorm = VK_FORMAT_R8G8B8A8_UNORM; *vk_srgb = VK_FORMAT_R8G8B8A8_SRGB;
        return true;
    case 65: /* 0x41 BC1 */
    case 66: /* 0x42 BC1 */
    case 69: /* 0x45 BC1 SRGB */
    case 70: /* 0x46 BC1 SRGB */
        *bw = 4; *bh = 4; *bpb = 8;
        *vk_unorm = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; *vk_srgb = VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
        return true;
    case 67: /* 0x43 BC2 */
    case 71: /* 0x47 BC2 SRGB */
        *bw = 4; *bh = 4; *bpb = 16;
        *vk_unorm = VK_FORMAT_BC2_UNORM_BLOCK; *vk_srgb = VK_FORMAT_BC2_SRGB_BLOCK;
        return true;
    case 68: /* 0x44 BC3 */
    case 72: /* 0x48 BC3 SRGB */
        *bw = 4; *bh = 4; *bpb = 16;
        *vk_unorm = VK_FORMAT_BC3_UNORM_BLOCK; *vk_srgb = VK_FORMAT_BC3_SRGB_BLOCK;
        return true;
    case 77: /* 0x4D BC7 */
    case 78: /* 0x4E BC7 SRGB */
        *bw = 4; *bh = 4; *bpb = 16;
        *vk_unorm = VK_FORMAT_BC7_UNORM_BLOCK; *vk_srgb = VK_FORMAT_BC7_SRGB_BLOCK;
        return true;
    default:
        return false;
    }
}

static bool vk_format_is_srgb(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
    case VK_FORMAT_BC2_SRGB_BLOCK:
    case VK_FORMAT_BC3_SRGB_BLOCK:
    case VK_FORMAT_BC7_SRGB_BLOCK:
        return true;
    default:
        return false;
    }
}

static uint32_t kbicons_block_height_log2(uint32_t hb) {
    uint32_t bh = 16, log2 = 4;
    while (bh > 1 && hb <= (bh / 2) * 8) { bh /= 2; log2--; }
    return log2;
}

static uint64_t calc_mip0_size(uint32_t w, uint32_t h, uint32_t bw, uint32_t bh_px, uint32_t bpb, uint32_t bh_log2) {
    uint32_t wb = (w + bw - 1) / bw;
    uint32_t hb = (h + bh_px - 1) / bh_px;
    uint64_t width_gobs = ((uint64_t)wb * bpb + 63) / 64;
    uint32_t gob_rows = 8u << bh_log2;
    return width_gobs * 512 * (1ull << bh_log2) * ((hb + gob_rows - 1) / gob_rows);
}

static uint8_t *read_disk_file(const char *path, size_t *out_len) {
    FILE *f = xcde_utf8_fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    uint8_t *buf = malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

// Read the size after the file reader has returned, regardless of argument evaluation order.
static uint8_t *decompress_wilay(uint8_t *raw, size_t *len) {
    const size_t raw_len = *len;
    if (!raw) return NULL;
    if (raw_len >= 0x30 && !memcmp(raw, "xbc1", 4)) {
        uint32_t dsz, csz;
        memcpy(&dsz, raw + 8, 4);
        memcpy(&csz, raw + 12, 4);
        if (0x30 + (size_t)csz > raw_len || dsz == 0 || dsz > (64u << 20)) {
            free(raw);
            return NULL;
        }
        uint8_t *dst = malloc(dsz);
        if (!dst) { free(raw); return NULL; }
        uLongf out = dsz;
        if (uncompress(dst, &out, raw + 0x30, csz) != Z_OK) {
            free(dst);
            free(raw);
            return NULL;
        }
        free(raw);
        *len = (size_t)out;
        return dst;
    }
    return raw;
}

typedef struct {
    const uint8_t *blk;
    uint32_t blk_size;
    uint32_t w, h, mibl_fmt;
} WilayTex;

static bool wilay_tex_count(const uint8_t *d, size_t n, uint32_t *out_cnt) {
    if (!d || n < 0x1000 || (memcmp(d, "LAHD", 4) && memcmp(d, "LAGP", 4))) return false;
    uint32_t t, ro, cnt;
    memcpy(&t, d + 0x24, 4);
    if (t + 8 > n) return false;
    memcpy(&ro, d + t, 4);
    memcpy(&cnt, d + t + 4, 4);
    if (t + ro + 12ull * cnt > n) return false;
    *out_cnt = cnt;
    return true;
}

static bool wilay_get_tex(const uint8_t *d, size_t n, uint32_t idx, WilayTex *out) {
    if (!d || n < 0x1000 || (memcmp(d, "LAHD", 4) && memcmp(d, "LAGP", 4))) return false;
    uint32_t t, ro, cnt;
    memcpy(&t, d + 0x24, 4);
    if (t + 8 > n) return false;
    memcpy(&ro, d + t, 4);
    memcpy(&cnt, d + t + 4, 4);
    if (idx >= cnt || t + ro + 12ull * (idx + 1) > n) return false;
    const uint8_t *it = d + t + ro + 12ull * idx;
    uint32_t off, size;
    memcpy(&off, it + 4, 4);
    memcpy(&size, it + 8, 4);
    if ((size_t)t + off + size > n || size < 0x28 || memcmp(d + t + off + size - 4, "LBIM", 4)) return false;
    const uint8_t *blk = d + t + off;
    uint32_t ft[9];
    memcpy(ft, blk + size - 0x28, 36);
    if (!ft[2] || !ft[3] || ft[2] > 4096 || ft[3] > 4096) return false;
    out->blk = blk;
    out->blk_size = size - 0x28;
    out->w = ft[2];
    out->h = ft[3];
    out->mibl_fmt = ft[6];
    return true;
}

static void record_dim(uint32_t w, uint32_t h) {
    if (w > 65535 || h > 65535) return;
    uint32_t k = (w << 16) | h;
    for (int i = 0; i < g_ndims; i++) if (g_dims[i] == k) return;
    if (g_ndims < (int)(sizeof g_dims / sizeof *g_dims)) g_dims[g_ndims++] = k;
}

static PromptEntry *find_or_add_entry(const char *rel_path, int tex_idx, const WilayTex *bt) {
    for (int i = 0; i < g_nentries; i++)
        if (g_entries[i].tex_idx == tex_idx && !strcmp(g_entries[i].rel_path, rel_path))
            return &g_entries[i];
    if (g_nentries >= 512) return NULL;
    uint32_t bw, bh_px, bpb;
    VkFormat vu, vs;
    if (!mibl_fmt_info(bt->mibl_fmt, &bw, &bh_px, &bpb, &vu, &vs)) return NULL;
    uint32_t hb = (bt->h + bh_px - 1) / bh_px;
    uint32_t bh_log2 = tegra_default_block_height_log2(hb);
    uint64_t m0 = calc_mip0_size(bt->w, bt->h, bw, bh_px, bpb, bh_log2);
    if (m0 == 0 || m0 > bt->blk_size) return NULL;
    if (g_nentries == g_cap) {
        int nc = g_cap ? g_cap * 2 : 32;
        PromptEntry *ne = realloc(g_entries, (size_t)nc * sizeof *g_entries);
        if (!ne) return NULL;
        g_entries = ne;
        g_cap = nc;
    }
    PromptEntry *e = &g_entries[g_nentries++];
    memset(e, 0, sizeof *e);
    snprintf(e->rel_path, sizeof e->rel_path, "%s", rel_path);
    e->tex_idx = tex_idx;
    e->width = bt->w;
    e->height = bt->h;
    e->base_mibl_fmt = bt->mibl_fmt;
    e->base_mip0_size = m0;
    e->base_mip0_hash = fnv64(bt->blk, (size_t)m0);
    record_dim(bt->w, bt->h);
    return e;
}

static const char *mods_base(char *buf, size_t size) {
    return xcde_utf8_getenv("XCDE_MODS_DIR", buf, size) ? buf : "mods";
}

static void scan_icon_mod(const char *mod_name, int mode) {
    if (getenv("XCDE_NO_MODS") || !g_romfs_dir || !*g_romfs_dir) return;
    char mb[1024], dir_path[1200];
    snprintf(dir_path, sizeof dir_path, "%s/%s/romfs/menu/image", mods_base(mb, sizeof mb), mod_name);
    XcdeDir *d = xcde_opendir(dir_path);
    if (!d) return;
    XcdeDirent *ent;
    int added = 0;
    while ((ent = xcde_readdir(d))) {
        const char *name = ent->d_name;
        size_t nl = strlen(name);
        if (nl < 7 || strcmp(name + nl - 6, ".wilay") != 0) continue;
        char rel[128], base_full[1200], mod_full[1400];
        if (snprintf(rel, sizeof rel, "menu/image/%s", name) >= (int)sizeof rel) continue;
        snprintf(base_full, sizeof base_full, "%s/%s", g_romfs_dir, rel);
        snprintf(mod_full, sizeof mod_full, "%s/%s", dir_path, name);
        size_t bn = 0, mn = 0;
        uint8_t *bd = decompress_wilay(gf_read(base_full, &bn), &bn);
        if (!bd) continue;
        uint8_t *md = decompress_wilay(read_disk_file(mod_full, &mn), &mn);
        if (!md) { free(bd); continue; }
        uint32_t bcnt = 0, mcnt = 0;
        if (wilay_tex_count(bd, bn, &bcnt) && wilay_tex_count(md, mn, &mcnt)) {
            uint32_t lim = bcnt < mcnt ? bcnt : mcnt;
            for (uint32_t idx = 0; idx < lim; idx++) {
                WilayTex bt, mt;
                if (!wilay_get_tex(bd, bn, idx, &bt) || !wilay_get_tex(md, mn, idx, &mt)) continue;
                bool differs = bt.w != mt.w || bt.h != mt.h || bt.mibl_fmt != mt.mibl_fmt ||
                               bt.blk_size != mt.blk_size || memcmp(bt.blk, mt.blk, bt.blk_size) != 0;
                if (!differs) continue;
                PromptEntry *pe = find_or_add_entry(rel, (int)idx, &bt);
                if (pe) {
                    if (mode == PROMPT_MODE_XBOX) pe->has_xbox_mod = true;
                    else if (mode == PROMPT_MODE_PLAYSTATION) pe->has_ps_mod = true;
                    added++;
                }
            }
        }
        free(md);
        free(bd);
    }
    xcde_closedir(d);
    if (added) LOG("[prompts] %s: indexed %d swappable textures\n", mod_name, added);
}

static void prompt_swap_init(void) {
    if (g_inited) return;
    g_inited = true;
    if (!g_romfs_dir || !*g_romfs_dir) return;

    KbIconTarget targets[64];
    int nt = kbicons_targets(targets, 64);
    char cached_file[64] = {0};
    uint8_t *cached_buf = NULL;
    size_t cached_len = 0;
    for (int i = 0; i < nt; i++) {
        char rel[128], full[1200];
        snprintf(rel, sizeof rel, "menu/image/%s", targets[i].file);
        if (strcmp(cached_file, targets[i].file) != 0) {
            free(cached_buf);
            cached_buf = NULL;
            cached_len = 0;
            snprintf(full, sizeof full, "%s/%s", g_romfs_dir, rel);
            cached_buf = decompress_wilay(gf_read(full, &cached_len), &cached_len);
            snprintf(cached_file, sizeof cached_file, "%s", targets[i].file);
        }
        if (!cached_buf) continue;
        WilayTex bt;
        if (!wilay_get_tex(cached_buf, cached_len, (uint32_t)targets[i].tex, &bt)) continue;
        PromptEntry *pe = find_or_add_entry(rel, targets[i].tex, &bt);
        if (pe) {
            pe->has_kb = true;
            pe->has_xbox_gen = true;
            pe->has_ps_gen = true;
        }
    }
    free(cached_buf);

    scan_icon_mod("icons_xbox", PROMPT_MODE_XBOX);
    scan_icon_mod("icons_playstation", PROMPT_MODE_PLAYSTATION);
    g_last_kb_hash = kbicons_bind_hash();
    g_last_pad_hash = kbicons_pad_bind_hash();
    LOG("[prompts] indexed %d dynamic button prompt textures\n", g_nentries);
}

static int desired_prompt_mode(void) {
    switch (g_settings.prompts) {
    case PROMPTS_NINTENDO:    return PROMPT_MODE_SWITCH;
    case PROMPTS_XBOX:        return PROMPT_MODE_XBOX;
    case PROMPTS_PLAYSTATION: return PROMPT_MODE_PLAYSTATION;
    case PROMPTS_KEYBOARD:    return PROMPT_MODE_KEYBOARD;
    default: /* PROMPTS_AUTO */
        if (!input_using_gamepad()) return PROMPT_MODE_KEYBOARD;
        int fam = input_pad_family();
        if (fam == 1) return PROMPT_MODE_XBOX;
        if (fam == 2) return PROMPT_MODE_PLAYSTATION;
        return PROMPT_MODE_SWITCH;
    }
}

static const char *mode_name(int mode) {
    switch (mode) {
    case PROMPT_MODE_KEYBOARD:    return "Keyboard/Mouse";
    case PROMPT_MODE_XBOX:        return "Xbox";
    case PROMPT_MODE_PLAYSTATION: return "PlayStation";
    default:                      return "Nintendo Switch";
    }
}

static void release_alt_backend(TexBackend *alt) {
    if (!alt) return;
    vk_views_forget(alt);
    if (alt->image) vk_defer_image(alt->image, alt->mem);
    free(alt);
}

void vk_prompt_poll(void) {
    int mode = desired_prompt_mode();
    bool changed = false;
    if (g_active_mode < 0) {
        g_active_mode = mode;
    } else if (mode != g_active_mode) {
        g_active_mode = mode;
        changed = true;
        LOG("[prompts] active prompts -> %s\n", mode_name(mode));
    }
    if (g_inited) {
        uint64_t kh = kbicons_bind_hash();
        if (kh != g_last_kb_hash) {
            g_last_kb_hash = kh;
            for (int i = 0; i < g_nentries; i++) {
                for (int s = 0; s < 2; s++) {
                    release_alt_backend(g_entries[i].alt[PROMPT_MODE_KEYBOARD][s]);
                    g_entries[i].alt[PROMPT_MODE_KEYBOARD][s] = NULL;
                    g_entries[i].alt_tried[PROMPT_MODE_KEYBOARD][s] = false;
                }
            }
            if (g_active_mode == PROMPT_MODE_KEYBOARD) changed = true;
        }
        uint64_t ph = kbicons_pad_bind_hash();
        if (ph != g_last_pad_hash) {
            g_last_pad_hash = ph;
            for (int i = 0; i < g_nentries; i++) {
                if (!g_entries[i].has_xbox_mod && g_entries[i].has_xbox_gen) {
                    for (int s = 0; s < 2; s++) {
                        release_alt_backend(g_entries[i].alt[PROMPT_MODE_XBOX][s]);
                        g_entries[i].alt[PROMPT_MODE_XBOX][s] = NULL;
                        g_entries[i].alt_tried[PROMPT_MODE_XBOX][s] = false;
                    }
                }
                if (!g_entries[i].has_ps_mod && g_entries[i].has_ps_gen) {
                    for (int s = 0; s < 2; s++) {
                        release_alt_backend(g_entries[i].alt[PROMPT_MODE_PLAYSTATION][s]);
                        g_entries[i].alt[PROMPT_MODE_PLAYSTATION][s] = NULL;
                        g_entries[i].alt_tried[PROMPT_MODE_PLAYSTATION][s] = false;
                    }
                }
            }
            if (g_active_mode == PROMPT_MODE_XBOX || g_active_mode == PROMPT_MODE_PLAYSTATION) changed = true;
        }
    }
    if (changed) vk_view_gen++;
}

uint16_t vk_prompt_match(uint32_t w, uint32_t h, const uint8_t *mem, uint64_t total) {
    if (!g_inited) prompt_swap_init();
    if (!g_nentries || !mem || w > 4096 || h > 4096) return 0;
    uint32_t dim = (w << 16) | h;
    bool dim_ok = false;
    for (int i = 0; i < g_ndims; i++) {
        if (g_dims[i] == dim) { dim_ok = true; break; }
    }
    if (!dim_ok) return 0;

    uint64_t last_sz = 0, last_hash = 0;
    for (int i = 0; i < g_nentries; i++) {
        const PromptEntry *e = &g_entries[i];
        if (e->width != w || e->height != h || total < e->base_mip0_size) continue;
        if (last_sz != e->base_mip0_size) {
            last_sz = e->base_mip0_size;
            last_hash = fnv64(mem, (size_t)last_sz);
        }
        if (last_hash == e->base_mip0_hash) return (uint16_t)(i + 1);
    }
    return 0;
}

static TexBackend *upload_alt_wilay_tex(const WilayTex *wt, bool is_kb, bool want_srgb) {
    uint32_t bw, bh_px, bpb;
    VkFormat vk_unorm, vk_srgb;
    if (!mibl_fmt_info(wt->mibl_fmt, &bw, &bh_px, &bpb, &vk_unorm, &vk_srgb)) return NULL;
    VkFormat vf = want_srgb ? vk_srgb : vk_unorm;
    uint32_t wb = (wt->w + bw - 1) / bw;
    uint32_t hb = (wt->h + bh_px - 1) / bh_px;
    uint32_t bh_log2 = is_kb ? kbicons_block_height_log2(hb) : tegra_default_block_height_log2(hb);
    uint64_t mip0_sz = calc_mip0_size(wt->w, wt->h, bw, bh_px, bpb, bh_log2);
    if (mip0_sz == 0 || mip0_sz > wt->blk_size) return NULL;

    TexBackend *alt = calloc(1, sizeof *alt);
    if (!alt) return NULL;
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = vf,
        .extent = {wt->w, wt->h, 1},
        .mipLevels = 1,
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
    alt->width = wt->w;
    alt->height = wt->h;
    alt->depth = 1;
    alt->layers = 1;
    alt->levels = 1;
    alt->samples = 1;
    alt->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    alt->uploaded = true;
    alt->gpu_owned = true;
    alt->sx = 1.0f;
    alt->sy = 1.0f;

    uint64_t lin_sz = (uint64_t)wb * hb * bpb;
    VkSpan s = vk_transient(lin_sz, 16);
    tegra_deswizzle(wt->blk, s.ptr, wb, hb, 1, bpb, bh_log2, 0);

    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, alt->image, VK_IMAGE_ASPECT_COLOR_BIT);
    alt->cur_layout = VK_IMAGE_LAYOUT_GENERAL;
    VkBufferImageCopy rg = {
        .bufferOffset = s.off,
        .bufferRowLength = wb * bw,
        .bufferImageHeight = hb * bh_px,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {wt->w, wt->h, 1},
    };
    vkCmdCopyBufferToImage(cb, s.buf, alt->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    VkImageLayout final_layout = vk_optimal_layouts_on() ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    vk_tex_transition(cb, alt, final_layout);
    vk_full_barrier(cb);
    return alt;
}

static TexBackend *build_alt_for_entry(PromptEntry *e, int mode, int srgb) {
    uint8_t *buf = NULL;
    size_t len = 0;
    bool use_kb_layout = false;
    if (mode == PROMPT_MODE_KEYBOARD) {
        if (!e->has_kb || !g_romfs_dir || !*g_romfs_dir) return NULL;
        char full[1200];
        snprintf(full, sizeof full, "%s/%s", g_romfs_dir, e->rel_path);
        uint64_t klen = 0;
        buf = kbicons_make_style(full, 0, &klen);
        len = (size_t)klen;
        use_kb_layout = true;
    } else if (mode == PROMPT_MODE_XBOX) {
        if (e->has_xbox_mod) {
            char mb[1024], mod_full[1400];
            snprintf(mod_full, sizeof mod_full, "%s/icons_xbox/romfs/%s", mods_base(mb, sizeof mb), e->rel_path);
            buf = decompress_wilay(read_disk_file(mod_full, &len), &len);
        } else if (e->has_xbox_gen && g_romfs_dir && *g_romfs_dir) {
            char full[1200];
            snprintf(full, sizeof full, "%s/%s", g_romfs_dir, e->rel_path);
            uint64_t klen = 0;
            buf = kbicons_make_style(full, 1, &klen);
            len = (size_t)klen;
            use_kb_layout = true;
        }
    } else if (mode == PROMPT_MODE_PLAYSTATION) {
        if (e->has_ps_mod) {
            char mb[1024], mod_full[1400];
            snprintf(mod_full, sizeof mod_full, "%s/icons_playstation/romfs/%s", mods_base(mb, sizeof mb), e->rel_path);
            buf = decompress_wilay(read_disk_file(mod_full, &len), &len);
        } else if (e->has_ps_gen && g_romfs_dir && *g_romfs_dir) {
            char full[1200];
            snprintf(full, sizeof full, "%s/%s", g_romfs_dir, e->rel_path);
            uint64_t klen = 0;
            buf = kbicons_make_style(full, 2, &klen);
            len = (size_t)klen;
            use_kb_layout = true;
        }
    }
    if (!buf) return NULL;
    WilayTex wt;
    TexBackend *alt = NULL;
    if (wilay_get_tex(buf, len, (uint32_t)e->tex_idx, &wt))
        alt = upload_alt_wilay_tex(&wt, use_kb_layout, srgb != 0);
    free(buf);
    return alt;
}

TexBackend *vk_prompt_backend(const TexBackend *b) {
    if (!b || !b->prompt_id) return NULL;
    int mode = g_active_mode >= 0 ? g_active_mode : desired_prompt_mode();
    if (mode == PROMPT_MODE_SWITCH) return NULL;
    int idx = (int)b->prompt_id - 1;
    if (idx < 0 || idx >= g_nentries) return NULL;
    PromptEntry *e = &g_entries[idx];
    if (mode == PROMPT_MODE_KEYBOARD && !e->has_kb) return NULL;
    if (mode == PROMPT_MODE_XBOX && !e->has_xbox_mod && !e->has_xbox_gen) return NULL;
    if (mode == PROMPT_MODE_PLAYSTATION && !e->has_ps_mod && !e->has_ps_gen) return NULL;
    int srgb = vk_format_is_srgb(b->format) ? 1 : 0;
    if (!e->alt[mode][srgb] && !e->alt_tried[mode][srgb]) {
        e->alt_tried[mode][srgb] = true;
        e->alt[mode][srgb] = build_alt_for_entry(e, mode, srgb);
    }
    return e->alt[mode][srgb];
}

void vk_prompt_reset(void) {
    for (int i = 0; i < g_nentries; i++) {
        for (int m = 0; m < PROMPT_MODE_COUNT; m++) {
            for (int s = 0; s < 2; s++) {
                release_alt_backend(g_entries[i].alt[m][s]);
                g_entries[i].alt[m][s] = NULL;
                g_entries[i].alt_tried[m][s] = false;
            }
        }
    }
    g_active_mode = -1;
}
