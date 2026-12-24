// Frame clock of Mario + Rabbids Kingdom Battle. The game presents with interval 2 (30 fps) and steps by the time that
// passed, so the frame limit only replaces the present interval (TB_FPS 30 keeps the game's own; 60; TB_FPS_UNLOCK above)
// and nothing here touches guest memory. What the rest of the runtime needs is the world clock (the wall
// time from the first present, without pauses), on which scripted input and --seconds runs are timed.
// The interface is the one of the Astral Chain Recomp's frame_rate.c (MIT), whose 60 fps patch, cutscene stepping and
// movie hooks belong to that game and have no counterpart here.
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "platform/platform.h"
#include "vk_exec.h"

#define STEP_MAX_S (1.0 / 15.0)    // a longer frame (loading, a debugger) moves the world clock by this much at most

static uint64_t last_ns, presents;
static _Atomic int64_t world_us = -1;
static _Atomic uint64_t game_us;   // game time stepped since the first present (frame_step_ticks)
static _Atomic int last_interval = 2;

void frame_step_init(void) {}
// The frame limit of the settings in Hz (uncapped: 1000), 0 for the game's own interval.
// A frame without a 3D scene (under SCENE_DRAWS draws: loading screens, splashes) stays at 60: uncapped, the loading
// screen's render loop kept the three guest cores from the loader threads and a level took over 50 s instead of 15 s.
#define SCENE_DRAWS 100
static _Atomic int scene_now;
static int limit_hz(void) {
    if (cfg_int("TB_FPS") < 60) return 0;
    const char *u = cfg_value("TB_FPS_UNLOCK");
    if (!u || !strcmp(u, "off") || !atomic_load_explicit(&scene_now, memory_order_relaxed)) return 60;
    return !strcmp(u, "uncapped") ? 1000 : atoi(u);
}
int frame_step_realtime(void) { return limit_hz() > 0; }
uint64_t frame_step_cap_ns(void) { int hz = limit_hz(); return 1000000000ull / (uint64_t)(hz > 0 ? hz : 60); }
uint64_t frame_step_gameplay_ns(void) { return 0; }
double frame_step_limit_hz(void) {
    int i = atomic_load_explicit(&last_interval, memory_order_relaxed), hz = limit_hz();
    return hz > 0 ? hz : 60.0 / (i < 1 ? 1 : i);
}
int frame_step_rush(void) { return 0; }
int frame_step_cutscene(void) { return 0; }
int frame_test_frozen(void) { return 0; }
int rt_movie_showing(void) { return 0; }
void rt_movie_list(char *buf, size_t cap) { if (cap) buf[0] = 0; }
int64_t frame_step_world_us(void) { return atomic_load_explicit(&world_us, memory_order_relaxed); }
uint64_t frame_step_ticks(void) { return atomic_load_explicit(&game_us, memory_order_relaxed) * 60 / 1000000; }

// TB_SKIP_INTRO=1: until the first 3D scene (the title screen) every present moves the game's clock on by INTRO_JUMP_MS
// more, so the warning and the logos, which the game shows for a set time, pass in a moment. Waits keep the real time.
#define INTRO_JUMP_MS 100
static void skip_intro(void) {
    static int on = -1, scenes;
    if (on < 0) on = cfg_bool("TB_SKIP_INTRO");
    scenes = atomic_load_explicit(&scene_now, memory_order_relaxed) ? scenes + 1 : 0;
    if (on && scenes >= 20) {   // a single frame of the start has many draws too
        on = 0;
        rt_log("frame step: intro over at present %llu", (unsigned long long)presents);
    }
    if (on) __atomic_fetch_sub(&kern_clock_lost, plat_counter_hz() * INTRO_JUMP_MS / 1000, __ATOMIC_RELAXED);
}

// TB_TRACE=perf: a line per 120 presents
static void speed_report(uint64_t now, int interval) {
    static uint64_t t0, frames, hist[4];
    if (!t0) {
        t0 = now;
        return;
    }
    frames++;
    hist[interval < 1 ? 1 : interval > 3 ? 3 : interval]++;
    if (frames < 120) return;
    double wall = (double)(now - t0) * 1e-9;
    rt_log("fps: %llu frames in %.3f s (%.1f fps); interval 1/2/3+ %llu/%llu/%llu", (unsigned long long)frames, wall,
           (double)frames / wall, (unsigned long long)hist[1], (unsigned long long)hist[2], (unsigned long long)hist[3]);
    t0 = now;
    frames = 0;
    memset(hist, 0, sizeof hist);
}

void frame_step_present(uint64_t display_ns, int interval) {
    display_ns -= kern_paused_ns();   // the world clock and the speed line leave pauses out
    double dt = last_ns && display_ns > last_ns ? (double)(display_ns - last_ns) * 1e-9 : 0;
    last_ns = display_ns;
    presents++;
    static uint64_t draws0;
    uint64_t draws = vk_exec_frame.draws;   // a running total of the replay (a frame or so behind)
    atomic_store_explicit(&scene_now, draws >= draws0 ? draws - draws0 >= SCENE_DRAWS : 1, memory_order_relaxed);
    draws0 = draws;
    skip_intro();
    atomic_store_explicit(&last_interval, interval, memory_order_relaxed);
    if (dt > STEP_MAX_S) dt = STEP_MAX_S;
    atomic_fetch_add_explicit(&game_us, (uint64_t)(dt * 1e6 + 0.5), memory_order_relaxed);
    int64_t w = atomic_load_explicit(&world_us, memory_order_relaxed);
    if (w < 0) {
        rt_log("frame step: world clock starts at present %llu, %.2f s after the guest started",
               (unsigned long long)presents, rt_guest_start_ns ? (kern_now_ns() - rt_guest_start_ns) / 1e9 : 0.0);
        w = 0;
    }
    atomic_store_explicit(&world_us, w + (int64_t)(dt * 1e6 + 0.5), memory_order_relaxed);
    if (rt_trace & RT_TRACE_PERF) speed_report(display_ns, interval);
}
