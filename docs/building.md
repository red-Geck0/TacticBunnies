# Building from source

Windows 10 or later, an x86-64 CPU with AVX2 and FMA, and a GPU with Vulkan 1.3 and `VK_EXT_external_memory_host`.

## Toolchain

`toolchain/` (llvm-mingw, Python, Ninja, SDL3, Opus and the shader translator `ac_xlate.exe`) is not in the repository
and is not built by it: copy it from a release of this project. A change to the dump extraction (`tools/nxextract`)
needs Rust (`cargo build --release --manifest-path tools/nxextract/Cargo.toml`, then copy `nxextract.exe` to
`toolchain/bin/`; for a release set `RUSTFLAGS=--remap-path-prefix=<your home folder>=.`, or the program names it). Rebuilding the shader translator from `tools/xlate/`
(`tools/build_xlate.py`) needs the .NET 10 SDK and the Visual Studio Build Tools; a change to its sources changes the
translator's identity, and every stored shader is then translated again.

## Build

1. `toolchain/python/python.exe tools/install.py --folder <dir>` or `--game <xci|nsp> [--update <nsp>] --keys <prod.keys>`
   does everything: it unpacks your game into `targets/` and builds it. `tools/data/expected-mrkb.json` has the hashes
   of the version this port handles; another one is refused.
2. `sh tools/dev_build.sh --full` lifts the game code to C (`recomp/gen.py` into `generated/mrkb/`, about 10
   minutes) and compiles it with the runtime (`tools/build_game.py`) into `build/mrkb/tacticbunnies.exe`. A `--full`
   run that was stopped goes on where it was at the next `--full`.
3. After a change, `sh tools/dev_build.sh` compiles only what changed (a change to `runtime/cpu.h` or another header the
   generated code includes recompiles all of it). `--progress` prints every line; the whole log is in
   `build/logs/build.log`. The build refuses to run while the game is running.

Besides the game, the build writes into `build/mrkb/` from your own dump: the button prompts (`tools/make_prompts.py`),
our settings in the game's own menus and the start without logos (`tools/make_menu.py`, `runtime/game_menu.c`), the level list (`levels.tsv`,
`tools/level_save.py`) and the launcher's fonts (`fonts/`). An installation, an update or "Compile build" (`--progress`)
ends with every shader of the game translated and built (`tools/prepare_shaders.py`, about three minutes on an SSD,
350 MB); a developer's build leaves them to the game. None of it goes into the repository.

Settings live in `tacticbunnies.ini` next to `tacticbunnies.exe` ([tacticbunnies.ini.example](../tacticbunnies.ini.example)
lists them). Saves go to `saves/` (`TB_PROFILE_DIR` names another folder: test on a copy of it). A start that finds
only the `build/profile-mrkb` of version 0.1.0 renames it to that (`move_old_saves`, `runtime/main.c`). The default folders are
baked in relative to the exe, so the project folder can be moved.

## Launcher and first start (Kingdom Battle)

`sh tools/dev_build.sh` (`tools/dev_build.py`) builds the game and `TacticBunnies Launcher.exe` into `build/mrkb/`;
`--full` makes everything again from `targets/`. `launcher/launcher.cpp` is a program of its own (SDL3, Dear ImGui).
It is drawn like the game's own menus, in the game's menu fonts, which the build copies from your dump into
`build/mrkb/fonts/` (never into the repository; without them it uses Windows' fonts). Up/down choose (left/right on the
upscaler cards), A/Enter selects, B/Esc goes back; LB/RB or Q/E switch the settings tabs, which the D-pad never reaches; the mouse reaches everything.
The prompts show the buttons of what was used last (Xbox, PlayStation or Nintendo by `prompts`, or the keys).

| Entry | Runs |
|---|---|
| Install game | `tools/install.py`; only while there is no build. Its `!! ` line is what the launcher tells the player |
| Play | `tacticbunnies.exe` |
| Settings | The pages and rows of the game's own settings menu, then the launcher's two (Skip intro, Check for updates). The launcher asks `tacticbunnies.exe --settings` for them and has them changed there (`menu_serve`, `runtime/ui/menu.cpp`), so there is one list. Changes save immediately to the game's `tacticbunnies.ini`. |
| Saves | The game's save, its three automatic backups (`save-backup/`) and those made here (`backups/`). A restored or imported save goes in with the steps of the game's own commit (`runtime/fs_host.c`), and the one it replaces becomes a backup |
| Check for updates | In a release only. `tools/update.py check` at the launcher's start (`UPDATE_CHECK=0` turns that off) and on request; `tools/update.py install` once the player agreed |
| Update build / Compile build | `tools/dev_build.py` (only in a copy of the repository) / `tools/dev_build.py --full` |
| Compile shaders | `tacticbunnies.exe --compile-shaders`: every stored shader, for the GPU of the settings |
| Upscaler files | `tools/upscaler_files.py nvidia|intel|amd`, after the player accepted the licence |

