// The in-game menu core: Dear ImGui state, the event queue the window adapter fills, gamepad navigation, the Vulkan back
// end on our device and the menu's pages. Free of any window system (menu.h). ImGui runs on the present path only,
// under gfx_present.c's present lock; the event functions only queue.
//
// The Vulkan set-up follows LAS Recomp's runtime/nvn/vulkan/imgui_glue.cpp (https://github.com/peiikai/LASRecomp @
// da35b83a9611d046a9a681aae668d7085954d37f, MIT, Copyright (c) 2026 Peiikai): dynamic rendering into the swapchain
// image, an internal descriptor pool, vertex buffers rotated over more frames than are in flight.
//
// The look (colours, rounding, the tab bar with L / R and Q / E, the window over a dimmed game) follows
// SavageWindRecomp's runtime/ui/menu.mm (https://github.com/Revivedx/SavageWindRecomp @
// 575ad88e02f9a89a9a885d90039d48af33c982f4, MIT, Copyright (c) 2026 Revivedx and the Savage Wind Recomp contributors,
// Copyright (c) 2026 Peiikai); the pages are rows of option_rows.cpp.
#include <atomic>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>

#include "imgui.h"
#include "imgui_internal.h"   // SetFocusID, NavCursorVisible
#include "backends/imgui_impl_vulkan.h"
// A private copy of stb_truetype, the parser Dear ImGui builds its font atlas with, to check a system font before the
// atlas gets it (font_usable). Its asserts only mark the font bad here, per thread: the menu and the game's thread that
// asks for the shared font (ov_system.c font_substitute) both check fonts.
static thread_local int g_font_bad;
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_assert(x) ((x) ? (void)0 : (void)(g_font_bad = 1))
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#include "imstb_truetype.h"
#pragma clang diagnostic pop
#include "ui/binds_page.h"
#include "ui/option_rows.h"
#include "window_sizes.h"

extern "C" {
#include "amiibo.h"
#include "audio_out.h"
#include "cheats.h"
#include "cfg.h"

#include "fs.h"
#include "gfx_warm.h"
#include "input.h"
#include "input_map.h"
#include "levels.h"
#include "mods.h"
#include "perfmon.h"
#include "platform/platform.h"
#include "ui/menu.h"
#include "ui_text.h"
// host.h and vk.h pull in cpu.h, which is C only: the functions the menu needs from them, as declared there.
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void vk_queue_lock(void);
void vk_queue_unlock(void);
void res_sizes(unsigned out[2], unsigned scene[2]);
void res_game_size(unsigned out[2]);
void res_scene_size(unsigned out[2]);
int res_scene_reduced(void);
void res_scene_for(const char *mode, unsigned out[2]);
const char *res_output_asked(void);
void res_auto_next(unsigned out[2]);
double frame_step_limit_hz(void);
extern const int rt_game_version;
extern const char rt_port_version[];
void cheats_frame(uint64_t frame);   // cheats.c
extern "C" int vk_dlaa_choice_state(const char *up);   // vk_dlaa.h: 0 runs, 1 after restart, 2 not available
extern "C" const char *vk_dlaa_upscaler_name(void);     // vk_dlaa.h: the upscaler that runs for the setting, or NULL
extern "C" const char *vk_dlaa_running(void);           // vk_dlaa.h: the upscaler's name while it runs, NULL when off
extern "C" int vk_fsr4_offered(void);                   // vk_fsr4.h: an AMD RDNA 2 or newer GPU, the library there
extern "C" const char *vk_fsr4_missing(void);           // vk_fsr4.h: the file FSR 4 needs that is not there, or NULL
extern "C" int vk_lowlat_backend(void);                 // vk.h: 0 off, 1 Reflex, 2 Anti-Lag 2, 3 built-in
extern "C" const char *vk_dlssg_running(void);          // vk_dlssg.h: "2x".."6x" while generated frames show, or NULL
extern "C" int vk_dlssg_choice_state(void);             // vk_dlssg.h: 0 runs, 1 restart, 2 not here, 3 no upscaler
extern "C" int vk_dlssg_max_multiplier(void);           // vk_dlssg.h: 2..6, 0 not offered here
extern "C" int vk_dlssg_method_offered(int m);          // vk_dlssg.h: method 1 DLSS, 2 FSR 3 runs here
extern "C" int vk_dlssg_method_in_use(void);            // vk_dlssg.h: 0 none, 1 DLSS, 2 FSR 3
bool tab_cheats(float scale);        // ui/cheats_tab.cpp; true: restart into the rebuild
int audout_mix_channels(void);       // ov_audout.c: what the game mixes, 2 or 6; 0 before it opened its output
void audout_meters(float peak[6]);   // ov_audout.c: the highest sample per speaker since the last call
void audout_test(int on);            // ov_audout.c: start (1) or stop (0) the speaker test
int audout_test_channel(void);       // ov_audout.c: the speaker the test plays on now, -1 none
int audout_test_running(void);       // ov_audout.c: the test runs or is about to
}

// Roboto Medium (Apache-2.0, ui/fonts/LICENSE-Roboto.txt) with Latin and Cyrillic glyphs.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"   // #embed in C++
static const unsigned char roboto_ttf[] = {
#embed "fonts/Roboto-Medium.ttf"
};
#pragma clang diagnostic pop

// ---- open state, any thread
static std::atomic<int> g_open;     // the menu is open
static std::atomic<int> g_reset;    // opened or closed since the last laid-out frame: drop stale input

// g_open, the input block and the log line change together under open_lock, so they cannot disagree when the window thread
// (F1, Esc), the polling thread (combo) and the present path (Continue, B) race.
static PlatMutex open_lock = PLAT_MUTEX_INIT;
extern "C" { int menu_launcher, menu_prepare; }
static int g_failed_flag();

// want 0 or 1 sets the state; -1 flips it. Returns the new state.
static int change_open(int want) {
    plat_mutex_lock(&open_lock);
    int open = want < 0 ? !g_open.load() : want;
    if (menu_launcher && !open && !g_failed_flag()) open = 1;   // nothing is behind it
    if (g_open.load() != open) {
        g_open.store(open);
        g_reset.store(1);
        input_menu(open);
        rt_log("menu: %s", open ? "open" : "closed");
    }
    plat_mutex_unlock(&open_lock);
    return open;
}

static void set_open(int open) { change_open(open); }

extern "C" int menu_is_open(void) { return g_open.load(std::memory_order_relaxed); }
extern "C" void menu_toggle(void) {
    if (!g_failed_flag()) change_open(-1);
}

// ---- events from the window adapter, queued while the menu is open; the present path hands them to ImGui
enum { EV_KEY, EV_POS, EV_BUTTON, EV_WHEEL, EV_FOCUS, EV_MAX = 256 };
struct Ev { int type, a, b; float x, y; };
static PlatMutex ev_lock = PLAT_MUTEX_INIT;
static Ev ev_q[EV_MAX];
static int ev_n;

static void push(Ev e) {
    if (!menu_is_open()) return;
    plat_mutex_lock(&ev_lock);
    if (e.type == EV_POS && ev_n && ev_q[ev_n - 1].type == EV_POS) ev_q[ev_n - 1] = e;   // only the newest position
    else if (ev_n < EV_MAX) ev_q[ev_n++] = e;
    plat_mutex_unlock(&ev_lock);
}

extern "C" void menu_event_key(int key, int down) { push({EV_KEY, key, down, 0, 0}); }
extern "C" void menu_event_mouse_pos(float x, float y) { push({EV_POS, 0, 0, x, y}); }
extern "C" void menu_event_mouse_button(int button, int down) { push({EV_BUTTON, button, down, 0, 0}); }
extern "C" void menu_event_wheel(float dx, float dy) { push({EV_WHEEL, 0, 0, dx, dy}); }
extern "C" void menu_event_focus(int focused) { push({EV_FOCUS, focused, 0, 0, 0}); }

static void drain_events(ImGuiIO &io) {
    Ev q[EV_MAX];
    plat_mutex_lock(&ev_lock);
    int n = ev_n;
    for (int i = 0; i < n; i++) q[i] = ev_q[i];
    ev_n = 0;
    plat_mutex_unlock(&ev_lock);
    for (int i = 0; i < n; i++) {
        const Ev &e = q[i];
        switch (e.type) {
        case EV_KEY: io.AddKeyEvent((ImGuiKey)e.a, e.b != 0); break;
        case EV_POS: io.AddMousePosEvent(e.x, e.y); break;
        case EV_BUTTON: io.AddMouseButtonEvent(e.a, e.b != 0); break;
        case EV_WHEEL: io.AddMouseWheelEvent(e.x, e.y); break;
        case EV_FOCUS: io.AddFocusEvent(e.a != 0); break;
        }
    }
}

// ---- gamepad navigation: the Switch buttons of our SDL3 gamepad to ImGui's gamepad keys. Nintendo layout: A (east)
// activates, B (south) cancels.
static const struct { int bit; ImGuiKey key; } pad_keys[] = {
    {B_A, ImGuiKey_GamepadFaceDown}, {B_B, ImGuiKey_GamepadFaceRight}, {B_X, ImGuiKey_GamepadFaceUp},
    {B_Y, ImGuiKey_GamepadFaceLeft}, {B_L, ImGuiKey_GamepadL1}, {B_R, ImGuiKey_GamepadR1},
    {B_ZL, ImGuiKey_GamepadL2}, {B_ZR, ImGuiKey_GamepadR2}, {B_LEFT, ImGuiKey_GamepadDpadLeft},
    {B_UP, ImGuiKey_GamepadDpadUp}, {B_RIGHT, ImGuiKey_GamepadDpadRight}, {B_DOWN, ImGuiKey_GamepadDpadDown},
};
static uint64_t pad_prev;   // buttons at the last frame; a button held when the menu opened counts once released
static int stick_dir = -1;  // the D-pad button the left stick holds, -1 none

// The left stick moves the cursor as the D-pad does (ImGui's own stick handling only scrolls the page): past half way
// it holds the D-pad direction of its larger axis, kept until that axis falls under 0.35; ImGui repeats a held one.
static int stick_to_dpad(int32_t lx, int32_t ly) {
    float x = lx / 32767.0f, y = ly / 32767.0f;   // y up
    float along = stick_dir == B_LEFT ? -x : stick_dir == B_RIGHT ? x : stick_dir == B_UP ? y : stick_dir == B_DOWN ? -y : 0;
    if (stick_dir >= 0 && along > 0.35f) return stick_dir;
    if (fmaxf(fabsf(x), fabsf(y)) < 0.5f) return -1;
    return fabsf(x) > fabsf(y) ? (x < 0 ? B_LEFT : B_RIGHT) : (y > 0 ? B_UP : B_DOWN);
}

static void pad_events(ImGuiIO &io, int reset) {
    uint64_t b;
    int32_t lx, ly;
    int have = input_pad_read(&b, &lx, &ly);
    if (have) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    else io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
    stick_dir = stick_to_dpad(lx, ly);
    if (stick_dir >= 0) b |= 1ull << stick_dir;
    if (reset) {
        pad_prev = b;
        return;
    }
    for (const auto &k : pad_keys) {
        uint64_t m = 1ull << k.bit;
        if ((b ^ pad_prev) & m) io.AddKeyEvent(k.key, (b & m) != 0);
    }
    pad_prev = b;
}

// ---- ImGui and its Vulkan back end (present path)
static int g_ctx_ok;              // context made
static std::atomic<int> g_failed; // set-up failed for good (the menu stays closed)
static int g_failed_flag() { return g_failed.load(std::memory_order_relaxed); }
static int g_vk_ok;               // back end initialised for g_vk_fmt
static VkFormat g_vk_fmt;
static float g_font_scale;        // the scale of the uploaded font atlas; 0 when none is uploaded
static float g_style_scale;       // the scale the style was last sized for
static ImGuiStyle g_base_style;   // the menu's style at 1080 lines
static uint64_t g_last_ns;
static uint64_t g_cost_ns, g_cost_frames;   // CPU time of layout and recording while open, logged per 600 frames

// Sizes are tuned for 1080 lines and follow the window's height. Under 720 lines at 100% display scale they stay at the
// 720 size; that floor grows with the window's DPI, so a small window on a 150% or 200% display (sizes are physical
// pixels) still gets text as large as the display scale asks for.
static float menu_scale(uint32_t h) {
    float least = 720.0f * (float)gfx_window_dpi() / 96.0f;
    return ((float)h >= least ? (float)h : least) / 1080.0f;
}

// SavageWindRecomp's colours: dark green panels, gold accents.
static void style_init(ImGuiStyle &s) {
    ImGui::StyleColorsDark(&s);
    s.WindowRounding = 14; s.FrameRounding = 8; s.GrabRounding = 8; s.TabRounding = 8; s.ChildRounding = 10;
    s.WindowPadding = ImVec2(28, 22); s.FramePadding = ImVec2(14, 8); s.ItemSpacing = ImVec2(14, 12);
    s.WindowBorderSize = 0; s.ScrollbarSize = 18;
    ImVec4 *c = s.Colors;
    ImVec4 gold(0.93f, 0.76f, 0.33f, 1), green(0.15f, 0.36f, 0.25f, 1);
    c[ImGuiCol_WindowBg] = ImVec4(0.06f, 0.09f, 0.08f, 0.94f);
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_Text] = ImVec4(0.96f, 0.94f, 0.88f, 1);
    c[ImGuiCol_TextDisabled] = ImVec4(0.62f, 0.64f, 0.58f, 1);
    c[ImGuiCol_Button] = ImVec4(0.14f, 0.22f, 0.18f, 1);
    c[ImGuiCol_ButtonHovered] = green;
    c[ImGuiCol_ButtonActive] = ImVec4(0.21f, 0.50f, 0.34f, 1);
    c[ImGuiCol_Tab] = ImVec4(0.12f, 0.18f, 0.15f, 1);
    c[ImGuiCol_TabHovered] = green;
    c[ImGuiCol_TabSelected] = ImVec4(0.21f, 0.44f, 0.31f, 1);
    c[ImGuiCol_TabSelectedOverline] = gold;
    c[ImGuiCol_NavCursor] = gold;
    c[ImGuiCol_Separator] = ImVec4(0.30f, 0.36f, 0.30f, 1);
}

static void make_context(void) {
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendPlatformName = "tacticbunnies_menu";
    style_init(g_base_style);
    ImGui::GetStyle() = g_base_style;
    g_ctx_ok = 1;
}

static void vk_down(void) {
    if (!g_vk_ok) return;
    ImGui_ImplVulkan_Shutdown();
    g_vk_ok = 0;
    g_font_scale = 0;
}

static int vk_up(const MenuTarget *t) {
    if (g_vk_ok && g_vk_fmt == t->format) return 1;
    if (g_vk_ok) {   // the swapchain changed format: pipelines for the new one
        vk_queue_lock();
        vkQueueWaitIdle(t->queue);
        vk_queue_unlock();
        vk_down();
    }
    ImGui_ImplVulkan_InitInfo ii = {};
    ii.ApiVersion = VK_API_VERSION_1_3;
    ii.Instance = t->instance;
    ii.PhysicalDevice = t->phys;
    ii.Device = t->device;
    ii.QueueFamily = t->queue_family;
    ii.Queue = t->queue;
    ii.DescriptorPoolSize = 16;
    ii.MinImageCount = 2;
    // vertex buffers rotate per recorded frame: more than gfx_present.c's frames in flight, 8 with frame generation
    // (FRAMES; with 4, ImGui resized a buffer a blit 4 frames back still read: vkDestroyBuffer in use, validation)
    ii.ImageCount = 9;
    ii.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    ii.UseDynamicRendering = true;
    g_vk_fmt = t->format;
    ii.PipelineRenderingCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    ii.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    ii.PipelineRenderingCreateInfo.pColorAttachmentFormats = &g_vk_fmt;
    if (!ImGui_ImplVulkan_Init(&ii)) return 0;
    g_vk_ok = 1;
    return 1;
}

// Roboto Medium (Latin, Cyrillic, dashes and quotes) at 26 px per 1080 lines, with the glyphs of the Japanese, Korean
// and Chinese language names merged in from a system font when there is one (each language is named in its own script,
// in the Game tab's language row and the Menu tab's), and the glyphs of every catalog whose X-Font-Lang names
// that font (ui_text.c): every string such a catalog has goes into the builder, since the merged font must cover the
// whole menu of that language, not only its name. The four names are merged even without a lang folder, as before the
// catalogs moved out of the executable. Made again when the window height changes; the old texture goes after the queue
// is idle (CreateFontsTexture).
static const ImWchar kRanges[] = {0x0020, 0x00FF, 0x0400, 0x052F, 0x2010, 0x2027, 0};
static const struct { const char *font; UiTextId name; } kCjk[] = {
    {"ja", UI_MENU_LANGNAME_JA}, {"ko", UI_MENU_LANGNAME_KO}, {"zh-Hans", UI_MENU_LANGNAME_ZH_HANS},
    {"zh-Hant", UI_MENU_LANGNAME_ZH_HANT},
};

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

