# TacticBunnies

A static recompilation of *Mario + Rabbids Kingdom Battle* (Nintendo Switch, version 1.9.5) into a native x86-64 program
for Windows. The game's ARM64 code is translated to C and compiled; its graphics calls run on Vulkan 1.3.

> [!IMPORTANT]
> **No game files and no keys are included.** You need your own copy of the game and your own console's keys, dumped by
> yourself. The result is built from your files and contains the game: it is for your own use, do not share it.

This project is not affiliated with or endorsed by Nintendo or Ubisoft. All trademarks belong to their owners.

## Status

Menus, cutscenes, saving and loading, exploration and battles work; levels of worlds 1 to 4 were started and checked.
Not checked: a complete playthrough, the Donkey Kong story and the versus mode. The network is always offline.

## Features

- 30, 60 or uncapped frames per second
- Upscaling with NVIDIA DLSS, Intel XeSS or AMD FSR 3, and DLSS or FSR 3 frame generation
- Ambient occlusion, indirect light, ray-traced shadows and light, HDR10 output
- A launcher, an in-game settings menu (F1) and a level selector (F2), all usable with a controller
- Xbox or PlayStation button prompts

## Building

Windows 10 or later and a GPU with Vulkan 1.3. There is no ready-made toolchain package for this project yet. `toolchain/`
(llvm-mingw, Python, Ninja, SDL3, Opus and the shader translator) is the one of the Windows release of
[Astral Chain Recomp](https://github.com/captainj-sparrow/astral-chain-pc-recomp); `dev_build.sh` needs a `sh`, such as
Git Bash.

1. Extract your dump (needs Rust):

       cargo build --release --manifest-path tools/nxextract/Cargo.toml
       tools/nxextract/target/release/nxextract extract <game.xci> --keys <prod.keys> --out targets --romfs-image

   `tools/data/expected-mrkb.json` has the hashes of the version this port handles.

2. Translate and compile it into `build/mrkb/` (about 20 minutes):

       sh tools/dev_build.sh --full

3. Start `build/mrkb/TacticBunnies Launcher.exe`, or `tacticbunnies.exe` beside it.

After a change, `sh tools/dev_build.sh` compiles only what is needed. More is in
[docs/building.md](docs/building.md#launcher-and-first-start-kingdom-battle). `docs/architecture.md` and
`docs/maxwell.md` were written for the code base this port started from and are only partly adapted to this game.

## Credits

- [Astral Chain Recomp](https://github.com/captainj-sparrow/astral-chain-pc-recomp) and
  [TotK Recomp](https://github.com/valentderah/totk-pc-recomp): the recompiler and runtime this port is built on
- [Witch-Time](https://github.com/Zexyen/Witch-Time): the dump extraction code
- [LAS Recomp](https://github.com/peiikai/LASRecomp), [MacNativeGames](https://github.com/ly05010419/MacNativeGames),
  Ryujinx and the others listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)

## License

[GPL-3.0](LICENSE). Parts taken from other projects keep their copyright notices and licenses:
[LICENSE-MIT.txt](LICENSE-MIT.txt) for Astral Chain Recomp and TotK Recomp, [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)
for the rest. The DLSS, XeSS and FSR libraries are not part of this repository and have their vendors' licenses.
