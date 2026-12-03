// [XCDE] GitHub #331: focused regression test for Automatic Event Scrolling countdowns.
// clang -D_GNU_SOURCE -ffunction-sections -fdata-sections -Wl,--gc-sections \
//   tests/native/test_event_scroll.c -pthread -lm -o /tmp/test-event-scroll
#include <assert.h>
#include <stdio.h>
#include "../../runtime/hle/party.c"

void rt_logf(const char *fmt, ...) { (void)fmt; }

Settings g_settings;
static uint64_t clock_ns = 1000000000ull;
uint64_t plat_now_ns(void) { return clock_ns; }
bool diag_deterministic(void) { return false; }
uint64_t diag_now_ns(void) { return clock_ns; }
void guest_call(Cpu *c, uint64_t fn) { (void)c; (void)fn; }

static uint64_t run_countdown(uint64_t owner, int slot, uint32_t initial, uint64_t step_ns, int *frames_out) {
    uint64_t start = clock_ns;
    uint32_t rem = initial;
    int frames = 0;
    while (rem > 0) {
        rem = xcde_event_scroll_step(owner, slot, rem);
        frames++;
        if (rem > 0) clock_ns += step_ns;
        assert(frames < 10000);
    }
    if (frames_out) *frames_out = frames;
    return clock_ns - start;
}

int main(void) {
    const uint64_t obj = 0x7001000000ull;

    // 1. 30 FPS preserves exact vanilla per-frame decrement (30 frames for +0xf0, 9 for +0xec).
    g_settings.fps = 30;
    xcde_event_scroll_reset(0);
    int frames = 0;
    run_countdown(obj, 0, 30, 33333333ull, &frames);
    assert(frames == 30);
    run_countdown(obj, 1, 9, 33333333ull, &frames);
    assert(frames == 9);

    // 2. 60 FPS: 30 authored frames takes ~1.0 s (60 steps), 9 authored frames takes ~0.3 s (18 steps).
    g_settings.fps = 60;
    xcde_event_scroll_reset(obj);
    uint64_t elapsed = run_countdown(obj, 0, 30, 16666667ull, &frames);
    assert(elapsed >= 990000000ull && elapsed <= 1020000000ull);
    elapsed = run_countdown(obj, 1, 9, 16666667ull, &frames);
    assert(elapsed >= 295000000ull && elapsed <= 320000000ull);

    // 3. 120 FPS: same real-time duration (~1.0 s and ~0.3 s).
    g_settings.fps = 120;
    xcde_event_scroll_reset(obj);
    elapsed = run_countdown(obj, 0, 30, 8333333ull, &frames);
    assert(elapsed >= 995000000ull && elapsed <= 1015000000ull);
    elapsed = run_countdown(obj, 1, 9, 8333333ull, &frames);
    assert(elapsed >= 295000000ull && elapsed <= 315000000ull);

    // 4. Unlimited FPS (g_settings.fps == 0) fluctuating between 60 and 300 FPS.
    g_settings.fps = 0;
    xcde_event_scroll_reset(obj);
    uint64_t start = clock_ns;
    uint32_t rem = 30;
    const uint64_t dts[] = {3333333ull, 5000000ull, 16666667ull, 4000000ull, 8333333ull};
    for (int i = 0; rem > 0; i++) {
        rem = xcde_event_scroll_step(obj, 0, rem);
        if (rem > 0) clock_ns += dts[i % 5];
        assert(i < 2000);
    }
    elapsed = clock_ns - start;
    assert(elapsed >= 995000000ull && elapsed <= 1020000000ull);

    // 5. Pause/stall >250 ms does not skip the remaining countdown on resume.
    g_settings.fps = 120;
    xcde_event_scroll_reset(obj);
    rem = 30;
    rem = xcde_event_scroll_step(obj, 0, rem); // start
    assert(rem == 30);
    clock_ns += 5000000000ull; // 5 s pause
    rem = xcde_event_scroll_step(obj, 0, rem); // resume: resets window, does not drain
    assert(rem == 30);

    // 6. Both slots (post-text +0xf0 and post-voice +0xec) run independently.
    xcde_event_scroll_reset(obj);
    uint32_t t0 = 30, t1 = 9;
    t0 = xcde_event_scroll_step(obj, 0, t0);
    t1 = xcde_event_scroll_step(obj, 1, t1);
    assert(t0 == 30 && t1 == 9);
    clock_ns += 100000000ull; // 0.1 s = 3 authored frames
    t0 = xcde_event_scroll_step(obj, 0, t0);
    t1 = xcde_event_scroll_step(obj, 1, t1);
    assert(t0 == 27 && t1 == 6);

    puts("Event scroll timing: OK");
    return 0;
}