// 1 when Dear ImGui can take this font file: more than the 100 bytes AddFontFromMemoryTTF asserts on, every table of its
// directory inside the file (stb_truetype reads tables without bounds checks, so a cut-off file faults when the glyphs
// are made), and stb_truetype parses it. ImGui asserts on a font it cannot parse, and an assert ends the process with
// 0xc0000409 and no line in the log.
static int font_usable(const uint8_t *d, uint64_t n) {
    if (!d || n <= 100 || n > INT_MAX) return 0;
    int off = stbtt_GetFontOffsetForIndex(d, 0);
    if (off < 0 || (uint64_t)off + 12 > n) return 0;
    uint32_t tables = (uint32_t)d[off + 4] << 8 | d[off + 5];
    if ((uint64_t)off + 12 + 16ull * tables > n) return 0;
    for (uint32_t i = 0; i < tables; i++) {
        const uint8_t *r = d + off + 12 + 16 * i;
        if ((uint64_t)be32(r + 8) + be32(r + 12) > n) return 0;
    }
    stbtt_fontinfo fi;
    g_font_bad = 0;
    return stbtt_InitFont(&fi, d, off) && !g_font_bad;
}

extern "C" int menu_font_usable(const uint8_t *d, uint64_t n) { return font_usable(d, n); }

extern "C" const uint8_t *menu_font_roboto(uint64_t *n) {
    *n = sizeof roboto_ttf;
    return roboto_ttf;
}

extern "C" int menu_font_check(void) {
    uint64_t n = sizeof roboto_ttf;
    uint8_t *bad = (uint8_t *)malloc(n);
    if (!bad) return 0;
    memcpy(bad, roboto_ttf, n);
    uint32_t tables = (uint32_t)bad[4] << 8 | bad[5];
    for (uint32_t i = 0; i < tables; i++)
        if (!memcmp(bad + 12 + 16 * i, "cmap", 4)) memset(bad + 12 + 16 * i, 0, 4);   // no character map
    int ok = font_usable(roboto_ttf, n) && !font_usable(roboto_ttf, 4096) && !font_usable(roboto_ttf, 100) &&
             !font_usable(bad, n);
    memset(bad, 0, 4);             // an unknown font tag
    ok = ok && !font_usable(bad, n);
    free(bad);
    return ok;
}

// The glyphs of every string of a catalog row (ui_text_visit), for the font that draws that language.
static void add_row_glyphs(void *ctx, const char *text) {
    static_cast<ImFontGlyphRangesBuilder *>(ctx)->AddText(text);
}

static ImFont *g_title, *g_figures;   // the compile screen's, in the game's logo font; NULL without it

static int fonts_up(float scale) {
    enum { N = 16 };
    ImFontAtlas *fa = ImGui::GetIO().Fonts;
    fa->Clear();
    ImFontConfig fc;
    fc.FontDataOwnedByAtlas = false;
    fa->AddFontFromMemoryTTF((void *)roboto_ttf, (int)sizeof roboto_ttf, 26.0f * scale, &fc, kRanges);
    uint8_t *data[N] = {};
    ImVector<ImWchar> ranges[N];
    // The system fonts to merge: the four of the CJK language names, then any other a catalog names
    const char *fonts[N];
    int tried = 0, merged = 0;
    for (const auto &c : kCjk) fonts[tried++] = c.font;
    for (int i = 0; i < ui_text_lang_count() && tried < N; i++) {
        const char *f = ui_text_font_lang(ui_text_lang_at(i));
        int seen = !f || !*f;
        for (int j = 0; j < tried && !seen; j++) seen = !strcmp(fonts[j], f);
        if (!seen) fonts[tried++] = f;
    }
    for (int k = 0; k < tried; k++) {
        const char *font_lang = fonts[k];
        char path[512];
        uint64_t size = 0;
        if (!plat_font_path(font_lang, path, sizeof path) || !(data[merged] = plat_file_read(path, &size))) continue;
        if (!font_usable(data[merged], size)) {
            rt_log("menu: system font %s left out: the font parser cannot read it (%llu bytes)", path,
                   (unsigned long long)size);
            free(data[merged]);
            data[merged] = NULL;
            continue;
        }
        ImFontGlyphRangesBuilder b;
        for (const auto &c : kCjk)
            if (!strcmp(c.font, font_lang)) b.AddText(ui_text_in("en", c.name));
        for (int i = 0; i < ui_text_lang_count(); i++) {
            const char *lang = ui_text_lang_at(i);
            if (strcmp(ui_text_font_lang(lang), font_lang)) continue;
            b.AddText(ui_text_lang_name(lang));
            ui_text_visit(lang, add_row_glyphs, &b);
        }
        b.BuildRanges(&ranges[merged]);
        ImFontConfig mc;
        mc.MergeMode = true;
        mc.FontDataOwnedByAtlas = false;
        fa->AddFontFromMemoryTTF(data[merged], (int)size, 26.0f * scale, &mc, ranges[merged].Data);
        merged++;
    }
    g_title = g_figures = NULL;
    uint8_t *logo = NULL;
    char exe[512];
    if (char *sep = menu_prepare && plat_exe_path(exe, sizeof exe) ? plat_last_sep(exe) : NULL) {
        uint64_t size = 0;   // tools/dev_build.py takes it from the player's dump, for the launcher too
        static const ImWchar figures[] = {'%', '%', '0', '9', 0};
        snprintf(sep + 1, sizeof exe - (size_t)(sep + 1 - exe), "fonts/mario font v3 solid.otf");
        if ((logo = plat_file_read(exe, &size)) && font_usable(logo, size)) {
            g_title = fa->AddFontFromMemoryTTF(logo, (int)size, 92.0f * scale, &fc);
            g_figures = fa->AddFontFromMemoryTTF(logo, (int)size, 240.0f * scale, &fc, figures);
        }
    }
    vk_queue_lock();   // the upload submits on the queue and waits for it
    int ok = ImGui_ImplVulkan_CreateFontsTexture();
    vk_queue_unlock();
    fa->ClearInputData();   // the glyphs are in the texture: the font files and the pixels are not needed again
    fa->ClearTexData();
    for (uint8_t *d : data) free(d);
    free(logo);
    rt_log("menu: font atlas at %.1f px, %d of %d system fonts merged (language names and catalogs)", 26.0f * scale,
           merged, tried);
    g_font_scale = ok ? scale : 0;
    return ok;
}

extern "C" void menu_vk_release(void) {
    if (g_ctx_ok) vk_down();
}

// ---- test hooks
// TB_MENU_TEST=<frame>[:<frames per page>]: at that presented frame the menu opens on its first tab; each tab stays
// <frames per page> frames (default 30) and its last frame's swapchain image goes to TB_MENU_TEST_DIR (default: the
// working directory) as menu-test-<frame>-<page>.png; after the last tab the menu closes.
// TB_MENU_TEST_FOCUS=<key>: the cursor starts on that setting's row (opt_focus_key), so the shot of its tab shows
// rows further down the page.
// TB_MENU_TEST_SET=<frame>:<key>=<value>[,<key>=<value>...][;<frame>:...]: cfg_set of each key (TB_ prefix
// optional) at that presented frame; changes live settings with no input, menu open or not. tacticbunnies.ini is written only by
// the pseudo-key SAVE=1 (cfg_save, as a row change does; a failed write shows the menu's save note).
// TB_MENU_TEST_KEYS=<frame>:<key>[,<frame>:<key>...]: at each presented frame, in frame order: OPEN or CLOSE the menu,
// LEVELS is F2, TAB<n> shows tab n, SHOT writes this frame's image to TB_MENU_TEST_DIR as keys-<frame>.png, and UP, DOWN, LEFT, RIGHT,
// A, B, L, R press that gamepad button for two frames, as the pad would (rows and confirmations driven from a script).
// The Cheats tab (ui/cheats_tab.cpp tab_cheats) is not listed: the cheats are not ready to be shown. Their switches
// are still read from tacticbunnies.ini (cheats.c). Nor is the Mods tab: no mod of this game to test it with; the mods
// folder itself works (mods.c). To show it again, move TAB_MODS and its name in front of the count.
enum { TAB_SCREEN, TAB_GAME, TAB_SOUND, TAB_CONTROLS, TAB_MENU, TAB_LEVELS, TAB_COUNT, TAB_MODS };
enum { TEST_PAGE_FRAMES = 30, TEST_SETS = 16 };
struct TestSet { uint64_t frame; char key[64], value[64]; };
static struct {
    int parsed;
    uint64_t at;          // TB_MENU_TEST frame; 0 none
    uint64_t per_page;
    uint64_t opened;      // the frame the hook opened the menu; 0 not yet
    int page;             // the tab being shot; -1 none
    TestSet sets[TEST_SETS];
    int n_sets, next_set; // TB_MENU_TEST_SET, in frame order
} g_test = {0, 0, 0, 0, -1, {}, 0, 0};

static void test_parse(void) {
    g_test.parsed = 1;
    if (const char *e = cfg_get("TB_MENU_TEST")) {
        long long at = atoll(e), per = 0;
        if (const char *c = strchr(e, ':')) per = atoll(c + 1);
        g_test.at = at > 0 ? (uint64_t)at : 0;
        g_test.per_page = per > 0 ? (uint64_t)per : TEST_PAGE_FRAMES;
    }
    const char *s = cfg_get("TB_MENU_TEST_SET");
    while (s && *s) {   // groups "<frame>:<key>=<value>,..." separated by ';'
        char *end;
        unsigned long long f = strtoull(s, &end, 10);
        if (*end != ':') break;
        s = end + 1;
        while (*s && *s != ';' && g_test.n_sets < TEST_SETS) {
            size_t n = strcspn(s, ",;");
            const char *eq = (const char *)memchr(s, '=', n);
            if (eq) {
                TestSet &t = g_test.sets[g_test.n_sets++];
                t.frame = f;
                int kn = (int)(eq - s), vn = (int)(s + n - eq - 1);
                snprintf(t.key, sizeof t.key, "%s%.*s", strncmp(s, "TB_", 3) ? "TB_" : "", kn, s);
                snprintf(t.value, sizeof t.value, "%.*s", vn, eq + 1);
            }
            s += n;
            if (*s == ',') s++;
        }
        while (*s && *s != ';') s++;
        if (*s == ';') s++;
    }
    if (g_test.at || g_test.n_sets)
        rt_log("menu: test hook: open at frame %llu, %llu frames per page, %d settings changes",
               (unsigned long long)g_test.at, (unsigned long long)g_test.per_page, g_test.n_sets);
}

// TB_MENU_TEST_KEYS: the steps, parsed at the first frame, and the button a step holds down.
enum { KEY_STEPS = 64 };
static struct {
    int parsed, n, next;
    struct { uint64_t frame; int what; } step[KEY_STEPS];   // what: -1 OPEN, -2 CLOSE, -3 SHOT, -100-n TAB n, else ImGuiKey
    ImGuiKey held;      // the button a step holds, ImGuiKey_None none
    int down;           // its press is still to be sent
    uint64_t release;   // the frame it goes up
} g_keys;

static void keys_parse(void) {
    g_keys.parsed = 1;
    const char *s = cfg_get("TB_MENU_TEST_KEYS");
    static const struct { const char *name; int what; } names[] = {
        {"OPEN", -1}, {"CLOSE", -2}, {"SHOT", -3}, {"LEVELS", -4}, {"UP", ImGuiKey_GamepadDpadUp}, {"DOWN", ImGuiKey_GamepadDpadDown},
        {"LEFT", ImGuiKey_GamepadDpadLeft}, {"RIGHT", ImGuiKey_GamepadDpadRight}, {"A", ImGuiKey_GamepadFaceDown},
        {"B", ImGuiKey_GamepadFaceRight}, {"L", ImGuiKey_GamepadL1}, {"R", ImGuiKey_GamepadR1},
    };
    while (s && *s && g_keys.n < KEY_STEPS) {
        char *end;
        unsigned long long f = strtoull(s, &end, 10);
        if (*end != ':') break;
        s = end + 1;
        size_t n = strcspn(s, ",");
        int what = 0;
        for (const auto &k : names)
            if (strlen(k.name) == n && !strncmp(s, k.name, n)) what = k.what;
        if (!what && n > 3 && !strncmp(s, "TAB", 3)) what = -100 - atoi(s + 3);
        if (what) g_keys.step[g_keys.n].frame = f, g_keys.step[g_keys.n++].what = what;
        else rt_log("menu: TB_MENU_TEST_KEYS: unknown step %.*s", (int)n, s);
        s += n;
        if (*s == ',') s++;
    }
    if (g_keys.n) rt_log("menu: test hook: %d key steps", g_keys.n);
}

static void test_apply_sets(uint64_t frame) {
    for (; g_test.next_set < g_test.n_sets && g_test.sets[g_test.next_set].frame <= frame; g_test.next_set++) {
        const TestSet &t = g_test.sets[g_test.next_set];
        rt_log("menu: test hook: frame %llu: %s=%s", (unsigned long long)frame, t.key, t.value);
        if (!strcmp(t.key, "TB_SAVE")) rt_log("menu: test hook: cfg_save %s", cfg_save() ? "wrote" : "failed");
        else cfg_set(t.key, t.value);
    }
}

// ---- the lists the Screen and Game tabs build
enum { MAX_GPUS = 8 };
static char g_gpu_names[MAX_GPUS][VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
static std::atomic<int> g_gpu_n = -1;   // -1: not listed yet
static bool g_nvidia, g_amd;   // one of them is NVIDIA's, AMD's
static int g_save_pending;   // a changed setting still waits for its write to tacticbunnies.ini (opt_save_tick)

// The Vulkan devices in vkEnumeratePhysicalDevices order, which TB_GPU_INDEX counts in (vk_device.c pick_device).
static void list_gpus(VkInstance inst) {
    if (g_gpu_n >= 0) return;
    VkPhysicalDevice pd[MAX_GPUS];
    uint32_t n = MAX_GPUS;
    if (vkEnumeratePhysicalDevices(inst, &n, pd) < 0) n = 0;   // VK_INCOMPLETE keeps the first MAX_GPUS
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        snprintf(g_gpu_names[i], sizeof g_gpu_names[i], "%s", p.deviceName);
        g_nvidia |= p.vendorID == 0x10de, g_amd |= p.vendorID == 0x1002;
    }
    g_gpu_n = (int)n;
}

// Offer the presets that fit the monitor, the default and the current size.
enum { MAX_SIZES = sizeof kWindowSizes / sizeof *kWindowSizes + 1 };

static void row_window_size(void) {
    int sz[MAX_SIZES][2], n = 0, mw = 0, mh = 0, cw = 0, ch = 0;
    int have = gfx_window_monitor_size(&mw, &mh);
    int cur_ok = sscanf(cfg_value("TB_WINDOW_SIZE"), "%dx%d", &cw, &ch) == 2;
    bool listed = false;
    for (const auto &size : kWindowSizes) {
        int w = size[0], h = size[1];
        bool cur = cur_ok && w == cw && h == ch;
        if (have && (w > mw || h > mh) && !cur && !(w == 1920 && h == 1080)) continue;
        listed |= cur;
        sz[n][0] = w, sz[n][1] = h, n++;
    }
    if (cur_ok && !listed) {   // the current size where its area puts it
        int at = n;
        while (at > 0 && (long)sz[at - 1][0] * sz[at - 1][1] > (long)cw * ch) at--;
        memmove(sz[at + 1], sz[at], sizeof sz[0] * (n - at));
        sz[at][0] = cw, sz[at][1] = ch, n++;
    }
    char vals[MAX_SIZES][24], shown[MAX_SIZES][32];
    const char *pv[MAX_SIZES], *pn[MAX_SIZES];
    for (int i = 0; i < n; i++) {
        snprintf(vals[i], sizeof vals[i], "%dx%d", sz[i][0], sz[i][1]);
        snprintf(shown[i], sizeof shown[i], "%d × %d", sz[i][0], sz[i][1]);   // U+00D7, the multiplication sign
        pv[i] = vals[i];
        pn[i] = shown[i];
    }
    opt_choice_list("TB_WINDOW_SIZE", UI_MENU_WINDOW_SIZE, pv, pn, n, UI_MENU_WINDOW_SIZE_DESC);
}

