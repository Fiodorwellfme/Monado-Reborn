// Virtual RomFS image over a folder of extracted game files (FR-020, M3).  [XCDE]
//
// The game's own SDK code parses a raw RomFS image through IStorage::Read(offset, size). Instead of writing a
// 13.6 GB image, this builds only the tables in memory and serves file data lazily from the host files. Layout as
// the Switch's: 0x50-byte header, data from 0x200 (each file 16-byte aligned), then dir hash table, dir entries,
// file hash table, file entries. Derived from LASRecomp runtime/romfs_build.c (MIT).
#include "romfs_virtual.h"

#include "../platform/dir_utf8.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../host/utf8_path.h"  // [XCDE] T278: UTF-8 paths through the wide APIs
#include "../platform.h"
#include "romfs_fd_cache.h"
#include "game_files.h"  // [XCDE] T280

#define EMPTY 0xFFFFFFFFu
#define DATA_START 0x200u
#define FD_CACHE XCDE_FD_CACHE

typedef struct Dir Dir;
// [XCDE] T280: src/base: a file inside a .nup package is read from the package at base (src NULL: the file at path)
typedef struct { char *name, *path; const char *src; uint64_t base, size, data_off; uint32_t off; Dir *parent; int index; uint8_t *mem; bool traced; } File;
struct Dir { char *name, *path; Dir *parent; Dir **dirs; File **files; int ndirs, nfiles; uint32_t off; };
typedef struct { Dir **dirs; File **files; int nd, nf, cd, cf; } Lists;

static uint8_t *g_hdr_tables;  // header (0x200) .. data gap .. tables are served from separate buffers below
static uint8_t g_hdr[DATA_START];
static uint8_t *g_tables;      // dir hash + dir meta + file hash + file meta, contiguous
static uint64_t g_tables_off, g_tables_size, g_image_size, g_data_end;
static File **g_files;         // sorted by data_off (table order)
static int g_nfiles;
static XcdeFdEntry g_fds[FD_CACHE];
static pthread_mutex_t g_fd_lock = PTHREAD_MUTEX_INITIALIZER;  // [XCDE] the loader threads read concurrently (T108)
static uint64_t g_stamp;

static int by_name_dir(const void *a, const void *b) { return strcmp((*(Dir *const *)a)->name, (*(Dir *const *)b)->name); }
static int by_name_file(const void *a, const void *b) { return strcmp((*(File *const *)a)->name, (*(File *const *)b)->name); }

