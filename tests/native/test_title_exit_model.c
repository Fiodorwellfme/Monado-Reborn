// [XCDE] Title menu rows: Monado Options goes between the game's Options (4) and Exit when two rows are spare.
#include <assert.h>
#include <stdio.h>
#include "../../runtime/hle/title_exit_model.h"

static void fill(TitleExitRow rows[7], const int32_t *actions, unsigned n) {
    for (unsigned i = 0; i < 7; ++i) rows[i] = (TitleExitRow){-1, 0, {0, 0, 0}};
    for (unsigned i = 0; i < n; ++i) rows[7 - n + i] = (TitleExitRow){actions[i], 1, {0, 0, 0}};
}

int main(void) {
    TitleExitRow rows[7];
    bool options;
    {   // five native rows: both authored rows fit, right aligned, Options before Exit
        const int32_t native[] = {0, 1, 2, 4, 5};
        fill(rows, native, 5);
        assert(xcde_title_exit_insert_rows(rows, &options) && options);
        const int32_t want[] = {0, 1, 2, 4, 8, 7, 5};
        for (unsigned i = 0; i < 7; ++i) assert(rows[i].action == want[i]);
    }
    {   // six native rows: only Exit, as before
        const int32_t native[] = {0, 1, 2, 3, 4, 5};
        fill(rows, native, 6);
        assert(xcde_title_exit_insert_rows(rows, &options) && !options);
        const int32_t want[] = {0, 1, 2, 3, 4, 7, 5};
        for (unsigned i = 0; i < 7; ++i) assert(rows[i].action == want[i]);
    }
    {   // already configured rows are rejected unchanged
        const int32_t native[] = {0, 1, 2, 4, 8, 7, 5};
        fill(rows, native, 7);
        assert(!xcde_title_exit_insert_rows(rows, &options) && !options);
        assert(rows[4].action == 8);
    }
    printf("title exit model: Monado Options row placement OK\n");
    return 0;
}