// Offer the internal 16:9 sizes the game can render. Other sizes from the ini show as entered.
// Read at start; the row says "after restart" while the stored value differs from the size this run renders, and for
// Automatic which size it took and, when the settings changed it, which it will take at the next start.
static void row_output_res(void) {
    static const char *const vals[] = {"auto", "1920x1080", "2560x1440", "3200x1800", "3840x2160"};
    enum { N = sizeof vals / sizeof *vals };
    char shown[N][32];
    const char *names[N];
    names[0] = menu_text(UI_MENU_OUTPUT_RES_AUTO);
    for (int i = 1; i < N; i++) {
        int w = 0, h = 0;
        sscanf(vals[i], "%dx%d", &w, &h);
        snprintf(shown[i], sizeof shown[i], "%d × %d", w, h);   // U+00D7, the multiplication sign
        names[i] = shown[i];
    }
    unsigned g[2];
    res_game_size(g);
    char now[16];
    snprintf(now, sizeof now, "%ux%u", g[0], g[1]);
    const char *v = cfg_value("TB_OUTPUT_RES"), *note = nullptr;
    static char buf[128];
    if (!strcmp(v, "auto") && !strcmp(res_output_asked(), "auto")) {   // the size auto took, and the next start's
        char in_use[32];
        snprintf(in_use, sizeof in_use, "%u × %u", g[0], g[1]);
        int n = snprintf(buf, sizeof buf, menu_text(UI_MENU_PRESENT_IN_USE), in_use);
        unsigned next[2];
        res_auto_next(next);
        if ((next[0] != g[0] || next[1] != g[1]) && n > 0 && n < (int)sizeof buf) {
            char after[32];
            snprintf(after, sizeof after, "%u × %u", next[0], next[1]);
            snprintf(buf + n, sizeof buf - n, menu_text(UI_MENU_OUTPUT_RES_NEXT), after);
        }
        note = buf;
    } else if (strcmp(v, strcmp(v, "auto") ? now : res_output_asked())) {
        note = menu_text(UI_MENU_AFTER_RESTART);
    }
    opt_choice_list("TB_OUTPUT_RES", UI_MENU_OUTPUT_RES, vals, names, N, UI_MENU_OUTPUT_RES_DESC, -1, note);
}

// The upscaler, its mode and the game's anti-aliasing (vk_dlaa.c, resolution.c), laid out as in other games. The
// upscaler is live among those that can run in this run (NGX and libxess.dll load at start for the choice made then);
// the mode sizes the scene at start. A choice that waits for a restart says what runs until then, one that cannot run
// here says so; the mode row shows the scene size its value gives at this game resolution. The game's anti-aliasing
// (SMAA, or off) applies while no upscaler runs and is greyed out otherwise. Off Windows, DLSS and XeSS are not offered;
// FSR 4 only on an AMD RDNA 2 or newer GPU with its library's files there. FSR 4 that cannot run says what runs in its
// place and which file it lacks.
// "Restart now" (below, with restart_confirm): the row of a setting that waits for a restart, and its confirmation
static void restart_row(bool needed, UiTextId desc, UiTextId label = UI_MENU_RESTART, bool rebuild = false);
static void restart_confirm(void);

static void rows_upscaling(void) {
#ifdef _WIN32
    static const char *const vals[] = {"off", "auto", "dlss", "xess", "fsr3", "fsr4"};
    const char *names[] = {menu_text(UI_MENU_UPSCALING_OFF), menu_text(UI_MENU_UPSCALING_AUTO), "NVIDIA DLSS", "Intel XeSS",
                           "AMD FSR 3", "AMD FSR 4"};
    const UiTextId desc = UI_MENU_UPSCALING_DESC;
#else   // DLSS through the driver's libnvidia-ngx.so.1 (vk_dlaa.c); XeSS is Windows only
    static const char *const vals[] = {"off", "auto", "dlss", "fsr3", "fsr4"};
    const char *names[] = {menu_text(UI_MENU_UPSCALING_OFF), menu_text(UI_MENU_UPSCALING_AUTO), "NVIDIA DLSS",
                           "AMD FSR 3", "AMD FSR 4"};
    const UiTextId desc = UI_MENU_UPSCALING_DESC_OTHER;
#endif
    const int N = sizeof vals / sizeof *vals;
    const char *up = cfg_upscaling(), *runs = vk_dlaa_upscaler_name();
    // FSR 4, the last entry, only on a GPU it can run on (vk_fsr4.c), or while it is the setting (to say it cannot)
    const int n = vk_fsr4_offered() || (menu_launcher && g_amd) || !strcmp(up, "fsr4") ? N : N - 1;
    int cur = -1;
    for (int i = 0; i < n; i++)
        if (!strcmp(up, vals[i])) cur = i;
    int state = vk_dlaa_choice_state(up);
    static char note_up[128];
    const char *note = nullptr;
    if (state == 2) {
        note = menu_text(UI_MENU_UPSCALING_UNAVAILABLE);
    } else if (state == 1) {
        if (runs) snprintf(note_up, sizeof note_up, menu_text(UI_MENU_UPSCALING_UNTIL), runs), note = note_up;
        else note = menu_text(UI_MENU_AFTER_RESTART);
    } else if (!strcmp(up, "auto") && runs) {
        snprintf(note_up, sizeof note_up, menu_text(UI_MENU_PRESENT_IN_USE), runs), note = note_up;
    }
    if (menu_launcher) note = nullptr;   // the upscalers' libraries are not loaded here: nothing to report yet
    opt_choice_list("TB_UPSCALING", UI_MENU_UPSCALING, vals, names, n, desc, cur, note);
    {
        static const char *const qv[] = {"native", "quality", "balanced", "performance", "ultra_performance"};
        const char *qn[] = {menu_text(UI_MENU_UPSCALING_NATIVE), menu_text(UI_MENU_DLSS_QUALITY),
                            menu_text(UI_MENU_DLSS_BALANCED), menu_text(UI_MENU_DLSS_PERFORMANCE),
                            menu_text(UI_MENU_UPSCALING_ULTRA)};
        const char *q = cfg_upscaling_quality();
        int qcur = -1;
        for (int i = 0; i < 5; i++)
            if (!strcmp(q, qv[i])) qcur = i;
        static char note_q[48];
        unsigned sz[2];
        res_scene_for(q, sz);   // the scene this mode gives at the game resolution
        snprintf(note_q, sizeof note_q, "%u × %u", sz[0], sz[1]);   // U+00D7, the multiplication sign
        bool off = !strcmp(up, "off") && !res_scene_reduced();
        if (off) opt_disable_next(UI_MENU_UPSCALING_MODE_OFF);
        opt_choice_list("TB_UPSCALING_QUALITY", UI_MENU_UPSCALING_QUALITY, qv, qn, 5, UI_MENU_UPSCALING_QUALITY_DESC, qcur,
                        off ? nullptr : note_q);
    }
    {
        static const char *const av[] = {"off", "smaa"};
        const char *an[] = {menu_text(UI_MENU_AA_OFF), "FXAA"};
        if (menu_launcher ? strcmp(up, "off") != 0 : vk_dlaa_running() != nullptr) opt_disable_next(UI_MENU_AA_BY_UPSCALER);
        opt_choice_list("TB_ANTI_ALIASING", UI_MENU_AA, av, an, 2, UI_MENU_AA_DESC, cfg_smaa() ? 1 : 0);
    }
    {   // frame generation (vk_dlssg.c): 3x and 4x where NVIDIA DLSS makes that many (the RTX 50 series), 2x with FSR 3
        static const char *const fv[] = {"off", "auto", "2x", "3x", "4x"};
        const char *fn[] = {menu_text(UI_MENU_UPSCALING_OFF), menu_text(UI_MENU_UPSCALING_AUTO), "2x", "3x", "4x"};
        const char *fg = cfg_value("TB_FRAME_GENERATION");
        int max = menu_launcher ? g_nvidia ? 4 : 2 : vk_dlssg_max_multiplier(), n = 3 + (max >= 3) + (max >= 4), fcur = -1;
        for (int i = 0; i < 5; i++)
            if (fg && !strcmp(fg, fv[i])) fcur = i;
        if (fcur >= n) n = fcur + 1;   // the setting asks for more than this GPU makes: shown, and clamped when it runs
        static char note_fg[64];
        const char *fnote = nullptr;
        switch (vk_dlssg_choice_state()) {
        case 1: fnote = menu_text(UI_MENU_AFTER_RESTART); break;
        case 2: fnote = menu_text(UI_MENU_UPSCALING_UNAVAILABLE); break;
        case 3: fnote = menu_text(UI_MENU_FRAMEGEN_NEEDS_TAA); break;
        default:
            if (const char *on = vk_dlssg_running())
                snprintf(note_fg, sizeof note_fg, menu_text(UI_MENU_PRESENT_IN_USE), on), fnote = note_fg;
        }
        if (menu_launcher) fnote = nullptr;
        opt_choice_list("TB_FRAME_GENERATION", UI_MENU_FRAMEGEN, fv, fn, n, UI_MENU_FRAMEGEN_DESC, fcur, fnote);
        // switched on after the start: NGX, NVIDIA Reflex and its present queue come up with the device
        restart_row(vk_dlssg_choice_state() == 1, UI_MENU_FRAMEGEN_RESTART_DESC);
        // the method: the note says which one makes the frames, or that the one asked for does not run here
        static const char *const mv[] = {"auto", "dlss", "fsr3"};
        const char *mn[] = {menu_text(UI_MENU_UPSCALING_AUTO), menu_text(UI_MENU_FRAMEGEN_METHOD_DLSS),
                            menu_text(UI_MENU_FRAMEGEN_METHOD_FSR)};
        const char *mset = cfg_value("TB_FRAME_GENERATION_METHOD");
        int mcur = 0;
        for (int i = 0; i < 3; i++)
            if (mset && !strcmp(mset, mv[i])) mcur = i;
        static char note_m[64];
        const char *mnote = nullptr;
        int inuse = vk_dlssg_method_in_use();
        if (mcur && !vk_dlssg_method_offered(mcur)) mnote = menu_text(UI_MENU_UPSCALING_UNAVAILABLE);
        else if (inuse && strcmp(fg ? fg : "off", "off"))
            snprintf(note_m, sizeof note_m, menu_text(UI_MENU_PRESENT_IN_USE), mn[inuse]), mnote = note_m;
        if (menu_launcher) mnote = nullptr;
        opt_choice_list("TB_FRAME_GENERATION_METHOD", UI_MENU_FRAMEGEN_METHOD, mv, mn, 3, UI_MENU_FRAMEGEN_METHOD_DESC,
                        mcur, mnote);
    }
}

static void row_shadow_scale(void) {
    static const char *const vals[] = {"1", "2", "3", "4"};
    static const char *const names[] = {"1x", "2x", "3x", "4x"};
    opt_choice_list("TB_SHADOW_SCALE", UI_MENU_SHADOW_SCALE, vals, names, 4, UI_MENU_SHADOW_SCALE_DESC);
}

static void row_gpu(void) {
    const char *vals[MAX_GPUS + 1], *names[MAX_GPUS + 1];
    char idx[MAX_GPUS][4];
    vals[0] = "";
    names[0] = menu_text(UI_MENU_GPU_AUTO);
    const int n = g_gpu_n < 0 ? 0 : (int)g_gpu_n;
    for (int i = 0; i < n; i++) {
        snprintf(idx[i], sizeof idx[i], "%d", i);
        vals[i + 1] = idx[i];
        names[i + 1] = g_gpu_names[i];
    }
    opt_choice_list("TB_GPU_INDEX", UI_MENU_GPU, vals, names, n + 1, UI_MENU_GPU_DESC);
}

// The game language: one entry per language of the list below (a Switch code that names it), each under its own name.
// These nine are what the game has, in the order of its own LANGUAGE page.
static void row_game_lang(void) {
    static const struct { const char *code; UiTextId name; } langs[] = {
        {"en-US", UI_MENU_LANGNAME_EN}, {"fr", UI_MENU_LANGNAME_FR}, {"it", UI_MENU_LANGNAME_IT},
        {"de", UI_MENU_LANGNAME_DE}, {"es", UI_MENU_LANGNAME_ES}, {"nl", UI_MENU_LANGNAME_NL},
        {"ru", UI_MENU_LANGNAME_RU}, {"zh-Hans", UI_MENU_LANGNAME_ZH_HANS}, {"zh-Hant", UI_MENU_LANGNAME_ZH_HANT},
    };
    enum { N = sizeof langs / sizeof *langs + 1 };
    const char *vals[N], *names[N];
    vals[0] = "";
    names[0] = menu_text(UI_MENU_GAME_LANG_AUTO);
    const char *now = cfg_value("TB_LANG");
    int cur = *now ? -1 : 0;
    for (int i = 1; i < N; i++) {
        vals[i] = langs[i - 1].code;
        names[i] = menu_text(langs[i - 1].name);
        if (*now && !strcmp(ui_text_lang(now), ui_text_lang(vals[i]))) cur = i;   // en-GB is English too
    }
    opt_choice_list("TB_LANG", UI_MENU_GAME_LANG, vals, names, N, UI_MENU_GAME_LANG_DESC, cur);
}

// The game's frame rate (frame_rate.c): 30 keeps the game's own present interval; it takes effect on the next frame.
static void row_fps() {
    static const char *const vals[] = {"30", "60", "90", "120", "144", "165", "240", "uncapped"};
    enum { N = sizeof vals / sizeof *vals };
    static char nums[N][8];
    const char *names[N];
    for (int i = 0; i < N - 1; i++) {
        snprintf(nums[i], sizeof nums[i], "%s FPS", vals[i]);
        names[i] = nums[i];
    }
    names[N - 1] = menu_text(UI_MENU_FPS_UNCAPPED);
    opt_choice_list("TB_FPS", UI_MENU_FPS_LIMIT, vals, names, N, UI_MENU_FPS_LIMIT_DESC);
}

// The menu's name of a TB_VK_PRESENT mode (gfx_window_present_mode); NULL for another.
static const char *present_name(const char *mode) {
    static const struct { const char *mode; UiTextId name; } names[] = {
        {"mailbox", UI_MENU_PRESENT_MAILBOX}, {"fifo", UI_MENU_PRESENT_VSYNC}, {"immediate", UI_MENU_PRESENT_IMMEDIATE},
    };
    for (const auto &n : names)
        if (!strcmp(n.mode, mode)) return menu_text(n.name);
    return nullptr;
}

// "in use: VSync" under the Presentation value when the swapchain got another mode than the setting (a driver without
// mailbox gets fifo); NULL when they agree or before the first swapchain.
static const char *present_note(void) {
    const char *got = gfx_window_present_mode(), *name = present_name(got);
    if (!*got || !strcmp(got, cfg_value("TB_VK_PRESENT")) || !name) return nullptr;
    static char note[96];
    snprintf(note, sizeof note, menu_text(UI_MENU_PRESENT_IN_USE), name);
    return note;
}

// "in use: NVIDIA Reflex" under the Low latency value: the back end that runs (vk_lowlat.c), none while it is off.
static const char *low_latency_note(void) {
    static const char *const names[] = {nullptr, "NVIDIA Reflex", "AMD Anti-Lag 2", nullptr};
    int b = vk_lowlat_backend();
    if (b <= 0 || b > 3) return nullptr;
    static char note[96];
    snprintf(note, sizeof note, menu_text(UI_MENU_PRESENT_IN_USE), names[b] ? names[b] : menu_text(UI_MENU_LOW_LATENCY_BUILTIN));
    return note;
}

// ---- the tabs
// Colour adjustment (vk_color.c): a profile writes the four values (STS78721's presets, issue #136); moving one of them
// makes the profile Custom.
static void rows_color(void) {
    static const struct { const char *name, *b, *c, *s, *g; } presets[] = {
        {"default", "0", "100", "100", "1"}, {"vivid", "0", "115", "135", "0.95"}, {"clarity", "2", "110", "115", "1"}};
    static const UiTextId names[] = {UI_MENU_COLOR_DEFAULT, UI_MENU_COLOR_VIVID, UI_MENU_COLOR_CLARITY,
                                     UI_MENU_COLOR_CUSTOM};
    if (opt_choice("TB_COLOR_PRESET", UI_MENU_COLOR_PRESET, names, 4, UI_MENU_COLOR_PRESET_DESC)) {
        const char *p = cfg_value("TB_COLOR_PRESET");
        for (const auto &e : presets)
            if (!strcmp(p, e.name)) {
                cfg_set("TB_COLOR_BRIGHTNESS", e.b), cfg_set("TB_COLOR_CONTRAST", e.c);
                cfg_set("TB_COLOR_SATURATION", e.s), cfg_set("TB_COLOR_GAMMA", e.g);
                cfg_save();
            }
    }
    bool moved = opt_slider("TB_COLOR_BRIGHTNESS", UI_MENU_COLOR_BRIGHTNESS, -30, 30, UI_MENU_COLOR_BRIGHTNESS_DESC, 1,
                            "%+.0f %%");
    moved |= opt_slider("TB_COLOR_CONTRAST", UI_MENU_COLOR_CONTRAST, 70, 150, UI_MENU_COLOR_CONTRAST_DESC, 5, "%.0f %%");
    moved |= opt_slider("TB_COLOR_SATURATION", UI_MENU_COLOR_SATURATION, 50, 200, UI_MENU_COLOR_SATURATION_DESC, 5,
                        "%.0f %%");
    moved |= opt_slider("TB_COLOR_GAMMA", UI_MENU_COLOR_GAMMA, 0.8f, 1.2f, UI_MENU_COLOR_GAMMA_DESC, 0.02f, "%.2f");
    if (moved && strcmp(cfg_value("TB_COLOR_PRESET"), "custom")) {
        cfg_set("TB_COLOR_PRESET", "custom");
        cfg_save();
    }
}

