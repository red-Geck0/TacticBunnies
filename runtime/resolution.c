// Game resolution of Mario + Rabbids Kingdom Battle: the size of the picture the game composes (output_res: HUD and
// swapchain) and of its 3D scene (upscaling_quality, or render_scale without an upscaler).
//
// Output: the game always asks for a 1920x1080 swapchain. vk_texture.c makes those images res_output_scale() times
// larger on the host; viewports and scissors follow (vk_exec.c pass_scale), so the final pass, which scales and grades
// the scene and draws the HUD, runs at output_res and the game sees nothing of it.
//
// Scene: the game sizes its scene from the swapchain times a factor (main+0x9c5c48: 5/6, 1600x900, docked). The engine
// has an override of that factor, a float behind the GOT slot main+0x318fa18, read each frame; 0 keeps the game's. The
// scene's targets follow a change of it, so the mode is live.
//
// Memory: the targets live in a GPU heap of the game's that may grow to 300 MiB (a table entry, main+0x2fd8468), enough
// for a scene of about 2560x1440. Its limit, and the application pool it comes from, are raised for the largest scene
// the output allows.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "cpu.h"
#include "gfx.h"
#include "host.h"
#include "layout.h"
#include "platform/platform.h"
#include "vk_dlaa.h"

int gfx_display_height(void);   // vk.h (which needs Vulkan): the screen the game shows on, 0 when unknown

#define GAME_W 1920             // the game's swapchain
#define GAME_H 1080
#define SCALE_GOT 0x318fa18ull  // main: the pointer to the scene factor's override
#define HEAP_LIMIT 0x2fd8470ull // main: the limit of the targets' heap, 300 MiB

#ifdef _WIN32
static int beside_exe(const char *name) {
    char exe[1024], path[1100];
    if (!plat_exe_path(exe, sizeof exe)) return 0;
    char *last = plat_last_sep(exe);
    if (!last) return 0;
    snprintf(path, sizeof path, "%.*s/%s", (int)(last - exe), exe, name);
    return plat_file_exists(path);
}
#else
// Linux: NVIDIA's DLSS model is libnvidia-ngx-dlss.so.<version>, so any file of that name beside the executable
static int dlss_model_beside_exe(void) {
    char exe[1024];
    if (!plat_exe_path(exe, sizeof exe)) return 0;
    char *last = plat_last_sep(exe);
    if (!last) return 0;
    *last = 0;
    DIR *d = opendir(exe);
    if (!d) return 0;
    int found = 0;
    for (struct dirent *e; !found && (e = readdir(d));) found = !strncmp(e->d_name, "libnvidia-ngx-dlss.so", 21);
    closedir(d);
    return found;
}
#endif

static int upscaler_at_start(void) {
    const char *up = cfg_upscaling();
    // fsr4: FSR 4, or FSR 3 in its place where it cannot run (vk_dlaa.c pick)
    if (!strcmp(up, "fsr3") || !strcmp(up, "auto") || !strcmp(up, "fsr4")) return 1;
#ifdef _WIN32
    if (!strcmp(up, "dlss")) return beside_exe("nvngx_dlss.dll");
    if (!strcmp(up, "xess")) return beside_exe("libxess.dll");
#else
    if (!strcmp(up, "dlss")) return dlss_model_beside_exe();
#endif
    return 0;
}


// ---- the output
static const unsigned SIZES[][2] = {{1920, 1080}, {2560, 1440}, {3840, 2160}};
static char asked[16];           // output_res as read at start ("" before)
static unsigned out_w, out_h;    // the output, decided at the first use

// output_res = auto: the largest of the sizes the screen (or the window) holds; more than 1080p only with an upscaler,
// as without one it costs the GPU a scene that many times larger.
static void auto_pick(unsigned o[2]) {
    unsigned w = 0, h = 0;
    int screen = !cfg_bool("TB_FULLSCREEN") && sscanf(cfg_value("TB_WINDOW_SIZE"), "%ux%u", &w, &h) == 2 ? (int)h
                                                                                                        : gfx_display_height();
    o[0] = GAME_W, o[1] = GAME_H;
    for (int i = 1; i < 3 && upscaler_at_start(); i++)
        if ((int)SIZES[i][1] <= screen) o[0] = SIZES[i][0], o[1] = SIZES[i][1];
}

