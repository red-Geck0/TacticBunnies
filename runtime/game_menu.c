// Our rows and pages in the game's own menus. tools/make_menu.py adds the rows "TacticBunnies Settings" and "Quit Game" to
// the pause menu and the title's list; their texts there are "tb:<what>", and A on one runs the game's SetOptions action
// with a language number no language has. Two nodes of the graph engine are told here what those mean.
//
// The rows open pages of ours: a list of the settings menu's tabs, the settings of one (menu_page_rows), the level selector,
// a question. The game has no such pages; its list draws ours while "tb:n" is not 0, and gets no buttons meanwhile
// (game_menu_input).
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "cpu.h"
#include "host.h"
#include "input_map.h"
#include "layout.h"
#include "levels.h"
#include "ov.h"
#include "platform/platform.h"
#include "ui/menu.h"
#include "ui_text.h"

#define TEXT_SLOT 0x2db6240      // Core_LocStringToStringNode's evaluate, in its class's table
#define TEXT_FN 0x2fc64
#define ACTION_SLOT 0x2e5e400    // Game::UI::CodeActionNode's execute
#define ACTION_FN 0x409490
#define SET_OPTIONS 22           // the action's number in a node; its third argument is the language
#define STRING_SET 0xf3d0b8      // the engine's string = const char *
#define PROFILE_AT 0x3179b78     // -> the variable that holds the player's profile
#define PROFILE_LANG 0x88        // its language number, -1 before one was chosen
#define SET_LANG_FN 0x8acf28     // (language number): text and voices

enum { OPEN_SETTINGS = -100, OPEN_QUIT = -101 };              // the actions, as in make_menu.py
enum { SHOWN = 7, ROWS = 48 };                                // rows the page has room for, and the most a page of ours has
enum { CLOSED, LIST, PAGE, CHAPTERS, LEVELS, ASK, VIEWS };    // LIST: the names of the pages, then the level selector
enum { UP = 1, DOWN = 2, LEFT = 4, RIGHT = 8, BACK = 16, OPEN = 32 };

static PlatMutex lock = PLAT_MUTEX_INIT;      // all of the below: the present path fills it, the game's threads draw it
static volatile int32_t view;
static MenuRow row[ROWS];
static int count, sel[VIEWS], top[VIEWS];     // the chosen row, the first one shown
static int level_of[ROWS], chapter;           // of a row, and the first one of the chapter shown
static const Level *level;                    // ASK: to load; NULL: whether to quit
static int refused;                           // it could not be loaded
static volatile int32_t wanted;               // the action of a row of ours that was pressed, for the present path
static volatile int64_t drawn;                // when the game last drew its page: without it, ours close
static volatile int32_t held, pressed;        // from the poll: what is down now, what went down since the last frame

int game_menu_open(void) { return __atomic_load_n(&view, __ATOMIC_ACQUIRE) != CLOSED; }

static int levels_ready(void) {
    static int saved;
    return levels_count() && (saved || (saved = fs_level_ready() != 0));
}

static void about(MenuRow *r, const char *title, const char *text) { snprintf(r->desc, sizeof r->desc, "%s\n\n%s", title, text); }

// A row per chapter, or per level of one. The rows say what fits, the description all of it.
static void fill_levels(int chapters) {
    for (int i = chapters ? 0 : chapter; i < levels_count() && count < ROWS; i++) {
        const Level *l = levels_at(i);
        int first = !i || strcmp(l->chapter, levels_at(i - 1)->chapter);
        if (chapters && !first) continue;
        if (!chapters && first && i != chapter) break;
        char text[1024];
        snprintf(text, sizeof text, menu_text(chapters ? UI_MENU_LEVELS_CHAPTER_DESC : UI_MENU_LEVELS_ROW_DESC), l->unit);
        const char *name = chapters ? l->chapter : l->label, *end = strstr(name, chapters ? ": " : " (");
        MenuRow *r = &row[count];
        snprintf(r->label, sizeof r->label, "%.*s", end ? (int)(end - name) : (int)strlen(name), name);
        about(r, name, text);
        level_of[count++] = i;
    }
}