static void tab_screen(float scale) {
    opt_begin("##screen", scale);
    static const UiTextId full[] = {UI_MENU_OFF, UI_MENU_FULLSCREEN_BORDERLESS, UI_MENU_FULLSCREEN_EXCLUSIVE};
    opt_choice("TB_FULLSCREEN", UI_MENU_FULLSCREEN, full, 3, UI_MENU_FULLSCREEN_DESC);
    row_window_size();
    static const char *const aspects[] = {"fit", "stretch", "expand"};
    const char *shape_names[] = {menu_text(UI_MENU_ASPECT_FIT), menu_text(UI_MENU_ASPECT_STRETCH), menu_text(UI_MENU_ASPECT_WIDE)};
    opt_choice_list("TB_ASPECT", UI_MENU_ASPECT, aspects, shape_names, 3, UI_MENU_ASPECT_DESC,
                    !strcmp(cfg_value("TB_ASPECT"), "expand") ? 2 : !strcmp(cfg_value("TB_ASPECT"), "stretch") ? 1 : 0);
    static const UiTextId hud_areas[] = {UI_MENU_HUD_EDGES, UI_MENU_HUD_CENTER, UI_MENU_HUD_INSET};
    opt_choice("TB_HUD_AREA", UI_MENU_HUD_AREA, hud_areas, 3, UI_MENU_HUD_AREA_DESC);
    static const UiTextId present[] = {UI_MENU_PRESENT_MAILBOX, UI_MENU_PRESENT_VSYNC, UI_MENU_PRESENT_IMMEDIATE};
    opt_choice("TB_VK_PRESENT", UI_MENU_PRESENT, present, 3, UI_MENU_PRESENT_DESC, present_note());
    static const UiTextId lowlat[] = {UI_MENU_LOW_LATENCY_OFF, UI_MENU_LOW_LATENCY_ON, UI_MENU_LOW_LATENCY_BOOST};
    opt_choice("TB_LOW_LATENCY", UI_MENU_LOW_LATENCY, lowlat, 3, UI_MENU_LOW_LATENCY_DESC, low_latency_note());
    row_gpu();
    static const UiTextId perf[] = {UI_MENU_PERF_OFF, UI_MENU_PERF_FPS, UI_MENU_PERF_FULL};
    opt_choice("TB_PERF_OVERLAY", UI_MENU_PERF_OVERLAY, perf, 3, UI_MENU_PERF_OVERLAY_DESC);
    opt_group(UI_MENU_GRAPHICS);
    row_fps();
    row_output_res();
    rows_upscaling();
    static const UiTextId up[] = {UI_MENU_UPSCALER_FSR, UI_MENU_UPSCALER_BILINEAR};
    opt_choice("TB_UPSCALER", UI_MENU_UPSCALER, up, 2, UI_MENU_UPSCALER_DESC);
    opt_slider("TB_SHARPNESS", UI_MENU_SHARPNESS, 0, 100, UI_MENU_SHARPNESS_DESC, 5, "%.0f %%");
    static const char *const aniso[] = {"auto", "game", "2", "4", "8", "16"};
    const char *aniso_names[] = {menu_text(UI_MENU_ANISO_AUTO), menu_text(UI_MENU_ANISO_GAME), "2x", "4x", "8x", "16x"};
    opt_choice_list("TB_ANISO", UI_MENU_ANISO, aniso, aniso_names, 6, UI_MENU_ANISO_DESC);
    row_shadow_scale();
    static const UiTextId ao[] = {UI_MENU_AO_OFF, UI_MENU_AO_LOW, UI_MENU_AO_HIGH, UI_MENU_AO_GI};
    opt_choice("TB_AO", UI_MENU_AO, ao, 4, UI_MENU_AO_DESC);
    static const UiTextId rt[] = {UI_MENU_AO_OFF, UI_MENU_RT_SHADOWS, UI_MENU_RT_FULL};
    const char *rv = cfg_value("TB_RT");   // the mode asked for at start, and whether it waits for another
    static const char *const rt_modes[] = {"off", "shadows", "full"};
    static const int rt_first = !strcmp(rv, rt_modes[2]) ? 2 : !strcmp(rv, rt_modes[1]) ? 1 : 0;
    opt_choice("TB_RT", UI_MENU_RT, rt, 3, UI_MENU_RT_DESC,
               strcmp(rv, rt_modes[rt_first]) ? menu_text(UI_MENU_AFTER_RESTART) : nullptr);
    opt_group(UI_MENU_COLOR);
    opt_toggle("TB_HDR", UI_MENU_HDR, UI_MENU_HDR_DESC);
    opt_slider("TB_HDR_PEAK_NITS", UI_MENU_HDR_PEAK, 400, 10000, UI_MENU_HDR_PEAK_DESC, 50, "%.0f");
    opt_slider("TB_HDR_GAME_NITS", UI_MENU_HDR_GAME, 80, 500, UI_MENU_HDR_GAME_DESC, 1, "%.0f");
    opt_slider("TB_HDR_UI_NITS", UI_MENU_HDR_UI, 80, 500, UI_MENU_HDR_UI_DESC, 1, "%.0f");
    opt_slider("TB_HDR_HUE", UI_MENU_HDR_HUE, 0, 100, UI_MENU_HDR_HUE_DESC, 5, "%.0f %%");
    rows_color();
    opt_end();
    restart_confirm();
}

static void tab_game(float scale) {
    opt_begin("##game", scale);
    row_game_lang();
    static const UiTextId mode[] = {UI_MENU_MODE_DOCKED, UI_MENU_MODE_HANDHELD};
    opt_choice("TB_OPERATION_MODE", UI_MENU_OPERATION_MODE, mode, 2, UI_MENU_OPERATION_MODE_DESC);
    opt_toggle("TB_ASSUME_FOCUS", UI_MENU_ASSUME_FOCUS, UI_MENU_ASSUME_FOCUS_DESC);
    opt_end();
}

// A confirmation is open (Controls: restart, Advanced: reset): B and Esc close it, not the menu; L / R stay on the page.
static bool g_modal;

// The menu text id of a layout in effect.
static UiTextId layout_name(int layout) {
    return layout == PAD_LAYOUT_XBOX         ? UI_MENU_PAD_LAYOUT_XBOX
           : layout == PAD_LAYOUT_PLAYSTATION ? UI_MENU_PAD_LAYOUT_PLAYSTATION
                                              : UI_MENU_PAD_LAYOUT_NINTENDO;
}

// The note under the layout: the layout in effect when it is not what the setting names (Automatic with a gamepad
// connected, or a prompts mod's forced layout under another setting). NULL otherwise (without a gamepad, or the
// setting naming the layout in effect).
static const char *pad_layout_note(void) {
    int got = input_pad_layout();
    if (got < 0) return nullptr;
    const char *set = cfg_value("TB_PAD_LAYOUT");
    int named = input_pad_layout_pick(set, input_pad_label(PAD_EAST) == PAD_LABEL_A, input_pad_kind());
    if (got == named && strcmp(set, "auto")) return nullptr;
    static char note[96];
    snprintf(note, sizeof note, menu_text(UI_MENU_PAD_LAYOUT_IN_USE), menu_text(layout_name(got)));
    return note;
}

// The action a key presses, or -1: the walk key is a key of its own, but Shift is B in the default bindings, and a
// walk key that also presses something walks and does that something at the same time. The bindings come from a
// snapshot, and every key of an action is looked at: binds_refresh rebuilds the live table on the polling thread while
// the menu draws, and an action may hold more than the two keys its cells show.
static int key_action(const InputMap *m, int key) {
    for (int a = 0; a < ACTION_COUNT; a++) {
        uint8_t keys[INPUT_BINDING_MAX];
        int n = input_map_keys_of(m, a, keys, INPUT_BINDING_MAX);
        for (int i = 0; i < n; i++)
            if (keys[i] == key) return a;
    }
    return -1;
}

// The walk key as the handful of keys a player is likely to pick. "none" rather than an empty value closes it: an
// unset key falls back to the default in the settings table, the same as a fresh installation. tacticbunnies.ini takes any name
// input_map.c knows (walks of the keyboard sticks, not of the gamepad). A key the current bindings also use says which
// action it presses.
static void row_walk_key(void) {
    static const char *const keys[] = {"none", "lshift", "lalt", "lctrl", "tab", "capslock"};
    const char *names[sizeof keys / sizeof *keys] = {menu_text(UI_MENU_OFF), "Shift", "Alt", "Ctrl", "Tab", "Caps Lock"};
    const char *cur = cfg_value("TB_WALK_KEY");
    static char note[64];
    const char *n = nullptr;
    InputMap m;
    input_map_snapshot(&m);
    for (int k = KEY_A; k < KEY_COUNT && !n; k++) {
        if (!input_key_name(k) || strcasecmp(input_key_name(k), cur)) continue;
        int a = key_action(&m, k);
        if (a >= 0 && input_action_name(a)) snprintf(note, sizeof note, menu_text(UI_MENU_WALK_KEY_TAKEN), input_action_name(a)), n = note;
    }
    opt_choice_list("TB_WALK_KEY", UI_MENU_WALK_KEY, keys, names, sizeof keys / sizeof *keys, UI_MENU_WALK_KEY_DESC,
                    -1, n);
}

// The note under the prompts. The settings name a prompts folder (input_prompts_folder: AUTO resolved through the
// gamepad in effect), but the game reads its UI archive once at start (romfs.c overlay_init). While the folder in
// use differs: "files missing" when the setup did not write the one asked for, why it was left out at start
// (damaged, a game resolution that is not 16:9, a RomFS mod with the same files, TB_ROMFS_PATCHES), else "prompts
// change after restart", and only then *restart is set: a restart would bring the prompts asked for. NULL when
// they match.
static const char *prompts_note(bool *restart) {
    *restart = false;
    const char *layout = cfg_value("TB_PAD_LAYOUT"), *used = romfs_prompts();
    int pick = input_prompts_pick(cfg_get("TB_PROMPTS"), layout);
    if (pick == PROMPTS_AUTO) pick = input_prompts_auto_live();
    const char *want = input_prompts_folder(pick, layout);
    if (want == used || (want && used && !strcmp(want, used))) return nullptr;
    if (want && !romfs_prompts_ready(want)) return menu_text(UI_MENU_PROMPTS_MISSING);
    switch (romfs_prompts_off(want)) {
    case ROMFS_PROMPTS_FAILED: return menu_text(UI_MENU_PROMPTS_FAILED);
    case ROMFS_PROMPTS_SHAPE: return menu_text(UI_MENU_PROMPTS_OFF_SHAPE);
    case ROMFS_PROMPTS_MODS: return menu_text(UI_MENU_PROMPTS_OFF_MODS);
    case ROMFS_PROMPTS_PATCHES: return menu_text(UI_MENU_PROMPTS_OFF_PATCHES);
    default: *restart = true; return menu_text(UI_MENU_PROMPTS_RESTART);
    }
}

// "Restart now", for a tab with a setting that waits for a restart: restart_row among its rows, shown while needed
// (label and desc say what the restart brings), and restart_confirm once after its opt_end(), the level
// BeginPopupModal looks the confirmation up at.
// The confirmation, over the menu; Cancel has the cursor first. Restart writes tacticbunnies.ini, then closes
// the game as Quit does and starts it again (gfx_window_request_restart). It waits while the game writes a save, and
// the game stays when tacticbunnies.ini cannot be written, as the new settings would not come back. From the Cheats tab
// (rebuild) Restart also lets the next start rebuild for cheats whose last rebuild failed (cheats_rebuild_allow).
static bool restart_asked, restart_rebuild;
static const char *restart_level;             // the Levels tab: the next start's unit, "" the player's own save; else NULL
static char restart_from[32] = "##restart";   // the row a cancelled confirmation gives the cursor back to
static int restart_frame;   // the ImGui frame restart_confirm last ran in: g_modal is this frame's
static void restart_row(bool needed, UiTextId desc, UiTextId label, bool rebuild) {
    if (menu_launcher || !needed || !opt_button("##restart", label, desc)) return;
    restart_asked = true;
    restart_rebuild = rebuild;
    restart_level = nullptr;
    snprintf(restart_from, sizeof restart_from, "##restart");
}

static void restart_confirm(void) {
    if (opt_listing()) return;
    restart_frame = ImGui::GetFrameCount();
    if (restart_asked) ImGui::OpenPopup("##restart_confirm");
    restart_asked = false;
    g_modal = false;
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("##restart_confirm", nullptr,
                                ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize))
        return;
    g_modal = true;
    const bool live = !menu_launcher && restart_level && *restart_level;
    static bool failed;
    if (ImGui::IsWindowAppearing()) failed = false;
    ImGui::TextUnformatted(menu_text(live ? UI_MENU_LEVELS_CONFIRM : UI_MENU_RESTART_CONFIRM));
    if (failed) ImGui::TextColored(ImVec4(1, 0.5f, 0.3f, 1), "%s", menu_text(UI_MENU_LEVELS_FAILED));
    bool saving = fs_save_busy() != 0;
    if (saving || !cfg_last_save_ok())
        ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.35f, 1), "%s",
                           menu_text(saving ? UI_MENU_RESTART_SAVING : UI_MENU_SAVE_FAILED));
    ImGui::Spacing();
    const char *yes = menu_text(live ? UI_MENU_LEVELS_LOAD : UI_MENU_RESTART_YES), *no = menu_text(UI_MENU_RESET_NO);
    const ImGuiStyle &st = ImGui::GetStyle();
    float bw = fmaxf(ImGui::CalcTextSize(yes).x, ImGui::CalcTextSize(no).x) + st.FramePadding.x * 4;
    bool close = ImGui::Button(no, ImVec2(bw, 0));
    if (ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
    ImGui::SameLine();
    ImGui::BeginDisabled(saving);
    bool accepted = ImGui::Button(yes, ImVec2(bw, 0));
    if (accepted && live) {
        failed = !level_switch(restart_level);
        if (!failed) {
            close = true;
            set_open(0);
        }
    } else if (accepted && cfg_save()) {
        if (restart_rebuild) cheats_rebuild_allow();
        if (restart_level) level_request(*restart_level ? restart_level : nullptr);
        if (menu_launcher) plat_setenv("TB_LAUNCHED", "1");
        gfx_window_request_restart();
    }
    ImGui::EndDisabled();
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
        close = true;
    if (close) {
        ImGui::CloseCurrentPopup();
        restart_rebuild = false;
        opt_focus_key(restart_from);
    }
    ImGui::EndPopup();
}

// ---- the Sound tab: the output (stereo or 5.1) and what the device takes, the speaker diagram and test, the 5.1 mix

// The speaker names of the rows and of the test, per channel of the mix (FL FR FC LFE SL SR); a stereo mix's two.
static const UiTextId kSpeakerRow[6] = {UI_MENU_AUDIO_FRONT_LEFT, UI_MENU_AUDIO_FRONT_RIGHT, UI_MENU_AUDIO_CENTER,
                                        UI_MENU_AUDIO_SUBWOOFER,  UI_MENU_AUDIO_SURROUND_LEFT,
                                        UI_MENU_AUDIO_SURROUND_RIGHT};
static const char *speaker_name(int ch, int nmix) {
    if (nmix != 6) return menu_text(ch ? UI_MENU_SPK_RIGHT : UI_MENU_SPK_LEFT);
    return menu_text(kSpeakerRow[ch]);
}