void res_game_size(unsigned out[2]) {
    if (!out_w) {
        const char *o = cfg_value("TB_OUTPUT_RES");
        snprintf(asked, sizeof asked, "%s", o);
        unsigned s[2] = {GAME_W, GAME_H};
        if (!strcmp(o, "auto")) auto_pick(s);
        else if (!res_output_grid(o, &s[0], &s[1])) rt_log("resolution: output_res = %s is not a size: 1920x1080", o);
        if (s[0] < GAME_W) s[0] = GAME_W, s[1] = GAME_H;   // the window scales the picture down
        out_h = s[1], out_w = s[0];
        rt_log("resolution: output %ux%u (output_res = %s)", out_w, out_h, o);
    }
    out[0] = out_w, out[1] = out_h;
}

float res_output_scale(void) {
    unsigned o[2];
    res_game_size(o);
    return (float)o[0] / GAME_W;
}

const char *res_output_asked(void) { return asked; }
void res_auto_next(unsigned out[2]) { auto_pick(out); }
void res_wanted(unsigned out[2]) { res_game_size(out); }

// ---- the scene
// The share of the output per mode, DLSS's and AMD's; without an upscaler the game's own 5/6, or render_scale.
static double share_of(const char *mode) {
    static const struct { const char *name; double k; } modes[] = {
        {"quality", 2.0 / 3.0}, {"balanced", 0.58}, {"performance", 0.5}, {"ultra_performance", 1.0 / 3.0}};
    for (size_t i = 0; i < sizeof modes / sizeof *modes; i++)
        if (!strcmp(mode, modes[i].name)) return modes[i].k;
    return 1.0;
}

// The nearest size on the 32 x 18 grid, whose halves and quarters (SSAO, depth of field, bloom) are whole.
static void sized(double share, unsigned out[2]) {
    unsigned g[2];
    res_game_size(g);
    int n = (int)lround(g[0] * share / 32.0);
    n = n < 20 ? 20 : n > 240 ? 240 : n;   // 640x360 (the smallest depth vk_dlaa.c takes for a scene) .. 7680x4320
    out[0] = 32u * (unsigned)n, out[1] = 18u * (unsigned)n;
}

void res_scene_for(const char *mode, unsigned out[2]) { sized(share_of(mode), out); }

void res_scene_size(unsigned out[2]) {
    if (vk_dlaa_upscaler_name()) {
        res_scene_for(cfg_upscaling_quality(), out);
        return;
    }
    int pct = atoi(cfg_value("TB_RENDER_SCALE"));   // "game": 0
    sized(pct > 0 ? pct / 100.0 : 5.0 / 6.0, out);
}

int res_scene_reduced(void) {
    unsigned g[2], s[2];
    res_game_size(g), res_scene_size(s);
    return s[0] < g[0];
}

void res_sizes(unsigned out[2], unsigned scene[2]) { res_game_size(out), res_scene_size(scene); }

// At each of the game's presents, on its thread, before it builds the next frame. Stored each time: the game clears the
// override when its settings load.
void res_hud_tick(void) {
    static unsigned now, seen = ~0u;
    static const char *up;
    static float want, own;
    if (!ldr_module(0)) return;   // --probe-vkexec presents without a game in memory
    float *factor = *(float **)(uintptr_t)(MOD_MAIN_BASE + SCALE_GOT);
    if (!factor) return;
    if (*factor != want) own = *factor;   // the game's, 0.8333 docked
    if (seen != cfg_version() || up != vk_dlaa_upscaler_name()) {
        seen = cfg_version(), up = vk_dlaa_upscaler_name();
        unsigned s[2];
        res_scene_size(s);
        if (s[1] != now) rt_log("resolution: scene %ux%u", s[0], s[1]);
        now = s[1];
    }
    // the game takes floor(1080 * factor) lines; its own size is left to its own factor (handheld has another)
    want = now == 900 ? own : (float)((now + 0.01) / GAME_H);
    if (*factor != want) *factor = want;
}

