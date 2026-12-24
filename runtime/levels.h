// The level selector (levels.c): the game's story units, and a start of the game at one of them.
#pragma once
#include <stdint.h>

// The game keeps checkpoints in explorations only: uid is the one to stand in, event "1" at its start, "2" at its end (a
// battle starts from the end of the exploration before it).
typedef struct { const char *unit, *uid, *event, *region, *chapter, *label; } Level;
void levels_init(void);                        // before hostfn_seal
int levels_count(void);                        // 0 without levels.tsv; the rows of a chapter follow each other
const Level *levels_at(int i);                 // NULL out of range
int levels_find(const char *unit);             // the index, -1 unknown
int levels_print(const char *text);            // --levels: the names holding text (NULL: all)

// TB_LEVEL=<unit> in the environment (--level, the menu's Levels tab): this start plays a copy of the player's save that
// stands at the unit, under <profile>/levels (fs_host.c level_storage). The player's own save is only read.
const Level *level_requested(void);            // NULL: a normal start
void level_request(const char *unit);          // for the next start; NULL: the player's own save
int level_has_save(const char *save_dir);      // the save has a slot to start from
int level_write_copy(const char *dir, const Level *level);
// Stage while the guest is paused. From inside a level the game then goes there itself. Otherwise the selector presses its
// way over the title: activate there, after the outgoing autosave.
int fs_level_stage(const Level *level);
int fs_level_activate(void);
int level_sync(const char *current, const char *target);
void level_pause_tick(void);
int level_switch(const char *unit);
void level_ask(const char *unit);               // level_switch at the next present, from any thread
int level_asked(void);                         // 1 not done yet, 0 done, -1 it was refused
int level_pending(void);
int level_stopped(void);
void level_cancel(void);
void level_ui(unsigned width, unsigned height, const float *quad);
void level_frame(void);
uint64_t level_buttons(uint64_t tick);
int fs_level_ready(void);                      // level_has_save of the player's own save (fs_host.c)
// The title screens press A until the game reads the slot's checkpoint.
void level_boot_start(void);
void level_boot_file(const char *path);        // a save file the game opened for reading
int level_boot_press(uint64_t tick);           // 1: A is down at this 60 Hz tick
int level_check(void);                         // --probe-cfg: the save edit on a sample; 1 ok