// The line under the output row (audio_out.h), so a player sees whether the setup is right before switching and that the
// 5.1 gets through after: what the device takes, then how many channels the game sends it now. A headset with Windows
// spatial sound on keeps a 2 channel mixer while it takes 5.1, so the line names spatial sound there rather than a count
// that reads as "no 5.1". NULL before the game opened its output, or with TB_AUDIO=none. *warn: 5.1 is asked for and the
// device takes none.
static const char *audio_output_line(bool *warn) {
    AudioOutInfo info;
    audio_out_info(&info);
    *warn = false;
    if (!info.started) return nullptr;
    static char line[512];
    if (!info.open) {
        snprintf(line, sizeof line, "%s", menu_text(UI_MENU_AUDIO_NO_DEVICE));
        *warn = true;
        return line;
    }
    int n;
    if (info.surround_ok && info.spatial == 1)
        n = snprintf(line, sizeof line, menu_text(UI_MENU_AUDIO_TAKES_51_SPATIAL), info.name);
    else
        n = snprintf(line, sizeof line, menu_text(info.surround_ok ? UI_MENU_AUDIO_TAKES_51 : UI_MENU_AUDIO_FOLDS_51),
                     info.name, info.device_channels);
#ifdef _WIN32
    if (!info.surround_ok && n > 0 && n < (int)sizeof line)
        n += snprintf(line + n, sizeof line - (size_t)n, " %s", menu_text(UI_MENU_AUDIO_SONIC_HINT));
#endif
    if (n > 0 && n < (int)sizeof line) {
        n += snprintf(line + n, sizeof line - (size_t)n, " ");
        snprintf(line + n, sizeof line - (size_t)n, menu_text(UI_MENU_AUDIO_SENDING), info.stream_channels);
    }
    *warn = !info.surround_ok && !strcmp(cfg_value("TB_AUDIO_OUTPUT"), "5.1");
    return line;
}

// What the output row asks the game to mix at the next start: 6 for 5.1, 2 for stereo, and under auto what the output
// in use takes now (audio_out.h audio_out_auto_channels), so the restart is offered once it would change the mix (a
// 5.1 receiver or a headset with spatial sound switched on during the run). 0: not known yet (no output tried).
static int audio_output_wanted(void) {
    const char *set = cfg_value("TB_AUDIO_OUTPUT");
    if (!strcmp(set, "5.1")) return 6;
    if (!strcmp(set, "stereo")) return 2;
    AudioOutInfo info;
    audio_out_info(&info);
    return info.open ? audio_out_auto_channels(&info) : 0;
}

// The room from above with the listener in the middle: each speaker of the mix lights up with its sound (the output's
// peaks since the last frame on a 48 dB scale, falling 24 dB a second) and is outlined while the speaker test plays on
// it, so a player sees that every speaker gets sound and which one is which. Not a row: the cursor passes it by.
static void speaker_map(int nmix) {
    if (opt_listing()) return;
    static float lit[6];
    static double last;
    float peak[6];
    audout_meters(peak);
    double now = ImGui::GetTime();
    float dt = (float)(now - last);
    last = now;
    if (dt < 0 || dt > 0.2f) dt = 0.2f;
    for (int c = 0; c < 6; c++) {
        float db = peak[c] > 1e-6f ? 20.0f * log10f(peak[c]) : -120.0f;
        float v = fminf(fmaxf((db + 48.0f) / 48.0f, 0.0f), 1.0f);
        lit[c] = fmaxf(v, lit[c] - dt * 0.5f);
    }
    const int testing = audout_test_channel();
    struct Spot { int ch; float x, y; UiTextId name; };
    static const Spot spots51[] = {{0, -0.62f, -0.82f, UI_MENU_SPK_LEFT},          {2, 0.0f, -1.0f, UI_MENU_SPK_CENTER},
                                   {1, 0.62f, -0.82f, UI_MENU_SPK_RIGHT},          {4, -1.0f, 0.42f, UI_MENU_SPK_SURROUND_LEFT},
                                   {5, 1.0f, 0.42f, UI_MENU_SPK_SURROUND_RIGHT},   {3, 0.62f, 1.0f, UI_MENU_SPK_SUB}};
    static const Spot spots20[] = {{0, -0.62f, -0.82f, UI_MENU_SPK_LEFT}, {1, 0.62f, -0.82f, UI_MENU_SPK_RIGHT}};
    const Spot *spots = nmix == 6 ? spots51 : spots20;
    const int count = nmix == 6 ? 6 : 2;

    float fs = ImGui::GetFontSize(), small = fs * 0.72f, w = ImGui::GetContentRegionAvail().x, h = floorf(fs * 9.0f);
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(w, h));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImFont *font = ImGui::GetFont();
    float r = 9 * fs / 26.0f;
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), IM_COL32(0, 0, 0, 40), r);
    dl->AddRect(p, ImVec2(p.x + w, p.y + h), IM_COL32(255, 255, 255, 38), r);
    float cx = p.x + w * 0.5f, cy = p.y + h * 0.5f, rx = fminf(w * 0.36f, h * 0.9f), ry = h * 0.32f;
    float box = fs * 1.15f;
    for (int i = 0; i < count; i++)   // faint lines from the listener to each speaker
        dl->AddLine(ImVec2(cx, cy), ImVec2(cx + spots[i].x * rx, cy + spots[i].y * ry), IM_COL32(255, 255, 255, 22), 1.0f);
    dl->AddCircleFilled(ImVec2(cx, cy), fs * 0.5f, IM_COL32(236, 194, 84, 70));
    dl->AddCircle(ImVec2(cx, cy), fs * 0.5f, IM_COL32(236, 194, 84, 200), 0, 1.5f);
    const char *you = menu_text(UI_MENU_SPK_YOU);
    float yw = font->CalcTextSizeA(small, FLT_MAX, 0, you).x;
    dl->AddText(font, small, ImVec2(cx - yw * 0.5f, cy + fs * 0.6f), IM_COL32(150, 150, 140, 255), you);
    for (int i = 0; i < count; i++) {
        const Spot &s = spots[i];
        float x = cx + s.x * rx, y = cy + s.y * ry, v = lit[s.ch];
        ImVec2 a(x - box * 0.5f, y - box * 0.5f), b(x + box * 0.5f, y + box * 0.5f);
        dl->AddRectFilled(a, b, IM_COL32(58, 58, 54, 255), box * 0.22f);
        dl->AddRectFilled(a, b, IM_COL32(236, 194, 84, (int)(225 * v)), box * 0.22f);
        dl->AddCircle(ImVec2(x, y), box * 0.27f, IM_COL32(20, 20, 18, 200), 0, 2.0f);   // the driver
        bool on = s.ch == testing;
        dl->AddRect(a, b, on ? IM_COL32(255, 244, 214, 255) : IM_COL32(255, 255, 255, 60), box * 0.22f, 0, on ? 2.5f : 1.0f);
        const char *name = menu_text(s.name);
        float nw = font->CalcTextSizeA(small, FLT_MAX, 0, name).x;
        dl->AddText(font, small, ImVec2(x - nw * 0.5f, b.y + fs * 0.12f),
                    on ? IM_COL32(236, 194, 84, 255) : IM_COL32(205, 205, 195, 255), name);
    }
}

// The 5.1 mix: a preset writes the speaker gains and the bass (as the colour presets do); moving one makes it Custom.
static void rows_mix(void) {
    static const struct { const char *name, *fl, *fr, *c, *sl, *sr, *sub, *bass; } presets[] = {
        {"balanced", "0", "0", "-2", "0", "0", "0", "0"},
        {"voices", "0", "0", "1", "-3", "-3", "0", "0"},
        {"immersive", "0", "0", "-3", "3", "3", "0", "1"}};
    static const UiTextId names[] = {UI_MENU_AUDIO_PRESET_BALANCED, UI_MENU_AUDIO_PRESET_VOICES,
                                     UI_MENU_AUDIO_PRESET_IMMERSIVE, UI_MENU_AUDIO_PRESET_CUSTOM};
    if (opt_choice("TB_AUDIO_MIX_PRESET", UI_MENU_AUDIO_PRESET, names, 4, UI_MENU_AUDIO_PRESET_DESC)) {
        const char *p = cfg_value("TB_AUDIO_MIX_PRESET");
        for (const auto &e : presets)
            if (!strcmp(p, e.name)) {
                cfg_set("TB_AUDIO_FRONT_LEFT", e.fl), cfg_set("TB_AUDIO_FRONT_RIGHT", e.fr);
                cfg_set("TB_AUDIO_CENTER", e.c), cfg_set("TB_AUDIO_SURROUND_LEFT", e.sl);
                cfg_set("TB_AUDIO_SURROUND_RIGHT", e.sr), cfg_set("TB_AUDIO_SUBWOOFER", e.sub);
                cfg_set("TB_AUDIO_BASS", e.bass);
                cfg_save();
            }
    }
    static const char *const keys[6] = {"TB_AUDIO_FRONT_LEFT", "TB_AUDIO_FRONT_RIGHT", "TB_AUDIO_CENTER",
                                        "TB_AUDIO_SURROUND_LEFT", "TB_AUDIO_SURROUND_RIGHT", "TB_AUDIO_SUBWOOFER"};
    static const UiTextId labels[6] = {UI_MENU_AUDIO_FRONT_LEFT, UI_MENU_AUDIO_FRONT_RIGHT, UI_MENU_AUDIO_CENTER,
                                       UI_MENU_AUDIO_SURROUND_LEFT, UI_MENU_AUDIO_SURROUND_RIGHT, UI_MENU_AUDIO_SUBWOOFER};
    static const UiTextId descs[6] = {UI_MENU_AUDIO_FRONT_DESC,    UI_MENU_AUDIO_FRONT_DESC,    UI_MENU_AUDIO_CENTER_DESC,
                                      UI_MENU_AUDIO_SURROUND_DESC, UI_MENU_AUDIO_SURROUND_DESC, UI_MENU_AUDIO_SUBWOOFER_DESC};
    bool moved = false;
    for (int i = 0; i < 6; i++) moved |= opt_slider(keys[i], labels[i], -12, 6, descs[i], 1, "%+.0f dB");
    moved |= opt_toggle("TB_AUDIO_BASS", UI_MENU_AUDIO_BASS, UI_MENU_AUDIO_BASS_DESC);
    if (moved && strcmp(cfg_value("TB_AUDIO_MIX_PRESET"), "custom")) {
        cfg_set("TB_AUDIO_MIX_PRESET", "custom");
        cfg_save();
    }
}

static void tab_sound(float scale) {
    opt_begin("##sound", scale);
    opt_slider("TB_VOLUME", UI_MENU_VOLUME, 0, 100, UI_MENU_VOLUME_DESC, 5, "%.0f %%");

    opt_group(UI_MENU_AUDIO_GROUP_OUTPUT);
    static const UiTextId output[] = {UI_MENU_AUDIO_AUTO, UI_MENU_AUDIO_STEREO, UI_MENU_AUDIO_51};   // cfg.c's values
#ifdef _WIN32
    const UiTextId output_desc = UI_MENU_AUDIO_OUTPUT_DESC_WIN;   // names Windows Sonic and the other spatial formats
#else
    const UiTextId output_desc = UI_MENU_AUDIO_OUTPUT_DESC;
#endif
    opt_choice("TB_AUDIO_OUTPUT", UI_MENU_AUDIO_OUTPUT, output, 3, output_desc);
    bool warn;
    if (const char *line = audio_output_line(&warn)) opt_text_str(line, warn);
    // The output is fixed when the game opens it: while the one asked for differs, offer the restart right here.
    const int want = audio_output_wanted(), nmix = menu_launcher && opt_listing() ? want : audout_mix_channels();
    restart_row(nmix && want && want != nmix, UI_MENU_AUDIO_RESTART_DESC);

    if (nmix) {
        opt_group(UI_MENU_AUDIO_GROUP_MIX);
        speaker_map(nmix);
        const bool running = audout_test_running() != 0;
        const int ch = audout_test_channel();
        const char *value = !running ? menu_text(UI_MENU_AUDIO_TEST_START) : ch >= 0 ? speaker_name(ch, nmix) : "...";
        if (opt_text_row("##audio_test", menu_text(UI_MENU_AUDIO_TEST), value,
                         running ? menu_text(UI_MENU_AUDIO_TEST_STOP) : nullptr, menu_text(UI_MENU_AUDIO_TEST_DESC),
                         false) == 2)
            audout_test(!running);
        if (nmix == 6) rows_mix();
        else opt_text(UI_MENU_AUDIO_MIX_HINT);
    }
    opt_end();
    restart_confirm();
}

static void tab_controls(float scale) {
    opt_begin("##controls", scale);
    static const UiTextId layout[] = {UI_MENU_PAD_LAYOUT_AUTO, UI_MENU_PAD_LAYOUT_NINTENDO, UI_MENU_PAD_LAYOUT_XBOX,
                                        UI_MENU_PAD_LAYOUT_PLAYSTATION};
    opt_choice("TB_PAD_LAYOUT", UI_MENU_PAD_LAYOUT, layout, 4, UI_MENU_PAD_LAYOUT_DESC, pad_layout_note());
    static const UiTextId prompts[] = {UI_MENU_PROMPTS_AUTO, UI_MENU_PROMPTS_NINTENDO, UI_MENU_PROMPTS_XBOX,
                                        UI_MENU_PROMPTS_PLAYSTATION};
    bool restart;
    const char *note = menu_launcher ? NULL : prompts_note(&restart);   // the launcher loads no game files
    opt_choice("TB_PROMPTS", UI_MENU_PROMPTS, prompts, 4, UI_MENU_PROMPTS_DESC, note);
    restart_row(restart, UI_MENU_RESTART_DESC);
    opt_toggle("TB_MOTION", UI_MENU_MOTION, UI_MENU_MOTION_DESC);
    opt_slider("TB_RUMBLE_STRENGTH", UI_MENU_RUMBLE_STRENGTH, 0, 300, UI_MENU_RUMBLE_STRENGTH_DESC, 10, "%.0f %%");
    opt_slider("TB_RUMBLE_CURVE", UI_MENU_RUMBLE_CURVE, 0.2f, 1.5f, UI_MENU_RUMBLE_CURVE_DESC, 0.05f, "%.2f");
    opt_toggle("TB_RUMBLE_TRIGGERS", UI_MENU_RUMBLE_TRIGGERS, UI_MENU_RUMBLE_TRIGGERS_DESC);
    // With a gamepad connected the trigger row shows how far each trigger is pulled now, to set the threshold above a
    // worn trigger's resting value.
    double trig[2];
    char trig_note[64];
    bool trig_pad = input_pad_trigger_percent(trig) != 0;
    snprintf(trig_note, sizeof trig_note, menu_text(UI_MENU_TRIGGER_THRESHOLD_NOW), trig[0], trig[1]);
    opt_slider("TB_TRIGGER_THRESHOLD", UI_MENU_TRIGGER_THRESHOLD, 0, 95, UI_MENU_TRIGGER_THRESHOLD_DESC, 1, "%.0f %%",
               trig_pad ? trig_note : nullptr);
    // One row per stick, falling back to TB_STICK_DEADZONE (both sticks) while unset. With a gamepad connected each
    // row shows its stick's deflection now, before the dead zone: a drifting stick's resting value, to set it above.
    double now[2];
    bool pad = input_pad_stick_percent(now) != 0;
    char stick_note[2][64];
    for (int s = 0; s < 2; s++)
        snprintf(stick_note[s], sizeof stick_note[s], menu_text(UI_MENU_STICK_DEADZONE_NOW), now[s]);
    opt_slider("TB_LSTICK_DEADZONE", UI_MENU_LSTICK_DEADZONE, 0, 50, UI_MENU_STICK_DEADZONE_DESC, 1, "%.0f %%",
               pad ? stick_note[0] : nullptr, "TB_STICK_DEADZONE");
    opt_slider("TB_RSTICK_DEADZONE", UI_MENU_RSTICK_DEADZONE, 0, 50, UI_MENU_STICK_DEADZONE_DESC, 1, "%.0f %%",
               pad ? stick_note[1] : nullptr, "TB_STICK_DEADZONE");
    opt_slider("TB_MOUSE_SENS", UI_MENU_MOUSE_SENS, 0, 10, UI_MENU_MOUSE_SENS_DESC, 0.1f, "%.1f");
    row_walk_key();
    opt_slider("TB_WALK_SCALE", UI_MENU_WALK_SCALE, 0.2f, 0.9f, UI_MENU_WALK_SCALE_DESC, 0.01f, "%.2f");
    if (!opt_listing()) binds_rows(scale);
    opt_end();
    if (!opt_listing()) binds_after_page();
    restart_confirm();
}