[RecompLauncher](https://recomplauncher.com) reads `recomplauncher.json`: it runs `tools/install.py` with `RECOMPLAUNCHER=1` as the
build step, again after every new release and then without the game, and starts `tacticbunnies.exe` itself. `build/files.txt` is the file
list of the release the game was last built from; with it the step sees what changed. A setting that is renamed or gets
another default or value in `runtime/cfg.c` has to change there too. The launcher and `tools/update.py` leave updates to it.

Translated shaders belong to one kind of GPU. A start that misses some of those met in earlier play shows the "Compiling
shaders" screen (`prepare_run`, `runtime/gfx_window_probe.c`; `layout_prepare`, `runtime/ui/menu.cpp`) until they are
done; its "Play now" (A, Enter, B, Esc or a click) starts the game at once and the rest is translated behind it. The
installation prepares every shader for the GPU in use, so the screen comes only after a change of GPU. Timed runs
(`--seconds`) have no screen and wait at most ten seconds (`WARM_WAIT_MS`, `runtime/gfx_shader.c`); `--shot` runs skip
all of this. To test the screen, `TB_SHADER_CACHE` names a folder with only an `in` folder of stored inputs, and
`TB_PIPELINE_CACHE` a file beside a copy of `pipeline-keys.bin`.

Checks: `python tools/upscaler_files.py test`, and `KB_LAUNCHER_TEST` (keys, `CLICK:x:y` and `HOVER:x:y` in 1280x720
layout units, `SHOT=`, for the launcher, `launcher.cpp`). Run it from a copy of `build/mrkb/`: a changed setting is saved.

In Settings, Display controls the window dimensions. Fullscreen, borderless or exclusive, uses the monitor's current mode.
Picture shape controls how the 16:9 game image is presented. Keep aspect ratio centres it with bars.
Stretch to fill stretches the original image. Expand view adjusts the camera projection to reveal
more scenery at the sides on ultrawide screens and above and below on taller screens. The internal
render targets stay 16:9. The game still decides which objects to draw using its original view,
so objects near the new edges may pop in. HUD area can follow the picture edges, retain its 16:9
proportions in the centre, or use a 90% safe area. These choices also apply to game UI panels.
With Expand view, the title and mode selection keep their original UI proportions over the expanded
castle scene, regardless of the gameplay HUD area. The logo and copyright follow the left corners,
the mode list follows the right edge and the start prompt stays centred.
The window and picture shape can change during
play. Internal resolution takes effect at restart.

On Windows the launcher and game test shader cache access by writing and reopening a temporary file.
If directory enumeration fails, the game can still look up individual shaders by name. If the
read/write test fails, the game tries `%LOCALAPPDATA%\TacticBunnies\shader-cache` automatically.
The first run there may recompile shaders. If both locations fail, check free space and write
permissions or set `shader_cache` in `tacticbunnies.ini` to a writable directory and restart.

## Release

`toolchain/python/python.exe tools/make_release.py [out dir]` packs the launcher and only what installing
and playing needs (`KEEP` and `DROP` in the script: a new file the build reads has to be named there) into
`TacticBunnies-<VERSION>-windows.zip` (after a `tools/dev_build.sh`). `tools/release_readme.txt` is its README.txt. In it
the launcher stands at the top as `TacticBunnies.exe` and works on `build/mrkb/` below it. The script refuses game files, keys and the vendors'
DLLs. It says "DO NOT PUBLISH" while `toolchain/licenses/` lacks one of the licence texts it names.

To publish: raise `VERSION`, build, make the zip, and put it on a GitHub release with the tag `v<VERSION>`, under the zip's
own name. Launchers offer it as soon as it is there; pre-releases are ignored. The first four lines of the description
(headings left out) are what the launcher shows. `tools/data/files.txt` in the zip lists its files: an update replaces what
differs, removes what the new list no longer has and touches nothing else. A change in `recomp/` or the compiler makes the
player's PC build everything again. To try it without GitHub, set `TB_UPDATE_URL` to an answer in the form of its
`releases/latest` (`tools/update.py test` checks the parts).

Test a release in an unpacked copy: one install from a folder, and `tools/install.py` with a base game alone, which it
must refuse.

## Level selector (Kingdom Battle)

F2, or Minus + L + R held for a moment, opens the menu at its Levels tab: 191 explorations and battles by world and
chapter. D-pad and A choose, B goes back to the chapters, then closes. After confirmation the game goes to the level
itself, in the same process and with its own loading screen. From the title screen there is no level to leave yet, so the
selector presses A through the title menus; B stops that, and it stops after 20 seconds of game time. The session stays
temporary even then. To start directly from a command line:

    tacticbunnies.exe --levels [text]               the names, e.g. W02_C05_B01_MidBoss
    tacticbunnies.exe --level W02_C05_B01_MidBoss

A level is played in a copy of the save slot used last, in `<profile>/levels`, made anew for each selection. The player's own
save is only read. "Return to my own save" restarts the game to reconnect to it. A normal start also uses it.
Without a started game there is nothing to copy and the game starts as usual.

The game keeps checkpoints in explorations only, so a battle starts at the end of the exploration before it, scenes have
no row, and neither have the battles that directly follow another one (W04_C05_B02, W04_C08_B03 and B04). Challenges,
co-op maps and the Donkey Kong story are not listed. `tools/dev_build.py` makes `levels.tsv` from the player's own game
(`tools/level_save.py export`); `runtime/levels.c` reads it, sets the game's checkpoint and edits the copy.

## Texts and translations

The text the port itself shows (the in-game menu, the performance overlay and the game's name-entry keyboard) is not
in the C code except for English:

- `runtime/ui_text.h`: the `UiTextId` enum, one id per string.
- `runtime/ui_text.c`: `text_en`, the English text of every id, compiled in. It is the fallback of every id in every
  language, so the game always has a text to show.
- `lang/<tag>.po`: one file per other language, in gettext's PO format (Poedit or any text editor). An entry is
  `msgctxt` = the id's name, `msgid` = the English source, `msgstr` = the translation. Two kinds: a **menu catalog**
  (`it`, `ru`, `pt-BR`, `zh-Hans`) has every id and is offered in the Menu tab; a **keyboard catalog** (`ja`, `fr`,
  `de`, `es`, `nl`, `pt`, `zh-Hant`, `ko`) has only the `UI_SWKBD_*` ids, which the name-entry keyboard uses in that
  game language.
- `lang/messages.pot`: the template a new language starts from (generated, committed).
- `runtime/ui_text_keys.inc`: the id names the runtime matches `msgctxt` against (generated, committed).
- `lang/*.mo`: the compiled catalogs the runtime reads. Build outputs: ignored by git, never committed.

`tools/ui_text_catalogs.py` turns the `.po` files into `.mo` files, and **`build_game.py` runs it before every build**
and copies the `.mo` files into `build\mrkb\lang\` beside the executable, which reads them at start (`TB_LANG_DIR`
points elsewhere). A build without them runs with an English menu, and `--probe-services` fails. Run it
by hand (`.venv\Scripts\python tools\ui_text_catalogs.py`) after editing a `.po` without building, and
`--check` to validate the committed files without writing anything.

It works like gettext's `msgmerge`, so a change of the English text never stops the build:

- **A new string**: add its id to the enum in `ui_text.h` and its English to `text_en`. The next build adds it to
  `messages.pot` and, with an empty `msgstr`, to every menu catalog; it shows in English until it is translated.
- **A changed English text**: its translations stay, marked `#, fuzzy` with the old English on a `#| msgid` line. A
  fuzzy entry is left out of the `.mo` (the menu shows the new English) until the translation is checked and the flag
  removed. The runtime also refuses any entry whose `msgid` is not this build's English, so a stale `.mo` cannot show
  an outdated sentence.
- **Translating**: fill in `msgstr` and delete `#, fuzzy` where it is set. Keep `msgctxt` and `msgid` as they are,
  and keep the printf conversions (`%s`, `%d`, `%.1f`...) of the English, in the same order: the menu formats the
  translation with the English arguments.
- **A new language**: copy `messages.pot` to `lang/<tag>.po` (the tag the game and Windows use: `fr`, `es`, `ja`...),
  fill in `Language`, `X-Language-Name` (the language's own name) and, for Japanese, Korean or Chinese,
  `X-Font-Lang` (the system font that draws it), then translate. Delete the entries left empty, or keep them:
  they show in English.

The build prints untranslated and fuzzy entries as warnings. It fails on a malformed file, a header without those
fields, an unknown `msgctxt`, or a translation the runtime would refuse: other printf conversions than the English,
a keyboard text over the Switch keyboard's limits, or a menu text over 1792 bytes (the description pane keeps 256 of
its 2048 for a note). `--probe-services` checks the loaded catalogs, sample texts of each kind and a hand-made
catalog.

## Linux

The runtime has Linux back ends from the code base this port started from: SDL3 for the window, input and menu
(`*_sdl.c` in place of `*_win.c`) and `runtime/platform/linux.c` for `platform.h`, and `tools/build_game.py` builds
on Linux with the system's clang, lld and Ninja. This game has not been built or run on Linux.

## Checks

Before a commit:

- `python tools/check_content.py --staged`: nothing game-derived is staged.
- `build\mrkb\tacticbunnies.exe --selftest`: layout, dispatch table and host-function registry, without game files.

A change to the host's texts (`runtime/ui_text.*`, `lang/*.po`, `tools/ui_text_catalogs.py`) passes
`.venv\Scripts\python tools\ui_text_catalogs.py --check`, `tests\ui_text_catalogs_test.py` (the tool's rules, no game
files) and `tacticbunnies.exe --probe-services`, which needs the
compiled catalogs beside the executable (`build_game.py` puts them there; "Texts and translations").

A change to our settings in the game's menus (`tools/make_menu.py`, `runtime/game_menu.c`) is checked by hand, in the pause
menu and in the main menu: the game's own rows still do what they say, every page behind "TacticBunnies settings", with a
value changed on each, Level Select, Quit Game, and `tacticbunnies.ini` looked at after the page is closed. The rows come from the F1 menu (`menu_page_rows`), so a new row
there needs nothing here; one that is only drawn there (a button, a text) does not appear in the game's page.

A change to `tools/prepare_shaders.py`, or to the inputs or keys of `runtime/gfx_shader.c` (raise the script's `VERSION`),
is checked by a first start with only the prepared shaders (no `pipeline-keys.bin`, `shader-answers.bin`): its log has no
"translated" line in a battle. A change to `tools/pack_shader_cache.py` passes `tests/pack_shader_cache_test.py`.

A change to the button prompts (`tools/make_prompts.py`, `runtime/romfs.c` overlay_init) passes
`tacticbunnies.exe --probe-cfg`, which checks the prompts pick and folders (input_map.c); a change to the settings
passes it too, and `tests/settings_pages_test.py` (what the launcher is told by `--settings`).

The lifter (`recomp/`) and the CPU headers (`runtime/cpu.h`, `runtime/simd.h`) are checked against Unicorn. Every lifter
change passes these, all run with `.venv`:

| Test | Checks | Game files |
|---|---|---|
| `tests\diff\lift.py` | instructions sampled from the extracted modules; `--coverage` lists every word the lifter rejects or traps | yes |
| `tests\diff\simd.py` | the whole FP/SIMD encoding space | no |
| `tests\diff\atomic.py` | exclusive load/store sequences and ARMv8.1 atomics | no |
| `tests\diff\func.py` | whole functions as the generator emits them, loops, jump tables and calls included (calls go to a stub that checks the registers at the call); `--abi-trust --ipa generated\mrkb\ipa.json` for the default lift's register syncs, without them for `gen.py --no-abi-trust` | yes |
| `tests\flags_check.py` | the function-local flag helpers of `runtime\cpu.h` against its packed ones | no |
| `tests\excl_mt.py` | the exclusive monitor helpers under contention, a changed value and a restored one (ABA, which the compare-and-swap does not see: reported, not failed), on several threads | no |
| `tests\excl_windows.py` | every exclusive window of the game's modules computes from registers alone (no memory access or call between the load and the store exclusive), the condition under which the compare-and-swap of `cpu.h` behaves as hardware; must report 0 windows | yes |
| `tests\jumptables_check.py` | `recomp/jumptables.py` against a Unicorn oracle; must report 0 disagreements and 0 unverified bases | yes |
| `tests\vlocals_check.py` | the V-locals syncs (`recomp/vlocals.py`) on the lifted chunks of `generated\mrkb`, the patch helper calls included, which `tests\diff\func.py` never emits; must report 0 violations | yes |

A `--cpu v2` build passes the same differential tests with `--cflags=-march=x86-64-v2`; they compile `runtime/fma.c`
too, so they check the software fma the v2 build links rather than the C runtime's.

Runtime probes, each a mode of `tacticbunnies.exe` (the list is at the top of `runtime/main.c`): `--probe-kernel`,
`--probe-vkexec`, `--probe-nvn-tex` and `--probe-shader` cover most runtime changes. `--probe-kernel` also checks the
pause (`runtime/pause.c`). A change to the service overrides passes `--probe-services`, which wants a test for every
linked override and knows which ones the game does not import (`tools/import_census.py` lists the same); one to nn::fs
passes `--probe-fs` and one to the NVN front end `--probe-nvn`.  `--probe-shader` and the draw
part of `--probe-vkexec` translate shaders of the census below: they look for `build/<ver>/shaders/jobs.json` of the
exe's own version first, then of the other one; without one the draw part is skipped. `--probe-xess` runs Intel XeSS once on synthetic images (it passes,
saying so, without `libxess.dll` or on a GPU XeSS cannot use); a change to `runtime/vk_dlaa.c` or `runtime/vk_xess.c`
also wants a scripted run into play with `TB_UPSCALING=xess` (and `TB_UPSCALING_QUALITY=performance` for the
upscaled path), whose log counts the frames resolved, with the scene and output sizes, and the history resets;
`TB_ANTI_ALIASING=dlaa|xess|fsr3` in the environment still runs that upscaler in its native mode. A change to the
present's scaling (`runtime/vk_fsr.c`, `runtime/shaders/downscale.comp`) passes `--probe-window`, which shows a noise
picture over the window at three crops (enlarged across and reduced down, reduced both ways, reduced across and
enlarged down) and compares every pixel with the same filter computed on the CPU, within one 8-bit step. A change to
`resolution.c`'s scene sizes wants such a run per mode, in handheld
(`TB_OPERATION_MODE=handheld`) too.
A change to `runtime/ov_libc.c` (the host memcpy, memset, memmove, memcmp, strlen, strcmp, strncmp) passes
`--probe-libc` (game files): each host function against the sdk's lifted one on the same inputs, which must report 0
mismatches, then a timing table of both per size.
A change to the per-object motion code (`vk_rt_motion` in `runtime/vk_rt.c`) wants a run with `TB_UPSCALING=fsr3`, with
`TB_RT=off` and `full`, to show the `rt: objects' motion:` log line with nearly every draw known from the last frame;
`TB_DLAA_MVDEBUG=1` shows the vectors (x red, y green) in place of the picture: still scenery stays black.
DLSS Frame Generation (`TB_FRAME_GENERATION=2x` with `TB_UPSCALING=dlss`, on an RTX 40 or newer card, with the DLSS
SDK's `nvngx_dlssg.dll` 310.4.0 or newer beside the executable) wants a run through `tools/input/new_game.txt` on a
blank profile with `TB_TRACE=present`: its `present:` lines end in "1 generated" (2x) once the motorway is reached,
and no `dlssg: NGX refused` line follows the `feature created` one. `TB_NGX_LOG=1` (2: verbose) puts NGX's own log in
the port's, which names what a refused evaluation lacked. AMD FSR 3 frame generation (`TB_FRAME_GENERATION_METHOD=fsr3`,
any GPU; the Intel iGPU with `TB_GPU_NAME=Arc` and `TB_UPSCALING=fsr3`) wants the same run with `TB_VK_VALIDATION=1`:
"1 generated" lines, no validation error, and the `ffxfg: GPU time` lines for the cost.
`.venv\Scripts\python tools\xess_sdk.py` puts the pinned SDK's `libxess.dll` in `toolchain\xess\`, which
`build_game.py` then copies next to `tacticbunnies.exe`. AMD FSR 3 (`TB_UPSCALING=fsr3`) needs no step of its own: when it compiles
`runtime/`, `build_game.py` calls `tools/ffx_sdk.py`, which fetches the pinned FidelityFX SDK files once into
`toolchain\ffx-sdk\` and compiles the passes with `glslc` into `fsr3_spv.h` in the build directory, again only when
the pins or the options change. A change to `runtime/vk_fsr3.c` wants the same scripted run with `TB_UPSCALING=fsr3`, native and upscaled.
AMD FSR 4 (`TB_UPSCALING=fsr4`) is not built from source: AMD ships it only as signed DLLs. `tools/fsr4_sdk.py`
downloads the pinned `amd_fidelityfx_loader_vk.dll` and `amd_fidelityfx_upscaler_vk.dll` (FSR SDK 2.4.0) and their
licence into `toolchain/fsr4/`, and `tools/build_game.py` copies the DLLs next to `tacticbunnies.exe`. Linux runs the
same two DLLs: AMD publishes no Linux library, so they are loaded by ffx-vk-linux, whose sources are in
`runtime/third_party/ffx-vk-linux/` (MIT, unmodified). On Linux `tools/build_game.py` builds it into
`libffx_vk_linux.so` next to `tacticbunnies` (`tools/ffx_vk_linux.py`) and then fetches the DLLs itself. The library
needs the development files of OpenSSL 3 or later, libdrm, SPIRV-Tools and the SPIR-V headers, and the Vulkan
registry (Fedora: `openssl-devel libdrm-devel spirv-tools-devel spirv-headers-devel vulkan-headers`); without them
the build says which header is missing and goes on without FSR 4. The SPIRV-Tools must know the capability
`Float8CooperativeMatrixEXT`, which AMD's FP8 model for the RX 9000 declares: a library that does not rejects its
shader at the first dispatch (`shader normalization failed: Invalid capability operand: 4213`) and the replay thread
then crashes in the driver. A build uses the system's, which must be that recent. `TB_FSR4_LIB` names another file to load. A change
to `runtime/vk_fsr4.c` wants a run with `TB_UPSCALING=fsr4`, native and upscaled, on an AMD RDNA 2 or newer GPU: its
log names the library, the upscaler the library made (`fsr4: context ... provider ...`), at start, and the first
dispatch. Which model AMD's library runs is its own choice from the GPU family; on Linux an AMD integrated GPU it
gives FSR 3.1 is asked again for FSR 4 Lite (a Ryzen Z1 Extreme; `TB_FSR4_MODEL=lite` asks for Lite on any GPU,
`=own` never). A refusal is logged with the library's reason, and so are a missing file (`fsr4: ... is missing`) and
a library that made another upscaler than FSR 4 (on a GPU it does not take AMD's loader makes FSR 3.1 without an
error): FSR 4 is then off for the run and FSR 3 runs in its place, at the scene's own size too. Take one of the DLLs
away to see the first; on another GPU `TB_FSR4_ANY_VERSION=1` (test) keeps that FSR 3.1 context, which exercises
`vk_fsr4.c`'s calls and layouts; run it with `TB_VK_VALIDATION=1`, since the recorder thread, which is off on AMD
GPUs, records beside the library there.

A change to the cutscene or movie timing (`runtime/frame_rate.c`), the present pacer (`runtime/nvn_api_obj.c`) or the
audio output (`runtime/ov_audout.c`) wants `.venv\Scripts\python tools\av_sync_test.py build\mrkb movie` and the same
with `cutscene --profile <a profile whose first save opens on an in-engine cutscene>`. Each runs its scene once per
scenario (a machine too slow for the scene, hitches of 80 ms to 2.5 s, a starved sound thread, a suspended process,
the 30 fps mode), brought about by the test knobs `TB_TEST_HITCH`, `TB_TEST_FREEZE` and `TB_TEST_AUDIO_STALL`, and
prints the picture's lead or lag on the sound from the log's `cutscene run` and `movie` lines: within 90 ms counts
as kept. Two cases lose the sound by design: `very-slow` (12 fps, below the 15 fps a step of 2.0 covers) and what a
stall leaves beyond the 5 s a cutscene catches up. In a player's log, `frame rate: audio desync:` marks a picture
more than 250 ms off its sound for 2 s (minus: the picture is late, the sound ahead), names the scenario of this
test it looks like, with the figures of the last seconds of cutscene frames, and `audio desync over:` its end; a
launch writes 12 such lines at most.

`tools\xlate_smoke.py` checks the translator alone, without game files.

## Reverse engineering (optional)

- Ghidra 12.1.2 with Adubbz's Ghidra-Switch-Loader in `toolchain\ghidra\` (JDK 21) opens the game modules (NSO).
- `tools\fetch_refs.sh` clones the upstream projects this port builds on into `refs\`, read-only.
