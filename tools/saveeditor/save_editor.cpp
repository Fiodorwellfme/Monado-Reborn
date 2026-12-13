#if defined(_WIN32)
#define XCDE_UI_LOCALE_HAVE_WINDOWS 1
#endif
// Monado Save Editor: standalone editor for bfsgame*.sav slots (money, party level/EXP/AP, arts levels and
// the inventory boxes), extracted from the launcher's former Save editor tab. Offsets and entry layouts are
// the ones verified there (v2.0.0 saves: 0x3C0-byte insertion before the party data vs the v1 XCDESave
// layout; the inventory boxes below that point are unshifted). Item names are resolved at runtime from the
// player's own game dump (romfs bdat/bdat_common.bdat plus the language bdat_common_ms.bdat, read with a
// small port of tools/tours/bdat1.py); nothing game-derived is embedded in this tool.
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <ctype.h>
#include <float.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "../../runtime/ui/i18n.h"
#include "../../runtime/host/ini_writer.h"
#include "../../runtime/host/utf8_path.h"
#include "../../runtime/ui/theme.h"
#ifdef _WIN32
#include <windows.h>
#endif

static int g_lang = XCDE_UI_EN;  // (English only: no language picker in this tool)
static const char *T(const char *en) { return xcde_ui_text(g_lang, en); }
static float g_scale = 1.0f;
static std::string g_exe_dir, g_root, g_status;

#ifdef _WIN32
static std::wstring W(const std::string &s) {
    int n = xcde_utf8_to_wide(s.c_str(), NULL, 0);
    std::vector<wchar_t> b((size_t)(n > 0 ? n : 0) + 1, L'\0');
    if (n > 0) xcde_utf8_to_wide(s.c_str(), b.data(), b.size());
    return std::wstring(b.data());
}
static void open_folder(const std::string &dir) { ShellExecuteW(NULL, L"open", W(dir).c_str(), NULL, NULL, SW_SHOWNORMAL); }
#else
static void open_folder(const std::string &dir) { SDL_OpenURL(("file://" + dir).c_str()); }
#endif
static bool file_exists(const std::string &path) { SDL_PathInfo pi; return SDL_GetPathInfo(path.c_str(), &pi); }
static std::string dir_of(const std::string &path) {
    size_t at = path.find_last_of("/\\");
    return at == std::string::npos ? std::string() : path.substr(0, at);
}
static bool read_ini_key(const std::string &file, const char *key, std::string &value) {
    FILE *f = xcde_utf8_fopen(file.c_str(), "r");
    if (!f) return false;
    char line[2048];
    bool found = false;
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        if (strlen(s) >= 3 && !memcmp(s, "\xEF\xBB\xBF", 3)) s += 3;
        while (*s == ' ' || *s == '\t') s++;
        if (!*s || *s == '#' || *s == ';') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char *e = s + strlen(s);
        while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
        if (strcmp(s, key)) continue;
        char *v = eq + 1;
        while (*v == ' ' || *v == '\t') v++;
        e = v + strlen(v);
        while (e > v && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
        value = v;
        found = true;
        break;
    }
    fclose(f);
    return found;
}

// ------------------------------------------------------------------ the save file
enum {
    SAVE_BYTES = 0x153F30,
    SAVE_MONEY_OFF = 0x151B40,
    SAVE_MEMBERS_OFF = 0x152728,
    SAVE_MEMBER_SIZE = 0x138,
    SAVE_MEMBER_COUNT = 8,
    SAVE_PARTY_COUNT_OFF = 0x1526F0,
    SAVE_ARTS_OFF = 0x153AA8,
    SAVE_ARTS_COUNT = 188
};
static const char *const k_save_member_names[SAVE_MEMBER_COUNT] = {
    "Shulk", "Reyn", "Fiora", "Dunban", "Sharla", "Riki", "Melia", "Fiora (Mechon)"};
struct SaveSlot { std::string profile, name, full; };
static std::vector<SaveSlot> g_save_slots;
static std::string g_save_root;
static int g_save_sel = -1;
static std::vector<unsigned char> g_save_data, g_save_disk;
static std::string g_save_path;
static int g_save_stats[SAVE_MEMBER_COUNT][3];
static int g_save_money = 0;
static int g_save_all_level = 99, g_save_arts_level = 12, g_save_arts_unlock = 3;
static std::string g_ini_last_save, g_ini_romfs;
static bool save_dirty() { return !g_save_data.empty() && g_save_data != g_save_disk; }

