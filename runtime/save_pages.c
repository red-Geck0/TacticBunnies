// Save pages: more save slots in the game's own LOAD DATA and SAVE screens, a page of slots at a time.
//
// What the game does (1.0.1, seen with AC_TRACE=fs and the game's memory): its save data is GameData.dat and eight
// slot files, SAVE:/SlotData_0.dat .. SlotData_7.dat of 0x151680 bytes each; the LOAD DATA screen shows DATA SLOT A
// (from SlotData_0.dat) and DATA SLOT B (from SlotData_3.dat). At start its save manager reads GameData.dat and then
// every slot file in order, on its I/O thread (SaveDataExecuteThreadLoop, fs_host.c's start-up sweep), and keeps
//   - the first 8 bytes of each slot file (u16 50000, u16 a version, u32 1; zeros for a file that is not there) in a
//     table of 8 entries at manager + 0x10 (manager + 0x18: the count, 8);
//   - each slot file's bytes from offset 8 on, 0x151680 bytes a slot, at 0x700c1f3f60 + slot * 0x151680 in main's
//     .bss (the last 8 bytes of an entry lie past the file's end);
// and the LOAD DATA screen builds its panels from that copy each time it opens: the play time (file offset 0x08, in
// seconds), the date (0x10: u16 year, month, day, hour, minute), the play style (0x1e), the player's name (UTF-16 at
// 0x77754). Loading a slot reads its file from the save again. The manager is reached through main's .bss at
// 0x700b194660; its state (+0x80) and its I/O thread's busy flag (+0x58) are 0 while it is idle.
//
// With save_pages above 1, fs_host.c keeps the other pages' slot files in page folders and swaps a page's files into
// the save on a switch. This file checks before the swap that the game's copy matches the active page's files (a copy
// that lies elsewhere, or one the game changed, refuses the switch) and fills the copy from the new page's files after
// it, both under the save's lock: the game's screens show the new page the next time they open. GameData.dat is shared
// by every page, as the game shares it between its own slots. A switch waits until no game is in progress: from the
// start until a slot is loaded or written, and again once the game reads every slot (fs_host.c).
//
// Controls (only with save_pages above 1): Page Up and Page Down (gfx_window_*.c), Minus held with L or R
// (input_map.c input_save_page_gate), and the Game tab's "Save page" row (ui/menu.cpp). The switch itself runs on the
// presenting thread (save_pages_tick), and a line at the top of the screen says what happened for a few seconds.
#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "fs.h"
#include "host.h"
#include "platform/platform.h"
#include "ui_text.h"

#define MANAGER_REF 0x700b194660ull   // main .bss: the save manager's address
#define SLOT_COPY 0x700c1f3f60ull     // main .bss: the game's copy of slot 0, from file offset 8
#define SLOT_SIZE 0x151680ull         // a slot file, and an entry of the copy
#define SLOTS 8
#define NOTE_NS 5000000000ull

static volatile int32_t g_request;   // page steps asked for and not taken yet (+ forward, - back)
static char g_note[200];
static volatile uint64_t g_note_ns;

int save_pages_count(void) {
    return 1;   // [mrkb] off: pages follow Astral Chain's slot files and its save manager
}

// The save manager, where 1.0.1 keeps it and as it was seen there; 0 otherwise.
static uint64_t manager(void) {
    return 0;   // [mrkb] the addresses below are Astral Chain's
    const RtGuestLayout *L = mem_layout();
    uint64_t m = LD64(MANAGER_REF);
    if ((m & 7) || m < L->heap.base || m - L->heap.base >= L->heap.size) return 0;
    if (LD32(m + 0x18) != SLOTS || !LD64(m + 0x10)) return 0;
    return m;
}

// Bytes [0, n) of slot file k of the save: 1 read, 0 no such file, -1 a file of another size or a failed read.
static int read_slot(const char *dir, int k, uint8_t *buf, uint64_t n) {
    char path[1300];
    snprintf(path, sizeof path, "%s/SlotData_%d.dat", dir, k);
    PlatFile *f = plat_fs_open(path, 0, NULL);
    if (!f) return 0;
    PlatFileId id;
    int ok = plat_file_id(f, &id) && id.size == SLOT_SIZE;
    for (uint64_t done = 0; ok && done < n;) {
        int64_t got = plat_file_pread(f, buf + done, (uint32_t)(n - done), done);
        if (got <= 0) ok = 0;
        else done += (uint64_t)got;
    }
    plat_file_close(f);
    return ok ? 1 : -1;
}

