// The boot prewarm as the "Compiling shaders" screen shows it (gfx_window_probe.c prepare_run). Any thread.
#pragma once
#include <stdint.h>

typedef struct {
    int screen;                       // set before the prewarm: the wait may be long, the player can end it with skip
    volatile int32_t skip;            // nothing more is loaded or translated ahead of the game; the rest follows behind it
    volatile int32_t step;            // 1 shaders, 2 pipelines, 0 neither
    volatile int64_t done, total;     // of the step
    volatile int64_t made;            // shaders translated, the cached ones not counted
} GfxWarm;
#ifdef __cplusplus
extern "C" {
#endif
extern GfxWarm gfx_warm;
#ifdef __cplusplus
}
#endif