static uint32_t save_u32(const unsigned char *d, size_t off) { uint32_t v; memcpy(&v, d + off, 4); return v; }
static void save_put_u32(unsigned char *d, size_t off, uint32_t v) { memcpy(d + off, &v, 4); }
static uint16_t save_u16(const unsigned char *d, size_t off) { uint16_t v; memcpy(&v, d + off, 2); return v; }
static void save_put_u16(unsigned char *d, size_t off, uint16_t v) { memcpy(d + off, &v, 2); }
static size_t save_member_off(int i, size_t field) {
    return (size_t)SAVE_MEMBERS_OFF + (size_t)i * SAVE_MEMBER_SIZE + field;
}
static void save_reload_mirrors() {
    if (g_save_data.empty()) return;
    for (int i = 0; i < SAVE_MEMBER_COUNT; i++)
        for (int j = 0; j < 3; j++)
            g_save_stats[i][j] = (int)save_u32(g_save_data.data(), save_member_off(i, (size_t)j * 4));
    g_save_money = (int)std::min<uint32_t>(save_u32(g_save_data.data(), SAVE_MONEY_OFF), 2147483647u);
}
static void save_ini_write() {
    FILE *f = xcde_utf8_fopen((g_exe_dir + "/save_editor.ini").c_str(), "w");
    if (!f) return;
    if (!g_save_path.empty()) fprintf(f, "last_save = %s\n", g_save_path.c_str());
    if (!g_ini_romfs.empty()) fprintf(f, "romfs = %s\n", g_ini_romfs.c_str());
    fclose(f);
}
static void scan_save_slots() {
    std::string keep;
    if (g_save_sel >= 0 && (size_t)g_save_sel < g_save_slots.size()) keep = g_save_slots[g_save_sel].full;
    g_save_slots.clear();
    const std::string candidates[] = {g_root + "/save", g_exe_dir + "/save", std::string("save")};
    g_save_root.clear();
    for (const std::string &cand : candidates) {
        SDL_PathInfo pi;
        if (SDL_GetPathInfo(cand.c_str(), &pi) && pi.type == SDL_PATHTYPE_DIRECTORY) { g_save_root = cand; break; }
    }
    if (g_save_root.empty()) return;
    struct Names { std::vector<std::string> *list; };
    Names ctx{nullptr};
    std::vector<std::string> profiles;
    ctx.list = &profiles;
    SDL_EnumerateDirectory(g_save_root.c_str(), [](void *ud, const char *dirname, const char *fname) -> SDL_EnumerationResult {
        (void)dirname;
        std::string n = fname ? fname : "";
        if (n.rfind("save_", 0) == 0) static_cast<Names *>(ud)->list->push_back(n);
        return SDL_ENUM_CONTINUE;
    }, &ctx);
    std::sort(profiles.begin(), profiles.end());
    for (const std::string &profile : profiles) {
        std::vector<std::string> files;
        ctx.list = &files;
        std::string dir = g_save_root + "/" + profile;
        SDL_EnumerateDirectory(dir.c_str(), [](void *ud, const char *dirname, const char *fname) -> SDL_EnumerationResult {
            (void)dirname;
            std::string n = fname ? fname : "";
            auto ends_sav = n.size() > 4 && n.compare(n.size() - 4, 4, ".sav") == 0;
            if (n.rfind("bfsgame", 0) == 0 && ends_sav) static_cast<Names *>(ud)->list->push_back(n);
            return SDL_ENUM_CONTINUE;
        }, &ctx);
        std::sort(files.begin(), files.end());
        for (const std::string &name : files) g_save_slots.push_back({profile, name, dir + "/" + name});
    }
    g_save_sel = -1;
    for (size_t i = 0; i < g_save_slots.size(); i++)
        if (g_save_slots[i].full == keep) g_save_sel = (int)i;
    if (g_save_sel < 0 && !g_save_slots.empty() && g_save_path.empty()) g_save_sel = 0;
}
static bool save_load_path(const std::string &full) {
    g_save_data.clear();
    g_save_disk.clear();
    g_save_path.clear();
    FILE *f = xcde_utf8_fopen(full.c_str(), "rb");
    std::vector<unsigned char> bytes;
    if (f) {
        unsigned char chunk[65536];
        size_t got;
        while ((got = fread(chunk, 1, sizeof chunk, f)) > 0) bytes.insert(bytes.end(), chunk, chunk + got);
        bool ok = !ferror(f);
        if (fclose(f) != 0) ok = false;
        if (!ok) bytes.clear();
    }
    const uint32_t count = bytes.size() == (size_t)SAVE_BYTES ? save_u32(bytes.data(), SAVE_PARTY_COUNT_OFF) : 0;
    const uint32_t first_level = bytes.size() == (size_t)SAVE_BYTES ? save_u32(bytes.data(), SAVE_MEMBERS_OFF) : 0;
    if (bytes.size() != (size_t)SAVE_BYTES || count < 1 || count > 12 || first_level < 1 || first_level > 99) {
        g_status = T("Not a Monado v2.0.0 save file; editing refused.");
        return false;
    }
    g_save_disk = bytes;
    g_save_data = bytes;
    g_save_path = full;
    save_reload_mirrors();
    g_ini_last_save = full;
    save_ini_write();
    g_status.clear();
    return true;
}
static bool save_load_selected() {
    if (g_save_sel < 0 || (size_t)g_save_sel >= g_save_slots.size()) return false;
    return save_load_path(g_save_slots[g_save_sel].full);
}
static void save_undo() {
    if (g_save_disk.empty()) return;
    g_save_data = g_save_disk;
    save_reload_mirrors();
    g_status = T("Changes discarded.");
}
static bool save_write_file() {
    if (g_save_data.empty() || g_save_data.size() != g_save_disk.size()) return false;
    char stamp[32];
    time_t now = time(NULL);
    strftime(stamp, sizeof stamp, "%Y%m%d_%H%M%S", localtime(&now));
    std::string backup = g_save_path + "." + stamp + ".bak";
    FILE *bf = xcde_utf8_fopen(backup.c_str(), "wb");
    bool ok = bf && fwrite(g_save_disk.data(), 1, g_save_disk.size(), bf) == g_save_disk.size();
    if (bf && fclose(bf) != 0) ok = false;
    std::string tmp = g_save_path + ".edit.tmp";
    FILE *f = ok ? xcde_utf8_fopen(tmp.c_str(), "wb") : NULL;
    ok = f && fwrite(g_save_data.data(), 1, g_save_data.size(), f) == g_save_data.size() && !ferror(f) && fflush(f) == 0;
    if (f && fclose(f) != 0) ok = false;
    if (ok) ok = xcde_atomic_replace(tmp.c_str(), g_save_path.c_str()) != 0;
    if (!ok) {
        xcde_utf8_remove(tmp.c_str());
        g_status = T("Could not write the save file.");
        return false;
    }
    g_save_disk = g_save_data;
    char buf[1024];
    snprintf(buf, sizeof buf, T("Applied to %s; backup kept as %s"), g_save_path.c_str(), backup.c_str());
    g_status = buf;
    return true;
}
// ------------------------------------------------------------------ inventory boxes
// Entry layouts (common base): Index u16@0, Type u16@2, FullID {ID u16@4, TypeID u16@6}, Quantity u16@8,
// SerialNo u32@0xC, Exists u8@0x10, Favourite u8@0x11; equipment adds Weight/GemSlots at 0x14/0x15,
// crystals and gems add NameID u16@0x14, Rank u8@0x16, Element u8@0x17, Buff1ID u16@0x1C (a crystal's own
// ID field stays 0 -- NameID is its identity; a gem's identity is its passive-skill buff).
enum SaveItemKind { SIK_EQUIP, SIK_CRYSTAL, SIK_GEM, SIK_STACK };
struct SaveBox { const char *name; uint32_t off; uint16_t size; uint16_t type; SaveItemKind kind; };
static const SaveBox k_save_boxes[] = {
    {"Weapons", 0x3B10, 0x30, 2, SIK_EQUIP},   {"Head armour", 0x98D0, 0x30, 4, SIK_EQUIP},
    {"Torso armour", 0xF690, 0x30, 5, SIK_EQUIP}, {"Arm armour", 0x15450, 0x30, 6, SIK_EQUIP},
    {"Leg armour", 0x1B210, 0x30, 7, SIK_EQUIP},  {"Foot armour", 0x20FD0, 0x30, 8, SIK_EQUIP},
    {"Crystals", 0x26D90, 0x2C, 9, SIK_CRYSTAL},  {"Gems", 0x2C380, 0x2C, 3, SIK_GEM},
    {"Collectables", 0x31970, 0x14, 10, SIK_STACK}, {"Materials", 0x34080, 0x14, 11, SIK_STACK},
    {"Key items", 0x36790, 0x14, 12, SIK_STACK}, {"Arts manuals", 0x38EA0, 0x14, 13, SIK_STACK}};
