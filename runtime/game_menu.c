// Our settings in the game's own options page (pause menu, OPTIONS). tools/make_menu.py adds the rows to the page's
// graphs; a row's texts there are "tb:<row>" and "tb:<row>=", and left/right on it run the game's SetOptions action with
// a language number no language has. Two nodes of the graph engine are told here what those mean.
//
// The last row opens pages of ours: a list of the settings menu's tabs, then the settings of one (menu_page_rows). The game
// has no such pages; its page draws ours while "tb:n" is not 0, and gets no buttons meanwhile (game_menu_input).
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "cpu.h"
#include "host.h"
#include "input_map.h"
#include "layout.h"
#include "platform/platform.h"
#include "ui/menu.h"
#include "ui_text.h"

#define TEXT_SLOT 0x2db6240      // Core_LocStringToStringNode's evaluate, in its class's table
#define TEXT_FN 0x2fc64
#define ACTION_SLOT 0x2e5e400    // Game::UI::CodeActionNode's execute
#define ACTION_FN 0x409490
#define SET_OPTIONS 22           // the action's number in a node; its third argument is the language
#define STRING_SET 0xf3d0b8      // the engine's string = const char *
#define FIRST_ACTION -100        // row r: left -100 - 2r, right -101 - 2r (make_menu.py)

enum { FIRST_ROW = 2, ROWS = 2, SHOWN = 6 };   // after the game's own two; what the page has room for, as in make_menu.py
enum { FPS, SETTINGS };                       // our rows there

static PlatMutex lock = PLAT_MUTEX_INIT;      // the pages below: the present path fills them, the game's threads draw them
static volatile int32_t depth;                // 0 the game's own page, 1 the list of ours, 2 one of them
static MenuRow row[48];                       // of the page, or the names of the pages
static int count, sel[3], top[3];             // by depth: the chosen row, the first one shown
static volatile int64_t drawn;                // when the game last drew its page: without it, ours close
static volatile int32_t held, pressed;        // from the poll: what is down now, what went down since the last frame
enum { UP = 1, DOWN = 2, LEFT = 4, RIGHT = 8, BACK = 16, OPEN = 32 };

static int fps_30(void) { return !strcmp(cfg_value("TB_FPS"), "30"); }

int game_menu_open(void) { return __atomic_load_n(&depth, __ATOMIC_ACQUIRE) != 0; }

// The page's rows into row[], after stepping the chosen one.
static void fill(int step, int fast) {
    if (depth == 2) {
        count = menu_page_rows(sel[1], row, sizeof row / sizeof *row, sel[2], step, fast);
    } else {
        count = MENU_PAGES;
        memset(row, 0, count * sizeof *row);
        for (int i = 0; i < count; i++) snprintf(row[i].label, sizeof row[i].label, "%s", menu_page_name(i));
    }
    int d = depth;
    if (sel[d] >= count) sel[d] = count ? count - 1 : 0;
    if (sel[d] < top[d]) top[d] = sel[d];
    if (sel[d] >= top[d] + SHOWN) top[d] = sel[d] - SHOWN + 1;
}

static void show(int d) {
    if (d == 2) sel[2] = top[2] = 0;
    __atomic_store_n(&depth, d, __ATOMIC_RELEASE);
}

void game_menu_tick(void) {
    static uint64_t since, next;   // the direction held: from when, its next repeat
    if (!game_menu_open()) return;
    uint64_t now = plat_now_ns();
    int hold = held, act = plat_xchg32(&pressed, 0), fast = 0;
    if (act) since = now, next = now + 400000000ull;
    else if ((hold & 15) && now >= next) act = hold & 15, next = now + 90000000ull, fast = now - since > 1000000000ull;
    plat_mutex_lock(&lock);
    if (now - (uint64_t)drawn > 500000000ull) show(0);   // the game left its page
    else if (act & BACK) show(depth - 1);
    else if (act & OPEN) show(depth == 1 ? 2 : depth - 1);   // on a setting: keep it and go back, as the game's own page
    else if (count && (act & (UP | DOWN))) sel[depth] = (sel[depth] + (act & UP ? count - 1 : 1)) % count;
    if (depth) fill(act & LEFT ? -1 : act & RIGHT ? 1 : 0, fast);
    plat_mutex_unlock(&lock);
}