// The view's rows into row[], after stepping the chosen one.
static void fill(int step, int fast) {
    char inside[MENU_PAGES][512];
    if (view == LIST)   // a page's description: the names of its settings
        for (int i = 0; i < MENU_PAGES; i++) {
            size_t at = 0;
            inside[i][0] = 0;
            for (int k = 0, n = menu_page_rows(i, row, ROWS, 0, 0, 0); k < n && at < sizeof *inside; k++)
                at += snprintf(inside[i] + at, sizeof *inside - at, "%s%s", k ? ", " : "", row[k].label);
        }
    memset(row, 0, sizeof row);
    count = 0;
    if (view == PAGE) {
        count = menu_page_rows(sel[LIST], row, ROWS, sel[PAGE], step, fast);
    } else if (view == LIST) {
        for (; count < MENU_PAGES; count++) {
            snprintf(row[count].label, sizeof row->label, "%s", menu_page_name(count));
            snprintf(row[count].desc, sizeof row->desc, "%s", inside[count]);
        }
        snprintf(row[count].label, sizeof row->label, "%s", menu_text(UI_MENU_LEVELS_SELECT));
        snprintf(row[count++].desc, sizeof row->desc, "%s",
                 menu_text(levels_ready() ? UI_MENU_LEVELS_INTRO : levels_count() ? UI_MENU_LEVELS_NO_SAVE : UI_MENU_LEVELS_NONE));
    } else if (view == CHAPTERS || view == LEVELS) {
        fill_levels(view == CHAPTERS);
    } else if (view == ASK) {
        snprintf(row[0].label, sizeof row->label, "%s", menu_text(UI_MENU_RESET_NO));
        snprintf(row[1].label, sizeof row->label, "%s", menu_text(level ? UI_MENU_LEVELS_LOAD : UI_MENU_QUIT));
        for (; count < 2; count++)
            if (level) about(&row[count], level->label, menu_text(refused ? UI_MENU_LEVELS_FAILED : UI_MENU_LEVELS_CONFIRM));
            else snprintf(row[count].desc, sizeof row->desc, "%s", menu_text(UI_MENU_QUIT_CONFIRM));
    }
    int v = view;
    if (sel[v] >= count) sel[v] = count ? count - 1 : 0;
    if (sel[v] < top[v]) top[v] = sel[v];
    if (sel[v] >= top[v] + SHOWN) top[v] = sel[v] - SHOWN + 1;
}

static void show(int v) { __atomic_store_n(&view, v, __ATOMIC_RELEASE); }

static void enter(int v) {
    sel[v] = top[v] = 0;
    refused = 0;
    show(v);
}

static void back(void) {
    show(view == ASK ? level ? LEVELS : CLOSED : view == LEVELS ? CHAPTERS : view == LIST ? CLOSED : LIST);
}

static void confirm(void) {
    int at = sel[view];
    if (view == LIST && at < MENU_PAGES) enter(PAGE);
    else if (view == LIST) levels_ready() ? enter(CHAPTERS) : (void)0;
    else if (view == PAGE) back();   // on a setting: keep it and go back, as the game's own page
    else if (view == CHAPTERS) chapter = level_of[at], enter(LEVELS);
    else if (view == LEVELS) level = levels_at(level_of[at]), enter(ASK);
    else if (!at) back();
    else if (level) refused = 0, level_ask(level->unit);
    else gfx_window_request_close();
}

