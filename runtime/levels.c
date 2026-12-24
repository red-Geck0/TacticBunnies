// The level selector's list and its save edit (levels.h). levels.tsv next to the exe is made from the player's own game by
// tools/level_save.py export: the fields of Level in order.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs.h"
#include "host.h"
#include "levels.h"
#include "input_map.h"
#include "layout.h"
#include "platform/platform.h"

static Level *list;
static int count;

static void load(void *unused) {
    (void)unused;
    char path[PLAT_PATH_MAX + 16];
    uint64_t size;
    char *cut = plat_exe_path(path, PLAT_PATH_MAX) ? plat_last_sep(path) : NULL;
    if (!cut) return;
    strcpy(cut + 1, "levels.tsv");
    char *t = (char *)plat_file_read(path, &size);   // kept: the rows point into it
    if (!t) return;
    int lines = 0;
    for (const char *p = t; (p = strchr(p, '\n')); p++) lines++;
    if (!(list = calloc(lines + 1, sizeof *list))) return;
    for (char *end; (end = strchr(t, '\n')); t = end + 1) {
        *end = 0;
        char *f[6] = {t};
        int n = 1;
        for (char *p = t; n < 6 && (p = strchr(p, '\t')); n++) *p++ = 0, f[n] = p;
        if (n == 6 && strlen(f[1]) == 32 && strlen(f[2]) == 1 && strlen(f[3]) == 32)
            list[count++] = (Level){f[0], f[1], f[2], f[3], f[4], f[5]};
    }
}

int levels_count(void) {
    static PlatOnce once = PLAT_ONCE_INIT;
    plat_once(&once, load, NULL);
    return count;
}

const Level *levels_at(int i) { return i >= 0 && i < levels_count() ? &list[i] : NULL; }

int levels_find(const char *unit) {
    for (int i = 0; i < levels_count(); i++)
        if (!strcmp(list[i].unit, unit)) return i;
    return -1;
}

int levels_print(const char *text) {
    if (!levels_count()) return fprintf(stderr, "no levels.tsv next to the program: build the game again\n"), 1;
    for (int i = 0; i < count; i++)
        if (!text || strstr(list[i].unit, text)) printf("%-36s %s, %s\n", list[i].unit, list[i].chapter, list[i].label);
    return 0;
}

const Level *level_requested(void) {
    char unit[64];
    return plat_getenv("TB_LEVEL", unit, sizeof unit) ? levels_at(levels_find(unit)) : NULL;
}

// "none", not unset: a restart keeps the command line, whose --level only counts while TB_LEVEL is not set
void level_request(const char *unit) { plat_setenv("TB_LEVEL", unit ? unit : "none"); }

// ---- the save: JSON the game writes without spaces, edited as text
static const char *const regions[] = {"F7B4C52556D5C0A100000001750F7170", "C7426213570CA94B0000264C676DE05E",
                                      "C7426213570CB009000027516A71FD6F", "C7426213570CB00F0000275319622715"};

// Replaces what stands between key (the first at or after from) and the next of the characters in stop.
static int put(char *text, size_t cap, const char *from, const char *key, const char *stop, const char *value) {
    const char *at = from ? strstr(from, key) : NULL;
    if (!at) return 0;
    at += strlen(key);
    const char *end = strpbrk(at, stop);
    size_t n = strlen(value);
    if (!end || strlen(text) - (end - at) + n >= cap) return 0;
    memmove(text + (at - text) + n, end, strlen(end) + 1);
    memcpy(text + (at - text), value, n);
    return 1;
}

// The story stands at the unit: its world is the one visited, the others are not.
static int edit_progress(char *text, size_t cap, const Level *l) {
    const char *logic = strstr(text, "\"myNamespace\":\"WorldLogic\"");
    char key[96], value[192];
    int world = 0;
    for (int i = 0; i < 4; i++) {
        snprintf(key, sizeof key, "{\"myRegionUID\":\"%s\",", regions[i]);
        snprintf(value, sizeof value, "\"myType\":0.000000,\"visitPurposeStr\":\"Story\"");
        if (!strcmp(regions[i], l->region)) {
            world = i + 1;
            snprintf(value, sizeof value, "\"myType\":1.000000,\"visitPurposeStr\":\"Story\",\"myUnitUID\":\"%s\","
                                          "\"myUnitEvent\":%s.000000", l->uid, l->event);
        }
        if (!put(text, cap, logic, key, "}", value)) return 0;
    }
    snprintf(value, sizeof value, "%d.000000", world);
    return world && put(text, cap, logic, "\"World Story Current Step\":", ",}", value);
}