// [XCDE] Edited game files, served from memory in place of the folder's copy. monolib/shader/lib_nx.ini is the
// game's graphics configuration ("key=value" lines): xcde.ini `game_blur = 0` turns off its temporal anti-aliasing
// (tmaa), FXAA-style AntiAliasing, motion blur (blur2) and fur blur - made for the Switch's 720p, they soften a 4K
// image (the same edit as the community "AA/Blur Removal" mod). XCDE_LIBNX="key=value,key=value": test edits.
#include "../settings.h"
#include "../quality_policy.h"
static void edit_ini(File *f, const char *edits) {
    size_t n = 0;
    uint8_t *bytes = gf_read(f->path, &n);  // [XCDE] T280: the folder's file, a mod's, or the package's
    if (!bytes) return;
    char *src = realloc(bytes, n + 1);
    if (!src) { free(bytes); return; }
    src[n] = 0;
    size_t cap = n + strlen(edits) + 64, len = 0;
    char *out = malloc(cap);
    int changed = 0;
    for (char *line = src; *line;) {
        char *eol = strchr(line, '\n');
        size_t ll = eol ? (size_t)(eol - line + 1) : strlen(line);
        char key[64] = {0};
        size_t k = 0;
        while (k < ll && k < 63 && line[k] != '=' && line[k] != ' ' && line[k] != '\r' && line[k] != '\n') key[k] = line[k], k++;
        const char *v = NULL;
        size_t vl = 0;
        if (k && k < ll && (line[k] == '=' || line[k] == ' '))
            for (const char *e = edits; *e;) {  // "key=value,key=value"
                const char *eq = strchr(e, '='), *end = strchr(e, ',');
                if (!end) end = e + strlen(e);
                if (eq && eq < end && (size_t)(eq - e) == k && !memcmp(e, key, k)) { v = eq + 1; vl = (size_t)(end - eq - 1); }
                e = *end ? end + 1 : end;
            }
        if (v) {
            len += (size_t)snprintf(out + len, cap - len, "%s=%.*s\r\n", key, (int)vl, v);
            changed++;
        } else {
            memcpy(out + len, line, ll);
            len += ll;
        }
        line += ll;
    }
    free(src);
    f->mem = (uint8_t *)out;
    f->size = len;
    rt_logf("[romfs] %s: %d settings edited (%s)\n", f->path, changed, edits);
}
static void maybe_edit(File *f) {
    extern bool kbicons_wanted(const char *path), kbicons_init(void), settings_mod_enabled(const char *name);
    extern uint8_t *kbicons_make(const char *path, uint64_t *len);
    if (kbicons_wanted(f->path)) {  // [XCDE] T234 + #366: keyboard prompts are swapped dynamically in prompt_swap.c
        static int loaded;
        if (!loaded++) settings_load();
        if (getenv("XCDE_KBICONS_DUMP") && settings_mod_enabled("icons_keyboard") && kbicons_init()) {
            uint64_t n;
            uint8_t *m = kbicons_make(f->path, &n);
            if (m) free(f->mem), f->mem = m, f->size = n;
        }
        return;
    }
    size_t pl = strlen(f->path);
    static const char lib[] = "monolib/shader/lib_nx.ini";
    if (pl < sizeof lib - 1 || strcmp(f->path + pl - (sizeof lib - 1), lib)) return;
    static char edits[1024];
    edits[0] = 0;  // (a mod's lib_nx.ini is edited again after it replaces the game's)
    settings_load();  // (the romfs may be scanned before the window reads it; reading it twice is harmless)
    // [XCDE] blur2 / furBlur follow the game-blur option; the game's FXAA stays off for the purists (blur off)
    // and under temporal upscalers (it would soften their input). GitHub #7: the game's temporal AA (tmaa) follows
    // the xcde.ini taa option only - it is the one setting that smooths the tiny bright particles / speculars at the
    // rock seams (they flickered hard without it; the user's game-blur=0 + FSR 3 build had every game AA forced off).
    // tmaa only has to be off when our Halton jitter is on (it would blur the jittered input, see #14): the jitter is
    // off by default since #14, XCDE_TMP_JIT_FORCE revives it as runtime/nvn/vulkan/temporal.c tmp_jitter decides.
    if (!g_settings.game_blur) strcat(edits, "AntiAliasing=off,blur2=off,furBlur=off");
    // [XCDE] v12 #29: with the jitter at zero (099d90f) the game's AA no longer blurs any jittered input, so turning it
    // off under FSR 3 / DLSS only left the image without any anti-aliasing at all (our SMAA was dead too, see exec.c
    // post_process). It stays off ONLY when the jitter is revived (XCDE_TMP_JIT_FORCE), the case this rule was written
    // for; tmaa=off below already follows taa_off otherwise.
    else if ((g_settings.upscaler == UPSCALE_FSR3 || g_settings.upscaler == UPSCALE_DLSS || g_settings.upscaler == UPSCALE_FSR4_LITE) &&
             g_settings.taa_off)
        strcat(edits, "AntiAliasing=off");
    if (g_settings.graphics.value[GFX_SHADOW_MASK] == 1) {  // [XCDE] full-resolution shadow mask (restart)
        if (*edits) strcat(edits, ","); strcat(edits, "shadowHalf=off");
    }
    // [XCDE] #125: ambient occlusion Classic = the game's per-frame SSAO, not the temporal one (restart: the game sets
    // its AO passes up from lib_nx.ini at boot; graphics_options.h gfx_overlay keeps the live flags in step)
    if (g_settings.graphics.value[GFX_AO] == GFX_AO_CLASSIC) { if (*edits) strcat(edits, ","); strcat(edits, "tssao=off,ssao=on"); }
    // [XCDE] The game's temporal AA (tmaa) is no longer edited here: xcde.ini taa = 0 and the temporal upscalers turn it
    // off live, per frame (runtime/hle/graphics.c xcde_game_taa_off), so the F1 toggle and an upscaler switch apply at
    // once. tmaa stays as the game (or a mod) authored it; XCDE_LIBNX=tmaa=off still forces it at boot for tests.
    // (T259's boot-time tssao/ssr/bloom/godray/shadowCloud edits are gone: those choices apply live through
    // graphics_options.h gfx_overlay, which also skips the passes - bloom Off: ~17 fewer render passes per frame.)
    const char *e = getenv("XCDE_LIBNX");
    if (e && *e) { if (*edits) strcat(edits, ","); strncat(edits, e, sizeof edits - strlen(edits) - 1); }
    if (*edits) edit_ini(f, edits);
}