enum { SAVE_BOX_COUNT = (int)(sizeof(k_save_boxes) / sizeof(k_save_boxes[0])), SAVE_BOX_SLOTS = 500 };
static int g_save_box = 0;
static int g_save_add_id = 0, g_save_add_amt = 1, g_save_add_rank = 1, g_save_add_elem = 4;
static char g_inv_search[64] = "", g_pick_search[64] = "";
static size_t save_item_off(const SaveBox &b, int slot) { return (size_t)b.off + (size_t)slot * b.size; }
static int save_add_one() {  // (1: added or merged, 0: the category is full)
    const SaveBox &b = k_save_boxes[g_save_box];
    unsigned char *d = g_save_data.data();
    int first_free = -1, clone = -1;
    uint32_t max_serial = 0;
    for (int s = 0; s < SAVE_BOX_SLOTS; s++) {
        size_t o = save_item_off(b, s);
        if (!d[o + 0x10]) { if (first_free < 0) first_free = s; continue; }
        max_serial = std::max(max_serial, save_u32(d, o + 0x0C));
        if (clone < 0 && b.kind != SIK_CRYSTAL && save_u16(d, o + 4) == (uint16_t)std::clamp(g_save_add_id, 0, 65535))
            clone = s;
    }
    if (b.kind == SIK_STACK && clone >= 0) {
        size_t o = save_item_off(b, clone);
        int qty = std::clamp((int)save_u16(d, o + 8) + std::clamp(g_save_add_amt, 1, 9999), 1, 9999);
        save_put_u16(d, o + 8, (uint16_t)qty);
        return 1;
    }
    if (first_free < 0) return 0;
    size_t o = save_item_off(b, first_free);
    memset(d + o, 0, b.size);
    save_put_u16(d, o + 0x00, (uint16_t)first_free);
    save_put_u16(d, o + 0x02, b.type);
    save_put_u16(d, o + 0x04, b.kind == SIK_CRYSTAL ? 0 : (uint16_t)std::clamp(g_save_add_id, 0, 65535));
    save_put_u16(d, o + 0x06, b.type);
    save_put_u16(d, o + 0x08, b.kind == SIK_STACK ? (uint16_t)std::clamp(g_save_add_amt, 1, 9999) : 1);
    save_put_u32(d, o + 0x0C, max_serial + 1);
    d[o + 0x10] = 1;
    if (b.kind == SIK_EQUIP && clone >= 0)
        memcpy(d + o + 0x14, d + save_item_off(b, clone) + 0x14, 4);
    if (b.kind == SIK_CRYSTAL || b.kind == SIK_GEM) {
        const size_t co = clone >= 0 ? save_item_off(b, clone) : o;
        save_put_u16(d, o + 0x14, b.kind == SIK_CRYSTAL ? (uint16_t)std::clamp(g_save_add_id, 0, 65535) : save_u16(d, co + 0x14));
        d[o + 0x16] = (unsigned char)(clone >= 0 ? d[co + 0x16] : std::clamp(g_save_add_rank, 1, 6));
        d[o + 0x17] = (unsigned char)(clone >= 0 ? d[co + 0x17] : std::clamp(g_save_add_elem, 0, 10));
        if (b.kind == SIK_GEM && clone >= 0)
            memcpy(d + o + 0x1A, d + co + 0x1A, 6);
    }
    return 1;
}
static void save_add_item() {
    // (Amount is the quantity for stackables, which merge in one call; for the other kinds it is how
    // many items to create, each in its own slot)
    const int want = k_save_boxes[g_save_box].kind == SIK_STACK ? 1 : std::clamp(g_save_add_amt, 1, 999);
    int added = 0;
    for (int i = 0; i < want; i++) {
        if (!save_add_one()) break;
        added++;
    }
    g_status = added ? T("Item added.") : T("That category is full.");
}