// The story's slot used last (0..2), -1 when the profile is not what is expected.
static int slot_of(const char *profile) {
    const char *key = "\"myIndex\":", *at = strstr(profile, "\"mySlotsInfos\":[");
    at = at ? strstr(at, key) : NULL;
    int slot = at ? atoi(at + strlen(key)) : -1;
    return slot >= 0 && slot < 3 ? slot : -1;
}

static int edit_profile(char *text, size_t cap, const Level *l, int slot) {
    const char *key = "\"Region With Inside Chapter Checkpoint\":\"", *at = strstr(text, "\"SlotsSummaries\":[");
    for (int i = 0; at && i < slot; i++) at = (at = strstr(at, key)) ? at + 1 : NULL;
    return put(text, cap, at, key, "\"", l->region);
}

static char *read_save(const char *dir, const char *name, size_t *cap) {
    char path[PLAT_PATH_MAX * 2];
    uint64_t size = 0;
    if (snprintf(path, sizeof path, "%s/user/%s.SAVE", dir, name) >= (int)sizeof path) return NULL;
    uint8_t *b = plat_file_read(path, &size);
    char *t = b ? realloc(b, size + 1024) : NULL;
    if (b && !t) free(b);
    *cap = size + 1024;
    return t;
}

static int write_save(const char *dir, const char *name, const char *text) {
    char path[PLAT_PATH_MAX * 2];
    return snprintf(path, sizeof path, "%s/user/%s.SAVE", dir, name) < (int)sizeof path
           && plat_file_write_atomic(path, text, strlen(text));
}

// l NULL: only whether there is a slot to start from.
static int each_file(const char *dir, const Level *l) {
    size_t cap;
    char name[40], *profile = read_save(dir, "RKB_Profile", &cap);
    int slot = profile ? slot_of(profile) : -1;
    int ok = slot >= 0 && (!l || (edit_profile(profile, cap, l, slot) && write_save(dir, "RKB_Profile", profile)));
    free(profile);
    if (!ok) return 0;
    snprintf(name, sizeof name, "RKB%d_WorldProgress", slot + 1);
    char *world = read_save(dir, name, &cap);
    if (!l || !world) return free(world), world != NULL;
    ok = edit_progress(world, cap, l) && write_save(dir, name, world);
    snprintf(name, sizeof name, "RKB%d_ChapterProgress", slot + 1);
    char *chapter = ok ? read_save(dir, name, &cap) : NULL;
    // a slot without a chapter's file gets the world's, which has the same sections
    if (ok) ok = chapter ? edit_progress(chapter, cap, l) && write_save(dir, name, chapter) : write_save(dir, name, world);
    free(chapter);
    free(world);
    return ok;
}

int level_write_copy(const char *dir, const Level *level) { return each_file(dir, level); }
int level_has_save(const char *save_dir) { return each_file(save_dir, NULL); }

// The game reads ProfileSummary only at boot. Returning to the castle title
// retains three 80-byte slot records, including the last chapter region.
// Match all three records against the outgoing profile while the guest is
// stopped. An unknown layout or a second match must never be written to.
typedef struct {
    uint8_t used, padding[7];
    uint64_t region[2], checkpoint[2];
    int32_t stats[7], team[3];
} SlotSummary;
_Static_assert(sizeof(SlotSummary) == 80, "ProfileSummary slot layout");

static int region_id(const char *s, uint64_t *id) {
    unsigned long long hi, lo;
    if (!s || sscanf(s, "%16llx%16llx", &hi, &lo) != 2) return 0;
    id[0] = hi;
    id[1] = lo;
    return 1;
}

