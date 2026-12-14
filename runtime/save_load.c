// Direct loads: the save files of every save page, read for the F1 menu's "Load saves" tab, and a load of one of them
// while the game runs, as the game's own LOAD DATA screen asks for it.
//
// What the game does (1.0.1, read from its code and checked against a real save):
//   - DATA SLOT A is SlotData_0.dat and SlotData_1.dat, DATA SLOT B SlotData_2.dat and SlotData_3.dat: two saves a
//     slot, written in turn. GameData keeps an age per file, two u32 a slot at GameData + 12 + slot * 8 (file 2s, then
//     2s+1); the file with the smaller age is the newer one (a tie: 2s). LOAD DATA shows the newer, Continue
//     (main+0x6f6070) loads it, and a save (main+0x6f5ee0) writes the slot's other file, a missing one first, and
//     makes it the newer. The slot a game is in is main .bss 0x700b194678.
//   - SlotData_4.dat .. SlotData_7.dat are checkpoints: the game writes one when a scene starts (main+0x6f57c0, from
//     the scene manager), to a file no slot file names, and keeps its number in the slot data (file offset 0x24);
//     Retry and Continue load it (main+0x6f5e40). They are listed, not loaded.
//   - The request to load a file (main+0x6f5610, which LOAD DATA and the headquarters' screen call): the file at
//     0x700b19467c; for a file of slot s, both ages of s one up and the file's own 0 (it becomes the newer) and the
//     slot in play s (0x700b194678); then the request 3 (load a slot file) at 0x700b194668 and its step 0 at
//     0x700b19466c. The save module's job (main+0x6f1070, every frame on the game's thread) reads the file, copies it
//     over the game's slot data and starts its scene (main+0x6f16e0, main+0x6f2170); the request goes back to 0, or to
//     -1 when the file could not be read. A request of the play style screen comes before it (main+0x6f66c0): with
//     0x700b194688 set, the load takes the play style at 0x700b194684 instead of the save's. LOAD DATA clears it to load
//     with the save's own (main+0x6f66f0), and so does this file.
//   - A slot file: u16 50000, u16 a version, u32 1, then the play time in seconds (0x08), the date (0x10: u16 year,
//     month, day, hour, minute), the file's own number (0x1c) and play style (0x1e, u16 each), the checkpoint it names
//     (0x24, i32, -1 none), the File it is in (0x75660, u32), the player's name (0x77754, UTF-16).
//
// The request is the game's own, written into its memory from the presenting thread: with the F1 menu open the whole
// guest stands still (pause.c), so nothing races it, and the game takes it when the menu closes; with the pause off the
// request goes in with a compare-and-swap, only over an idle one. It is made only while the save manager and the save
// module are idle and no save is being written. A file on another save page is switched in first
// (save_pages_switch_for_load, which checks the game's copy of the slots as a switch on the title screen does): the
// load then makes that page's slot the one in play, so the game's saves go there.
//
// The GOT slots the game reaches these through are checked against 1.0.1's places before anything is read or written.
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "fs.h"
#include "host.h"
#include "platform/platform.h"
#include "save_load.h"
#include "ui_text.h"

#define MAIN 0x7000000000ull
#define SLOT_SIZE 0x151680ull
#define SLOTS 8
#define TAKE_LOG_NS 30000000000ull   // a request the game has not taken in this long gets a line in the log

// The game's places, through its GOT: {GOT slot, the global it holds}, main-relative.
enum { R_REQ, R_STEP, R_FILE, R_SLOT, R_STYLE_SET, R_STYLE_SET2, R_STYLE, R_GAMEDATA, R_MANAGER, R_COUNT };
static const struct { uint32_t got, at; const char *what; } kRefs[R_COUNT] = {
    [R_REQ] = {0xdbf718, 0xb194668, "the save module's request"},
    [R_STEP] = {0xdbf720, 0xb19466c, "its step"},
    [R_FILE] = {0xdbf6e0, 0xb19467c, "the slot file it reads or writes"},
    [R_SLOT] = {0xdbf6f8, 0xb194678, "the slot in play"},
    [R_STYLE_SET] = {0xdbf700, 0xb194688, "the play style override"},
    [R_STYLE_SET2] = {0xdbf708, 0xb19468c, "its second flag"},
    [R_STYLE] = {0xdbf6e8, 0xb194684, "the play style it sets"},
    [R_GAMEDATA] = {0xdb9540, 0xa3d7aa0, "GameData"},
    [R_MANAGER] = {0xdbf6d0, 0xb194660, "the save manager's address"},
};
static uint64_t g_ref[R_COUNT];