// ------------------------------------------------------------------ BDAT item names (from the player's dump)
struct Bdat {
    std::vector<unsigned char> f;
    bool load(const std::string &path) {
        f.clear();
        FILE *fp = xcde_utf8_fopen(path.c_str(), "rb");
        if (!fp) return false;
        unsigned char chunk[65536];
        size_t got;
        while ((got = fread(chunk, 1, sizeof chunk, fp)) > 0) f.insert(f.end(), chunk, chunk + got);
        fclose(fp);
        return f.size() >= 8;
    }
    struct Row { std::map<std::string, int64_t> n; std::map<std::string, std::string> s; };
    static uint16_t u16(const std::vector<unsigned char> &t, size_t o) {
        uint16_t v = 0;
        if (o + 2 <= t.size()) memcpy(&v, &t[o], 2);
        return v;
    }
    static uint32_t u32(const std::vector<unsigned char> &t, size_t o) {
        uint32_t v = 0;
        if (o + 4 <= t.size()) memcpy(&v, &t[o], 4);
        return v;
    }
    static std::string cstr(const std::vector<unsigned char> &t, size_t o) {
        if (o >= t.size()) return std::string();
        size_t e = o;
        while (e < t.size() && t[e]) e++;
        return std::string((const char *)t.data() + o, e - o);
    }
    static void decrypt(std::vector<unsigned char> &t, size_t start, size_t end, uint16_t key) {
        int k1 = ((key >> 8) & 0xFF) ^ 0xFF, k2 = (key & 0xFF) ^ 0xFF;
        for (size_t i = start; i + 1 < end && i + 1 < t.size(); i += 2) {
            unsigned b1 = t[i], b2 = t[i + 1];
            t[i] = (unsigned char)(b1 ^ k1);
            t[i + 1] = (unsigned char)(b2 ^ k2);
            k1 = (k1 + b1) & 0xFF;
            k2 = (k2 + b2) & 0xFF;
        }
    }
    bool table_rows(const char *want, std::map<int, Row> &out) const {
        out.clear();
        if (f.size() < 8) return false;
        const uint32_t ntab = u32(f, 0);
        std::vector<uint32_t> offs;
        for (uint32_t i = 0; i < ntab; i++) {
            uint32_t o = u32(f, 8 + (size_t)i * 4);
            if (o && o < f.size()) offs.push_back(o);
        }
        std::sort(offs.begin(), offs.end());
        for (size_t ti = 0; ti < offs.size(); ti++) {
            size_t base = offs[ti], end = ti + 1 < offs.size() ? offs[ti + 1] : f.size();
            std::vector<unsigned char> t(f.begin() + (ptrdiff_t)base, f.begin() + (ptrdiff_t)end);
            if (t.size() < 36) continue;
            uint16_t flags = u16(t, 4), names_off = u16(t, 6), row_size = u16(t, 8), hash_off = u16(t, 10);
            uint16_t rows_off = u16(t, 14), nrows = u16(t, 16), base_id = u16(t, 18), key = u16(t, 22);
            uint32_t str_off = u32(t, 24), str_len = u32(t, 28);
            uint16_t mem_off = u16(t, 32), nmem = u16(t, 34);
            if (flags & 2) {
                decrypt(t, names_off, hash_off, key);
                decrypt(t, str_off, (size_t)str_off + str_len, key);
            }
            if (cstr(t, names_off) != want) continue;
            struct Col { std::string name; int kind, vt; uint16_t off; int cnt; };
            std::vector<Col> cols;
            for (int m = 0; m < nmem; m++) {
                size_t mo = (size_t)mem_off + (size_t)m * 6;
                uint16_t info = u16(t, mo), nameo = u16(t, mo + 4);
                if ((size_t)info + 6 > t.size()) continue;
                Col c;
                c.name = cstr(t, nameo);
                c.kind = t[info];
                c.vt = t[info + 1];
                c.off = u16(t, (size_t)info + 2);
                c.cnt = c.kind == 2 ? u16(t, (size_t)info + 4) : 1;
                cols.push_back(c);
            }
            static const int k_sizes[9] = {0, 1, 2, 4, 1, 2, 4, 4, 4};
            for (int r = 0; r < nrows; r++) {
                size_t ro = (size_t)rows_off + (size_t)r * row_size;
                if (ro >= t.size()) break;
                Row row;
                for (const Col &c : cols) {
                    if (c.kind == 3 || c.vt < 1 || c.vt > 8 || c.vt == 8) continue;
                    size_t at = ro + c.off;
                    if (at >= t.size()) continue;
                    if (c.vt == 7) {
                        uint32_t so = u32(t, at);
                        row.s[c.name] = (size_t)so < t.size() ? cstr(t, so) : std::string("?");
                    } else {
                        int sz = k_sizes[c.vt];
                        if (at + (size_t)sz > t.size()) continue;
                        int64_t v = 0;
                        if (c.vt == 4) { int8_t x; memcpy(&x, &t[at], 1); v = x; }
                        else if (c.vt == 5) { int16_t x; memcpy(&x, &t[at], 2); v = x; }
                        else if (c.vt == 6) { int32_t x; memcpy(&x, &t[at], 4); v = x; }
                        else memcpy(&v, &t[at], (size_t)sz);
                        row.n[c.name] = v;
                    }
                }
                out[base_id + r] = row;
            }
            return true;
        }
        return false;
    }
};
struct ItemNames {
    bool ok = false;
    std::map<int, int> local_of, type_of;
    std::map<int, std::string> wpn, equip, collect, material, valuable, arts, gem_by_buff, crystal_by_nameid;
    // (a view into the name maps, so resolving a name allocates nothing; the "#id" fallback lives in a
    // thread_local and is only borrowed until the next fallback -- callers use it immediately)
    std::string_view resolve(const SaveBox &b, int save_id, const unsigned char *entry, int local_override = -1) const {
        char buf[32];
        auto fallback = [&]() -> std::string_view {
            static thread_local std::string fb;
            snprintf(buf, sizeof buf, "#%d", save_id);
            fb = buf;
            return fb;
        };
        if (!ok) return fallback();
        if (b.kind == SIK_CRYSTAL) {
            int id = entry ? save_u16(entry, 0x14) : save_id;
            auto it = crystal_by_nameid.find(id);
            return it != crystal_by_nameid.end() ? it->second : fallback();
        }
        if (b.kind == SIK_GEM) {
            int buff = entry ? save_u16(entry, 0x1C) : local_override;
            auto it = gem_by_buff.find(buff);
            return it != gem_by_buff.end() ? it->second : fallback();
        }
        int local = local_override;
        if (local < 0) {
            auto it = local_of.find(save_id);
            if (it == local_of.end()) return fallback();
            local = it->second;
        }
        const std::map<int, std::string> *mp = nullptr;
        switch (b.type) {
        case 2: mp = &wpn; break;
        case 4: case 5: case 6: case 7: case 8: mp = &equip; break;
        case 10: mp = &collect; break;
        case 11: mp = &material; break;
        case 12: mp = &valuable; break;
        case 13: mp = &arts; break;
        }
        if (!mp) return fallback();
        auto it = mp->find(local);
        return it != mp->end() ? it->second : fallback();
    }
};
static ItemNames g_names;
static std::string g_romfs_dir;
static std::string g_dump_lang_folder;  // (bdat language folder of the loaded dump, "" when no names)
static void names_build_table(const Bdat &common, const Bdat &ms, const char *table, const char *ms_table,
                              std::map<int, std::string> &out) {
    std::map<int, Bdat::Row> rows, msrows;
    if (!common.table_rows(table, rows) || !ms.table_rows(ms_table, msrows)) return;
    for (const auto &kv : rows) {
        auto ni = kv.second.n.find("name");
        if (ni == kv.second.n.end()) continue;
        auto mi = msrows.find((int)ni->second);
        if (mi != msrows.end()) {
            auto si = mi->second.s.find("name");
            if (si != mi->second.s.end()) out[kv.first] = si->second;
        }
    }
}
static bool names_try_load(const std::string &romfs) {
    static const char *const k_lang_folder[XCDE_UI_LANG_COUNT] = {"gb", "sp", "jp", "tw", "cn", "gb", "fr", "ge", "it", "gb"};
    std::string folder = (g_lang >= 0 && g_lang < XCDE_UI_LANG_COUNT) ? k_lang_folder[g_lang] : "gb";
    Bdat common, ms;
    if (!common.load(romfs + "/bdat/bdat_common.bdat")) return false;
    if (!ms.load(romfs + "/bdat/" + folder + "/bdat_common_ms.bdat") && folder[0] != 'g') {
        if (!ms.load(romfs + "/bdat/gb/bdat_common_ms.bdat")) return false;
        folder = "gb";
    }
    if (ms.f.empty()) return false;
    g_names = ItemNames();
    std::map<int, Bdat::Row> items;
    if (!common.table_rows("ITM_itemlist", items)) return false;
    for (const auto &kv : items) {
        auto li = kv.second.n.find("itemID"), ti = kv.second.n.find("itemType");
        if (li != kv.second.n.end()) g_names.local_of[kv.first] = (int)li->second;
        if (ti != kv.second.n.end()) g_names.type_of[kv.first] = (int)ti->second;
    }
    names_build_table(common, ms, "ITM_wpnlist", "ITM_wpnlist_ms", g_names.wpn);
    names_build_table(common, ms, "ITM_equiplist", "ITM_equiplist_ms", g_names.equip);
    names_build_table(common, ms, "ITM_collectlist", "ITM_collectlist_ms", g_names.collect);
    names_build_table(common, ms, "ITM_materiallist", "ITM_materiallist_ms", g_names.material);
    names_build_table(common, ms, "ITM_valuablelist", "ITM_valuablelist_ms", g_names.valuable);
    names_build_table(common, ms, "ITM_artslist", "ITM_artslist_ms", g_names.arts);
    {
        std::map<int, Bdat::Row> rows;
        if (ms.table_rows("BTL_PSSlist_ms", rows))
            for (const auto &kv : rows) {
                auto si = kv.second.s.find("name");
                if (si != kv.second.s.end()) g_names.gem_by_buff[kv.first] = si->second;
            }
        std::map<int, Bdat::Row> en;
        if (ms.table_rows("BTL_enelist_ms", en))
            for (const auto &kv : en) {
                auto si = kv.second.s.find("name");
                if (si != kv.second.s.end()) g_names.crystal_by_nameid[kv.first] = si->second;
            }
        std::map<int, Bdat::Row> cn;
        if (ms.table_rows("BTL_crystalnamelist_ms", cn))
            for (const auto &kv : cn) {
                auto si = kv.second.s.find("name");
                if (si != kv.second.s.end() && !g_names.crystal_by_nameid.count(kv.first))
                    g_names.crystal_by_nameid[kv.first] = si->second;
            }
    }
    g_names.ok = true;
    g_romfs_dir = romfs;
    g_dump_lang_folder = folder;
    return true;
}
static bool names_load_auto() {
    std::vector<std::string> romfs_candidates;
    if (!g_ini_romfs.empty()) romfs_candidates.push_back(g_ini_romfs);
    std::string dump;
    const std::string ini_files[] = {g_root + "/xcde.ini", g_exe_dir + "/xcde.ini", std::string("xcde.ini")};
    for (const std::string &ini : ini_files)
        if (read_ini_key(ini, "game_dump", dump) && !dump.empty()) break;
    if (!dump.empty() && dump.size() > 4 && dump.compare(dump.size() - 4, 4, ".nup") != 0)
        romfs_candidates.push_back(dump + "/romfs");
    romfs_candidates.push_back(g_root + "/targets/romfs");
    romfs_candidates.push_back(g_exe_dir + "/targets/romfs");
    romfs_candidates.push_back(std::string("targets/romfs"));
    for (const std::string &r : romfs_candidates)
        if (file_exists(r + "/bdat/bdat_common.bdat") && names_try_load(r)) return true;
    g_names.ok = false;
    g_romfs_dir.clear();
    g_dump_lang_folder.clear();
    return false;
}
struct Cand { int id; std::string label; };
static std::map<int, std::vector<Cand>> g_cands;
static int g_cand_gen = 0;  // (bumped wherever g_cands is cleared; keys the picker's filtered-list cache)
static const std::vector<Cand> &candidates_for(int box) {
    auto it = g_cands.find(box);
    if (it != g_cands.end()) return it->second;
    std::vector<Cand> out;
    const SaveBox &b = k_save_boxes[box];
    if (g_names.ok) {
        char buf[512];
        if (b.kind == SIK_CRYSTAL) {
            for (const auto &kv : g_names.crystal_by_nameid) {
                snprintf(buf, sizeof buf, "%s (%d)", kv.second.c_str(), kv.first);
                out.push_back({kv.first, buf});
            }
        } else {
            for (const auto &kv : g_names.type_of) {
                if (kv.second != b.type) continue;
                int local = g_names.local_of.count(kv.first) ? g_names.local_of.at(kv.first) : -1;
                const std::string_view nm = g_names.resolve(b, kv.first, nullptr, local);
                snprintf(buf, sizeof buf, "%s (%d)", nm.data(), kv.first);
                out.push_back({kv.first, buf});
            }
        }
        std::sort(out.begin(), out.end(), [](const Cand &a, const Cand &c) {
            bool an = !a.label.empty() && a.label[0] == '#', cn = !c.label.empty() && c.label[0] == '#';
            return an != cn ? cn : a.label < c.label;  // (nameless BDAT rows, shown as #id, last)
        });
    }
    return g_cands.emplace(box, std::move(out)).first->second;
}
static std::string lower_ascii(std::string_view s) {
    std::string r(s);
    for (char &c : r) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return r;
}
static bool contains_ci(std::string_view hay, const std::string &needle_lower) {
    return lower_ascii(hay).find(needle_lower) != std::string::npos;
}
// ------------------------------------------------------------------ fonts (condensed from the launcher's)
static void tool_fonts(ImGuiIO &io, float scale, float density) {
    io.Fonts->Clear();
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 2;
    static const ImWchar ranges_latin[] = {0x0020, 0x00FF, 0x0100, 0x024F, 0x0400, 0x052F, 0x1E00, 0x1EFF, 0x2000, 0x206F, 0x20A0, 0x20BF, 0};
    cfg.GlyphRanges = ranges_latin;
    float px = 17.0f * scale * density;
#ifdef _WIN32
    static const char *body_files[] = {"C:\\Windows\\Fonts\\segoeui.ttf"};
    static const char *ja_files[] = {"C:\\Windows\\Fonts\\YuGothR.ttc", "C:\\Windows\\Fonts\\YuGothM.ttc", "C:\\Windows\\Fonts\\msgothic.ttc"};
    static const char *zh_files[] = {"C:\\Windows\\Fonts\\msjh.ttc", "C:\\Windows\\Fonts\\mingliu.ttc", "C:\\Windows\\Fonts\\simsun.ttc"};
#else
    static const char *body_files[] = {"/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                                       "/usr/share/fonts/TTF/DejaVuSans.ttf"};
    static const char *ja_files[] = {"/usr/share/fonts/truetype/takao/TakaoPGothic.ttf", "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
                                     "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc"};
    static const char *zh_files[] = {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
                                     "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc"};
#endif
    auto add = [&](const char *const *files, size_t n, const ImFontConfig &c) -> bool {
        for (size_t i = 0; i < n; i++) {
            SDL_PathInfo pi;
            if (SDL_GetPathInfo(files[i], &pi) && io.Fonts->AddFontFromFileTTF(files[i], px, &c)) return true;
        }
        return false;
    };
    if (!add(body_files, sizeof body_files / sizeof *body_files, cfg)) {
        ImFontConfig d;
        d.SizePixels = 13.0f * scale * density;
        io.Fonts->AddFontDefault(&d);
    }
    // (English UI: merge a full CJK set only when the dump's item names are in that language -- merging
    // both always bloats the atlas to ~128 MB of glyphs nobody sees; otherwise just the selector endonyms)
    static ImWchar ranges_endonym[129] = {};
    (void)xcde_ui_endonym_glyph_ranges(ranges_endonym, (int)(sizeof ranges_endonym / sizeof *ranges_endonym));
    const bool need_ja = g_dump_lang_folder == "jp";
    const bool need_zh = g_dump_lang_folder == "cn" || g_dump_lang_folder == "tw";
    ImFontConfig ja = cfg;
    ja.MergeMode = true;
    ja.GlyphRanges = need_ja ? io.Fonts->GetGlyphRangesJapanese() : ranges_endonym;
    add(ja_files, sizeof ja_files / sizeof *ja_files, ja);
    ImFontConfig zh = cfg;
    zh.MergeMode = true;
    zh.GlyphRanges = need_zh ? io.Fonts->GetGlyphRangesChineseSimplifiedCommon() : ranges_endonym;
    add(zh_files, sizeof zh_files / sizeof *zh_files, zh);
    io.FontGlobalScale = 1.0f / density;
}

// ------------------------------------------------------------------ UI
static SDL_Window *g_win = nullptr;
static void file_selected(void *, const char *const *filelist, int) {
    if (!filelist || !filelist[0]) return;
    save_load_path(filelist[0]);
}
static void romfs_selected(void *, const char *const *filelist, int) {
    if (!filelist || !filelist[0]) return;
    std::string picked = filelist[0];
    std::string romfs = dir_of(dir_of(picked));
    if (file_exists(picked) && names_try_load(romfs)) {
        g_ini_romfs = romfs;
        save_ini_write();
        g_cands.clear(); g_cand_gen++;
        g_status = T("Item names: from your game files.");
    }
}
static bool input_int_u16(const char *label, unsigned char *d, size_t off, int lo, int hi) {
    int v = save_u16(d, off);
    if (ImGui::InputInt(label, &v)) {
        save_put_u16(d, off, (uint16_t)std::clamp(v, lo, hi));
        return true;
    }
    return false;
}
static void find_game_files_dialog() {
    static const SDL_DialogFileFilter filters[] = {{"BDAT table", "bdat"}};
    SDL_ShowOpenFileDialog(romfs_selected, nullptr, g_win, filters, 1, nullptr, false);
}
static void draw_editor() {
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->WorkPos);
    ImGui::SetNextWindowSize(ImGui::GetMainViewport()->WorkSize);
    ImGui::Begin("main", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    {
        ImGui::PushStyleColor(ImGuiCol_Text, monado_teal());
        ImGui::TextUnformatted("MONADO SAVE EDITOR");
        ImGui::PopStyleColor();
    }
    ImGui::Separator();
    if (ImGui::Button(T("Open save file"))) {
        static const SDL_DialogFileFilter filters[] = {{"Xenoblade save", "sav"}};
        SDL_ShowOpenFileDialog(file_selected, nullptr, g_win, filters, 1,
                               g_save_path.empty() ? nullptr : dir_of(g_save_path).c_str(), false);
    }
    ImGui::SameLine();
    if (!g_save_slots.empty()) {
        std::vector<std::string> labels;
        labels.reserve(g_save_slots.size());
        for (const SaveSlot &s : g_save_slots) labels.push_back(s.profile + "/" + s.name);
        std::vector<const char *> items;
        items.reserve(labels.size());
        for (const std::string &l : labels) items.push_back(l.c_str());
        int sel = g_save_sel;
        ImGui::SetNextItemWidth(320 * g_scale);
        if (ImGui::Combo(T("Save slot"), &sel, items.data(), (int)items.size())) {
            g_save_sel = sel;
            save_load_selected();
        }
        ImGui::SameLine();
        if (ImGui::Button(T("Refresh list"))) { scan_save_slots(); if (g_save_sel >= 0) save_load_selected(); }
    }
    if (!g_save_path.empty()) {
        ImGui::SameLine();
        if (ImGui::Button(T("Open save folder"))) open_folder(dir_of(g_save_path));
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!save_dirty());
    if (ImGui::Button(T("Undo changes"))) save_undo();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!save_dirty());
    if (ImGui::Button(T("Write save file"))) save_write_file();
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("%s", T("Writes the slot in place; the previous contents are kept next to it with a .<date>.bak suffix."));
    if (save_dirty()) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(1, 0.75f, 0.35f, 1), "%s", T("Unsaved changes"));
    }
    if (!g_status.empty()) ImGui::TextWrapped("%s", g_status.c_str());
    if (g_save_data.empty()) {
        ImGui::Spacing();
        ImGui::TextWrapped("%s", T("Open a bfsgame*.sav file to start editing."));
        ImGui::TextDisabled("%s", T("Close the game before applying: it overwrites this file when it saves."));
        if (!g_names.ok) {
            ImGui::Spacing();
            ImGui::TextWrapped("%s", T("Item names unavailable (game files not found)"));
            if (ImGui::Button(T("Find game files"))) find_game_files_dialog();
        }
        ImGui::End();
        return;
    }
    ImGui::TextDisabled("%s", g_save_path.c_str());
    ImGui::TextWrapped("%s", T("Close the game before applying: it overwrites this file when it saves."));
    ImGui::SeparatorText(T("Money"));
    {
        ImGui::SetNextItemWidth(220 * g_scale);
        if (ImGui::InputInt(T("Money"), &g_save_money)) {
            g_save_money = std::clamp(g_save_money, 0, 2147483647);
            save_put_u32(g_save_data.data(), SAVE_MONEY_OFF, (uint32_t)g_save_money);
        }
        static const int adds[] = {1000, 10000, 100000};
        for (int add : adds) {
            char buf[32];
            snprintf(buf, sizeof buf, T("+%d"), add);
            ImGui::SameLine();
            if (ImGui::Button(buf)) {
                g_save_money = (int)std::min<int64_t>((int64_t)g_save_money + add, 2147483647);
                save_put_u32(g_save_data.data(), SAVE_MONEY_OFF, (uint32_t)g_save_money);
            }
        }
    }
    ImGui::SeparatorText(T("Party"));
    if (ImGui::BeginTable("party", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn(T("Name"), ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn(T("Level"), ImGuiTableColumnFlags_WidthStretch, 1.1f);
        ImGui::TableSetupColumn(T("EXP"), ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn(T("AP"), ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableHeadersRow();
        for (int i = 0; i < SAVE_MEMBER_COUNT; i++) {
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(k_save_member_names[i]);
            ImGui::TableSetColumnIndex(1);
            if (ImGui::InputInt("##level", &g_save_stats[i][0])) {
                g_save_stats[i][0] = std::clamp(g_save_stats[i][0], 1, 99);
                save_put_u32(g_save_data.data(), save_member_off(i, 0x00), (uint32_t)g_save_stats[i][0]);
            }
            ImGui::TableSetColumnIndex(2);
            if (ImGui::InputInt("##exp", &g_save_stats[i][1])) {
                g_save_stats[i][1] = std::clamp(g_save_stats[i][1], 0, 999999999);
                save_put_u32(g_save_data.data(), save_member_off(i, 0x04), (uint32_t)g_save_stats[i][1]);
            }
            ImGui::TableSetColumnIndex(3);
            if (ImGui::InputInt("##ap", &g_save_stats[i][2])) {
                g_save_stats[i][2] = std::clamp(g_save_stats[i][2], 0, 999999999);
                save_put_u32(g_save_data.data(), save_member_off(i, 0x08), (uint32_t)g_save_stats[i][2]);
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::SetNextItemWidth(340 * g_scale);
    ImGui::SliderInt(T("Set all levels"), &g_save_all_level, 1, 99);
    ImGui::SameLine();
    ImGui::PushID("all-levels");
    if (ImGui::Button(T("Apply"))) {
        for (int i = 0; i < SAVE_MEMBER_COUNT; i++) {
            g_save_stats[i][0] = g_save_all_level;
            save_put_u32(g_save_data.data(), save_member_off(i, 0x00), (uint32_t)g_save_all_level);
        }
    }
    ImGui::PopID();
    ImGui::SeparatorText(T("Arts"));
    ImGui::SetNextItemWidth(340 * g_scale);
    ImGui::SliderInt(T("All arts level"), &g_save_arts_level, 0, 12);
    ImGui::SameLine();
    ImGui::PushID("arts-level");
    if (ImGui::Button(T("Apply")))
        for (int i = 0; i < SAVE_ARTS_COUNT; i++) g_save_data[SAVE_ARTS_OFF + i * 2] = (unsigned char)g_save_arts_level;
    ImGui::PopID();
    ImGui::SetNextItemWidth(340 * g_scale);
    ImGui::SliderInt(T("All arts max unlock"), &g_save_arts_unlock, 0, 3);
    ImGui::SameLine();
    ImGui::PushID("arts-unlock");
    if (ImGui::Button(T("Apply")))
        for (int i = 0; i < SAVE_ARTS_COUNT; i++) g_save_data[SAVE_ARTS_OFF + i * 2 + 1] = (unsigned char)g_save_arts_unlock;
    ImGui::PopID();
    ImGui::SameLine();
    if (ImGui::Button(T("Max all arts"))) {
        for (int i = 0; i < SAVE_ARTS_COUNT; i++) {
            g_save_data[SAVE_ARTS_OFF + i * 2] = 12;
            g_save_data[SAVE_ARTS_OFF + i * 2 + 1] = 3;
        }
    }
    ImGui::SeparatorText(T("Inventory"));
    {
        std::vector<const char *> box_items;
        box_items.reserve(SAVE_BOX_COUNT);
        for (const SaveBox &b : k_save_boxes) box_items.push_back(T(b.name));
        int bx = g_save_box;
        ImGui::SetNextItemWidth(320 * g_scale);
        if (ImGui::Combo(T("Category"), &bx, box_items.data(), (int)box_items.size())) g_save_box = bx;
        const SaveBox &b = k_save_boxes[g_save_box];
        unsigned char *d = g_save_data.data();
        int alive = 0;
        for (int s = 0; s < SAVE_BOX_SLOTS; s++) alive += d[save_item_off(b, s) + 0x10] == 1;
        char count_buf[512];
        snprintf(count_buf, sizeof count_buf, "%s: %d/%d", T(b.name), alive, SAVE_BOX_SLOTS);
        ImGui::SameLine();
        ImGui::TextDisabled("%s", count_buf);
        if (!g_names.ok) {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", T("Item names unavailable (game files not found)"));
            ImGui::SameLine();
            if (ImGui::Button(T("Find game files"))) find_game_files_dialog();
        } else {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", T("Item names: from your game files."));
        }
        ImGui::SetNextItemWidth(420 * g_scale);
        ImGui::InputTextWithHint("##invsearch", T("Search"), g_inv_search, sizeof g_inv_search);
        const std::string query = lower_ascii(g_inv_search);
        enum InvField { INV_SLOT, INV_NAME, INV_ID, INV_NAMEID, INV_RANK, INV_ELEMENT, INV_AMOUNT, INV_DELETE };
        struct InvCol { const char *hdr; float weight; InvField field; };
        std::vector<InvCol> cols = {{T("Slot"), 0.5f, INV_SLOT}, {T("Name"), 2.2f, INV_NAME}};
        if (b.kind == SIK_CRYSTAL) {
            cols.push_back({T("Name ID"), 1.0f, INV_NAMEID});
            cols.push_back({T("Rank"), 0.8f, INV_RANK});
            cols.push_back({T("Element"), 0.8f, INV_ELEMENT});
        } else {
            cols.push_back({T("ID"), 1.1f, INV_ID});
            if (b.kind == SIK_GEM) {
                cols.push_back({T("Rank"), 0.8f, INV_RANK});
                cols.push_back({T("Element"), 0.8f, INV_ELEMENT});
            }
        }
        if (b.kind == SIK_STACK) cols.push_back({T("Amount"), 1.0f, INV_AMOUNT});
        cols.push_back({"", 0.9f, INV_DELETE});
        ImGui::BeginChild("inv", ImVec2(0, 240 * g_scale), ImGuiChildFlags_Borders);
        if (ImGui::BeginTable("items", (int)cols.size(),
                              ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp)) {
            for (const InvCol &c : cols) ImGui::TableSetupColumn(c.hdr, ImGuiTableColumnFlags_WidthStretch, c.weight);
            ImGui::TableHeadersRow();
            for (int s = 0; s < SAVE_BOX_SLOTS; s++) {
                size_t o = save_item_off(b, s);
                if (!d[o + 0x10]) continue;
                const int sid = save_u16(d, o + 4);
                const std::string_view nm = g_names.resolve(b, sid, d + o);
                if (!query.empty() && !contains_ci(nm, query) && std::to_string(sid).find(query) == std::string::npos &&
                    std::to_string(s).find(query) == std::string::npos)
                    continue;
                ImGui::PushID(s);
                ImGui::TableNextRow();
                for (size_t ci = 0; ci < cols.size(); ci++) {
                    ImGui::TableSetColumnIndex((int)ci);
                    switch (cols[ci].field) {
                    case INV_SLOT: ImGui::Text("%d", s); break;
                    case INV_NAME: ImGui::TextUnformatted(nm.data()); break;  // (backed by a std::string: NUL-terminated)
                    case INV_ID: input_int_u16("##id", d, o + 4, 0, 65535); break;
                    case INV_NAMEID: input_int_u16("##nameid", d, o + 0x14, 0, 65535); break;
                    case INV_RANK: {
                        int v = d[o + 0x16];
                        if (ImGui::InputInt("##rank", &v)) d[o + 0x16] = (unsigned char)std::clamp(v, 1, 6);
                        break;
                    }
                    case INV_ELEMENT: {
                        int v = d[o + 0x17];
                        if (ImGui::InputInt("##elem", &v)) d[o + 0x17] = (unsigned char)std::clamp(v, 0, 10);
                        break;
                    }
                    case INV_AMOUNT: input_int_u16("##amt", d, o + 8, 1, 9999); break;
                    case INV_DELETE:
                        if (ImGui::Button(T("Delete"))) d[o + 0x10] = 0;
                        break;
                    }
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        ImGui::EndChild();
        if (g_names.ok) {
            const std::vector<Cand> &cands = candidates_for(g_save_box);
            ImGui::SetNextItemWidth(420 * g_scale);
            ImGui::InputTextWithHint("##picksearch", T("Search"), g_pick_search, sizeof g_pick_search);
            const std::string pq = lower_ascii(g_pick_search);
            static std::vector<int> shown;
            static std::string shown_for;
            static int shown_gen = -1, shown_box = -1;
            if (shown_gen != g_cand_gen || shown_box != g_save_box || shown_for != pq) {
                shown.clear();
                shown.reserve(cands.size());
                for (size_t i = 0; i < cands.size(); i++)
                    if (pq.empty() || contains_ci(cands[i].label, pq)) shown.push_back((int)i);
                shown_for = pq;
                shown_box = g_save_box;
                shown_gen = g_cand_gen;
            }
            ImGui::BeginChild("pick", ImVec2(0, 170 * g_scale), ImGuiChildFlags_Borders);
            ImGuiListClipper clipper;
            clipper.Begin((int)shown.size());
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; i++) {
                    const Cand &c = cands[shown[i]];
                    ImGui::PushID(c.id);
                    if (ImGui::Selectable(c.label.c_str(), c.id == g_save_add_id)) g_save_add_id = c.id;
                    ImGui::PopID();
                }
            }
            ImGui::EndChild();
        }
        ImGui::PushID("add-item");
        ImGui::SetNextItemWidth(190 * g_scale);
        ImGui::InputInt(b.kind == SIK_CRYSTAL ? T("Name ID") : T("ID"), &g_save_add_id);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(150 * g_scale);
        if (ImGui::InputInt(T("Amount"), &g_save_add_amt)) g_save_add_amt = std::clamp(g_save_add_amt, 1, 999);
        if (b.kind == SIK_CRYSTAL || b.kind == SIK_GEM) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(120 * g_scale);
            ImGui::InputInt(T("Rank"), &g_save_add_rank);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(140 * g_scale);
            ImGui::InputInt(T("Element"), &g_save_add_elem);
        }
        ImGui::SameLine();
        if (ImGui::Button(T("Add item"))) save_add_item();
        ImGui::SetItemTooltip("%s", T("Fills the first empty slot of the category. Stackables merge into an existing entry with the same ID."));
        ImGui::PopID();
    }
    ImGui::End();
}

int main(int argc, char **argv) {
    const char *base = SDL_GetBasePath();
    g_exe_dir = base ? base : ".";
    while (!g_exe_dir.empty() && (g_exe_dir.back() == '/' || g_exe_dir.back() == '\\')) g_exe_dir.pop_back();
    g_root = g_exe_dir;
#ifndef _WIN32
    if (g_root.size() > 6 && g_root.compare(g_root.size() - 6, 6, "/linux") == 0) g_root.resize(g_root.size() - 6);
    {
        const char *dr = getenv("LARECOMP_DATA_ROOT");
        if (dr && *dr) g_root = dr;
    }
#endif
    if (g_root.size() > 6 && (g_root.compare(g_root.size() - 6, 6, "\\build") == 0 || g_root.compare(g_root.size() - 6, 6, "/build") == 0))
        g_root.resize(g_root.size() - 6);
    read_ini_key(g_exe_dir + "/save_editor.ini", "last_save", g_ini_last_save);
    read_ini_key(g_exe_dir + "/save_editor.ini", "romfs", g_ini_romfs);
    const char *shot = argc > 2 && !strcmp(argv[1], "--shot") ? argv[2] : NULL;  // (argv[3] kept for position compatibility; the tool is English-only now)
    if (!SDL_Init(SDL_INIT_VIDEO)) return 1;
    SDL_Window *win = SDL_CreateWindow("Monado Save Editor", 1280, 860, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!win) return 1;
    g_win = win;
    SDL_Renderer *ren = SDL_CreateRenderer(win, NULL);
    if (!ren) ren = SDL_CreateRenderer(win, "software");
    if (!ren) return 1;
    SDL_SetRenderVSync(ren, 1);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = NULL;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    float density = SDL_GetWindowPixelDensity(win);
    if (density <= 0) density = 1;
    float scale = shot && argc > 5 ? (float)atof(argv[5]) : SDL_GetWindowDisplayScale(win) / density;
    if (scale <= 0) scale = 1;
    g_scale = scale;
    if (shot && argc > 4) {
        int h = std::clamp(atoi(argv[4]), 540, 2160);
        SDL_SetWindowSize(win, h * 16 / 9, h);
    }
    SDL_SetWindowMinimumSize(win, 900, 620);
    SDL_SetWindowPosition(win, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    scan_save_slots();
    names_load_auto();
    g_cands.clear(); g_cand_gen++;
    if (!g_ini_last_save.empty() && file_exists(g_ini_last_save)) save_load_path(g_ini_last_save);
    else if (g_save_sel >= 0) save_load_selected();
    tool_fonts(io, scale, density);  // (after names_load_auto: it knows the dump's language for the CJK merges)
    monado_launcher_theme(scale);
    ImGui_ImplSDL3_InitForSDLRenderer(win, ren);
    ImGui_ImplSDLRenderer3_Init(ren);
    if (!shot) SDL_ShowWindow(win);
    int frame_no = 0;
    bool run = true;
    auto handle_event = [&](const SDL_Event &e) {
        if (e.type == SDL_EVENT_QUIT) run = false;
        else if (e.type == SDL_EVENT_DROP_FILE && e.drop.data) {
            save_load_path(e.drop.data);
            SDL_free((void *)e.drop.data);
        } else {
            ImGui_ImplSDL3_ProcessEvent(&e);
        }
    };
    // (the editor is static between interactions: sleep in SDL_WaitEventTimeout instead of rendering at
    // the display refresh; redraw on any event, and continuously while dragging or typing)
    bool need_redraw = true;
    while (run) {
        // (minimized: nothing to present to, and presenting to an occluded swapchain does not block on
        // VSync -- with the expose events each present provokes, that is a full-speed feedback loop)
        {
            int win_w = 0, win_h = 0;
            SDL_GetWindowSize(win, &win_w, &win_h);
            if (!shot && ((SDL_GetWindowFlags(win) & SDL_WINDOW_MINIMIZED) || win_w <= 0 || win_h <= 0)) {
                SDL_Event e;
                SDL_Delay(50);
                while (SDL_PollEvent(&e)) handle_event(e);
                continue;
            }
        }
        SDL_Event e;
        if (!need_redraw && !shot) {
            if (!SDL_WaitEventTimeout(&e, 250)) continue;
            handle_event(e);
            while (SDL_PollEvent(&e)) handle_event(e);
        } else {
            while (SDL_PollEvent(&e)) handle_event(e);
        }
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();
        draw_editor();
        ImGui::Render();
        if (shot && ++frame_no == 5) {
            SDL_Surface *sf = SDL_RenderReadPixels(ren, NULL);
            if (sf) {
                SDL_SaveBMP(sf, shot);
                SDL_DestroySurface(sf);
            }
            run = false;
        }
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), ren);
        SDL_RenderPresent(ren);
        need_redraw = io.WantCaptureKeyboard || (io.WantCaptureMouse && io.MouseDown[0]);
    }
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