static int summaries(const char *s, SlotSummary expected[3]) {
    static const char *keys[] = {"myLastCompletedChapterRegionNumber", "myLastCompletedChapterNumber",
                                 "myChaptersCompletedCount", "myChallengesCompletedCount",
                                 "myDlcChallengesCompletedCount", "myCollectiblesCount", "myPuzzlePiecesCollectedCount"};
    s = strstr(s, "\"SlotsSummaries\":[");
    for (int i = 0; i < 3; i++) {
        if (!s || !(s = strstr(s, "\"myIsUsed\":"))) return 0;
        expected[i].used = !strncmp(s + strlen("\"myIsUsed\":"), "true", 4);
        const char *key = "\"Region With Inside Chapter Checkpoint\":\"";
        if (!(s = strstr(s, key)) || !region_id(s + strlen(key), expected[i].checkpoint)) return 0;
        for (int j = 0; j < 7; j++) {
            if (!(s = strstr(s, keys[j]))) return 0;
            expected[i].stats[j] = atoi(s + strlen(keys[j]) + 2);
        }
        if (!(s = strstr(s, "\"myTeamMembers\":["))) return 0;
        s = strchr(s, '[');
        for (int j = 0; j < 3; j++) {
            expected[i].team[j] = atoi(s + 1);
            if (j < 2 && !(s = strchr(s + 1, ','))) return 0;
        }
    }
    return 1;
}

static int matches(const SlotSummary *p, const SlotSummary *expected) {
    for (int i = 0; i < 3; i++, p++, expected++)
        if (p->used != expected->used || memcmp(p->checkpoint, expected->checkpoint, 16) ||
            memcmp(p->stats, expected->stats, sizeof p->stats) || memcmp(p->team, expected->team, sizeof p->team))
            return 0;
    return 1;
}

int level_sync(const char *current, const char *target) {
    size_t cap;
    char *from = read_save(current, "RKB_Profile", &cap), *to = read_save(target, "RKB_Profile", &cap);
    SlotSummary before[3] = {0}, after[3] = {0};
    int slot = to ? slot_of(to) : -1;
    int ok = slot >= 0 && from && slot_of(from) == slot && summaries(from, before) && summaries(to, after);
    free(from);
    free(to);
    if (!ok || !kern_paused()) return 0;
    if (!memcmp(before[slot].checkpoint, after[slot].checkpoint, 16)) return 1;
    RtRange alias = mem_layout()->alias;
    SlotSummary *found = NULL;
    for (uint64_t a = alias.base; a < alias.base + alias.size;) {
        RtMemoryInfo m;
        if (mem_query(a, &m) || !m.size || m.base + m.size <= a) return 0;
        a = m.base + m.size;
        if ((m.perm & 3) != 3) continue;
        for (uint64_t p = m.base; p + sizeof before <= a; p += 8) {
            SlotSummary *row = (SlotSummary *)(uintptr_t)p;
            if (row[slot].stats[0] != before[slot].stats[0] || !matches(row, before)) continue;
            if (found) return 0;
            found = row;
        }
    }
    if (!found) return 0;
    SlotSummary *row = found + slot;
    mem_thaw((uintptr_t)row, sizeof *row);
    memcpy(row->checkpoint, after[slot].checkpoint, 16);
    if (!memcmp(row->region, before[slot].checkpoint, 16)) memcpy(row->region, after[slot].checkpoint, 16);
    return 1;
}

// ---- the game's own way to a level: the checkpoint is set in the world of the level, then the game goes on in that world,
// with its loading screen. It takes the thread that updates the game's state, inside a level: the update of its two states
// goes through here from the request on.
#define FLOW_AT 0x3178620        // -> the variable that holds the Game::Flow object
#define LOGIC_AT 0x3179ad0       // -> the one that holds the world logic
#define MAY_LEAVE_FN 0x442830    // (world logic): 1 when the pause menu may leave the level for another one
#define FIND_UNIT_FN 0x435a34    // (region, uid *): its place in the region's list, the list's end when it is not there
#define CHECKPOINT_FN 0x667ea0   // (progress, region, event, keep one that is there): a story checkpoint
#define SET_STEP_FN 0x6697e4     // (story step): back to its first value, at +0x20
#define GO_ON_FN 0x32cf2c        // (flow, region uid *, kind)
enum { GO_ON_KIND = 4, STATES = 2 };
static const struct { uint32_t slot, fn; } updates[STATES] = {{0x2e4e710, 0x343770},    // Exploration
                                                              {0x2e4c710, 0x334d3c}};   // Encounter