static Dir *scan(const char *path, const char *name, Dir *parent, int depth) {
    if (depth > 32) return NULL;
    XcdeDir *d = xcde_opendir(path);
    if (!d) return NULL;
    Dir *dir = calloc(1, sizeof *dir);
    dir->name = strdup(name), dir->path = strdup(path), dir->parent = parent;
    int cd = 0, cf = 0;
    XcdeDirent *e;
    while ((e = xcde_readdir(d))) {
        if (e->d_name[0] == '.') continue;
        size_t n = strlen(path) + strlen(e->d_name) + 2;
        char *p = malloc(n);
        snprintf(p, n, "%s/%s", path, e->d_name);
        struct stat st;
        if (xcde_utf8_stat(p, &st) != 0) { free(p); continue; }
        if (S_ISDIR(st.st_mode)) {
            Dir *c = scan(p, e->d_name, dir, depth + 1);
            free(p);
            if (!c) continue;
            if (dir->ndirs == cd) dir->dirs = realloc(dir->dirs, sizeof *dir->dirs * (cd = cd ? cd * 2 : 8));
            dir->dirs[dir->ndirs++] = c;
        } else if (S_ISREG(st.st_mode)) {
            File *f = calloc(1, sizeof *f);
            f->name = strdup(e->d_name), f->path = p, f->size = (uint64_t)st.st_size, f->parent = dir;
            maybe_edit(f);
            if (dir->nfiles == cf) dir->files = realloc(dir->files, sizeof *dir->files * (cf = cf ? cf * 2 : 16));
            dir->files[dir->nfiles++] = f;
        } else {
            free(p);
        }
    }
    xcde_closedir(d);
    if (dir->ndirs) qsort(dir->dirs, dir->ndirs, sizeof *dir->dirs, by_name_dir);
    if (dir->nfiles) qsort(dir->files, dir->nfiles, sizeof *dir->files, by_name_file);
    return dir;
}

// [XCDE] T280: the romfs inside a .nup package (runtime/services/game_files.c): the same tree as scan() makes from a
// folder, with each file read in place from the package. path stays "<package>/romfs/...", so the edits and mods
// below find their files by the same names.
static Dir *scan_package(int node, const char *path, const char *name, Dir *parent, int depth) {
    if (depth > 32 || !gf_pkg_is_dir(node)) return NULL;
    Dir *dir = calloc(1, sizeof *dir);
    dir->name = strdup(name), dir->path = strdup(path), dir->parent = parent;
    int cd = 0, cf = 0;
    const uint32_t *children;
    int count = gf_pkg_children(node, &children);
    for (int i = 0; i < count; i++) {
        int child = (int)children[i];
        const char *child_name = gf_pkg_name(child);
        size_t n = strlen(path) + strlen(child_name) + 2;
        char *p = malloc(n);
        snprintf(p, n, "%s/%s", path, child_name);
        if (gf_pkg_is_dir(child)) {
            Dir *c = scan_package(child, p, child_name, dir, depth + 1);
            free(p);
            if (!c) continue;
            if (dir->ndirs == cd) dir->dirs = realloc(dir->dirs, sizeof *dir->dirs * (cd = cd ? cd * 2 : 8));
            dir->dirs[dir->ndirs++] = c;
            continue;
        }
        GfSource src = gf_pkg_source(child);
        File *f = calloc(1, sizeof *f);
        f->name = strdup(child_name), f->path = p, f->src = src.path, f->base = src.base, f->size = src.size;
        f->parent = dir;
        maybe_edit(f);
        if (dir->nfiles == cf) dir->files = realloc(dir->files, sizeof *dir->files * (cf = cf ? cf * 2 : 16));
        dir->files[dir->nfiles++] = f;
    }
    if (dir->ndirs) qsort(dir->dirs, dir->ndirs, sizeof *dir->dirs, by_name_dir);
    if (dir->nfiles) qsort(dir->files, dir->nfiles, sizeof *dir->files, by_name_file);
    return dir;
}