void game_menu_input(uint64_t *buttons, int32_t sticks[4]) {
    static const struct { int button, bit; } map[] = {{B_UP, UP}, {B_DOWN, DOWN}, {B_LEFT, LEFT}, {B_RIGHT, RIGHT}, {B_B, BACK}, {B_A, OPEN}};
    static uint64_t hidden;   // held when the page closed: not the game's until released
    static int before;
    int now = abs(sticks[1]) > 16000   ? (sticks[1] > 0 ? UP : DOWN)
              : abs(sticks[0]) > 16000 ? (sticks[0] < 0 ? LEFT : RIGHT)
                                       : 0;
    for (int i = 0; i < 6; i++)
        if (*buttons >> map[i].button & 1) now |= map[i].bit;
    int fresh = now & ~before;
    before = now;
    if (!game_menu_open()) {
        hidden &= *buttons;
        *buttons &= ~hidden;
        return;
    }
    __atomic_store_n(&held, now, __ATOMIC_RELAXED);
    if (fresh) __atomic_fetch_or(&pressed, fresh, __ATOMIC_RELAXED);
    hidden = *buttons;
    *buttons = 0;
    memset(sticks, 0, 4 * sizeof *sticks);
}

// The value of a node's pin, NULL when it has none: in place, or behind a pointer (bit 24 of the count).
static void *pin(uint64_t p) {
    if (!p || !(*(uint16_t *)(uintptr_t)(p + 0x1c))) return NULL;
    return (void *)(uintptr_t)(*(uint32_t *)(uintptr_t)(p + 0x1c) >> 24 & 1 ? *(uint64_t *)(uintptr_t)p : p);
}

// A text as the page writes them: capitals (a-z and the accented letters of Latin-1), at most most characters, and spaces
// that do not break the line: the page neither shrinks a text nor stops it at the next column. cap >= 2 * most + 8.
static void page_text(char *out, size_t cap, const char *s, int most) {
    size_t i = 0;
    int n = 0;
    for (const char *p = s; *p; p++) n += (*p & 0xc0) != 0x80;
    int left = n > most ? most - 3 : n;
    for (unsigned char ch, before = 0; (ch = (unsigned char)*s) && i + 8 < cap; before = ch, s++) {
        if ((ch & 0xc0) != 0x80 && left-- == 0) break;
        int low = (ch >= 'a' && ch <= 'z') || (before == 0xc3 && ch >= 0xa0 && ch <= 0xbe && ch != 0xb7);
        if (ch == ' ') out[i++] = (char)0xc2, ch = 0xa0;
        out[i++] = (char)(low ? ch - 0x20 : ch);
    }
    strcpy(out + i, n > most ? "..." : "");
}

static const char *string(const char *s) { return s[0xf] ? *(char *const *)s : s; }   // up to 14 characters in place