static uint64_t update_hook[STATES], to_region[2], to_unit[2];
static int to_event;
static volatile int32_t travel;   // 1 wanted, 2 taken, 3 on the way

static uint64_t *guest(uint64_t a) { return (uint64_t *)(uintptr_t)a; }
static uint64_t object(uint32_t at) { return **(uint64_t **)guest(MOD_MAIN_BASE + at); }

static void hook(int on) {
    for (int i = 0; i < STATES; i++) *guest(MOD_MAIN_BASE + updates[i].slot) = on ? update_hook[i] : MOD_MAIN_BASE + updates[i].fn;
}

static void travel_end(void) {
    if (plat_xchg32(&travel, 0)) hook(0);
}

static int go(Cpu *c, uint64_t flow) {
    uint64_t *logic = guest(object(LOGIC_AT)), *list = logic + 0xa8 / 8, *at = guest(list[0]), *end = guest(list[1]);
    while (at != end && memcmp(guest(guest(*at)[0x78 / 8] + 8), to_region, sizeof to_region)) at++;
    if (at == end) return 0;
    uint64_t *region = guest(*at), progress = region[1];
    uint64_t unit = rt_call(c, MOD_MAIN_BASE + FIND_UNIT_FN, 2, *at, (uint64_t)(uintptr_t)to_unit);
    if (unit == region[0x20 / 8]) return 0;
    rt_call(c, MOD_MAIN_BASE + CHECKPOINT_FN, 4, progress, *at, (uint64_t)to_event, 0ull);
    guest(guest(progress)[0x20 / 8])[0x10 / 8] = unit;
    *(int32_t *)guest(region[0]) = 1;   // the visit is the story's, not a return after it
    int32_t *step = (int32_t *)guest(logic[0x110 / 8] + 0x20), first = *step;
    *step = (int32_t)(at - guest(list[0])) + 1;   // the story stands in this world, as edit_progress writes it
    rt_call(c, MOD_MAIN_BASE + SET_STEP_FN, 1, logic[0x110 / 8]);
    *step = first;
    rt_call(c, MOD_MAIN_BASE + GO_ON_FN, 3, flow, (uint64_t)(uintptr_t)to_region, (uint64_t)GO_ON_KIND);
    return 1;
}

static void update(Cpu *c, uint32_t fn) {
    uint64_t flow = object(FLOW_AT), self = c->x[0];
    // no change of state asked for, nor under way
    if (*(int32_t *)guest(flow + 0x58) == -1 && !*(uint8_t *)guest(flow + 0x88) &&
        (rt_call(c, MOD_MAIN_BASE + MAY_LEAVE_FN, 1, object(LOGIC_AT)) & 1) && plat_cas32(&travel, 2, 1) == 1) {
        if (go(c, flow)) {
            plat_xchg32(&travel, 3);
            return;
        }
        rt_log("level: not one of this story's worlds, over the title then");
        travel_end();
    }
    rt_call(c, MOD_MAIN_BASE + fn, 1, self);
}

static void update_exploration(Cpu *c) { update(c, updates[0].fn); }
static void update_encounter(Cpu *c) { update(c, updates[1].fn); }

void levels_init(void) {
    for (int i = 0; i < STATES; i++)
        if (*guest(MOD_MAIN_BASE + updates[i].slot) != MOD_MAIN_BASE + updates[i].fn) return;   // not the known game version
    update_hook[0] = hostfn_register("<level: exploration>", update_exploration);
    update_hook[1] = hostfn_register("<level: encounter>", update_encounter);
}

// ---- the title screens
static volatile int32_t boot_on;
static volatile int32_t switching;
static volatile int64_t pulse;
static uint64_t started, next_press;
static int direct, opened, quitting;   // direct: the game may still go there itself
static volatile int32_t activated, activate_request;
static const char *volatile ask_unit;
static volatile int32_t ask_state;