static int refs_ok(void) {
    static int ok = -1;
    if (ok >= 0) return ok;
    ok = rt_game_version == 101;
    if (!ok) rt_log("save load: game version %d; direct loads need 1.0.1", rt_game_version);
    for (int i = 0; ok && i < R_COUNT; i++) {
        uint64_t v = LD64(MAIN + kRefs[i].got);
        if (v != MAIN + kRefs[i].at) {
            rt_log("save load: %s is at %#llx, not main+%#x; no direct loads", kRefs[i].what, (unsigned long long)v,
                   kRefs[i].at);
            ok = 0;
        }
        g_ref[i] = v;
    }
    return ok;
}

// The save manager as save_pages.c finds it, 0 when it is not (yet) there.
static uint64_t manager(void) {
    const RtGuestLayout *L = mem_layout();
    uint64_t m = LD64(g_ref[R_MANAGER]);
    if ((m & 7) || m < L->heap.base || m - L->heap.base >= L->heap.size) return 0;
    if (LD32(m + 0x18) != SLOTS || !LD64(m + 0x10)) return 0;
    return m;
}

// ---- reading the files

static int pread_all(PlatFile *f, void *buf, uint32_t n, uint64_t at) {
    for (uint32_t done = 0; done < n;) {
        int64_t got = plat_file_pread(f, (uint8_t *)buf + done, n - done, at + done);
        if (got <= 0) return 0;
        done += (uint32_t)got;
    }
    return 1;
}

static void utf16_to_utf8(const uint8_t *s, int units, char *out, size_t cap) {
    size_t k = 0;
    for (int i = 0; i < units; i++) {
        uint32_t c = s[2 * i] | (uint32_t)s[2 * i + 1] << 8;
        if (!c) break;
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < units) {
            uint32_t lo = s[2 * i + 2] | (uint32_t)s[2 * i + 3] << 8;
            if (lo >= 0xdc00 && lo < 0xe000) c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00), i++;
        }
        char b[4];
        int n = c < 0x80 ? (b[0] = (char)c, 1)
              : c < 0x800 ? (b[0] = (char)(0xc0 | c >> 6), b[1] = (char)(0x80 | (c & 0x3f)), 2)
              : c < 0x10000 ? (b[0] = (char)(0xe0 | c >> 12), b[1] = (char)(0x80 | (c >> 6 & 0x3f)),
                               b[2] = (char)(0x80 | (c & 0x3f)), 3)
                            : (b[0] = (char)(0xf0 | c >> 18), b[1] = (char)(0x80 | (c >> 12 & 0x3f)),
                               b[2] = (char)(0x80 | (c >> 6 & 0x3f)), b[3] = (char)(0x80 | (c & 0x3f)), 4);
        if (k + (size_t)n >= cap) break;
        memcpy(out + k, b, (size_t)n);
        k += (size_t)n;
    }
    out[k] = 0;
}

// 1 an entry (e->ok says whether the game would take it), 0 no such file.
static int read_entry(int page, int k, SaveLoadEntry *e) {
    char path[1300];
    if (!fs_save_page_file(page, k, path, sizeof path)) return 0;
    PlatFile *f = plat_fs_open(path, 0, NULL);
    if (!f) return 0;
    memset(e, 0, sizeof *e);
    e->page = page, e->file = k, e->checkpoint = -1;
    PlatFileId id;
    uint8_t h[0x28], name[0x40];
    uint32_t chapter = 0;
    int ok = plat_file_id(f, &id) && id.size == SLOT_SIZE && pread_all(f, h, sizeof h, 0) &&
             pread_all(f, &chapter, 4, 0x75660) && pread_all(f, name, sizeof name, 0x77754);
    plat_file_close(f);
    if (!ok || (h[0] | h[1] << 8) != 50000) return 1;
    e->ok = 1;
    memcpy(&e->play_s, h + 0x08, 4);
    memcpy(e->date, h + 0x10, sizeof e->date);
    e->style = h[0x1e] | h[0x1f] << 8;
    int32_t cp;
    memcpy(&cp, h + 0x24, 4);
    e->checkpoint = cp >= 4 && cp < SLOTS ? cp : -1;
    e->chapter = chapter < 100 ? (int)chapter : 0;
    utf16_to_utf8(name, sizeof name / 2, e->name, sizeof e->name);
    return 1;
}

