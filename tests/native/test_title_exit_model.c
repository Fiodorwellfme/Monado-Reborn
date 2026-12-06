// [XCDE] Title menu rows: Monado Options and Exit are ALWAYS present after Options (4), scrolling when >7 rows.
#include <assert.h>
#include <stdio.h>
#include "../../runtime/hle/title_exit_model.h"

static void fill(TitleExitRow rows[7], const int32_t *actions, unsigned n) {
    for (unsigned i = 0; i < 7; ++i) rows[i] = (TitleExitRow){-1, 0, {0, 0, 0}};
    for (unsigned i = 0; i < n; ++i) rows[7 - n + i] = (TitleExitRow){actions[i], 1, {0, 0, 0}};
}

int main(void) {
    TitleExitRow rows[7], vis[7];
    TitleExitMenu menu;
    {   // five native rows: both authored rows fit without scrolling, right aligned, Options before Exit
        const int32_t native[] = {0, 2, 4, 5, 6};
        fill(rows, native, 5);
        assert(xcde_title_exit_build_menu(rows, &menu, vis));
        assert(!menu.scrolled && menu.count == 7);
        const int32_t want[] = {0, 2, 4, 8, 7, 5, 6};
        for (unsigned i = 0; i < 7; ++i) assert(vis[i].action == want[i]);
    }
    {   // six native rows (all unlocked): BOTH Monado Options (8) and Exit (7) are present; scrolls across 6 upper slots, slot 6 pinned to action 6
        const int32_t native[] = {0, 2, 3, 4, 5, 6};
        fill(rows, native, 6);
        assert(xcde_title_exit_build_menu(rows, &menu, vis));
        assert(menu.scrolled && menu.pinned_bottom && menu.count == 8 && menu.window == 6 && menu.scroll_top == 0);
        const int32_t want0[] = {0, 2, 3, 4, 8, 7, 6};
        for (unsigned i = 0; i < 7; ++i) assert(vis[i].action == want0[i]);

        // Step down through all 8 items and wrap back to 0
        bool changed = false;
        int32_t phys = 0;
        for (int step = 1; step <= 5; ++step) {
            phys = xcde_title_exit_step(&menu, phys, 1, vis, &changed);
            assert(!changed && phys == step);
        }
        assert(vis[phys].action == 7);  // Exit to desktop
        // Next step reveals action 5 (Event Theater) by scrolling top from 0 -> 1
        phys = xcde_title_exit_step(&menu, phys, 1, vis, &changed);
        assert(changed && menu.scroll_top == 1 && phys == 5 && vis[phys].action == 5);
        const int32_t want1[] = {2, 3, 4, 8, 7, 5, 6};
        for (unsigned i = 0; i < 7; ++i) assert(vis[i].action == want1[i]);
        // Next step moves to pinned slot 6 (Future Connected)
        phys = xcde_title_exit_step(&menu, phys, 1, vis, &changed);
        assert(!changed && phys == 6 && vis[phys].action == 6);
        // Next step wraps to action 0 and scrolls back to top = 0
        phys = xcde_title_exit_step(&menu, phys, 1, vis, &changed);
        assert(changed && menu.scroll_top == 0 && phys == 0 && vis[phys].action == 0);

        // Wrap up from 0 -> pinned slot 6 -> action 5 (scrolls to top = 1)
        phys = xcde_title_exit_step(&menu, phys, -1, vis, &changed);
        assert(!changed && phys == 6 && vis[phys].action == 6);
        phys = xcde_title_exit_step(&menu, phys, -1, vis, &changed);
        assert(changed && menu.scroll_top == 1 && phys == 5 && vis[phys].action == 5);

        // Focusing action 0 brings scroll_top back to 0; focusing action 5 brings it to 1
        assert(xcde_title_exit_focus_action(&menu, 0, vis) && menu.scroll_top == 0 && vis[0].action == 0);
        assert(xcde_title_exit_focus_action(&menu, 5, vis) && menu.scroll_top == 1 && vis[5].action == 5);
    }
    {   // already configured rows are rejected unchanged
        const int32_t native[] = {0, 2, 4, 8, 7, 5, 6};
        fill(rows, native, 7);
        assert(!xcde_title_exit_build_menu(rows, &menu, vis));
    }
    printf("title exit model: always-on Monado Options + virtual scroll OK\n");
    return 0;
}
