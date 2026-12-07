// [XCDE] Mod conflict indicator, shared by the launcher's Mods tab (tools/launcher/launcher.cpp) and the F1 Mods tab
// (runtime/ui/menu_vk.cpp): the RomFS files that two or more enabled mods both ship, and the BDAT cells two or more
// enabled mods' bdat/*.json patches both set (runtime/services/bdat_patch.h).
//
// It matches files the way runtime/services/romfs_virtual.c overlays them: path components compared without ASCII
// case (mod folders made on Windows may change case), mods applied in load order, so the last mod listed for a file
// is the one the game reads. BDAT table and column names are compared exactly, as the patcher matches them.
#pragma once
#include "../services/bdat_patch.h"
#include <map>
#include <string>
#include <utility>
#include <vector>

struct XcdeModConflict {
    std::string file;               // romfs-relative path as the first mod spelled it ("bdat/bdat_common.bdat"), or a
                                    // BDAT cell ("bdat/bdat_common.bdat: BTL_enelist #1234 lv")
    std::vector<std::string> mods;  // every enabled mod that ships it, in load order: mods.back() wins
};

// Collects (mod, romfs-relative path) pairs in load order. Pure (no file system), so tests can feed it directly.
class XcdeModConflictScan {
public:
    void add(const std::string &mod, const std::string &rel) { add_key(mod, fold(rel), rel); }
    // A BDAT cell a patch sets; file = the romfs .bdat it patches.
    void add_cell(const std::string &mod, const std::string &file, const std::string &table, long row, const std::string &column) {
        const std::string cell = table + " #" + std::to_string(row) + " " + column;
        add_key(mod, fold(file) + '\x01' + cell, file + ": " + cell);
    }
    std::vector<XcdeModConflict> conflicts() const {  // sorted by folded path
        std::vector<XcdeModConflict> out;
        for (const auto &kv : files_)
            if (kv.second.mods.size() > 1) out.push_back(XcdeModConflict{kv.second.file, kv.second.mods});
        return out;
    }
    static std::string fold(const std::string &rel) {
        std::string k = rel;
        for (char &c : k) {
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            else if (c == '\\') c = '/';
        }
        return k;
    }

private:
    struct Entry { std::string file; std::vector<std::string> mods; };
    void add_key(const std::string &mod, const std::string &key, const std::string &shown) {
        Entry &e = files_[key];
        if (e.mods.empty()) e.file = shown;
        if (e.mods.empty() || e.mods.back() != mod) e.mods.push_back(mod);  // (one mod, two case spellings: one owner)
    }
    std::map<std::string, Entry> files_;
};

// How many conflicts a mod takes part in, and how many of them it loses (a later enabled mod ships the same file).
static inline void xcde_mod_conflict_counts(const std::vector<XcdeModConflict> &conflicts, const std::string &mod,
                                            int *involved, int *overridden) {
    int n = 0, lost = 0;
    for (const XcdeModConflict &c : conflicts)
        for (size_t i = 0; i < c.mods.size(); i++)
            if (c.mods[i] == mod) { n++; lost += i + 1 < c.mods.size(); break; }
    *involved = n, *overridden = lost;
}

#if defined(SDL_h_)  // the folder walk: both UIs have SDL 3, whose directory API takes UTF-8 paths on every OS
static inline void xcde_mod_conflicts_walk(XcdeModConflictScan &scan, const std::string &mod, const std::string &dir,
                                           const std::string &rel, int depth) {
    struct Ctx { XcdeModConflictScan *scan; const std::string *mod, *rel; std::vector<std::pair<std::string, std::string>> subdirs; };
    if (depth > 32) return;  // (romfs_virtual.c's overlay limit)
    Ctx ctx{&scan, &mod, &rel, {}};
    SDL_EnumerateDirectory(dir.c_str(), [](void *ud, const char *dirname, const char *fname) -> SDL_EnumerationResult {
        Ctx *c = static_cast<Ctx *>(ud);
        if (!fname || fname[0] == '.') return SDL_ENUM_CONTINUE;
        const std::string full = std::string(dirname) + fname;
        const std::string r = c->rel->empty() ? std::string(fname) : *c->rel + "/" + fname;
        SDL_PathInfo pi;
        if (!SDL_GetPathInfo(full.c_str(), &pi)) return SDL_ENUM_CONTINUE;
        if (pi.type == SDL_PATHTYPE_FILE) c->scan->add(*c->mod, r);
        else if (pi.type == SDL_PATHTYPE_DIRECTORY) c->subdirs.emplace_back(full, r);
        return SDL_ENUM_CONTINUE;
    }, &ctx);
    for (const auto &sd : ctx.subdirs) xcde_mod_conflicts_walk(scan, mod, sd.first, sd.second, depth + 1);
}

// The cells of every bdat/**/*.json patch under dir (rel: the path below the mod's bdat/ folder).
static inline void xcde_mod_conflicts_bdat(XcdeModConflictScan &scan, const std::string &mod, const std::string &dir,
                                           const std::string &rel, int depth) {
    struct Ctx { std::vector<std::pair<std::string, std::string>> files, subdirs; const std::string *rel; };
    if (depth > 8) return;  // (romfs_virtual.c's bdat_patch_dir limit)
    Ctx ctx{{}, {}, &rel};
    SDL_EnumerateDirectory(dir.c_str(), [](void *ud, const char *dirname, const char *fname) -> SDL_EnumerationResult {
        Ctx *c = static_cast<Ctx *>(ud);
        if (!fname || fname[0] == '.') return SDL_ENUM_CONTINUE;
        const std::string full = std::string(dirname) + fname;
        const std::string r = c->rel->empty() ? std::string(fname) : *c->rel + "/" + fname;
        SDL_PathInfo pi;
        if (!SDL_GetPathInfo(full.c_str(), &pi)) return SDL_ENUM_CONTINUE;
        if (pi.type == SDL_PATHTYPE_DIRECTORY) c->subdirs.emplace_back(full, r);
        else if (pi.type == SDL_PATHTYPE_FILE && r.size() > 5 && XcdeModConflictScan::fold(r.substr(r.size() - 5)) == ".json")
            c->files.emplace_back(full, r);
        return SDL_ENUM_CONTINUE;
    }, &ctx);
    for (const auto &f : ctx.files) {
        size_t len = 0;
        void *text = SDL_LoadFile(f.first.c_str(), &len);
        if (!text) continue;
        struct Cell { XcdeModConflictScan *scan; const std::string *mod; std::string file; };
        Cell cell{&scan, &mod, "bdat/" + f.second.substr(0, f.second.size() - 5) + ".bdat"};
        xbdat_patch_cells(static_cast<const char *>(text), len, [](void *ud, const char *table, long row, const char *column) {
            Cell *c = static_cast<Cell *>(ud);
            c->scan->add_cell(*c->mod, c->file, table, row, column);
        }, &cell, nullptr, nullptr);
        SDL_free(text);
    }
    for (const auto &sd : ctx.subdirs) xcde_mod_conflicts_bdat(scan, mod, sd.first, sd.second, depth + 1);
}

// mods: (name, mod folder: mods/<name>) of every enabled mod, in load order. Covers its romfs/ files and bdat/ patches.
static inline std::vector<XcdeModConflict> xcde_mod_conflicts(const std::vector<std::pair<std::string, std::string>> &mods) {
    XcdeModConflictScan scan;
    for (const auto &m : mods) {
        xcde_mod_conflicts_walk(scan, m.first, m.second + "/romfs", "", 0);
        xcde_mod_conflicts_bdat(scan, m.first, m.second + "/bdat", "", 0);
    }
    return scan.conflicts();
}
#endif