// ---- memory
// Measured: the 300 MiB hold 60 MiB that do not depend on the scene and 1600x900 targets of about 150 MiB, some of them
// twice while a size change goes through.
uint64_t res_heap_extra_bytes(void) {
    unsigned g[2];
    res_game_size(g);
    int pct = vk_dlaa_upscaler_name() ? 100 : atoi(cfg_value("TB_RENDER_SCALE"));
    double side = g[0] * (pct > 100 ? pct / 100.0 : 1.0) / 1600.0;
    return side <= 1.2 ? 0 : (uint64_t)((side * side - 1.0) * 180.0 / 2.0 + 1.0) << 21;   // 2 MiB steps
}

void res_init(void) {   // before the game runs
    uint64_t *limit = (uint64_t *)(uintptr_t)(MOD_MAIN_BASE + HEAP_LIMIT), extra = res_heap_extra_bytes();
    if (!extra) return;
    if (*limit != 300ull << 20) rt_fatal("resolution: the targets' heap limit at main+%#llx is %#llx", HEAP_LIMIT, (unsigned long long)*limit);
    *limit += extra;
    rt_log("resolution: the game's target heap may grow to %llu MiB", (unsigned long long)(*limit >> 20));
}

// ---- what the base's other games need and this one does not
uint64_t res_heap_extra_kib(void) { return 0; }
int res_heapdef_build(const void *in, size_t n, void **out, size_t *out_n) { return (void)in, (void)n, *out = NULL, *out_n = 0, 0; }
void res_heapdef_served(void) {}
void res_settle(int upscaler_ok, unsigned vram_mib) { (void)upscaler_ok, (void)vram_mib; }
int res_is_16x9(unsigned w, unsigned h) { return fabs((double)w / h / (16.0 / 9.0) - 1.0) < 0.01; }
int res_wants_wide_overlay(const unsigned out[2]) { return (void)out, 0; }
void res_fov_live(void) {}
void res_drawdist_live(void) {}
float res_wide_tick(void) { return 0; }
static uint64_t window_extent;
void res_wide_window(unsigned w, unsigned h) {
    __atomic_store_n(&window_extent, ((uint64_t)w << 32) | h, __ATOMIC_RELAXED);
}

float res_expand_ratio(void) {
    if (strcmp(cfg_value("TB_ASPECT"), "expand")) return 1;
    uint64_t extent = __atomic_load_n(&window_extent, __ATOMIC_RELAXED);
    unsigned w = (unsigned)(extent >> 32), h = (unsigned)extent;
    return w && h ? (float)w * GAME_H / ((float)h * GAME_W) : 1;
}

// Fractions of the composed image occupied by the UI. The final blit may stretch
// that image, so compensate on the long axis before compositing the UI.
int res_hud_scale(float *sx, float *sy, int title) {
    static unsigned seen = ~0u;
    static int centered, stretch, expand;
    static float inset;
    unsigned version = cfg_version();
    if (version != seen) {
        const char *area = cfg_value("TB_HUD_AREA");
        centered = !strcmp(area, "center") || !strcmp(area, "inset");
        inset = !strcmp(area, "inset") ? 0.9f : 1.0f;
        const char *shape = cfg_value("TB_ASPECT");
        expand = !strcmp(shape, "expand");
        stretch = !strcmp(shape, "stretch") || expand;
        seen = version;
    }
    int menu = title && expand;
    if (!centered && !menu) return 0;
    *sx = *sy = menu ? 1.0f : inset;
    uint64_t extent = __atomic_load_n(&window_extent, __ATOMIC_RELAXED);
    unsigned w = (unsigned)(extent >> 32), h = (unsigned)extent;
    if (stretch && w && h) {
        double relative = ((double)w * GAME_H) / ((double)h * GAME_W);
        if (relative > 1) *sx /= relative;
        else *sy *= relative;
    }
    return *sx < 1 || *sy < 1;
}
