"""Builds the game and the launcher into build/mrkb/ (tools/dev_build.sh, tools/update.py, and the launcher's Update and Compile build).

    toolchain/python/python.exe tools/dev_build.py [--full] [--progress]

Without options only what changed is compiled. --full makes everything again from the dump in targets/: the C code
(recomp/gen.py), then every object; a run that was stopped continues with the next --full. --progress prints every
line of the build instead of the errors and the times.
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

import prepare_shaders

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / 'build' / 'mrkb'
LLVM = ROOT / 'toolchain' / 'llvm-mingw' / 'bin'
NINJA = ROOT / 'toolchain' / 'bin' / 'ninja.exe'
EXE = OUT / 'tacticbunnies.exe'
LAUNCHER = ROOT / 'TacticBunnies.exe'         # in a release (tools/make_release.py) it stands at the top
if not LAUNCHER.exists():
    LAUNCHER = OUT / 'TacticBunnies Launcher.exe'
JOBS = os.environ.get('JOBS') or str(max(2, (os.cpu_count() or 4) - 2))
UPDATE = ROOT / 'build/update.part'           # tools/update.py: new files are here that the game was not compiled with yet
update = UPDATE.read_text() if UPDATE.exists() else ''
full, progress = '--full' in sys.argv or 'full' in update, '--progress' in sys.argv
BEGIN = float(next((a[8:] for a in sys.argv if a.startswith('--begin=')), 0))   # the share an installation had done

LIFT = 0.58   # of a full build's time: the translation, before the compiler
BUILT = 1     # the share of the time before the shaders are prepared


def step(what, a, b):
    """A step for the launcher: its name and where it takes the whole job, in percent."""
    if progress:
        print(f'== {what} @{BEGIN + (100 - BEGIN) * a * BUILT:.1f}-{BEGIN + (100 - BEGIN) * b * BUILT:.1f}', flush=True)


def run(log, what, *cmd, span=(0.99, 1), must=True):
    """Runs one step with its output in the log; ends the build when it fails and must not."""
    step(what, *span)
    p = subprocess.Popen([str(c) for c in cmd], cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                         encoding='utf-8', errors='replace')
    tail = []
    for line in p.stdout:
        log.write(line)
        tail = tail[-4:] + [line]
        if progress or any(w in line for w in ('error:', 'undefined', 'duplicate', 'FAILED')) or \
                line.startswith(('compile', 'link')):
            print(line, end='', flush=True)
    if p.wait() and must:
        sys.exit(('' if progress else ''.join(tail)) + f'build failed ({p.returncode}): {what}')


def build(log):
    py = sys.executable
    part = ROOT / 'build' / 'full-build.part'   # the old objects are gone: a stopped --full goes on where it was
    lifted = 0
    OUT.mkdir(parents=True, exist_ok=True)
    for f in ('ac_xlate.exe', 'ac_xlate.id', 'libxess.dll', 'nvngx_dlss.dll', 'nvngx_dlssg.dll'):
        src = ROOT / 'toolchain' / 'bin' / f
        if src.is_file() and (not (OUT / f).exists() or src.stat().st_mtime > (OUT / f).stat().st_mtime):   # newer: an update
            shutil.copy2(src, OUT / f)
    global BUILT
    # An installation or update (--progress) ends with the game's shaders; a developer's build leaves them to the game.
    shaders = progress and not prepare_shaders.ready(OUT)
    if shaders:
        BUILT = 0.85 if full else 0.5   # an update compiles anything from a few files to all
    if full:
        if not (ROOT / 'targets' / 'exefs' / 'main').is_file():
            sys.exit('The game dump is not in targets/exefs.')
        if not part.exists() or any(f.stat().st_mtime > part.stat().st_mtime for f in (ROOT / 'recomp').glob('*')):
            run(log, 'Translating the game code from your dump', py, '-u', 'recomp/gen.py', '--exefs', 'targets/exefs',
                '--out', 'generated/mrkb', '--version', 'mrkb', '--jobs', JOBS, span=(0, LIFT))
            lifted = LIFT
        if not part.exists():
            part.touch()
            if (OUT / 'build.ninja').is_file():
                run(log, 'Removing the old objects', NINJA, '-f', 'build/mrkb/build.ninja', '-t', 'clean', '-r', 'cc_gen', 'cc_rt',
                    span=(lifted, lifted))
    run(log, 'Compiling the game', py, '-u', 'tools/build_game.py', '--toolchain', 'toolchain/llvm-mingw', '--ninja',
        NINJA, '--jobs', JOBS, span=(lifted, 0.98))
    runtime = OUT / 'obj/runtime'
    source = ROOT / 'launcher/launcher.cpp'   # a release has only the finished launcher
    inputs = [source, runtime / 'cfg.o', runtime / 'platform/win32.o',
              *sorted((runtime / 'third_party/imgui').glob('*.o'))]
    dependencies = [inputs[0], *(ROOT / 'runtime' / f for f in ('window_sizes.h', 'cfg.h', 'cfg.c', 'platform/win32.c')), ROOT / 'VERSION']
    if source.exists() and (not LAUNCHER.exists() or any(f.stat().st_mtime > LAUNCHER.stat().st_mtime for f in dependencies)):
        rc, new, old = ROOT / 'build/launcher.rc', LAUNCHER.with_name('launcher.new.exe'), LAUNCHER.with_name('launcher.old.exe')
        rc.write_text('1 ICON "runtime/tacticbunnies.ico"\n')
        run(log, 'Compiling the launcher', LLVM / 'llvm-windres.exe', rc, 'build/launcher_rc.o')
        run(log, 'Linking the launcher', LLVM / 'clang++.exe', '-std=c++20', '-O2', '-Wall', '-Wno-c23-extensions', '-mwindows',
            '-static', '-Iruntime/third_party/imgui', '-Itoolchain/deps-mingw/include', *inputs, 'build/launcher_rc.o',
            '-Ltoolchain/deps-mingw/lib', '-l:libSDL3.dll.a', '-lbcrypt', '-lwinmm', '-lpsapi', '-lole32', '-luuid', '-o', new)
        try:   # a running program can be renamed, not overwritten
            old.unlink(missing_ok=True)
            if LAUNCHER.exists():
                LAUNCHER.rename(old)
            new.rename(LAUNCHER)
            old.unlink(missing_ok=True)
        except PermissionError:
            print('The launcher was rebuilt too: close it and open it again.')
    # the Xbox and PlayStation button prompts, made from the player's own game
    made, script = OUT / 'romfs-patches-playstation/manifest.tsv', ROOT / 'tools/make_prompts.py'
    if not made.exists() or made.stat().st_mtime <= script.stat().st_mtime:
        run(log, 'Making the button prompts', py, script, 'targets/romfs/romfs.bin', OUT / 'romfs-index.bin', OUT)
    made, script = OUT / 'romfs-patches-menu/manifest.tsv', ROOT / 'tools/make_menu.py'   # our rows in the game's options page
    if not made.exists() or made.stat().st_mtime <= script.stat().st_mtime:
        run(log, "Adding our rows to the game's options", py, script, 'targets/romfs/romfs.bin', OUT / 'romfs-index.bin', OUT)
    levels, script = OUT / 'levels.tsv', ROOT / 'tools/level_save.py'
    if not levels.exists() or levels.stat().st_mtime <= script.stat().st_mtime:
        run(log, 'Listing the levels', py, script, 'export', levels)
    fonts = OUT / 'fonts'   # the launcher's look: the game's own menu fonts, from the player's dump (never in the repository)
    names = ('mario font v3 solid.otf', 'ubigametexttmp3-bold.otf', 'ubigametexttmp3.otf')
    if not all((fonts / n).exists() for n in names):
        step('Taking the menu fonts from your game', 0.99, 1)
        from sdf_list import Sdf
        sdf = Sdf(ROOT / 'targets/romfs/romfs.bin', OUT / 'romfs-index.bin')
        fonts.mkdir(exist_ok=True)
        for n in names:
            new = fonts / (n + '.part')
            new.write_bytes(b''.join(sdf.data('moria/baked/art/fonts/' + n)))
            new.replace(fonts / n)
    if shaders:   # without them the game makes each shader when it first appears
        run(log, 'Preparing the shaders', py, '-u', 'tools/prepare_shaders.py', 'targets/romfs/romfs.bin', OUT / 'romfs-index.bin', OUT,
            span=(1, 1 / BUILT), must=False)
    os.utime(EXE)   # the launcher compares the source files with it
    if full:
        part.unlink(missing_ok=True)
    if 'swap' not in update:
        UPDATE.unlink(missing_ok=True)


if EXE.exists():
    try:
        open(EXE, 'r+b').close()
    except PermissionError:
        sys.exit('The game is running: close it first, then build again.')
(ROOT / 'build' / 'logs').mkdir(parents=True, exist_ok=True)
with open(ROOT / 'build' / 'logs' / 'build.log', 'w', encoding='utf-8') as f:
    build(f)