void level_ask(const char *unit) {
    ask_unit = unit;
    __atomic_store_n(&ask_state, 1, __ATOMIC_RELEASE);
}

int level_asked(void) { return __atomic_load_n(&ask_state, __ATOMIC_ACQUIRE); }

void level_pause_tick(void) {
    if (level_asked() == 1 && !fs_save_busy() && kern_pause()) {
        plat_xchg32(&ask_state, level_switch(ask_unit) ? 0 : -1);
        kern_resume();
    }
    if (!__atomic_load_n(&activate_request, __ATOMIC_ACQUIRE) || !level_pending() || !kern_pause()) return;
    int status = fs_level_activate();
    if (status < 0) level_cancel();
    if (status > 0) plat_xchg32(&activated, 1);
    if (status) plat_xchg32(&activate_request, 0);
    kern_resume();
}
static volatile int64_t stopped_until;

int level_stopped(void) {
    uint64_t until = (uint64_t)__atomic_load_n(&stopped_until, __ATOMIC_RELAXED);
    return until && plat_now_ns() < until;
}

void level_cancel(void) {
    if (!plat_xchg32(&switching, 0)) return;
    travel_end();
    plat_xchg64(&stopped_until, (int64_t)plat_now_ns() + 8000000000ll);
    rt_log("level: automatic loading stopped; save remains isolated");
}

// Only navigate the game's menus when the corresponding screen is visible.
// Screen observations belong to one replay frame. Buttons expire on game time.
static struct {
    int logo, prompt, story, slots, pause, rows, selected, question;
} screen;

int level_pending(void) { return __atomic_load_n(&switching, __ATOMIC_ACQUIRE); }

int level_switch(const char *unit) {
    const Level *level = levels_at(levels_find(unit));
    if (level_pending() || !fs_level_stage(level)) return 0;
    level_request(unit);
    plat_xchg32(&boot_on, 0);
    started = frame_step_ticks();
    next_press = started + 24;
    opened = quitting = 0;
    plat_xchg32(&activate_request, 0);
    plat_xchg32(&activated, 0);
    plat_xchg64(&stopped_until, 0);
    plat_xchg64(&pulse, 0);
    memset(&screen, 0, sizeof screen);
    to_event = atoi(level->event);
    direct = update_hook[0] && region_id(level->region, to_region) && region_id(level->uid, to_unit);
    plat_xchg32(&switching, 1);
    return 1;
}

// The title logo, story ribbon, file cards, pause dimmer and confirmation
// badge have fixed rectangles on the original 1920x1080 canvas in every language.
void level_ui(unsigned w, unsigned h, const float *v) {
    float x = v[0], y = v[1], right = v[28];
    if (w == 1024 && h == 512 && ((fabsf(x + 614) <= 2 && y < 0) || (x < -800 && y > 150)))
        screen.logo = 1;
    if (w == 128 && h == 128 && y == 0 && fabsf(right - x - 60) <= 1) screen.prompt = 1;
    if (w == 1024 && h == 128) {
        if (fabsf(x + 140) <= 2 && fabsf(y + 118) <= 2) screen.story = 1;
        if (fabsf(x + 230) <= 2 && fabsf(y - 80) <= 2) screen.slots = 1;
    }
    if (w == 1024 && h == 128 && x < -400 && x > -600 && y < 0 && y > -50 && right > 0) {
        if (fabsf(right - x - 768) < 3) screen.selected = ++screen.rows;
        else if (fabsf(right - x - 563) < 3) screen.rows++;
    }
    // The pause artwork changes by world. Its dimmer and stacked ribbons do not.
    if (w == 1 && h == 1 && fabsf(x + 1024) < 2 && fabsf(y + 1024) < 2 && fabsf(right - 1024) < 2)
        screen.pause = 1;
    if (w == 512 && h == 512 && fabsf(x - 162) <= 2 && fabsf(y + 238) <= 2) screen.question = 1;
}

uint64_t level_buttons(uint64_t tick) {
    uint64_t p = (uint64_t)__atomic_load_n(&pulse, __ATOMIC_ACQUIRE);
    return level_pending() && tick < (p >> 8) ? 1ull << (p & 63) : 0;
}

