// Direct loads (save_load.c): the save files of every save page, and a load of one of them while the game runs, without
// the game's own LOAD DATA screen. The F1 menu's "Load saves" tab (ui/menu.cpp) uses it. Presenting thread only.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int page, file;        // the save page (from 1) and SlotData_<file>.dat
    int ok;                // 1 a slot file the game would take (size and header), 0 another file of that name
    uint32_t play_s;       // play time, seconds
    uint16_t date[5];      // when it was saved: year, month, day, hour, minute
    int style;             // play style: 1 Casual, 2 Pt Standard, 3 Pt Ultimate, 4 Unchained (others: as read)
    int chapter;           // the File the save is in
    int checkpoint;        // the checkpoint file (4..7) this save names, -1 none
    char name[64];         // the player's name, UTF-8
} SaveLoadEntry;

enum { SAVE_LOAD_MAX = 99 * 8 };
enum { SAVE_LOAD_STARTED, SAVE_LOAD_BUSY, SAVE_LOAD_REFUSED, SAVE_LOAD_PAGE_FAILED, SAVE_LOAD_MISSING };

// Every slot file of every page (1 .. save_pages_count()), in page and file order; returns how many went into out.
int save_load_scan(SaveLoadEntry *out, int cap);
// For a file of the active page's DATA SLOT A (0, 1) or B (2, 3): which of the slot's two files the game takes as the
// newer one (GameData's ages), the one its LOAD DATA shows and Continue loads; -1 when the game's data is not where
// 1.0.1 keeps it.
int save_load_newer(int file);
// Asks the game to load page's SlotData_<file>.dat (0..3) as its LOAD DATA screen does, switching pages first when
// page is not the active one. The game takes the request when it runs next: with the menu open it stands still, so
// the caller closes the menu. SAVE_LOAD_STARTED or why not.
int save_load_request(int page, int file);
// A request is under way (taken or not): 1.
int save_load_pending(void);
// Every frame: follows a request to its end, says it in the line at the top of the screen, and undoes it when the game
// could not load the file.
void save_load_tick(void);

#ifdef __cplusplus
}
#endif