// [XCDE] Mods: mods/<name>/romfs/... (the Ryujinx / yuzu layout) replaces or adds game files. Every folder in mods/
// with a romfs/ inside is on unless xcde.ini says `mod_<name> = 0` (the launcher's Mods tab); they apply in
// alphabetical order, so a later mod wins over an earlier one for the same file. Only data: code mods (exefs / NSO
// patches, .pchtxt) don't apply to recompiled code. XCDE_MODS_DIR=<dir>: another folder; XCDE_NO_MODS=1: none.
// The applied files are listed in the log ([mods] lines).
static int ci_eq(const char *a, const char *b) {  // (case-insensitive: mod folders made on Windows may change case)
    for (; *a && *b; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? *a + 32 : *a, y = *b >= 'A' && *b <= 'Z' ? *b + 32 : *b;
        if (x != y) return 0;
    }
    return *a == *b;
}
static void overlay(Dir *dst, const char *path, int depth, int *replaced, int *added) {
    if (depth > 32) return;
    XcdeDir *d = xcde_opendir(path);
    if (!d) return;
    XcdeDirent *e;
    while ((e = xcde_readdir(d))) {
        if (e->d_name[0] == '.') continue;
        size_t n = strlen(path) + strlen(e->d_name) + 2;
        char *p = malloc(n);
        snprintf(p, n, "%s/%s", path, e->d_name);
        struct stat st;
        if (xcde_utf8_stat(p, &st) != 0) { free(p); continue; }
        if (S_ISDIR(st.st_mode)) {
            Dir *c = NULL;
            for (int i = 0; i < dst->ndirs && !c; i++) if (ci_eq(dst->dirs[i]->name, e->d_name)) c = dst->dirs[i];
            if (!c) {
                c = calloc(1, sizeof *c);
                c->name = strdup(e->d_name), c->path = strdup(p), c->parent = dst;
                dst->dirs = realloc(dst->dirs, sizeof *dst->dirs * (dst->ndirs + 1));
                dst->dirs[dst->ndirs++] = c;
            }
            overlay(c, p, depth + 1, replaced, added);
            free(p);
        } else if (S_ISREG(st.st_mode)) {
            File *f = NULL;
            for (int i = 0; i < dst->nfiles && !f; i++) if (ci_eq(dst->files[i]->name, e->d_name)) f = dst->files[i];
            if (f) {
                (*replaced)++;
                f->src = NULL, f->base = 0;  // [XCDE] T280: the mod's own file now
                free(f->path);
                free(f->mem);
                f->mem = NULL;
            } else {
                (*added)++;
                f = calloc(1, sizeof *f);
                f->name = strdup(e->d_name), f->parent = dst;
                dst->files = realloc(dst->files, sizeof *dst->files * (dst->nfiles + 1));
                dst->files[dst->nfiles++] = f;
            }
            f->path = p, f->size = (uint64_t)st.st_size;
            rt_logf("[mods]   %s\n", p);
            maybe_edit(f);
        } else {
            free(p);
        }
    }
    xcde_closedir(d);
    if (dst->ndirs) qsort(dst->dirs, dst->ndirs, sizeof *dst->dirs, by_name_dir);
    if (dst->nfiles) qsort(dst->files, dst->nfiles, sizeof *dst->files, by_name_file);
}
static int by_mod_order(const void *a, const void *b) {
    extern int settings_mod_priority(const char *name);
    const char *sa = *(char *const *)a, *sb = *(char *const *)b;
    int pa = settings_mod_priority(sa), pb = settings_mod_priority(sb);
    if (pa != pb) return pa < pb ? -1 : 1;
    return strcmp(sa, sb);
}
static const char *mods_base(char *buf, size_t size) {
    return xcde_utf8_getenv("XCDE_MODS_DIR", buf, size) ? buf : "mods";
}
// The folders in base with a romfs/ or a bdat/ (BDAT patches, bdat_patch.h) inside, in load order (xcde.ini mod_order,
// then alphabetical). Caller frees.
static int mod_folders(const char *base, char **names, int max) {
    XcdeDir *d = xcde_opendir(base);
    if (!d) return 0;
    int n = 0;
    XcdeDirent *e;
    while ((e = xcde_readdir(d)) && n < max) {
        if (e->d_name[0] == '.') continue;
        char p[1024], q[1024];
        snprintf(p, sizeof p, "%s/%s/romfs", base, e->d_name);
        snprintf(q, sizeof q, "%s/%s/bdat", base, e->d_name);
        struct stat st;
        if ((xcde_utf8_stat(p, &st) == 0 && S_ISDIR(st.st_mode)) || (xcde_utf8_stat(q, &st) == 0 && S_ISDIR(st.st_mode)))
            names[n++] = strdup(e->d_name);
    }
    xcde_closedir(d);
    qsort(names, n, sizeof *names, by_mod_order);
    return n;
}

// [XCDE] F1 Mods tab (runtime/ui/menu_vk.cpp): what this run applied, so the tab can tell a restart is needed.
static RvfsMod g_boot_mods[RVFS_MODS_MAX];
static int g_boot_nmods;
int rvfs_boot_mods(const RvfsMod **out) { *out = g_boot_mods; return g_boot_nmods; }

const char *rvfs_mods_dir(char *buf, size_t size) { return mods_base(buf, size); }

int rvfs_mod_folders(char (*names)[RVFS_MOD_NAME], int max) {
    if (getenv("XCDE_NO_MODS")) return 0;
    char mods_env[1100], *found[RVFS_MODS_MAX];
    int n = mod_folders(mods_base(mods_env, sizeof mods_env), found, max < RVFS_MODS_MAX ? max : RVFS_MODS_MAX), k = 0;
    for (int i = 0; i < n; i++) {
        if (strlen(found[i]) < RVFS_MOD_NAME) snprintf(names[k++], RVFS_MOD_NAME, "%s", found[i]);
        free(found[i]);
    }
    return k;
}