static void tab_menu(float scale) {
    opt_begin("##menu", scale);
    enum { MAX_LANGS = 32 };
    const char *values[MAX_LANGS + 1], *names[MAX_LANGS + 1];
    values[0] = "";
    names[0] = menu_text(UI_MENU_MENU_LANG_AUTO);
    int n = 0;   // English and the catalogs with menu text; a keyboard catalog has none to show
    for (int i = 0; i < ui_text_lang_count() && n < MAX_LANGS; i++) {
        const char *lang = ui_text_lang_at(i);
        if (!ui_text_is_menu_lang(lang)) continue;
        values[n + 1] = lang;
        names[n + 1] = ui_text_lang_name(lang);
        n++;
    }
    opt_choice_list("TB_MENU_LANG", UI_MENU_MENU_LANG, values, names, n + 1, UI_MENU_MENU_LANG_DESC);
    opt_end();
}

static const UiTextId kTabNames[TAB_COUNT] = {UI_MENU_TAB_SCREEN, UI_MENU_TAB_GAME, UI_MENU_TAB_SOUND,
                                              UI_MENU_TAB_CONTROLS, UI_MENU_TAB_MENU, UI_MENU_TAB_LEVELS};

// ---- our pages in the game's own options page (game_menu.c): the tabs' rows, the Display tab's by its headings
static const struct { UiTextId name; void (*tab)(float); int group; } kPages[MENU_PAGES] = {
    {UI_MENU_TAB_SCREEN, tab_screen, 0}, {UI_MENU_GRAPHICS, tab_screen, 1}, {UI_MENU_COLOR, tab_screen, 2},
    {UI_MENU_TAB_GAME, tab_game, -1},    {UI_MENU_TAB_SOUND, tab_sound, -1}, {UI_MENU_TAB_CONTROLS, tab_controls, -1}};

extern "C" const char *menu_page_name(int page) { return menu_text(kPages[page].name); }

extern "C" int menu_page_rows(int page, MenuRow *rows, int cap, int at, int step, int held) {
    OptList l = {};
    for (int pass = step ? 0 : 1; pass < 2; pass++) {   // the second one lists what the step made of them
        l = {rows, cap, 0, kPages[page].group, at, pass ? 0 : step, held, 0};
        opt_list(&l);
        kPages[page].tab(1);
        opt_list(nullptr);
    }
    if (step) g_save_pending = 1;
    return l.n;
}

// The launcher shows these rows on its settings page and has them changed here, so the two never differ. It writes a line
// "<page> <row> <step> <held>" (step 0 only asks). The answer: 1 when tacticbunnies.ini could be written, then every page as
// its name and its rows; a field ends with \x1f, a row with \x1e, a page with \x1d, the answer with a zero.
extern "C" int menu_serve(void) {
    menu_launcher = 1;
    plat_setenv("TB_MENU_LANG", "en");   // the launcher is in English
    std::thread gpus([] {                // the drivers take seconds to load; only these rows wait for them
        VkInstance inst;
        const VkInstanceCreateInfo ci = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        if (vkCreateInstance(&ci, nullptr, &inst) == VK_SUCCESS) list_gpus(inst), vkDestroyInstance(inst, nullptr);
    });
    static MenuRow rows[48];
    const int cap = sizeof rows / sizeof *rows;
    char line[64];
    while (fgets(line, sizeof line, stdin)) {
        int page = 0, at = 0, step = 0, held = 0;
        sscanf(line, "%d %d %d %d", &page, &at, &step, &held);
        cfg_init();   // the launcher and a running game write the file too
        if (step && (page < 0 || page >= MENU_PAGES || at < 0 || at >= menu_page_rows(page, rows, cap, 0, 0, 0))) step = 0;
        const char *key = step ? rows[at].key : "";
        if (gpus.joinable() && (*cfg_value("TB_GPU_INDEX") || !strcmp(key, "TB_GPU_INDEX") || !strcmp(key, "TB_UPSCALING") ||
                                !strcmp(key, "TB_FRAME_GENERATION"))) gpus.join();
        if (step) menu_page_rows(page, rows, cap, at, step, held), opt_save_tick(1);
        putchar(cfg_last_save_ok() ? '1' : '0');
        for (int p = 0; p < MENU_PAGES; p++) {
            printf("%s\x1f\x1e", menu_page_name(p));
            for (int i = 0, n = menu_page_rows(p, rows, cap, 0, 0, 0); i < n; i++)
                printf("%s\x1f%s\x1f%s\x1f%s\x1f%d\x1f\x1e", rows[i].key, rows[i].label, rows[i].value, rows[i].desc, rows[i].off);
            putchar(0x1d);
        }
        putchar(0);
        fflush(stdout);
    }
    if (gpus.joinable()) gpus.join();
    return 0;
}

static std::atomic<int> g_tab;               // the tab shown
static int g_tab_request = -1;  // select this tab at the next layout; -1 none
static int g_focus_page = -1;   // this tab's first row takes the cursor once it is shown; -1 none

static std::atomic<int> g_levels_asked;   // the next frame shows the Levels tab
extern "C" int menu_levels_active(void) { return g_levels_asked.load() || g_tab.load() == TAB_LEVELS; }
extern "C" void menu_levels(void) {
    if (g_failed_flag()) return;
    bool close = menu_is_open() && g_tab == TAB_LEVELS;
    if (!close) g_levels_asked.store(1);
    set_open(!close);
}

// ---- Mods: the mods folder (mods.c) with switches and the load order. The folder was read at start; the rows
// change the order and switches for the next start.
static void tab_mods(float scale) {
    opt_begin("##mods", scale);
    opt_group(UI_MENU_MODS_INSTALLED);
    int n = mods_count();
    if (!n) opt_text(UI_MENU_MODS_NONE);
    const char *after = mods_changed() ? menu_text(UI_MENU_AFTER_RESTART) : nullptr;
    for (int i = 0; i < n; i++) {
        const ModInfo *m = mods_at(i);
        char id[32], desc[1536];
        snprintf(id, sizeof id, "##mod%d", i);
        char over[512] = "", other[512] = "";
        if (m->overridden) snprintf(over, sizeof over, menu_text(UI_MENU_MODS_OVERRIDDEN), m->overridden, m->overridden_by);
        if (m->other_version) snprintf(other, sizeof other, menu_text(UI_MENU_MODS_OTHER_VERSION), m->other_version);
        char cheat[256] = "";
        if (m->kind & MOD_CHEATS) {   // its cheats as read at start, or the file they come from
            int count = 0;
            for (int j = 0; j < cheats_count(); j++)
                count += !strcmp(cheats_info(j)->mod, m->name) && cheats_info(j)->kind != CHEAT_HEADING;
            if (count) snprintf(cheat, sizeof cheat, menu_text(UI_MENU_MODS_CHEATS), count);
            else snprintf(cheat, sizeof cheat, menu_text(UI_MENU_MODS_CHEATS_FILE), cheats_file());
        }
        char code[512] = "", problem[512] = "";
        if (m->nsets && m->overrides[0])
            snprintf(code, sizeof code, menu_text(UI_MENU_MODS_REPLACES_BUILTIN), m->nsets, m->overrides);
        else if (m->nsets)
            snprintf(code, sizeof code, menu_text(UI_MENU_MODS_EXEFS_ON), m->nsets);
        switch (m->problem) {
        case MOD_EMPTY: snprintf(problem, sizeof problem, "%s", menu_text(UI_MENU_MODS_EMPTY)); break;
        case MOD_PLUGIN: snprintf(problem, sizeof problem, "%s", menu_text(UI_MENU_MODS_SUBSDK)); break;
        case MOD_EXEFS_LATER: snprintf(problem, sizeof problem, "%s", menu_text(UI_MENU_MODS_EXEFS_LATER)); break;
        case MOD_EXEFS_UNSUPPORTED:
            snprintf(problem, sizeof problem, menu_text(UI_MENU_MODS_EXEFS_UNSUPPORTED), m->note);
            break;
        case MOD_EXEFS_OTHER: snprintf(problem, sizeof problem, "%s", menu_text(UI_MENU_MODS_EXEFS_OTHER)); break;
        case MOD_BAD_NAME: snprintf(problem, sizeof problem, "%s", menu_text(UI_MENU_MODS_BAD_NAME)); break;
        default: break;
        }
        int k = snprintf(desc, sizeof desc, menu_text(UI_MENU_MODS_ROW_DESC), m->replaced, m->added);
        const char *parts[] = {over, other, cheat, code, problem, menu_text(UI_MENU_MODS_MOVE_HINT)};
        for (const char *part : parts)
            if (*part && k >= 0 && k < (int)sizeof desc) k += snprintf(desc + k, sizeof desc - k, "\n\n%s", part);
        const char *note = m->enabled && m->problem != MOD_OK ? menu_text(UI_MENU_MODS_UNUSED) : after;
        int s = opt_text_row(id, m->name, menu_text(m->enabled ? UI_MENU_ON : UI_MENU_OFF), note, desc, true);
        if (s == 2 || s == -1 || s == 1) {
            mods_set_enabled(i, !m->enabled);
            opt_save_soon();
        } else if ((s == 3 && i > 0) || (s == 4 && i + 1 < n)) {
            int to = s == 3 ? i - 1 : i + 1;
            mods_move(i, to - i);
            snprintf(id, sizeof id, "##mod%d", to);
            opt_focus_key(id);   // the cursor follows the mod
            opt_save_soon();
        }
    }
    restart_row(cheats_rebuild_pending(), UI_MENU_CHEATS_REBUILD_DESC, UI_MENU_CHEATS_REBUILD, true);
    static uint64_t open_failed;   // plat_now_ns until which the button says it failed
    if (opt_button("##mods_open", UI_MENU_MODS_OPEN, UI_MENU_MODS_OPEN_DESC,
                   plat_now_ns() < open_failed ? menu_text(UI_MENU_ACTION_FAILED) : "")) {
        bool ok = mods_dir()[0] != 0;
        if (ok) plat_file_mkdir_p(mods_dir());
        if (!ok || !plat_open_folder(mods_dir())) open_failed = plat_now_ns() + 3000000000ull;
    }
    opt_end();
    restart_confirm();
}

// ---- Levels (levels.c): the chapters, then the levels of the one chosen; B goes back to the chapters first.
static int g_chapter = -1;   // the first level of the chapter shown, -1 the chapters

static void level_restart(const char *unit, const char *row) {
    restart_asked = true;
    restart_rebuild = false;
    restart_level = unit;
    snprintf(restart_from, sizeof restart_from, "%s", row);
}

static void tab_levels(float scale) {
    static bool ready;   // there is a save to start from
    char id[32], desc[1024];
    int n = levels_count();
    if (!ready) ready = fs_level_ready() != 0;
    opt_begin("##levels", scale);
    if (!n || !ready) {
        opt_text(n ? UI_MENU_LEVELS_NO_SAVE : UI_MENU_LEVELS_NONE);
    } else if (g_chapter < 0) {
        opt_text(UI_MENU_LEVELS_INTRO);
        if (level_requested() && opt_button("##level_mine", UI_MENU_LEVELS_MINE, UI_MENU_LEVELS_MINE_DESC))
            level_restart("", "##level_mine");
        for (int i = 0; i < n; i++) {
            if (i && !strcmp(levels_at(i)->chapter, levels_at(i - 1)->chapter)) continue;
            snprintf(id, sizeof id, "##chapter%d", i);
            if (opt_text_row(id, levels_at(i)->chapter, "", nullptr, menu_text(UI_MENU_LEVELS_CHAPTER_DESC), false) != 2)
                continue;
            g_chapter = i;
            snprintf(id, sizeof id, "##level%d", i);
            opt_focus_key(id);
        }
    } else {
        bool back = opt_button("##level_back", UI_MENU_LEVELS_BACK, UI_MENU_LEVELS_BACK_DESC) ||
                    (!g_modal && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                                  ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)));
        opt_group_text(levels_at(g_chapter)->chapter);
        for (int i = g_chapter; i < n && !strcmp(levels_at(i)->chapter, levels_at(g_chapter)->chapter); i++) {
            const Level *l = levels_at(i);
            snprintf(id, sizeof id, "##level%d", i);
            snprintf(desc, sizeof desc, menu_text(UI_MENU_LEVELS_ROW_DESC), l->unit);
            if (opt_text_row(id, l->label, "", nullptr, desc, false) == 2) level_restart(l->unit, id);
        }
        if (back) {
            snprintf(id, sizeof id, "##chapter%d", g_chapter);
            opt_focus_key(id);
            g_chapter = -1;
        }
    }
    opt_end();
    restart_confirm();
}

// ---- the window: title, tabs (L / R or Q / E switch), the page, and the bottom row with "Continue" and "Quit game".
// B on the gamepad and Esc close it.
static void layout_menu(uint32_t w, uint32_t h, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), ImVec2((float)w, (float)h), IM_COL32(0, 0, 0, 120));
    float ww = fminf(w * 0.88f, 1400 * scale), wh = fminf(h * 0.86f, 820 * scale);
    ImGui::SetNextWindowPos(ImVec2(w * 0.5f, h * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(ww, wh), ImGuiCond_Always);
    ImGui::Begin("##menu", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                        ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "%s", menu_text(UI_MENU_TITLE));
    // the port version and the game update, right-aligned on the title line: what a bug report needs first
    char game[16], version[96];
    snprintf(game, sizeof game, "%d.%d.%d", rt_game_version / 100, rt_game_version / 10 % 10, rt_game_version % 10);
    snprintf(version, sizeof version, menu_text(UI_MENU_VERSION), rt_port_version, game);
    ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - ImGui::CalcTextSize(version).x);
    ImGui::TextDisabled("%s", version);

    int step = g_modal || binds_modal()                                                                  ? 0
             : ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
             : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1
                                                                                                         : 0;
    if (step) g_tab_request = (g_tab + step + TAB_COUNT) % TAB_COUNT;
    if (g_tab_request >= 0) g_focus_page = g_tab_request;   // the new page's first row takes the cursor

    // frames "Play" takes the cursor for: the launcher opens with it there (some frames, as ImGui puts it on the first row
    // of a new window by itself) and B brings it back
    static int to_play = menu_launcher ? 5 : 0;
    bool in_chapter = g_tab == TAB_LEVELS && g_chapter >= 0;   // this frame's B goes back to the chapters
    const ImGuiStyle &st = ImGui::GetStyle();
    float bottom = ImGui::GetFrameHeight() + st.ItemSpacing.y * 2;
    if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTabListScrollingButtons)) {
        for (int k = 0; k < TAB_COUNT; k++) {
            char label[128];
            snprintf(label, sizeof label, "  %s  ###tab%d", menu_text(kTabNames[k]), k);   // the id stays per language
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);   // the tabs answer L/R (Q/E) and the mouse, never the D-pad
            const bool open = ImGui::BeginTabItem(label, nullptr, g_tab_request == k ? ImGuiTabItemFlags_SetSelected : 0);
            ImGui::PopItemFlag();
            if (!open) continue;
            g_tab = k;
            if (g_focus_page == k) {
                if (!to_play) opt_focus_first();
                g_focus_page = -1;
            }
            ImGui::Spacing();
            // the page's rows are a NavFlattened child of this window itself: ImGui clips the items of a direct child
            // only, so behind a second child level the rows scrolled out above the tabs won D-pad moves from the
            // buttons and the tabs (up from "Continue" went to the tabs, down from the tabs to "Continue")
            opt_reserve_bottom(bottom);
            switch (k) {
            case TAB_SCREEN: tab_screen(scale); break;
            case TAB_GAME: tab_game(scale); break;
            case TAB_MODS: tab_mods(scale); break;
            case TAB_SOUND: tab_sound(scale); break;
            case TAB_CONTROLS: tab_controls(scale); break;
            case TAB_MENU: tab_menu(scale); break;
            case TAB_LEVELS: tab_levels(scale); break;
            }
            ImGui::EndTabItem();
        }
        g_tab_request = -1;
        ImGui::EndTabBar();
    }

    // bottom row: the save status on the left, the two buttons on the right
    ImGui::Spacing();
    float y = ImGui::GetCursorPosY();
    if (!cfg_last_save_ok()) {   // stays until a save succeeds; the settings hold for the session
        ImGui::SetCursorPosY(y + st.FramePadding.y);
        ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.35f, 1), "%s", menu_text(UI_MENU_SAVE_FAILED));
    }
    const char *cont = menu_text(menu_launcher ? UI_MENU_PLAY : UI_MENU_CONTINUE), *quit = menu_text(UI_MENU_QUIT);
    float bw = fmaxf(ImGui::CalcTextSize(cont).x, ImGui::CalcTextSize(quit).x) + st.FramePadding.x * 4;
    ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - st.WindowPadding.x - bw * 2 - st.ItemSpacing.x, y));
    bool play = ImGui::Button(cont, ImVec2(bw, 0));
    if (to_play) {
        ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
        ImGui::SetNavCursorVisible(true);
        to_play--;
    }
    if (play) {
        if (!menu_launcher) set_open(0);
        else if (cfg_save()) plat_setenv("TB_LAUNCHED", "1"), gfx_window_request_restart();
    }
    ImGui::SameLine();
    if (ImGui::Button(quit, ImVec2(bw, 0))) gfx_window_request_close();
    bool was_modal = g_modal || binds_modal();
    // a tab without "Restart now"
    if (restart_frame != ImGui::GetFrameCount()) g_modal = false;
    if (!was_modal && !in_chapter && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))) {
        if (menu_launcher) to_play = 1;
        else set_open(0);
    }
    ImGui::End();
}