static void press(int button, uint64_t tick) {
    plat_xchg64(&pulse, (int64_t)((tick + 6) << 8) | button);
    next_press = tick + 50;
}

void level_frame(void) {
    if (!level_pending()) return;
    uint64_t tick = frame_step_ticks();
    if (__atomic_load_n(&travel, __ATOMIC_ACQUIRE) == 3) {
        rt_log("level: the game goes there itself");
        travel_end();
        plat_xchg32(&switching, 0);
    } else if (tick - started > 1200) {
        level_cancel();
    } else if (tick >= next_press) {
        if ((screen.logo && screen.prompt) || screen.story || screen.slots) {
            if (!activated) plat_xchg32(&activate_request, 1);
            if (activated) press(B_A, tick);
        } else if (screen.logo) {
            press(B_UP, tick);   // the title's list on another row: up to the story
        } else if (direct && screen.pause && tick - started < 300) {
            press(B_B, tick);   // the pause menu would stay open in the new level
        } else if (direct) {
            direct = 0;
            next_press = tick + 60;
            plat_xchg32(&travel, 1);
            hook(1);
        } else if (screen.pause && screen.rows >= 3 && screen.selected) {
            opened = 1;
            quitting = screen.selected == screen.rows;
            press(quitting ? B_A : B_UP, tick);
        } else if (quitting && screen.question) {
            press(B_A, tick);
            quitting = 0;
        } else if (!opened && !activated) {
            opened = 1;
            press(B_PLUS, tick);
        }
    }
    memset(&screen, 0, sizeof screen);
}

void level_boot_start(void) { plat_xchg32(&boot_on, 1); }

void level_boot_file(const char *path) {
    // Returning from an exploration can resume from the world checkpoint.
    // Both progress files in the temporary slot point to the selected unit.
    if (!path || (!strstr(path, "_ChapterProgress.SAVE") && !strstr(path, "_WorldProgress.SAVE"))) return;
    if (plat_xchg32(&boot_on, 0)) rt_log("level: the game loads the slot");
    if (level_pending() && activated && plat_xchg32(&switching, 0)) {
        travel_end();
        rt_log("level: loading the private save via %s without restart", path);
    }
}

int level_boot_press(uint64_t tick) {
    // after a minute and a half something else is on the screen than the title: the player takes over
    return plat_cas32(&boot_on, 0, 0) && tick > 300 && tick < 5400 && tick % 60 < 6;
}

int level_check(void) {
    char t[2048] = "{\"myNamespace\":\"WorldLogic\",\"myData\":{\"RegionsSaveData\":["
                   "{\"myRegionUID\":\"F7B4C52556D5C0A100000001750F7170\",\"myType\":1.0,\"myUnitUID\":\"AA\"},"
                   "{\"myRegionUID\":\"C7426213570CA94B0000264C676DE05E\",\"myType\":0.0},"
                   "{\"myRegionUID\":\"C7426213570CB009000027516A71FD6F\",\"myType\":0.0},"
                   "{\"myRegionUID\":\"C7426213570CB00F0000275319622715\",\"myType\":0.0}],"
                   "\"World Story Current Step\":1.000000}}";
    char p[512] = "{\"mySlotsInfos\":[{\"LastUsedSlot\":{\"myIndex\":1.0},\"SlotsSummaries\":["
                  "{\"Region With Inside Chapter Checkpoint\":\"R0\"},{\"Region With Inside Chapter Checkpoint\":\"R1\"}]}]}";
    const Level l = {"W02", "BB", "2", "C7426213570CA94B0000264C676DE05E", "", ""};
    return edit_progress(t, sizeof t, &l) && !strstr(t, "\"AA\"") && strstr(t, "\"World Story Current Step\":2.000000}}")
           && strstr(t, "E05E\",\"myType\":1.000000,\"visitPurposeStr\":\"Story\",\"myUnitUID\":\"BB\",\"myUnitEvent\":2.000000},")
           && slot_of(p) == 1 && edit_profile(p, sizeof p, &l, 1) && strstr(p, ":\"R0\"") && !strstr(p, "R1")
           && !edit_progress(p, sizeof p, &l) && slot_of("{}") < 0;
}