// What the page's text "tb:<what>" says: a row's name ("<row>") or value ("<row>="), or how the page stands.
static void answer(const char *what, char *out, size_t cap) {
    int d = depth, r = what[0] - '0', shown = count < SHOWN ? count : SHOWN;
    char text[320] = "";
    if (r >= 0 && r < SHOWN && d) {
        const MenuRow *m = r < shown ? &row[top[d] + r] : NULL;
        if (m) snprintf(text, sizeof text, "%s", what[1] ? m->value : m->label);
    } else if (r == FIRST_ROW + FPS) {
        snprintf(text, sizeof text, "%s", menu_text(!what[1] ? UI_MENU_FPS_LIMIT : fps_30() ? UI_MENU_FPS_30 : UI_MENU_FPS_60));
    } else if (r == FIRST_ROW + SETTINGS || (*what == 't' && d == 1)) {
        snprintf(text, sizeof text, "TacticBunnies %s", menu_text(UI_MENU_TITLE));
    } else if (*what == 't' && d == 2 && count) {   // the page, where the chosen row is in it, and its note
        const char *note = row[sel[2]].note;
        snprintf(text, sizeof text, "%s  %d / %d%s%s", menu_page_name(sel[1]), sel[2] + 1, count, *note ? "  -  " : "", note);
    } else if (*what == 'n') {   // rows of ours to show, 0 for the game's own page
        drawn = (int64_t)plat_now_ns();
        snprintf(text, sizeof text, "%d", d ? shown : 0);
    } else if (*what == 's') {   // the chosen one
        snprintf(text, sizeof text, "%d", d ? sel[d] - top[d] : 0);
    } else if (*what == 'k') {   // how many of the rows have a value
        snprintf(text, sizeof text, "%d", d == 2 ? shown : d ? 0 : FIRST_ROW + SETTINGS);
    }
    page_text(out, cap, text, r >= SHOWN ? 64 : what[1] ? 14 : 25);   // what the columns have room for
}

static void text_node(Cpu *c) {
    const char *line = pin(*(uint64_t *)(uintptr_t)(c->x[1] + 0x28)), *s = line ? string(line + 0x10) : "";
    int ours = s && !strncmp(s, "tb:", 3);
    uint64_t out = c->x[1] + 0x20;
    rt_call(c, MOD_MAIN_BASE + TEXT_FN, 2, c->x[0], c->x[1]);
    char *str = pin(*(uint64_t *)(uintptr_t)out), text[320];
    if (!ours || !str) return;
    plat_mutex_lock(&lock);
    answer(s + 3, text, sizeof text);
    plat_mutex_unlock(&lock);
    rt_call(c, MOD_MAIN_BASE + STRING_SET, 2, (uint64_t)(uintptr_t)str, (uint64_t)(uintptr_t)text);
}

static void action_node(Cpu *c) {
    uint8_t *node = (uint8_t *)(uintptr_t)c->x[0];
    int32_t *arg = *(uint32_t *)(node + 0x118) == SET_OPTIONS ? pin(*(uint64_t *)(uintptr_t)(c->x[1] + 0x38)) : NULL;
    int act = arg ? FIRST_ACTION - *arg : -1;
    if (act < 0 || act >= 2 * ROWS) {
        rt_call(c, MOD_MAIN_BASE + ACTION_FN, 2, c->x[0], c->x[1]);
        return;
    }
    if (node[0x170]) return;   // once a press: the engine clears it when the node rests
    node[0x170] = 1;
    if (act / 2 == SETTINGS) {
        plat_mutex_lock(&lock);
        sel[1] = top[1] = 0;
        drawn = (int64_t)plat_now_ns();
        show(1);
        fill(0, 0);
        plat_mutex_unlock(&lock);
        return;
    }
    cfg_set("TB_FPS", fps_30() ? "60" : "30");
    if (!cfg_save()) rt_log("game menu: tacticbunnies.ini was not written; TB_FPS holds until the game closes");
}

void game_menu_init(void) {
    static const struct { uint32_t slot, fn; const char *name; GuestFn host; } hooks[] = {
        {TEXT_SLOT, TEXT_FN, "<game menu text>", text_node},
        {ACTION_SLOT, ACTION_FN, "<game menu action>", action_node},
    };
    for (int i = 0; i < 2; i++)
        if (*(uint64_t *)(uintptr_t)(MOD_MAIN_BASE + hooks[i].slot) != MOD_MAIN_BASE + hooks[i].fn) {
            rt_log("game menu: not the known game version, no rows of ours");
            return;
        }
    for (int i = 0; i < 2; i++)
        *(uint64_t *)(uintptr_t)(MOD_MAIN_BASE + hooks[i].slot) = hostfn_register(hooks[i].name, hooks[i].host);
}
