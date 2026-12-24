// The in-game menu (ui/menu.cpp, Dear ImGui) and its seams to the platform side: the window and its input (ui/menu_win.cpp
// on Windows, ui/menu_sdl.cpp with SDL), the gamepad (input_pad_read, input.h) and the present path
// (gfx_present.c). The menu core calls no window system: events come in through menu_event_*, the drawing happens in the
// present path's command buffer.
//
// F1 or Esc on the keyboard and Minus and Plus held together (consumed in poll_merged, input_menu_gate in input.h) open it;
// F1, Esc, B or "Continue" close it. While it is open the game gets no input (input_menu, input.h) and is paused
// (pause.c, TB_MENU_PAUSE); the cursor is released from the mouse camera. Tabs Display, Game, Sound, Controls, Menu and Levels (L / R or Q / E
// switch them) hold option rows (ui/option_rows.h) over the cfg settings; the bottom row has "Continue" and "Quit game".
// Test hooks (ui/menu.cpp): TB_MENU_TEST=<frame>[:<frames per page>] opens the menu at that presented frame and saves
// one swapchain shot per tab into TB_MENU_TEST_DIR; TB_MENU_TEST_SET=<frame>:<key>=<value>[,...][;...] sets settings
// at given frames without input (SAVE=1 writes tacticbunnies.ini).
//
// Threads: the event functions are called by the window thread, menu_toggle by whichever thread polls the pad, the
// overlay functions by the present path under its lock. ImGui itself runs on the present path only.
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- state, any thread
int menu_is_open(void);
int menu_levels_active(void);
void menu_toggle(void);                   // F1 / Esc on the keyboard, Minus+Plus on the pad
// --launcher (gfx_window_probe.c launcher_run): the menu is all there is. It stays open, its first button is "Play", which
// saves and starts the game in a new process (TB_LAUNCHED tells main.c), and it has no notes about a running game.
extern int menu_launcher;
// The boot's "Compiling shaders" screen (gfx_window_probe.c prepare_run) in the menu's place: its progress is gfx_warm.
extern int menu_prepare;
void menu_levels(void);                   // F2, Minus+L+R on the pad: the menu at its Levels tab, or closed again
void menu_perf_cycle(void);               // F10: the performance overlay off, fps, full

// ---- events from the window adapter, used only while the menu is open. key: an ImGuiKey; coordinates in pixels of the
// window's client area, which is the swapchain image.
void menu_event_key(int key, int down);
void menu_event_mouse_pos(float x, float y);
void menu_event_mouse_button(int button, int down);   // 0 left, 1 right, 2 middle
void menu_event_wheel(float dx, float dy);
void menu_event_focus(int focused);

// ---- the overlay, drawn into the swapchain image after the game image (gfx_present.c, present lock held)
typedef struct {
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice device;
    uint32_t queue_family;
    VkQueue queue;                        // submissions take vk_queue_lock
    VkFormat format;                      // of the swapchain image, a colour attachment
    uint32_t width, height;
    int image_w, image_h;                 // the game image this present shows (its crop)
    int scaler;                           // how the last present scaled it to the window: 0 not, 1 bilinear blit, 2 FSR 1,
                                          // 3 area average (a picture larger than the window)
    int fg_more;                          // this present is a further picture of a game frame already shown (frame
                                          // generation, vk_present_fg): a picture more, not a frame of the game's
} MenuTarget;
// Lays out this frame's overlay; 1 when there is something to draw. frame: the presented frame (0 unknown). *shot: a
// path when the test hook wants this frame's swapchain image saved, else NULL. The first open starts ImGui's Vulkan
// back end and uploads the font. With the menu closed it costs two loads and a compare.
int menu_overlay_frame(uint64_t frame, const MenuTarget *t, const char **shot);
// Records the frame menu_overlay_frame laid out into cb, which is inside dynamic rendering on the image.
void menu_overlay_draw(VkCommandBuffer cb);
void menu_vk_release(void);               // before the device goes away (gfx_window_release_vk)
// The check the font atlas runs on a system font, on the embedded font and damaged copies of it: 1 when it takes the
// whole font and refuses a cut-off one, one without a character map and one with an unknown tag (--probe-window).
int menu_font_check(void);
// The same check on any font file (face 0 of a collection), for the shared-font substitute (ov_system.c).
int menu_font_usable(const uint8_t *d, uint64_t n);
// The embedded Roboto Medium (Latin, Greek, Cyrillic): the shared-font substitute when the game's language needs no
// other script (ov_system.c font_substitute).
const uint8_t *menu_font_roboto(uint64_t *n);

// ---- our pages in the game's own menus (game_menu.c), made from the tabs' rows
// desc: as in the menu's right pane; off: it cannot be changed now, desc says why
typedef struct MenuRow { char key[32], label[96], value[96], desc[2048]; int off; } MenuRow;
enum { MENU_PAGES = 6 };
const char *menu_page_name(int page);
// The page's settings, their number returned. step: -1 or 1 steps the row at first, held as after a second of it.
// Present path only.
int menu_page_rows(int page, MenuRow *rows, int cap, int at, int step, int held);
int game_menu_open(void);                 // one of them is shown; any thread
void game_menu_tick(void);                // present path, every frame
// The polled pad (or keys): while a page of ours is shown it has the buttons and the left stick, the game gets none.
void game_menu_input(uint64_t *buttons, int32_t sticks[4]);

// ---- what the menu asks of the platform side (gfx_window_win.c, gfx_window_sdl.c)
void gfx_window_apply_settings(void);     // TB_FULLSCREEN or TB_WINDOW_SIZE changed: the window follows
void gfx_window_request_close(void);      // as the window's close button: the process ends
void gfx_window_request_restart(void);    // the same, then tacticbunnies.exe starts again with the same command line
int gfx_window_monitor_size(int *w, int *h);   // pixels of the monitor the window is on; 0 when unknown
double gfx_window_refresh_hz(void);            // its refresh rate (TB_FPS_LIMIT=display); 0 when unknown
unsigned gfx_window_dpi(void);                 // the window's DPI (96 at 100% display scale); any thread
// The present mode the swapchain got, as a TB_VK_PRESENT value ("fifo" when mailbox is missing); "" before the first
// swapchain. Any thread.
const char *gfx_window_present_mode(void);

#ifdef __cplusplus
}
#endif