int save_load_scan(SaveLoadEntry *out, int cap) {
    int n = 0, pages = save_pages_count();
    for (int p = 1; p <= pages; p++)
        for (int k = 0; k < SLOTS && n < cap; k++)
            if (read_entry(p, k, &out[n])) n++;
    return n;
}

static uint64_t ages_at(int file) { return g_ref[R_GAMEDATA] + 12 + 8ull * (uint64_t)(file >> 1); }

int save_load_newer(int file) {
    if (file < 0 || file > 3 || !refs_ok()) return -1;
    int32_t a = (int32_t)LD32(ages_at(file)), b = (int32_t)LD32(ages_at(file) + 4);
    return (file & ~1) + (a > b);
}

// ---- the request

static const char *file_name(int k) {
    static char b[4][24];
    static int i;
    char *s = b[i++ & 3];
    snprintf(s, sizeof b[0], "SlotData_%d.dat", k);
    return s;
}

static void note(UiTextId id, ...) {
    char s[200];
    va_list ap;
    va_start(ap, id);
    vsnprintf(s, sizeof s, menu_text(id), ap);
    va_end(ap);
    save_pages_note_text(s);
}

// The request under way, with what it changed, to undo when the game cannot load the file.
static struct {
    int on, page, file, from;   // from: the page that was active before, when the load switched pages; 0 none
    int back;                   // a failed load's page switch back is still to do
    uint32_t file_was, slot_was, ages_was[2], style_was[3];
    uint64_t at_ns;             // kern_guest_ns when asked
    int took_logged;
} g_pend;

int save_load_pending(void) { return g_pend.on || g_pend.back; }

static void thaw_globals(void) {
    mem_thaw(g_ref[R_MANAGER], 0x30);   // 0x700b194660 .. the play style flags
    mem_thaw(g_ref[R_GAMEDATA], 12 + 8 * 4);
}

