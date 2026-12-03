#pragma once
#include <stdbool.h>
#include <stdint.h>

// [XCDE] GitHub #331: pace 30-Hz authored event-dialogue auto-scroll countdowns
// in real time above 30 FPS (slot 0 = +0xf0 post-text 30 frames / 1.0 s,
// slot 1 = +0xec post-voice 9 frames / 0.3 s).
typedef struct {
    uint64_t owner;
    uint64_t last_ns;
    uint64_t accum_30; // accumulated (dt_ns * 30); 1e9 == 1 authored 30-Hz frame
    uint32_t last_val;
    bool active;
} EventScrollTimer;

static inline void event_scroll_timer_reset(EventScrollTimer *t, uint64_t owner) {
    if (!owner || t->owner == owner) {
        t->owner = 0;
        t->last_ns = 0;
        t->accum_30 = 0;
        t->last_val = 0;
        t->active = false;
    }
}

static inline uint32_t event_scroll_timer_step(EventScrollTimer *t, uint64_t owner,
                                               uint32_t remaining, uint64_t now_ns) {
    if (remaining == 0) {
        event_scroll_timer_reset(t, owner);
        return 0;
    }
    // Start a fresh measurement window when the timer first begins counting,
    // switches owner, reloads a larger value, or resumes after a >250 ms pause.
    if (!t->active || t->owner != owner || remaining > t->last_val ||
        now_ns < t->last_ns || (now_ns - t->last_ns) > 250000000ull) {
        t->owner = owner;
        t->last_ns = now_ns;
        t->accum_30 = 0;
        t->last_val = remaining;
        t->active = true;
        return remaining;
    }
    uint64_t dt = now_ns - t->last_ns;
    t->last_ns = now_ns;
    t->accum_30 += dt * 30ull;
    uint64_t ticks = t->accum_30 / 1000000000ull;
    t->accum_30 %= 1000000000ull;
    uint32_t next = (ticks >= remaining) ? 0u : (remaining - (uint32_t)ticks);
    t->last_val = next;
    if (next == 0) t->active = false;
    return next;
}