// The boot's compile screen, in the launcher's look (launcher/launcher.cpp), in its 1280x720 units.
static void layout_prepare(uint32_t w, uint32_t h, bool open) {
    const float S = fminf((float)w / 1280, (float)h / 720), ox = ((float)w - 1280 * S) / 2, oy = ((float)h - 720 * S) / 2;
    const float W = (float)w, H = (float)h;
    const ImU32 white = IM_COL32(255, 255, 255, 255), navy = IM_COL32(11, 31, 92, 255), yellow = IM_COL32(255, 210, 0, 255),
                deep = IM_COL32(6, 42, 120, 255), card = IM_COL32(7, 26, 82, 255), pale = IM_COL32(201, 214, 245, 255);
    ImDrawList *dl = ImGui::GetBackgroundDrawList();
    auto P = [&](float x, float y) { return ImVec2(ox + x * S, oy + y * S); };
    auto band = [&](float y, float height, float rise, ImU32 c) {   // across the window, its right end `rise` higher
        float a = oy + y * S, b = a - rise * S, d = height * S;
        dl->AddQuadFilled(ImVec2(0, a), ImVec2(W, b), ImVec2(W, b + d), ImVec2(0, a + d), c);
    };
    auto slant = [&](float x, float y, float bw, float bh, float k, ImU32 c) {
        dl->AddQuadFilled(P(x + k, y), P(x + bw + k, y), P(x + bw - k, y + bh), P(x - k, y + bh), c);
    };
    auto text = [&](ImFont *f, float px, float x, float y, ImU32 c, const char *s, float wrap = 0) {
        dl->AddText(f, px * S, P(x, y), c, s, NULL, wrap * S);
    };
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(0, 81, 181, 255));
    band(270, 150, 225, IM_COL32(10, 95, 204, 255));
    band(640, 110, 225, IM_COL32(0, 68, 158, 255));

    ImFont *body = ImGui::GetFont();
    const char *title = menu_text(gfx_warm.made ? UI_MENU_SHADERS_TITLE : UI_MENU_SHADERS_LOADING);
    ImFont *tf = g_title;
    for (const char *p = title; *p; p++)
        if ((uint8_t)*p >= 0x80) tf = NULL;   // the logo font has no other script
    if (!tf) tf = body;
    const float tw = tf->CalcTextSizeA(60 * S, FLT_MAX, 0, title).x / S, end = 64 + tw + 70;
    for (int i = 0; i < 2; i++) {             // the title's yellow slab, off the top left, over its shadow
        float d = i ? 0.f : 12.f;
        dl->AddQuadFilled(ImVec2(0, 0), P(end - 10, -oy / S), P(end, 112 + d), ImVec2(0, oy + (154 + d) * S), i ? yellow : deep);
    }
    text(tf, 60, 67, 45, IM_COL32(240, 168, 0, 255), title);
    text(tf, 60, 64, 42, navy, title);

    const int step = gfx_warm.step;
    const int total = (int)gfx_warm.total, done = (int)gfx_warm.done;
    static float part;   // of both steps together: it never goes back (one screen a run)
    if (step && total > 0) part = fmaxf(part, (step == 1 ? 0 : 0.8f) + (step == 1 ? 0.8f : 0.2f) * fminf((float)done / (float)total, 1));
    char b[160];
    snprintf(b, sizeof b, "%d%%", (int)(part * 100));
    ImFont *ff = g_figures ? g_figures : body;
    text(ff, 160, 72, 218, deep, b), text(ff, 160, 64, 210, white, b);

    // the time left, from the pace since the screen opened
    static uint64_t t0;
    static int from, of;
    if (!t0 || of != step) t0 = plat_now_ns(), from = done, of = step;
    const double sec = (double)(plat_now_ns() - t0) / 1e9;
    if (step) {
        snprintf(b, sizeof b, menu_text(step == 2 ? UI_MENU_SHADERS_PIPES : UI_MENU_SHADERS_COUNT), done, total);
        text(body, 24, 600, 250, white, b);
        if (step == 1 && open && sec > 10 && done > from + 20) {
            snprintf(b, sizeof b, menu_text(UI_MENU_SHADERS_ETA), (int)(sec * (total - done) / (done - from) / 60) + 1);
            text(body, 20, 600, 284, pale, b);
        }
    }
    if (gfx_warm.made) text(body, 18, 600, 330, pale, menu_text(UI_MENU_SHADERS_DESC), 600);

    slant(69, 447, 1142, 50, 6.2f, white);    // the bar: a white edge, a navy track, yellow
    slant(72, 450, 1136, 44, 5.5f, card);
    if (part > 0) slant(72, 450, fmaxf(12, 1136 * part), 44, 5.5f, yellow);

    if (!open || gfx_warm.skip || step == 2) {   // the pipelines take seconds and are always waited for
        text(body, 22, 72, 560, white, menu_text(UI_MENU_SHADERS_ENDING));
        return;
    }
    text(body, 18, 72, 536, pale, menu_text(UI_MENU_SHADERS_NOTE), 760);
    // the one button: it has the cursor from the first frame on; A, Enter, a click, or B and Esc use it
    const char *play = menu_text(UI_MENU_SHADERS_PLAY);
    const float bw = body->CalcTextSizeA(24 * S, FLT_MAX, 0, play).x / S + 80, bx = 1200 - bw;
    slant(bx + 8, 548, bw, 60, 6.4f, deep);
    slant(bx - 5, 535, bw + 10, 70, 7.5f, yellow), slant(bx, 540, bw, 60, 6.4f, white);   // yellow: the focus frame
    dl->AddTriangleFilled(P(bx + 24, 560), P(bx + 38, 570), P(bx + 24, 580), IM_COL32(0, 81, 181, 255));
    text(body, 24, bx + 54, 558, navy, play);
    ImGui::SetNextWindowPos(P(bx, 540));
    ImGui::SetNextWindowSize(ImVec2(bw * S, 60 * S));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleColor(ImGuiCol_NavCursor, 0);   // its frame is not slanted
    ImGui::Begin("##prepare", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground |
                                           ImGuiWindowFlags_NoSavedSettings);
    if (ImGui::InvisibleButton("##play", ImVec2(bw * S, 60 * S), ImGuiButtonFlags_EnableNav)) set_open(0);
    ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
    ImGui::SetNavCursorVisible(true);
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) set_open(0);   // Esc: the window thread closes the menu
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
}


// ---- the performance overlay (TB_PERF_OVERLAY), in the top right corner. "fps": the frame rate over the presents of
// the last half second; with frame generation (vk_dlssg.c) that of the pictures shown, its frames among them, then the
// game's own and the multiplier, "120 fps (60 x2 FG)". "full": a panel of perfmon.c's numbers, in the style of SavageWindRecomp's perf_overlay_draw
// (menu.mm): the machine's load and temperatures, the frame rate and frame times with a graph, the render thread's waits.
// Off, it costs a cfg_version load per present.
static unsigned g_perf_ver = ~0u;
static int g_perf_mode;                  // 0 off, 1 fps, 2 full
static std::atomic<int> g_perf_save;     // F10 changed the mode: tacticbunnies.ini is written on the present thread
static uint64_t g_perf_last_ns, g_perf_win_ns, g_perf_max_ns;
static int g_perf_frames;
// The same window over the game's own frames (MenuTarget.fg_more leaves frame generation's pictures out), measured
// from one of them to the next so that their count over it is exact
static uint64_t g_perf_glast_ns, g_perf_gwin_ns;
static int g_perf_gframes;
static float g_perf_shown_fps;   // pictures shown per second over the last window
static int g_perf_fg_mult;       // frame generation's multiplier while its pictures were among them (2..6), else 0
static char g_perf_text[96];

static int perf_mode_of(const char *s) { return !strcmp(s, "full") ? 2 : !strcmp(s, "fps") ? 1 : 0; }

extern "C" void menu_perf_cycle(void) {
    static const char *const modes[] = {"off", "fps", "full"};
    cfg_set("TB_PERF_OVERLAY", modes[(perf_mode_of(cfg_value("TB_PERF_OVERLAY")) + 1) % 3]);
    g_perf_save.store(1);
}

// The device the game renders on, for perfmon's GPU counters (by LUID), NVML (by name) and ADL (by PCI bus, else
// name); once, before full mode.
static void perf_gpu_once(const MenuTarget *t) {
    static bool done;
    if (done) return;
    done = true;
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(t->phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = (VkExtensionProperties *)calloc(ne ? ne : 1, sizeof *ep);
    bool has_bus = false;
    if (ep && vkEnumerateDeviceExtensionProperties(t->phys, NULL, &ne, ep) >= 0)
        for (uint32_t i = 0; i < ne && !has_bus; i++) has_bus = !strcmp(ep[i].extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME);
    free(ep);
    VkPhysicalDevicePCIBusInfoPropertiesEXT bus = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT};
    VkPhysicalDeviceIDProperties id = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES, has_bus ? &bus : nullptr};
    VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
    vkGetPhysicalDeviceProperties2(t->phys, &p2);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(t->phys, &mp);
    uint64_t vram = 0;
    for (uint32_t h = 0; h < mp.memoryHeapCount; h++)
        if (mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) vram += mp.memoryHeaps[h].size;
    perfmon_set_gpu(p2.properties.deviceName, id.deviceLUIDValid ? id.deviceLUID : NULL, has_bus ? (int)bus.pciBus : -1,
                    (float)(vram >> 20), p2.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
}

static void perf_tick(uint64_t now, const MenuTarget *t) {
    if (cfg_version() != g_perf_ver) {
        g_perf_ver = cfg_version();
        int m = perf_mode_of(cfg_value("TB_PERF_OVERLAY"));
        if (m != g_perf_mode) {
            g_perf_last_ns = 0, g_perf_text[0] = 0;
            if (m == 2) perf_gpu_once(t);
            perfmon_mode(m);
        }
        g_perf_mode = m;
    }
    if (!g_perf_mode) return;
    uint64_t d = now - g_perf_last_ns;
    if (!g_perf_last_ns || d > 2000000000ull) {   // first frame, or a stall the window should not average in
        g_perf_win_ns = g_perf_max_ns = g_perf_gwin_ns = g_perf_glast_ns = 0;
        g_perf_frames = g_perf_gframes = 0;
        g_perf_shown_fps = 0, g_perf_fg_mult = 0;
    } else {
        g_perf_win_ns += d;
        g_perf_frames++;
        if (d > g_perf_max_ns) g_perf_max_ns = d;
    }
    if (!t->fg_more) {
        if (g_perf_glast_ns) g_perf_gwin_ns += now - g_perf_glast_ns, g_perf_gframes++;
        g_perf_glast_ns = now;
    }
    if (g_perf_win_ns >= 500000000ull) {
        double shown = g_perf_frames * 1e9 / g_perf_win_ns;
        const char *fg = g_perf_gframes < g_perf_frames && g_perf_gwin_ns ? vk_dlssg_running() : nullptr;
        g_perf_fg_mult = fg ? atoi(fg) : 0;   // "2x" .. "6x"
        g_perf_shown_fps = (float)shown;
        if (g_perf_fg_mult)   // "120 fps (60 x2 FG)": the pictures shown, then the game's own frames
            snprintf(g_perf_text, sizeof g_perf_text, menu_text(UI_PERF_LINE_FPS_FG), shown,
                     g_perf_gframes * 1e9 / g_perf_gwin_ns, g_perf_fg_mult);
        else
            snprintf(g_perf_text, sizeof g_perf_text, menu_text(UI_PERF_LINE_FPS), shown);
        g_perf_win_ns = g_perf_max_ns = g_perf_gwin_ns = 0;
        g_perf_frames = g_perf_gframes = 0;
    }
    g_perf_last_ns = now;
}

// The panel keeps its width while the numbers change: every column is as wide as the widest text it can show, measured
// on samples of 8s (Roboto's digits share one width), and the numbers are right-aligned in it.
struct PerfCol { UiTextId fmt; float sample; };

static float perf_text_w(UiTextId fmt, float v) {
    char b[64];
    snprintf(b, sizeof b, menu_text(fmt), v);
    return ImGui::CalcTextSize(b).x;
}

// A fixed column as wide as the widest of the formats (with their samples) and labels given.
static void perf_column(const char *id, const PerfCol *cols, int n, const UiTextId *labels = nullptr, int nl = 0) {
    float w = ImGui::CalcTextSize(menu_text(UI_MENU_OV_NONE)).x;
    for (int i = 0; i < n; i++) w = fmaxf(w, perf_text_w(cols[i].fmt, cols[i].sample));
    for (int i = 0; i < nl; i++) w = fmaxf(w, ImGui::CalcTextSize(menu_text(labels[i])).x);
    ImGui::TableSetupColumn(id, ImGuiTableColumnFlags_WidthFixed, w);
}

static void perf_right(const char *s, bool dim) {
    float pad = ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(s).x;
    if (pad > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + pad);
    if (dim) ImGui::TextDisabled("%s", s);
    else ImGui::TextUnformatted(s);
}

// One cell of the full panel's table: fmt (a catalog format, one number) with v, or "-" when the machine gives none.
static void perf_cell(UiTextId fmt, float v) {
    ImGui::TableNextColumn();
    if (v < 0) return perf_right(menu_text(UI_MENU_OV_NONE), true);
    char b[64];
    snprintf(b, sizeof b, menu_text(fmt), v);
    perf_right(b, false);
}

static void perf_label(UiTextId label, const ImVec4 &c) {
    ImGui::TableNextColumn();
    ImGui::TextColored(c, "%s", menu_text(label));
}

static float perf_gb(float mb) { return mb < 0 ? -1 : mb / 1024; }


