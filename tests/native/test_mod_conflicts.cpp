// [XCDE] runtime/ui/mod_conflicts.h: the Mods tabs' conflict indicator (launcher and F1 menu).
// Build: clang++ -std=c++17 -Wall -Wextra -Werror $(pkg-config --cflags sdl3) tests/native/test_mod_conflicts.cpp \
//        $(pkg-config --libs sdl3) -o test_mod_conflicts; ./test_mod_conflicts
#include <SDL3/SDL.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "ui/mod_conflicts.h"

static void scan_rules() {
    XcdeModConflictScan s;
    s.add("A", "bdat/bdat_common.bdat");
    s.add("A", "menu/only_a.wilay");
    s.add("B", "BDAT/Bdat_Common.bdat");  // the overlay matches without case (romfs_virtual.c ci_eq)
    s.add("B", "chr/pc/pc010101.wimdo");
    s.add("C", "bdat\\bdat_common.bdat");  // (a Windows separator, same file)
    s.add("C", "chr/pc/pc010101.wimdo");
    s.add("C", "chr/pc/PC010101.WIMDO");    // one mod, two spellings: still one owner
    std::vector<XcdeModConflict> c = s.conflicts();
    assert(c.size() == 2);
    assert(c[0].file == "bdat/bdat_common.bdat");  // (spelled as the first mod has it)
    assert(c[0].mods.size() == 3 && c[0].mods[0] == "A" && c[0].mods.back() == "C");  // load order: C wins
    assert(c[1].file == "chr/pc/pc010101.wimdo" && c[1].mods.size() == 2 && c[1].mods.back() == "C");

    int n, lost;
    xcde_mod_conflict_counts(c, "A", &n, &lost); assert(n == 1 && lost == 1);
    xcde_mod_conflict_counts(c, "B", &n, &lost); assert(n == 2 && lost == 2);
    xcde_mod_conflict_counts(c, "C", &n, &lost); assert(n == 2 && lost == 0);
    xcde_mod_conflict_counts(c, "D", &n, &lost); assert(n == 0 && lost == 0);
    assert(XcdeModConflictScan().conflicts().empty());
}

static void put(const std::string &p) {
    for (size_t i = 1; i < p.size(); i++)
        if (p[i] == '/') mkdir(p.substr(0, i).c_str(), 0755);
    FILE *f = fopen(p.c_str(), "wb");
    assert(f);
    fputs("x", f);
    fclose(f);
}

static void folder_walk() {
    char tmpl[] = "/tmp/xcde_modconf_XXXXXX";
    const char *tmpdir = getenv("TMPDIR");
    std::string root = tmpdir && *tmpdir ? std::string(tmpdir) + "/xcde_modconf_XXXXXX" : tmpl;
    assert(mkdtemp(&root[0]));
    put(root + "/a/romfs/bdat/bdat_common.bdat");
    put(root + "/a/romfs/menu/deep/x/y/only_a.wilay");
    put(root + "/b/romfs/Bdat/BDAT_COMMON.bdat");
    put(root + "/b/romfs/.hidden");  // (the overlay skips dot files)
    put(root + "/c/romfs/.hidden");
    std::vector<XcdeModConflict> c = xcde_mod_conflicts({{"a", root + "/a"}, {"b", root + "/b"},
                                                          {"c", root + "/c"}, {"gone", root + "/gone"}});
    assert(c.size() == 1);
    assert(XcdeModConflictScan::fold(c[0].file) == "bdat/bdat_common.bdat");
    assert(c[0].mods.size() == 2 && c[0].mods[0] == "a" && c[0].mods[1] == "b");
    assert(xcde_mod_conflicts({{"b", root + "/b"}, {"a", root + "/a"}})[0].mods.back() == "a");  // order

    // BDAT patches (runtime/services/bdat_patch.h): cells, not files. Mods with only a bdat/ folder count too.
    put(root + "/p1/bdat/bdat_common.json");
    put(root + "/p2/bdat/BDAT_COMMON.json");
    put(root + "/p2/bdat/gb/bdat_common_ms.json");
    put(root + "/p3/bdat/bdat_common.json");
    auto write = [](const std::string &p, const char *text) { FILE *f = fopen(p.c_str(), "wb"); assert(f); fputs(text, f); fclose(f); };
    write(root + "/p1/bdat/bdat_common.json", "{\"BTL_enelist\": {\"12\": {\"lv\": 50, \"hp\": 1}}, \"_note\": {}}");
    write(root + "/p2/bdat/BDAT_COMMON.json", "{\"BTL_enelist\": {\"12\": {\"lv\": 60, \"LV\": 1}, \"13\": {\"lv\": 1}}}");
    write(root + "/p2/bdat/gb/bdat_common_ms.json", "{\"BTL_enelist\": {\"12\": {\"hp\": 9}}}");  // (another file)
    write(root + "/p3/bdat/bdat_common.json", "{ not json");
    c = xcde_mod_conflicts({{"p1", root + "/p1"}, {"p2", root + "/p2"}, {"p3", root + "/p3"}});
    assert(c.size() == 1);  // only lv of row 12 in the same file: hp is in another file, LV is another column
    assert(c[0].file == "bdat/bdat_common.bdat: BTL_enelist #12 lv" && c[0].mods.size() == 2 && c[0].mods.back() == "p2");
    // a whole-file replacement and a patch of the same file are not a conflict (the patch edits the winning copy)
    c = xcde_mod_conflicts({{"a", root + "/a"}, {"p1", root + "/p1"}});
    assert(c.empty());
    std::string rm = "rm -rf '" + root + "'";
    assert(system(rm.c_str()) == 0);
}

int main() {
    scan_rules();
    folder_walk();
    puts("test_mod_conflicts: ok");
    return 0;
}