void game_menu_tick(void) {
    static uint64_t since, next;   // the direction held: from when, its next repeat
    static int asked;
    int32_t open = plat_xchg32(&wanted, 0);
    uint64_t now = plat_now_ns();
    if (!game_menu_open()) {
        if (!open) return;
        plat_mutex_lock(&lock);
        drawn = (int64_t)now + 1000000000ll;   // the title takes half a second to its next page
        level = NULL;
        enter(open == OPEN_QUIT ? ASK : LIST);
        fill(0, 0);
        plat_mutex_unlock(&lock);
        return;
    }
    int hold = held, act = plat_xchg32(&pressed, 0), fast = 0;
    if (act) since = now, next = now + 400000000ull;
    else if ((hold & 15) && now >= next) act = hold & 15, next = now + 90000000ull, fast = now - since > 1000000000ull;
    plat_mutex_lock(&lock);
    int loads = level_asked();
    if ((int64_t)now - drawn > 500000000ll) show(CLOSED);   // the game left its page
    else if (loads == 1) asked = 1;
    else if (asked) asked = 0, loads < 0 ? (void)(refused = 1) : show(CLOSED);
    else if (act & BACK) back();
    else if ((act & OPEN) && count) confirm();
    else if (count && (act & (UP | DOWN))) sel[view] = (sel[view] + (act & UP ? count - 1 : 1)) % count;
    if (view) fill(act & LEFT ? -1 : act & RIGHT ? 1 : 0, fast);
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

// A text as the menus write them: capitals (a-z and the accented letters of Latin-1), at most most characters, and spaces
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

// What the menus' text "tb:<what>" says: a shown row's name ("<row>") or value ("<row>="), a word, or how the page stands.
static void answer(const char *what, char *out, size_t cap) {
    int v = view, r = what[0] - '0', shown = count < SHOWN ? count : SHOWN, most = 64;
    char text[320] = "";
    if (r >= 0 && r <= 9) {
        if (v && r < shown) snprintf(text, sizeof text, "%s", what[1] ? row[top[v] + r].value : row[top[v] + r].label);
        most = what[1] ? 20 : v == PAGE ? 25 : 40;   // what the columns have room for
    } else switch (*what) {
    case 'd':   // what the chosen row does
        snprintf(out, cap, "%s", v && count ? row[sel[v]].desc : "");
        return;
    case 'S': case 'h':
        if (v == ASK && !level && *what == 'h') snprintf(text, sizeof text, "%s", menu_text(UI_MENU_QUIT));
        else snprintf(text, sizeof text, "TacticBunnies %s", menu_text(UI_MENU_TITLE));
        break;
    case 'Q': snprintf(text, sizeof text, "%s", menu_text(UI_MENU_QUIT)); break;
    case 'a': snprintf(text, sizeof text, "%s", menu_text(UI_MENU_CONFIRM)); break;
    case 'b': snprintf(text, sizeof text, "%s", menu_text(UI_MENU_BACK)); break;
    case 't':   // the page, and where the chosen row is in it
        if (v == PAGE || v == CHAPTERS || v == LEVELS)
            snprintf(text, sizeof text, "%s  %d / %d", v == PAGE ? menu_page_name(sel[LIST]) : v == CHAPTERS
                     ? menu_text(UI_MENU_LEVELS_SELECT) : levels_at(chapter)->chapter, sel[v] + 1, count);
        else if (v == ASK && level) snprintf(text, sizeof text, "%s", level->chapter);
        break;
    case 'n':   // rows of ours to show, 0 for the game's own page
        if ((int64_t)plat_now_ns() > drawn) drawn = (int64_t)plat_now_ns();
        snprintf(text, sizeof text, "%d", v ? shown : 0);
        break;
    case 's': snprintf(text, sizeof text, "%d", v ? sel[v] - top[v] : 0); break;   // the chosen one
    case 'k': snprintf(text, sizeof text, "%d", v == PAGE ? shown : v ? 0 : 2); break;   // how many of the rows have a value
    }
    page_text(out, cap, text, most);
}

// The game keeps its language in the player's profile and asks the system for one only without it. TB_LANG and the profile
// follow each other: a language set in one of our menus, or the game's own LANGUAGE page, becomes the other's.
static const struct { const char *code; int number; } langs[] = {
    {"en-US", 0}, {"fr", 48}, {"ru", 55}, {"zh-Hans", 56}, {"es", 57}, {"zh-Hant", 59}, {"it", 70}, {"nl", 74}, {"de", 76}};
enum { LANGS = sizeof langs / sizeof *langs };

static int lang_number(const char *code) {   // of a Switch language code; English for one the game does not have
    for (int i = 0; i < LANGS; i++)
        if (!strncmp(code, langs[i].code, strncmp(code, "zh", 2) ? 2 : 7)) return langs[i].number;
    return 0;
}

static void sync_language(Cpu *c) {
    static int asked = -1, was = -1;   // TB_LANG's number (-1 automatic) and the profile's, when last seen
    static unsigned version;
    uint64_t *at = *(uint64_t **)(uintptr_t)(MOD_MAIN_BASE + PROFILE_AT);
    if (!at || !*at) return;
    int32_t *profile = (int32_t *)(uintptr_t)(*at + PROFILE_LANG);
    int now = *profile;
    if (now < 0 || (now == was && version == cfg_version())) return;
    version = cfg_version();
    const char *code = cfg_get("TB_LANG");
    int set = code && *code ? lang_number(ov_language()) : -1;
    if (set != asked || was < 0) {   // changed in a menu of ours, or the profile was just loaded
        int to = set >= 0 ? set : was < 0 ? now : lang_number(ov_language());
        if (to != now) {
            rt_log("game menu: language %d -> %d", now, to);
            rt_call(c, MOD_MAIN_BASE + SET_LANG_FN, 1, (uint64_t)to);
            *profile = now = to;
        }
    } else if (now != was) {
        for (int i = 0; i < LANGS; i++)
            if (langs[i].number == now) cfg_set("TB_LANG", langs[i].code), set = now;
        if (!cfg_save()) rt_log("game menu: tacticbunnies.ini was not written; the language holds until the game closes");
        version = cfg_version();
    }
    asked = set, was = now;
}

static void text_node(Cpu *c) {
    const char *line = pin(*(uint64_t *)(uintptr_t)(c->x[1] + 0x28)), *s = line ? string(line + 0x10) : "";
    int ours = s && !strncmp(s, "tb:", 3);
    uint64_t out = c->x[1] + 0x20;
    char what[8] = "";
    if (ours) snprintf(what, sizeof what, "%s", s + 3);
    rt_call(c, MOD_MAIN_BASE + TEXT_FN, 2, c->x[0], c->x[1]);
    char *str = pin(*(uint64_t *)(uintptr_t)out), text[sizeof row->desc];
    if (!ours || !str) return;
    if (*what == 'n' || *what == 'Q') sync_language(c);   // once a frame of our pages, of the title's menu and of the pause menu
    plat_mutex_lock(&lock);
    answer(what, text, sizeof text);
    plat_mutex_unlock(&lock);
    rt_call(c, MOD_MAIN_BASE + STRING_SET, 2, (uint64_t)(uintptr_t)str, (uint64_t)(uintptr_t)text);
}

static void action_node(Cpu *c) {
    uint8_t *node = (uint8_t *)(uintptr_t)c->x[0];
    int32_t *arg = *(uint32_t *)(node + 0x118) == SET_OPTIONS ? pin(*(uint64_t *)(uintptr_t)(c->x[1] + 0x38)) : NULL;
    if (!arg || (*arg != OPEN_SETTINGS && *arg != OPEN_QUIT)) {
        rt_call(c, MOD_MAIN_BASE + ACTION_FN, 2, c->x[0], c->x[1]);
        return;
    }
    plat_xchg32(&wanted, *arg);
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