// The picture lines: the window, the game image the present shows and the 3D scene it holds (resolution.c), the
// temporal AA that resolved the scene (vk_dlaa.c) and how the present scales the image to the window (gfx_present.c,
// the last present), the frame limit and the presentation mode in use.
static void perf_picture(const MenuTarget *t, const ImVec4 &c, const PerfStats &s) {
    unsigned out[2], scene[2];
    res_sizes(out, scene);
    res_game_size(out);     // the res / res1062 sets: the game resolution
    res_scene_size(scene);  // the scene in it: smaller while an upscaling mode reduced it (resolution.c)
    unsigned rw = scene[0], rh = scene[1];
    char v[7][64];
    snprintf(v[0], sizeof v[0], menu_text(UI_MENU_OV_FMT_SIZE), t->width, t->height);
    snprintf(v[1], sizeof v[1], menu_text(UI_MENU_OV_FMT_SIZE), (unsigned)t->image_w, (unsigned)t->image_h);
    snprintf(v[2], sizeof v[2], menu_text(UI_MENU_OV_FMT_SCENE), rw, rh, rw * 100.0 / out[0]);
    if (t->scaler == 4) {   // the upscaled scene was sharpened before the HUD, the present copies it
        int s = cfg_int("TB_SHARPNESS");
        snprintf(v[3], sizeof v[3], menu_text(UI_MENU_OV_FMT_PRESHARP), s < 0 ? 0 : s > 100 ? 100 : s);
    } else if (t->scaler >= 2) {
        int s = cfg_int("TB_SHARPNESS");
        snprintf(v[3], sizeof v[3], menu_text(t->scaler == 3 ? UI_MENU_OV_FMT_AREA : UI_MENU_OV_FMT_FSR),
                 s < 0 ? 0 : s > 100 ? 100 : s);
    } else {
        snprintf(v[3], sizeof v[3], "%s", menu_text(t->scaler ? UI_MENU_OV_SCALE_BILINEAR : UI_MENU_OV_SCALE_NONE));
    }
    // the temporal AA that resolved the scene in the last frames, ahead of the present's scaling (vk_dlaa.c)
    if (const char *taa = vk_dlaa_running()) {
        char sc[64];
        snprintf(sc, sizeof sc, "%s", v[3]);
        snprintf(v[3], sizeof v[3], "%s + %s", taa, sc);
    }
    double hz = frame_step_limit_hz();
    snprintf(v[4], sizeof v[4], "%s", menu_text(UI_MENU_OV_NONE));
    if (hz > 0) snprintf(v[4], sizeof v[4], menu_text(UI_MENU_OV_FPS), hz);
    const char *pm = present_name(gfx_window_present_mode());
    snprintf(v[5], sizeof v[5], "%s", pm ? pm : menu_text(UI_MENU_OV_NONE));
    // the low latency back end that runs (vk_lowlat.c): NVIDIA Reflex also when frame generation alone turned it on
    static const char *const ll[] = {nullptr, "NVIDIA Reflex", "AMD Anti-Lag 2", nullptr};
    int lb = vk_lowlat_backend();
    snprintf(v[6], sizeof v[6], "%s",
             lb > 0 && lb < 3 ? ll[lb] : menu_text(lb == 3 ? UI_MENU_LOW_LATENCY_BUILTIN : UI_MENU_LOW_LATENCY_OFF));
    static const UiTextId labels[8] = {UI_MENU_OV_WINDOW,  UI_MENU_OV_OUTPUT,  UI_MENU_OV_SCENE,   UI_MENU_OV_SCALING,
                                       UI_MENU_OV_LIMIT,   UI_MENU_OV_PRESENT, UI_MENU_LOW_LATENCY, UI_MENU_OV_TEX};
    if (!ImGui::BeginTable("##perfp", 2, ImGuiTableFlags_SizingFixedFit)) return;
    float vw = 0;
    for (auto &line : v) vw = fmaxf(vw, ImGui::CalcTextSize(line).x);
    vw = fmaxf(vw, ImGui::CalcTextSize(s.tex_mode).x);
    ImGui::TableSetupColumn("##p0", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("##p1", ImGuiTableColumnFlags_WidthFixed, vw);
    for (int i = 0; i < 8; i++) {
        perf_label(labels[i], c);
        ImGui::TableNextColumn();
        perf_right(i == 7 ? s.tex_mode : v[i], false);
    }
    ImGui::EndTable();
}

static void perf_full_draw(const MenuTarget *t, float scale) {
    float w = (float)t->width;
    PerfStats s;
    perfmon_snapshot(&s);
    ImGui::SetNextWindowPos(ImVec2(w - 12 * scale, 12 * scale), ImGuiCond_Always, ImVec2(1, 0));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##perf", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    // under the menu while it is open (the settings stay readable), else over everything
    if (g_open.load(std::memory_order_relaxed)) ImGui::BringWindowToDisplayBack(ImGui::GetCurrentWindow());
    else ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    ImGui::SetWindowFontScale(0.72f);
    const ImVec4 gpu_c(0.55f, 0.83f, 0.31f, 1), cpu_c(0.18f, 0.59f, 0.80f, 1), ram_c(0.80f, 0.45f, 0.70f, 1),
        fps_c(0.95f, 0.95f, 0.95f, 1), wait_c(0.93f, 0.76f, 0.33f, 1), pic_c(0.62f, 0.70f, 0.95f, 1);
    if (ImGui::BeginTable("##perft", 4, ImGuiTableFlags_SizingFixedFit)) {
        static const UiTextId labels[] = {UI_MENU_OV_GPU, UI_MENU_OV_VRAM, UI_MENU_OV_CPU, UI_MENU_OV_RAM};
        static const PerfCol c0[] = {{UI_MENU_OV_FPS, 888}};
        static const PerfCol c1[] = {{UI_MENU_OV_FMT_PCT, 100}, {UI_MENU_OV_FMT_GB, 888.8f}, {UI_MENU_OV_FRAME_MS, 888.8f}};
        static const PerfCol c2[] = {{UI_MENU_OV_FMT_TEMP, 188}, {UI_MENU_OV_FMT_GB_OF, 888.8f}, {UI_MENU_OV_MAX_MS, 8888.8f}};
        static const PerfCol c3[] = {{UI_MENU_OV_FMT_POWER, 888}, {UI_MENU_OV_FMT_MHZ, 8888}, {UI_MENU_OV_GAME_PCT, 100},
                                     {UI_MENU_OV_GAME_GB, 888.8f}};
        perf_column("##c0", c0, 1, labels, 4);
        perf_column("##c1", c1, 3);
        perf_column("##c2", c2, 3);
        perf_column("##c3", c3, 4);
        perf_label(UI_MENU_OV_GPU, gpu_c);
        perf_cell(UI_MENU_OV_FMT_PCT, s.gpu_pct);
        perf_cell(UI_MENU_OV_FMT_TEMP, s.gpu_temp_c);
        perf_cell(UI_MENU_OV_FMT_POWER, s.gpu_power_w);
        perf_label(UI_MENU_OV_VRAM, gpu_c);
        perf_cell(UI_MENU_OV_FMT_GB, perf_gb(s.vram_used_mb));
        perf_cell(UI_MENU_OV_FMT_GB_OF, perf_gb(s.vram_total_mb));
        perf_cell(UI_MENU_OV_FMT_MHZ, s.gpu_clock_mhz);
        perf_label(UI_MENU_OV_CPU, cpu_c);
        perf_cell(UI_MENU_OV_FMT_PCT, s.cpu_total_pct);
        perf_cell(UI_MENU_OV_FMT_TEMP, s.cpu_temp_c);
        perf_cell(UI_MENU_OV_GAME_PCT, s.cpu_game_pct);
        perf_label(UI_MENU_OV_RAM, ram_c);
        perf_cell(UI_MENU_OV_FMT_GB, perf_gb(s.ram_used_mb));
        perf_cell(UI_MENU_OV_FMT_GB_OF, perf_gb(s.ram_total_mb));
        perf_cell(UI_MENU_OV_GAME_GB, perf_gb(s.ram_game_mb));
        // The frame row: no label, the rate in its place. With frame generation (vk_dlssg.c) the rate is that of the
        // pictures shown, and the row's last cell, else empty, holds the game's own rate and the multiplier, so the
        // panel gets no wider; the frame times stay the game's.
        ImGui::TableNextColumn();
        char b[64];
        snprintf(b, sizeof b, menu_text(UI_MENU_OV_FPS), g_perf_fg_mult ? g_perf_shown_fps : s.fps);
        ImGui::TextColored(fps_c, "%s", b);
        perf_cell(UI_MENU_OV_FRAME_MS, s.frame_ms_avg);
        perf_cell(UI_MENU_OV_MAX_MS, s.frame_ms_max);
        if (g_perf_fg_mult) {
            ImGui::TableNextColumn();
            snprintf(b, sizeof b, "(%.0f x%d FG)", s.fps, g_perf_fg_mult);
            perf_right(b, false);
        }
        ImGui::EndTable();
    }
    float top = s.frame_ms_max > 50 ? s.frame_ms_max : 50;
    // as wide as the panel the tables size; the plot does not count toward that width, so the panel can still shrink
    ImGuiWindow *win = ImGui::GetCurrentWindow();
    float max_x = win->DC.CursorMaxPos.x;
    ImGui::PlotLines("##ft", s.frame_ms, PERF_HISTORY, 0, nullptr, 0, top, ImVec2(-FLT_MIN, 48 * scale));
    win->DC.CursorMaxPos.x = max_x;
    // per frame, averaged over the last half second; the labels' column stretches, so the numbers end at the panel's
    // right edge, and the table still asks for no more than its widest label and number
    if (ImGui::BeginTable("##perfw", 2, ImGuiTableFlags_SizingFixedFit)) {
        static const PerfCol c1[] = {{UI_MENU_OV_FMT_MS, 888.88f}, {UI_MENU_OV_PER_FRAME, 888.8f}};
        ImGui::TableSetupColumn("##w0", ImGuiTableColumnFlags_WidthStretch);
        perf_column("##w1", c1, 2);
        perf_label(UI_MENU_OV_REPLAY, wait_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.replay_ms);
        perf_label(UI_MENU_OV_GPU_TIME, wait_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.gpu_ms);
        perf_label(UI_MENU_OV_PIPE_WAIT, wait_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.pipe_wait_ms);
        perf_label(UI_MENU_OV_SHADER_WAIT, wait_c);
        perf_cell(UI_MENU_OV_FMT_MS, s.xlate_ms);
        perf_label(UI_MENU_OV_TEX_UPLOADS, wait_c);
        perf_cell(UI_MENU_OV_PER_FRAME, s.tex_uploads);
        ImGui::EndTable();
    }
    perf_picture(t, pic_c, s);
    if (s.gpu_name[0]) ImGui::TextDisabled("%s", s.gpu_name);
    if (s.cpu_name[0]) ImGui::TextDisabled("%s", s.cpu_name);
    if (s.os_name[0]) ImGui::TextDisabled("%s: %s", menu_text(UI_MENU_OV_OS), s.os_name);
    ImGui::End();
}

// The level selector's status line (levels.c): at the top centre, over the game and the menu.
static void level_note_draw(const MenuTarget *t, float scale) {
    const char *s = level_pending() ? menu_text(UI_MENU_LEVELS_WAIT) :
                    level_stopped() ? menu_text(UI_MENU_LEVELS_STOP) : NULL;
    if (!s) return;
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    ImVec2 sz = ImGui::CalcTextSize(s);
    float pad = 8 * scale;
    ImVec2 p(((float)t->width - sz.x) * 0.5f - pad, 24 * scale);
    dl->AddRectFilled(p, ImVec2(p.x + sz.x + pad * 2, p.y + sz.y + pad * 2), IM_COL32(0, 0, 0, 170), 4 * scale);
    dl->AddText(ImVec2(p.x + pad, p.y + pad), IM_COL32(255, 255, 255, 240), s);
}

static void perf_draw(const MenuTarget *t, float scale) {
    if (g_perf_mode == 2) return perf_full_draw(t, scale);
    float w = (float)t->width;
    if (!g_perf_mode || !g_perf_text[0]) return;
    // with the menu open: under its window, over the dimming layout_menu drew before
    ImDrawList *dl = g_open.load(std::memory_order_relaxed) ? ImGui::GetBackgroundDrawList() : ImGui::GetForegroundDrawList();
    ImVec2 sz = ImGui::CalcTextSize(g_perf_text);
    float pad = 6 * scale;
    ImVec2 p(w - 12 * scale - sz.x - pad * 2, 12 * scale);   // the top right corner: the game's HUD leaves it empty
    dl->AddRectFilled(p, ImVec2(p.x + sz.x + pad * 2, p.y + sz.y + pad * 2), IM_COL32(0, 0, 0, 150), 4 * scale);
    dl->AddText(ImVec2(p.x + pad, p.y + pad), IM_COL32(255, 255, 255, 235), g_perf_text);
}

extern "C" int menu_overlay_frame(uint64_t frame, const MenuTarget *t, const char **shot) {
    *shot = NULL;
    cheats_frame(frame);   // the data cheats and the buttons of the cheats that need them held
    if (!g_test.parsed) test_parse();
    if (g_test.next_set < g_test.n_sets && frame >= g_test.sets[g_test.next_set].frame) test_apply_sets(frame);
    if (g_perf_save.exchange(0)) cfg_save();
    list_gpus(t->instance);
    game_menu_tick();
    perf_tick(plat_now_ns(), t);
    amiibo_tick();
    if (!g_keys.parsed) keys_parse();
    const char *key_shot = NULL;
    if (g_keys.held && !g_open.load(std::memory_order_relaxed) && frame >= g_keys.release) g_keys.held = ImGuiKey_None;
    while (g_keys.next < g_keys.n && frame >= g_keys.step[g_keys.next].frame) {   // TB_MENU_TEST_KEYS
        int w = g_keys.step[g_keys.next++].what;
        if (w == -1) set_open(1);
        else if (w == -2) set_open(0);
        else if (w == -4) menu_levels();
        else if (w == -3) {
            static char path[512];
            const char *dir = cfg_get("TB_MENU_TEST_DIR");
            snprintf(path, sizeof path, "%s/keys-%llu.png", dir ? dir : ".", (unsigned long long)frame);
            key_shot = path;
        } else if (w <= -100) {
            g_tab_request = -100 - w;
        } else if (g_keys.held) {   // one button at a time: this step waits for the one held to go up
            g_keys.next--;
            break;
        } else {
            g_keys.held = (ImGuiKey)w;
            g_keys.down = 1;
            g_keys.release = frame + 2;
        }
    }
    bool open = g_open.load(std::memory_order_relaxed);
    if (open && g_levels_asked.exchange(0)) g_tab_request = TAB_LEVELS;
    if (!open) {
        // closed: the last change goes to tacticbunnies.ini now, unless a page of ours in the game's menu may change more
        if (g_save_pending) g_save_pending = opt_save_tick(!game_menu_open());
        if (g_test.at && !g_test.opened && frame >= g_test.at) {
            g_test.opened = frame;
            g_test.page = 0;
            g_tab_request = 0;
            if (const char *f = cfg_get("TB_MENU_TEST_FOCUS")) opt_focus_key(f);
            set_open(1);
            open = true;
        } else if (!menu_prepare && !g_perf_mode && !level_pending() && !level_stopped()) {
            return 0;
        }
    }
    if (g_failed_flag()) {
        set_open(0);
        return 0;
    }
    uint64_t t0 = plat_now_ns();
    if (!g_ctx_ok) make_context();
    float scale = menu_scale(t->height);
    if (!vk_up(t) || (g_font_scale != scale && !fonts_up(scale))) {
        rt_log("menu: Dear ImGui Vulkan back end set-up failed; the menu stays closed");
        g_failed.store(1);
        set_open(0);
        return 0;
    }
    if (g_style_scale != scale) {
        ImGui::GetStyle() = g_base_style;
        ImGui::GetStyle().ScaleAllSizes(scale);
        g_style_scale = scale;
    }
    ImGuiIO &io = ImGui::GetIO();
    int reset = g_reset.exchange(0);
    if (reset) {
        io.ClearInputKeys();
        io.ClearInputMouse();
        g_last_ns = 0;
        g_focus_page = g_tab_request >= 0 ? g_tab_request : g_tab.load();   // opening: the first row has the cursor
        if (GImGui->OpenPopupStack.Size) ImGui::ClosePopupToLevel(0, false);   // a confirmation left open on closing
        g_modal = false;
    }
    io.DisplaySize = ImVec2((float)t->width, (float)t->height);
    double dt = g_last_ns ? (t0 - g_last_ns) / 1e9 : 1 / 60.0;
    io.DeltaTime = (float)(dt < 1e-4 ? 1e-4 : dt > 0.1 ? 0.1 : dt);
    g_last_ns = t0;
    if (!open) {   // the overlay alone: no input reaches ImGui
    } else if (g_test.page < 0) {
        drain_events(io);
        pad_events(io, reset);
        if (g_keys.n) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;   // ImGui navigates by gamepad keys only then
        if (g_keys.held && g_keys.down) {
            io.AddKeyEvent(g_keys.held, true);
            g_keys.down = 0;
        } else if (g_keys.held && frame >= g_keys.release) {
            io.AddKeyEvent(g_keys.held, false);
            g_keys.held = ImGuiKey_None;
        }
    } else {   // the test hook's pages: the user's input in a background test window must not change settings
        plat_mutex_lock(&ev_lock);
        ev_n = 0;
        plat_mutex_unlock(&ev_lock);
    }
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    if (menu_prepare) layout_prepare(t->width, t->height, open);
    else if (open) layout_menu(t->width, t->height, scale);
    if (!menu_prepare) perf_draw(t, scale);
    level_note_draw(t, scale);
    ImGui::Render();
    if (open) g_save_pending = opt_save_tick(0);
    g_cost_ns += plat_now_ns() - t0;
    if (key_shot) *shot = key_shot;
    if (g_test.page >= 0 && frame >= g_test.opened + g_test.per_page * (uint64_t)(g_test.page + 1)) {
        static char path[512];   // this frame's image goes to a file; then the next tab, or the menu closes
        const char *dir = cfg_get("TB_MENU_TEST_DIR");
        snprintf(path, sizeof path, "%s/menu-test-%llu-%d.png", dir ? dir : ".", (unsigned long long)frame, g_test.page);
        *shot = path;
        if (++g_test.page == TAB_COUNT) {
            g_test.page = -1;
            set_open(0);   // the next frame lays out nothing
        } else {
            g_tab_request = g_test.page;
        }
    }
    return ImGui::GetDrawData()->TotalVtxCount > 0;
}

extern "C" void menu_overlay_draw(VkCommandBuffer cb) {
    uint64_t t0 = plat_now_ns();
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cb);
    g_cost_ns += plat_now_ns() - t0;
    if (++g_cost_frames == 600) {
        rt_log("menu: %.3f ms CPU per open frame (layout and recording, mean of 600)", g_cost_ns / 600 / 1e6);
        g_cost_ns = g_cost_frames = 0;
    }
}
