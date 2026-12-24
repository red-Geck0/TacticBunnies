# TacticBunnies

A static recompilation of *Mario + Rabbids Kingdom Battle* (Nintendo Switch, version 1.9.5) into a native x86-64 program
for Windows. The game's ARM64 code is translated to C and compiled; its graphics calls run on Vulkan 1.3.

![The launcher before the installation](docs/launcher.png)

> [!IMPORTANT]
> **No game files and no keys are included.** You need your own copy of the game and your own console's keys, dumped by
> yourself. The result is built from your files and contains the game: it is for your own use, do not share it.

This project is not affiliated with or endorsed by Nintendo or Ubisoft. All trademarks belong to their owners.

## Status

Menus, cutscenes, saving and loading, exploration and battles work; levels of worlds 1 to 4 were started and checked.
Not checked: a complete playthrough, the Donkey Kong story and the versus mode. The network is always offline. This is an
early version that ran on few PCs so far: expect some graphics bugs.

## Features

- 30, 60 or uncapped frames per second
- Upscaling with NVIDIA DLSS, Intel XeSS or AMD FSR 3, and DLSS or FSR 3 frame generation
- Ambient occlusion, indirect light, ray-traced shadows and light, HDR10 output
- All settings in the game's own menus as well: TacticBunnies Settings, in the main menu and the pause menu
- A launcher that also manages saves and looks for updates, an in-game settings menu (F1) and a level selector (F2), all usable with a controller
- Xbox or PlayStation button prompts

## Installing

You need Windows 10 or later, a processor with AVX2, a graphics card with Vulkan 1.3, 7 GB of free space and your own
copy of the game, **version 1.9.5**. Nothing else has to be installed.

1. Download `TacticBunnies-<version>-windows.zip` from the
   [releases](https://github.com/red-Geck0/TacticBunnies/releases) and unpack it into a folder with a short path, such
   as `C:\Games`.
2. Open `TacticBunnies.exe`, choose **Install game**, then where your game is:

   | Source | What to choose | Keys |
   |---|---|---|
   | Extracted folder | the folder that holds `exefs` and `romfs`, extracted with the update 1.9.5 applied | none |
   | XCI or NSP file | the game file, the update 1.9.5 if it is a file of its own, and `prod.keys` | from your own console |

3. **Install** checks the PC and the game, then translates and compiles it: 15 to 25 minutes, once. It can be stopped and
   continued. After that the menu has **Play**.

The base game without the update 1.9.5 is not enough, and compressed NSZ and XCZ files have to be unpacked first. Your
files are only read. All of it works with a controller, a mouse or the keyboard.

`TacticBunnies.exe` has no digital signature, so Windows may warn about an unknown publisher. The release page shows the
SHA-256 of the zip to compare with.

### With RecompLauncher

Releases after 0.1.0 have a `recomplauncher.json`, with which [RecompLauncher](https://recomplauncher.com) can install, set up,
update and start them. It then replaces the launcher's own check for updates.

## Updating, saves and removing

- The launcher looks for a newer release when it opens and asks before it downloads one. Settings > Launcher turns the
  check off.
- **Saves** in the launcher backs up, restores, imports and deletes saves. They are in the folder `saves`, settings in
  `build\mrkb\tacticbunnies.ini`. An update keeps both. (Version 0.1.0 had the saves in `build\profile-mrkb`; the first
  start of a newer version moves them.)
- To remove TacticBunnies, copy your saves if you want to keep them, then delete its folder and the desktop shortcut.

## Reporting a problem

Open an [issue](https://github.com/red-Geck0/TacticBunnies/issues) with your graphics card and driver version, what you did
and what happened. Attach `build\mrkb\logs\tacticbunnies.log`, or `build\logs\build.log` when the installation failed.
Please do not post game files, keys or links to them.

## Building from source

A clone of this repository has no `toolchain/` folder: take the one of a release. [docs/building.md](docs/building.md)
has the commands. `docs/architecture.md` and `docs/maxwell.md` were written for the code base this port started from and
are only partly adapted to this game.

## Credits

- [Astral Chain Recomp](https://github.com/captainj-sparrow/astral-chain-pc-recomp) and
  [TotK Recomp](https://github.com/valentderah/totk-pc-recomp): the recompiler and runtime this port is built on
- [Witch-Time](https://github.com/Zexyen/Witch-Time): the dump extraction code
- [Hotel-Luigi](https://github.com/Zexyen/Hotel-Luigi): a reference for the launcher, the level selector, the shader screen and
  ray tracing
- [LAS Recomp](https://github.com/peiikai/LASRecomp), [MacNativeGames](https://github.com/ly05010419/MacNativeGames),
  Ryujinx and the others listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)

## License

[GPL-3.0](LICENSE). Parts taken from other projects keep their copyright notices and licenses:
[LICENSE-MIT.txt](LICENSE-MIT.txt) for Astral Chain Recomp and TotK Recomp, [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)
for the rest. The DLSS, XeSS and FSR libraries are not part of this repository and have their vendors' licenses.