static void apply_mods(Dir *root) {
    g_boot_nmods = 0;
    if (getenv("XCDE_NO_MODS")) return;
    char mods_env[1100], *names[RVFS_MODS_MAX];
    const char *base = mods_base(mods_env, sizeof mods_env);
    int n = mod_folders(base, names, RVFS_MODS_MAX);
    extern bool settings_mod_enabled(const char *name);
    for (int i = 0; i < n; i++) {
        char p[1024];
        snprintf(p, sizeof p, "%s/%s/romfs", base, names[i]);
        RvfsMod *m = strlen(names[i]) < RVFS_MOD_NAME ? &g_boot_mods[g_boot_nmods++] : NULL;
        if (m) *m = (RvfsMod){.on = false}, snprintf(m->name, sizeof m->name, "%s", names[i]);
        if (g_settings.prompts == PROMPTS_AUTO &&
            (!strcmp(names[i], "icons_xbox") || !strcmp(names[i], "icons_playstation"))) {
            rt_logf("[mods] %s: managed dynamically (button_icons = auto)\n", names[i]);
            free(names[i]);
            continue;
        }
        if (!settings_mod_enabled(names[i])) { rt_logf("[mods] %s: off (xcde.ini)\n", names[i]); free(names[i]); continue; }
        int rep_ = 0, add = 0;
        rt_logf("[mods] %s:\n", names[i]);
        overlay(root, p, 0, &rep_, &add);
        rt_logf("[mods] %s: %d files replaced, %d added\n", names[i], rep_, add);
        if (m) m->on = true, m->replaced = rep_, m->added = add;
        free(names[i]);
    }
}