// fs_save_page_switch's check, on the active page's files: the manager idle, and its table and copy what the files hold.
static int copy_matches(const char *dir) {
    uint64_t m = manager();
    if (!m) {
        rt_log("save pages: the save manager is not where 1.0.1 keeps it (main+0xb194660); no switch");
        return FS_PAGE_REFUSED;
    }
    if (LD32(m + 0x80) || LD32(m + 0x58)) return FS_PAGE_BUSY;
    uint64_t table = LD64(m + 0x10);
    int compared = 0;
    for (int k = 0; k < SLOTS; k++) {
        uint8_t head[0x20] = {0};
        int r = read_slot(dir, k, head, sizeof head);
        // A slot without a file says nothing: the game leaves its entry as the heap had it (seen: 0x120 and a heap
        // address in a start with no slot file at all), and its copy unused.
        if (r != 1) continue;
        compared++;
        const uint8_t *entry = (const uint8_t *)(uintptr_t)(table + 8ull * (uint64_t)k);
        const uint8_t *copy = (const uint8_t *)(uintptr_t)(SLOT_COPY + (uint64_t)k * SLOT_SIZE);
        int same = !memcmp(entry, head, 8) && !memcmp(copy, head + 8, sizeof head - 8);
        if (!same) {
            rt_log("save pages: the game's copy of SlotData_%d.dat does not match the file in the save (%s; entry "
                   "%02x%02x%02x%02x %02x%02x%02x%02x, file %02x%02x%02x%02x %02x%02x%02x%02x); no switch", k,
                   r == 1 ? "file" : "no file", entry[0], entry[1], entry[2], entry[3], entry[4], entry[5], entry[6],
                   entry[7], head[0], head[1], head[2], head[3], head[4], head[5], head[6], head[7]);
            for (int j = 0; j < SLOTS; j++) {
                const uint8_t *e = (const uint8_t *)(uintptr_t)(table + 8ull * (uint64_t)j);
                rt_log("save pages:   table entry %d: %02x%02x%02x%02x %02x%02x%02x%02x", j, e[0], e[1], e[2], e[3], e[4],
                       e[5], e[6], e[7]);
            }
            return FS_PAGE_REFUSED;
        }
    }
    if (!compared) rt_log("save pages: the active page has no slot file; the game's copy is taken on the manager's word");
    return FS_PAGE_OK;
}

// fs_save_page_switch's refresh, on the new page's files: the table and the copy as the game's start-up read leaves
// them, zeros for a slot without a file.
static void copy_fill(const char *dir) {
    static uint8_t buf[SLOT_SIZE];   // used under the save's lock only
    uint64_t m = manager();
    if (!m) return;
    uint64_t table = LD64(m + 0x10);
    for (int k = 0; k < SLOTS; k++) {
        uint64_t entry = table + 8ull * (uint64_t)k, copy = SLOT_COPY + (uint64_t)k * SLOT_SIZE;
        mem_thaw(entry, 8);
        mem_thaw(copy, SLOT_SIZE);
        int r = read_slot(dir, k, buf, SLOT_SIZE);
        if (r == 1) {
            memcpy((void *)(uintptr_t)entry, buf, 8);
            memcpy((void *)(uintptr_t)copy, buf + 8, SLOT_SIZE - 8);
            memset((void *)(uintptr_t)(copy + SLOT_SIZE - 8), 0, 8);
        } else {
            if (r < 0) rt_log("save pages: SlotData_%d.dat is not a slot file of %#llx bytes; the slot shows empty", k,
                              (unsigned long long)SLOT_SIZE);
            memset((void *)(uintptr_t)entry, 0, 8);
            memset((void *)(uintptr_t)copy, 0, SLOT_SIZE);
        }
    }
}

static void note(UiTextId id, int page, int pages) {
    if (id == UI_MENU_SAVE_PAGE_NOTE) snprintf(g_note, sizeof g_note, menu_text(id), page, pages);
    else snprintf(g_note, sizeof g_note, "%s", menu_text(id));
    g_note_ns = plat_now_ns();
}

void save_pages_step(int delta) {
    if (delta && save_pages_count() > 1) plat_add32(&g_request, delta);
}

int save_pages_chord_on(void) { return save_pages_count() > 1 && !fs_save_page_in_game(); }

void save_pages_tick(void) {
    int32_t d = plat_xchg32(&g_request, 0);
    if (!d) return;
    int n = save_pages_count(), cur = fs_save_page();
    if (n < 2) return;
    int to = ((cur - 1 + d) % n + n) % n + 1;
    int r = fs_save_page_switch(to, copy_matches, copy_fill);
    static const UiTextId why[] = {[FS_PAGE_OK] = UI_MENU_SAVE_PAGE_NOTE, [FS_PAGE_BUSY] = UI_MENU_SAVE_PAGE_BUSY,
                                   [FS_PAGE_IN_GAME] = UI_MENU_SAVE_PAGE_IN_GAME,
                                   [FS_PAGE_REFUSED] = UI_MENU_SAVE_PAGE_REFUSED,
                                   [FS_PAGE_FAILED] = UI_MENU_SAVE_PAGE_FAILED};
    if (r != FS_PAGE_OK) rt_log("save pages: page %d asked for, page %d stays (%d)", to, cur, r);
    note(why[r], fs_save_page(), n);
}

int save_pages_switch_for_load(int page) {
    if (save_pages_count() < 2 || page > save_pages_count()) return FS_PAGE_FAILED;
    int r = fs_save_page_switch_for(page, 1, copy_matches, copy_fill);
    if (r != FS_PAGE_OK) rt_log("save pages: page %d asked for a load, page %d stays (%d)", page, fs_save_page(), r);
    return r;
}

void save_pages_note_text(const char *text) {
    snprintf(g_note, sizeof g_note, "%s", text);
    g_note_ns = plat_now_ns();
}

const char *save_pages_note(void) {
    uint64_t t = g_note_ns;
    return t && plat_now_ns() - t < NOTE_NS ? g_note : NULL;
}