int save_load_request(int page, int file) {
    if (file < 0 || file > 3 || page < 1 || page > save_pages_count() || !refs_ok()) return SAVE_LOAD_REFUSED;
    if (save_load_pending()) return SAVE_LOAD_BUSY;
    uint64_t m = manager();
    if (!m) return SAVE_LOAD_REFUSED;
    int32_t req = (int32_t)LD32(g_ref[R_REQ]);
    if (LD32(m + 0x80) || LD32(m + 0x58) || fs_save_busy() || (req != 0 && req != -1)) {
        rt_log("save load: busy (manager %u/%u, request %d, save writing %d); %s of page %d not loaded",
               LD32(m + 0x80), LD32(m + 0x58), req, fs_save_busy(), file_name(file), page);
        return SAVE_LOAD_BUSY;
    }
    int from = fs_save_page();
    if (page != from) {
        int r = save_pages_switch_for_load(page);
        if (r == FS_PAGE_BUSY) return SAVE_LOAD_BUSY;
        if (r == FS_PAGE_REFUSED) return SAVE_LOAD_REFUSED;
        if (r != FS_PAGE_OK) return SAVE_LOAD_PAGE_FAILED;
    }
    SaveLoadEntry e;
    if (!read_entry(page, file, &e) || !e.ok) {
        rt_log("save load: %s of page %d is not a slot file the game takes; nothing loaded", file_name(file), page);
        if (page != from && save_pages_switch_for_load(from) != FS_PAGE_OK)
            rt_log("save load: page %d could not be put back; page %d stays in the save", from, page);
        return SAVE_LOAD_MISSING;
    }
    thaw_globals();
    uint64_t ages = ages_at(file);
    g_pend.page = page, g_pend.file = file, g_pend.from = page != from ? from : 0, g_pend.back = 0;
    g_pend.file_was = LD32(g_ref[R_FILE]);
    g_pend.slot_was = LD32(g_ref[R_SLOT]);
    g_pend.ages_was[0] = LD32(ages), g_pend.ages_was[1] = LD32(ages + 4);
    g_pend.style_was[0] = LD32(g_ref[R_STYLE_SET]), g_pend.style_was[1] = LD32(g_ref[R_STYLE_SET2]);
    g_pend.style_was[2] = LD32(g_ref[R_STYLE]);
    // main+0x6f5610 for this file, and main+0x6f66f0 before it: the save's own play style
    ST32(g_ref[R_FILE], (uint32_t)file);
    ST32(ages, g_pend.ages_was[0] + 1);
    ST32(ages + 4, g_pend.ages_was[1] + 1);
    ST32(ages + 4 * (uint64_t)(file & 1), 0);
    ST32(g_ref[R_SLOT], (uint32_t)(file >> 1));
    ST32(g_ref[R_STYLE_SET], 0);
    ST32(g_ref[R_STYLE_SET2], 0);
    ST32(g_ref[R_STYLE], 0xffffffffu);
    ST32(g_ref[R_STEP], 0);
    if (plat_cas32((volatile int32_t *)(uintptr_t)g_ref[R_REQ], 3, req) != req) {   // the game asked for something meanwhile
        ST32(g_ref[R_FILE], g_pend.file_was);
        ST32(ages, g_pend.ages_was[0]);
        ST32(ages + 4, g_pend.ages_was[1]);
        ST32(g_ref[R_SLOT], g_pend.slot_was);
        ST32(g_ref[R_STYLE_SET], g_pend.style_was[0]);
        ST32(g_ref[R_STYLE_SET2], g_pend.style_was[1]);
        ST32(g_ref[R_STYLE], g_pend.style_was[2]);
        if (g_pend.from && save_pages_switch_for_load(from) != FS_PAGE_OK)
            rt_log("save load: page %d could not be put back; page %d stays in the save", from, page);
        rt_log("save load: the game made a request of its own meanwhile; %s of page %d not loaded", file_name(file), page);
        return SAVE_LOAD_BUSY;
    }
    g_pend.on = 1;
    g_pend.at_ns = kern_guest_ns();
    g_pend.took_logged = 0;
    rt_log("save load: asked the game to load %s of page %d (DATA SLOT %c, File %02d, %s, %u s played; slot in play "
           "was %d, ages %u %u)",
           file_name(file), page, file < 2 ? 'A' : 'B', e.chapter, e.name, e.play_s, (int)g_pend.slot_was,
           g_pend.ages_was[0], g_pend.ages_was[1]);
    note(UI_MENU_LOAD_NOTE_LOADING, file_name(file), page);
    return SAVE_LOAD_STARTED;
}

void save_load_tick(void) {
    if (g_pend.back) {   // a failed load's page switch back, until the save lets it
        if (save_pages_switch_for_load(g_pend.from) == FS_PAGE_OK || ++g_pend.back > 600) {
            if (g_pend.back > 600) rt_log("save load: page %d could not be put back; page %d stays", g_pend.from, g_pend.page);
            g_pend.back = 0;
        }
        return;
    }
    if (!g_pend.on) return;
    int32_t req = (int32_t)LD32(g_ref[R_REQ]);
    if (req == 3) {
        if (!g_pend.took_logged && kern_guest_ns() - g_pend.at_ns > TAKE_LOG_NS) {
            g_pend.took_logged = 1;
            rt_log("save load: the game has not finished the load in 30 s of play (step %u)", LD32(g_ref[R_STEP]));
        }
        return;
    }
    g_pend.on = 0;
    if (req != -1) {
        rt_log("save load: the game loaded %s of page %d in %.2f s of play", file_name(g_pend.file), g_pend.page,
               (double)(kern_guest_ns() - g_pend.at_ns) / 1e9);
        note(UI_MENU_LOAD_NOTE_DONE, file_name(g_pend.file), g_pend.page);
        return;
    }
    // The game could not read the file: the game in play goes on, so its slot and ages go back.
    thaw_globals();
    uint64_t ages = ages_at(g_pend.file);
    ST32(g_ref[R_FILE], g_pend.file_was);
    ST32(ages, g_pend.ages_was[0]);
    ST32(ages + 4, g_pend.ages_was[1]);
    ST32(g_ref[R_SLOT], g_pend.slot_was);
    plat_cas32((volatile int32_t *)(uintptr_t)g_ref[R_REQ], 0, -1);
    rt_log("save load: the game could not load %s of page %d; the slot in play and the ages are back", file_name(g_pend.file),
           g_pend.page);
    note(UI_MENU_LOAD_NOTE_FAILED, file_name(g_pend.file));
    if (g_pend.from) g_pend.back = 1;
}
