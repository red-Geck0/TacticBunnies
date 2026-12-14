// The level selector's list and its save edit (levels.h). levels.tsv next to the exe is made from the player's own game by
// tools/level_save.py export: the fields of Level in order.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "levels.h"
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
    return plat_getenv("AC_LEVEL", unit, sizeof unit) ? levels_at(levels_find(unit)) : NULL;
}

// "none", not unset: a restart keeps the command line, whose --level only counts while AC_LEVEL is not set
void level_request(const char *unit) { plat_setenv("AC_LEVEL", unit ? unit : "none"); }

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

int level_has_save(const char *save_dir) { return each_file(save_dir, NULL); }
int level_apply(const char *save_dir) { return level_requested() && each_file(save_dir, level_requested()); }

// ---- the title screens
static volatile int32_t boot_on;

void level_boot_start(void) { plat_xchg32(&boot_on, 1); }

void level_boot_file(const char *path) {
    if (path && strstr(path, "_ChapterProgress") && plat_xchg32(&boot_on, 0)) rt_log("level: the game loads the slot");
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