// [XCDE] BDAT delta patches (runtime/services/bdat_patch.h): each enabled mod's bdat/<file>.json edits rows of the
// romfs bdat/<file>.bdat that won the overlay above, in load order, so mods touching the same table file stack. The
// edited file is served from memory. A cell two mods both set goes to the later one, and the log names both.
#include "bdat_patch.h"
static File *tree_file(Dir *root, const char *rel) {  // (path components without case, as overlay() matches them)
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", rel);
    Dir *d = root;
    for (char *part = buf, *slash; d && part; part = slash ? slash + 1 : NULL) {
        slash = strchr(part, '/');
        if (slash) *slash = 0;
        if (!slash) {
            for (int i = 0; i < d->nfiles; i++) if (ci_eq(d->files[i]->name, part)) return d->files[i];
            return NULL;
        }
        Dir *next = NULL;
        for (int i = 0; i < d->ndirs && !next; i++) if (ci_eq(d->dirs[i]->name, part)) next = d->dirs[i];
        d = next;
    }
    return NULL;
}
typedef struct { uint64_t hash; char *key; const char *mod; } BdatOwner;  // who set a cell (file|table|row|column)
typedef struct {
    const char *mod, *target;
    int logged;
    BdatOwner *owners;
    size_t cap, used;
    int overrides;
} BdatCtx;
static void bdat_log(void *ud, const char *msg) {
    BdatCtx *c = (BdatCtx *)ud;
    if (c->logged < 20) rt_logf("[bdat] %s: %s: %s\n", c->mod, c->target, msg);
    else if (c->logged == 20) rt_logf("[bdat] %s: %s: (more problems not shown)\n", c->mod, c->target);
    c->logged++;
}
static void bdat_cell(void *ud, const char *table, long row, const char *column) {
    BdatCtx *c = (BdatCtx *)ud;
    char key[512];
    int tl = snprintf(key, sizeof key, "%s|", c->target);
    for (int i = 0; i < tl && i < (int)sizeof key; i++) if (key[i] >= 'A' && key[i] <= 'Z') key[i] += 32;  // (path: no case)
    if (tl < (int)sizeof key) snprintf(key + tl, sizeof key - (size_t)tl, "%s|%ld|%s", table, row, column);
    uint64_t h = 1469598103934665603ull;
    for (const unsigned char *p = (const unsigned char *)key; *p; p++) h = (h ^ *p) * 1099511628211ull;
    if (c->used * 2 >= c->cap) {  // (open addressing, kept at most half full)
        size_t ncap = c->cap ? c->cap * 2 : 1024;
        BdatOwner *n = (BdatOwner *)calloc(ncap, sizeof *n);
        if (!n) return;
        for (size_t i = 0; i < c->cap; i++)
            if (c->owners[i].key) {
                size_t k = c->owners[i].hash & (ncap - 1);
                while (n[k].key) k = (k + 1) & (ncap - 1);
                n[k] = c->owners[i];
            }
        free(c->owners);
        c->owners = n, c->cap = ncap;
    }
    size_t k = h & (c->cap - 1);
    while (c->owners[k].key && (c->owners[k].hash != h || strcmp(c->owners[k].key, key))) k = (k + 1) & (c->cap - 1);
    BdatOwner *o = &c->owners[k];
    if (!o->key) { o->hash = h, o->key = strdup(key), o->mod = c->mod, c->used++; return; }
    if (strcmp(o->mod, c->mod)) {
        if (c->overrides < 50) rt_logf("[bdat] %s %s row %ld %s: %s overrides %s\n", c->target, table, row, column, c->mod, o->mod);
        c->overrides++;
    }
    o->mod = c->mod;
}
static int bdat_patch_dir(Dir *root, BdatCtx *c, const char *dir, const char *rel, int depth) {
    if (depth > 8) return 0;
    XcdeDir *d = xcde_opendir(dir);
    if (!d) return 0;
    int cells = 0;
    XcdeDirent *e;
    while ((e = xcde_readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[1100], r[1100];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        snprintf(r, sizeof r, "%s%s%s", rel, *rel ? "/" : "", e->d_name);
        struct stat st;
        if (xcde_utf8_stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { cells += bdat_patch_dir(root, c, p, r, depth + 1); continue; }
        size_t rl = strlen(r);
        if (!S_ISREG(st.st_mode) || rl < 6 || !ci_eq(r + rl - 5, ".json")) continue;
        char target[1100];
        snprintf(target, sizeof target, "bdat/%.*s.bdat", (int)(rl - 5), r);
        c->target = target, c->logged = 0;
        File *f = tree_file(root, target);
        if (!f) { bdat_log(c, "no such file in the game's bdat folder"); continue; }
        size_t jn = 0;
        uint8_t *json = gf_read(p, &jn);
        if (!json) { bdat_log(c, "cannot read the patch"); continue; }
        if (!f->mem) {  // (first patch of this file: load the copy that won the romfs overlay)
            size_t n = 0;
            uint8_t *bytes = gf_read(f->path, &n);
            if (!bytes) { bdat_log(c, "cannot read the game's file"); free(json); continue; }
            f->mem = bytes, f->size = n;
        }
        size_t size = (size_t)f->size;  // (text and new rows grow the file: f->mem may be replaced)
        XBdatResult res = xbdat_apply(&f->mem, &size, (const char *)json, jn, bdat_log, c, bdat_cell, c);
        f->size = size;
        rt_logf("[bdat] %s: %s: %d values set, %d rows added%s\n", c->mod, target, res.cells, res.rows,
                res.errors ? " (see the problems above)" : "");
        cells += res.cells;
        free(json);
    }
    xcde_closedir(d);
    return cells;
}
static void apply_bdat_patches(Dir *root) {
    if (getenv("XCDE_NO_MODS")) return;
    char mods_env[1100];
    const char *base = mods_base(mods_env, sizeof mods_env);
    BdatCtx c = {0};
    for (int i = 0; i < g_boot_nmods; i++) {
        RvfsMod *m = &g_boot_mods[i];
        if (!m->on) continue;
        char dir[1100];
        snprintf(dir, sizeof dir, "%s/%s/bdat", base, m->name);
        c.mod = m->name;
        m->bdat_cells = bdat_patch_dir(root, &c, dir, "", 0);
    }
    if (c.overrides) rt_logf("[bdat] values set by more than one mod: %d (the later mod in the load order wins)\n", c.overrides);
    for (size_t i = 0; i < c.cap; i++) free(c.owners[i].key);
    free(c.owners);
}

static void flatten(Dir *d, Lists *l) {
    for (int i = 0; i < d->nfiles; i++) {
        if (l->nf == l->cf) l->files = realloc(l->files, sizeof *l->files * (l->cf = l->cf ? l->cf * 2 : 256));
        l->files[l->nf++] = d->files[i];
    }
    for (int i = 0; i < d->ndirs; i++) {
        if (l->nd == l->cd) l->dirs = realloc(l->dirs, sizeof *l->dirs * (l->cd = l->cd ? l->cd * 2 : 64));
        l->dirs[l->nd++] = d->dirs[i];
    }
    for (int i = 0; i < d->ndirs; i++) flatten(d->dirs[i], l);
}

static uint32_t name_hash(uint32_t parent, const char *name) {
    uint32_t h = parent ^ 123456789u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) h = ((h >> 5) | (h << 27)) ^ *p;
    return h;
}
static uint32_t bucket_count(uint32_t n) {
    if (n < 3) return 3;
    if (n < 19) return n | 1;
    uint32_t c = n;
    while (c % 2 == 0 || c % 3 == 0 || c % 5 == 0 || c % 7 == 0 || c % 11 == 0 || c % 13 == 0 || c % 17 == 0) c++;
    return c;
}
static uint32_t align4(uint32_t x) { return (x + 3) & ~3u; }
static uint64_t align16(uint64_t x) { return (x + 15) & ~15ull; }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

bool rvfs_init(const char *dir, char *why, size_t why_size) {
    // [XCDE] T280: the romfs inside a .nup package, or the romfs/ folder
    Dir *root = gf_is_package() ? scan_package(gf_pkg_node(dir), dir, "", NULL, 0) : scan(dir, "", NULL, 0);
    if (!root) { snprintf(why, why_size, "cannot read %s", dir); return false; }
    apply_mods(root);
    apply_bdat_patches(root);  // [XCDE] after every overlay: patches edit whichever copy of a .bdat won
    Lists l = {0};
    l.dirs = malloc(sizeof *l.dirs * 64), l.cd = 64;
    l.dirs[l.nd++] = root;
    flatten(root, &l);
    if (!l.nf) { free(l.dirs); free(l.files); snprintf(why, why_size, "no files in %s", dir); return false; }

    uint32_t dsize = 0, fsize = 0;
    for (int i = 0; i < l.nd; i++) l.dirs[i]->off = dsize, dsize += 0x18 + align4((uint32_t)strlen(l.dirs[i]->name));
    for (int i = 0; i < l.nf; i++) l.files[i]->off = fsize, fsize += 0x20 + align4((uint32_t)strlen(l.files[i]->name));
    uint64_t data = 0;
    for (int i = 0; i < l.nf; i++) {
        data = align16(data);
        l.files[i]->data_off = data;
        l.files[i]->index = i;
        data += l.files[i]->size;
    }
    uint32_t nbd = bucket_count((uint32_t)l.nd), nbf = bucket_count((uint32_t)l.nf);
    uint64_t dhash_off = (DATA_START + data + 3) & ~3ull;
    uint64_t dmeta_off = dhash_off + 4ull * nbd, fhash_off = dmeta_off + dsize, fmeta_off = fhash_off + 4ull * nbf;
    g_tables_off = dhash_off;
    g_tables_size = fmeta_off + fsize - dhash_off;
    g_tables = calloc(1, g_tables_size);
    uint32_t *dbuckets = (uint32_t *)g_tables;
    uint8_t *dtab = g_tables + (dmeta_off - dhash_off);
    uint32_t *fbuckets = (uint32_t *)(g_tables + (fhash_off - dhash_off));
    uint8_t *ftab = g_tables + (fmeta_off - dhash_off);
    for (uint32_t i = 0; i < nbd; i++) dbuckets[i] = EMPTY;
    for (uint32_t i = 0; i < nbf; i++) fbuckets[i] = EMPTY;
    for (int i = 0; i < l.nd; i++) {
        Dir *d = l.dirs[i];
        uint8_t *e = dtab + d->off;
        uint32_t parent = d->parent ? d->parent->off : 0, nl = (uint32_t)strlen(d->name), sib = EMPTY;
        if (d->parent)
            for (int k = 0; k + 1 < d->parent->ndirs; k++)
                if (d->parent->dirs[k] == d) sib = d->parent->dirs[k + 1]->off;
        uint32_t h = name_hash(parent, d->name) % nbd;
        put32(e, parent), put32(e + 4, sib);
        put32(e + 8, d->ndirs ? d->dirs[0]->off : EMPTY);
        put32(e + 12, d->nfiles ? d->files[0]->off : EMPTY);
        put32(e + 16, dbuckets[h]), put32(e + 20, nl);
        memcpy(e + 0x18, d->name, nl);
        dbuckets[h] = d->off;
    }
    for (int i = 0; i < l.nf; i++) {
        File *f = l.files[i];
        uint8_t *e = ftab + f->off;
        uint32_t nl = (uint32_t)strlen(f->name), sib = EMPTY;
        for (int k = 0; k + 1 < f->parent->nfiles; k++)
            if (f->parent->files[k] == f) sib = f->parent->files[k + 1]->off;
        uint32_t h = name_hash(f->parent->off, f->name) % nbf;
        put32(e, f->parent->off), put32(e + 4, sib);
        put64(e + 8, f->data_off), put64(e + 16, f->size);
        put32(e + 24, fbuckets[h]), put32(e + 28, nl);
        memcpy(e + 0x20, f->name, nl);
        fbuckets[h] = f->off;
    }
    uint64_t hv[10] = {0x50, dhash_off, 4ull * nbd, dmeta_off, dsize, fhash_off, 4ull * nbf, fmeta_off, fsize, DATA_START};
    memcpy(g_hdr, hv, sizeof hv);
    g_files = l.files;
    g_nfiles = l.nf;
    g_data_end = DATA_START + data;
    g_image_size = g_tables_off + g_tables_size;
    for (int i = 0; i < FD_CACHE; i++) g_fds[i].fd = -1, g_fds[i].file = -1;
    free(l.dirs);
    (void)g_hdr_tables;
    return true;
}

uint64_t rvfs_size(void) { return g_image_size; }

// [XCDE] T108: the cache used to be unlocked, so two threads whose files shared a slot closed each other's descriptor
// mid-pread (-> read as zeros, or another file's bytes after the fd number was reused). A slot in use is never recycled:
// the colliding reader gets a private descriptor instead. `*slot` is -1 for a private one.
static int file_fd(int idx, int *slot) {
    const File *f = g_files[idx];  // [XCDE] T280: a package's files are all read from the package
    return xcde_fd_acquire(g_fds,&g_fd_lock,&g_stamp,idx,f->src ? f->src : f->path,O_RDONLY|O_BINARY_FLAG,slot);
}
static void file_fd_release(int fd, int slot) { xcde_fd_release(g_fds,&g_fd_lock,fd,slot); }

static void copy_mem(uint8_t *dst, uint64_t off, uint64_t n, const uint8_t *src, uint64_t src_off) {
    memcpy(dst, src + (off - src_off), (size_t)n);
}

// Reads `size` bytes at image offset `off` into dst; bytes outside any file or table read as zero. Returns bytes.
int64_t rvfs_read(uint8_t *dst, uint64_t size, uint64_t off) {
    if (off >= g_image_size) return 0;
    if (off + size > g_image_size) size = g_image_size - off;
    plat_will_write((uint64_t)(uintptr_t)dst, size);
    uint64_t done = 0;
    while (done < size) {
        uint64_t o = off + done, n = size - done;
        if (o < DATA_START) {  // header
            if (n > DATA_START - o) n = DATA_START - o;
            copy_mem(dst + done, o, n, g_hdr, 0);
        } else if (o < g_data_end) {  // file data region
            uint64_t rel = o - DATA_START;
            int lo = 0, hi = g_nfiles - 1, hit = -1;
            while (lo <= hi) {  // last file whose data_off <= rel
                int mid = (lo + hi) / 2;
                if (g_files[mid]->data_off <= rel) hit = mid, lo = mid + 1; else hi = mid - 1;
            }
            File *f = hit >= 0 ? g_files[hit] : NULL;
            {   // [XCDE] XCDE_TRACE_FILE=<a,b,..>: the first read of each file whose path holds one of the substrings is
                // logged with the game frame and the host backtrace (guest functions f_<addr>): who loads maps / events
                static const char *tf = (const char *)1;
                if (tf == (const char *)1) tf = getenv("XCDE_TRACE_FILE");
                if (tf && f && rel < f->data_off + f->size && !f->traced) {
                    char pat[256];
                    snprintf(pat, sizeof pat, "%s", tf);
                    for (char *tok = strtok(pat, ","); tok; tok = strtok(NULL, ","))
                        if (strstr(f->path, tok)) {
                            extern uint64_t vk_frame_counter(void);
                            f->traced = true;
                            rt_logf("[file] frame %llu: %s\n", (unsigned long long)vk_frame_counter(), f->path);
                            if (getenv("XCDE_TRACE_FILE_BT")) plat_print_backtrace();
                            break;
                        }
                }
            }
            if (f && rel < f->data_off + f->size && f->mem) {  // (an edited file)
                uint64_t in = rel - f->data_off, avail = f->size - in;
                if (n > avail) n = avail;
                memcpy(dst + done, f->mem + in, (size_t)n);
            } else if (f && rel < f->data_off + f->size) {
                uint64_t in = rel - f->data_off, avail = f->size - in;
                if (n > avail) n = avail;
                int slot, fd = file_fd(hit, &slot);
                // [XCDE] T280: a 64-bit offset (a file deep in a 15 GB package; off_t is 32-bit in the Windows build)
                int64_t r = fd >= 0 ? gf_pread_at(fd, dst + done, n, f->base + in) : -1;
                file_fd_release(fd, slot);
                if (r < 0) rt_logf("[romfs] read error %s +%llx (%llu bytes): zero-filled\n", g_files[hit]->path, (unsigned long long)in, (unsigned long long)n);
                if (r < 0) r = 0;
                if ((uint64_t)r < n) memset(dst + done + r, 0, (size_t)(n - r));
            } else {  // padding between files
                uint64_t next = (hit + 1 < g_nfiles) ? DATA_START + g_files[hit + 1]->data_off : g_data_end;
                if (n > next - o) n = next - o;
                memset(dst + done, 0, (size_t)n);
            }
        } else if (o < g_tables_off) {  // gap after the data
            if (n > g_tables_off - o) n = g_tables_off - o;
            memset(dst + done, 0, (size_t)n);
        } else {  // tables
            copy_mem(dst + done, o, n, g_tables, g_tables_off);
        }
        done += n;
    }
    return (int64_t)done;
}

// Path of the file containing image offset `off` (NULL if none).
const char *rvfs_file_at(uint64_t off) {
    if (off < DATA_START || off >= g_data_end) return NULL;
    uint64_t rel = off - DATA_START;
    int lo = 0, hi = g_nfiles - 1, hit = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (g_files[mid]->data_off <= rel) hit = mid, lo = mid + 1; else hi = mid - 1;
    }
    return hit >= 0 && rel < g_files[hit]->data_off + g_files[hit]->size ? g_files[hit]->path : NULL;
}
