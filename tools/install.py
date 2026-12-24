"""Installs the game from the player's own copy: checks the PC and the game, unpacks it into targets/ and builds it.

    toolchain/python/python.exe tools/install.py --folder <dir with exefs/ and romfs/>
    toolchain/python/python.exe tools/install.py --game <xci|nsp> [--update <nsp>] --keys <prod.keys>
    toolchain/python/python.exe tools/install.py                   goes on after the game was unpacked

The launcher runs it and reads its lines: "== step @from-to" (percent of the whole), "N of M" and, when it cannot go on, "!! what to do". An extracted
folder needs no keys. Only the version of tools/data/expected-mrkb.json is taken, file by file.

RecompLauncher runs it too (recomplauncher.json), again after each new release and then without the game: with
RECOMPLAUNCHER=1 the lines are the ones it reads ("progress 0.4 text", "wrong-input <id> <reason>"), --game may be the
extracted folder, and a game that was built from this release's files is left as it is.
"""
import argparse
import ctypes
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

import update

ROOT = Path(__file__).resolve().parent.parent
TARGETS, PART = ROOT / 'targets', ROOT / 'targets.part'
EXPECTED = json.loads((ROOT / 'tools/data/expected-mrkb.json').read_text(encoding='utf-8'))
VERSION, TITLE = EXPECTED['display_version'], EXPECTED['title_id']
NEED = 7 << 30          # the game data 3 GB, the translated code and its objects 1 GB, the shader caches, room to work
FILE_DATA = 0x200       # where a RomFS image's file data starts


MANAGED = os.environ.get('RECOMPLAUNCHER') == '1'
BUILT = ROOT / 'build/files.txt'   # the release's file list (update.LIST) the game was last built from


class Problem(Exception):
    """Something the player can do something about; wrong: the input of recomplauncher.json that has to be another one."""
    def __init__(self, text, wrong=None):
        super().__init__(text)
        self.wrong = wrong


COPIED = 10             # percent of an installation done when the game data is there


shown = {'step': '', 'from': 0.0, 'to': 0.0, 'part': 0.0, 'line': ''}


def progress(line):
    """The RecompLauncher line for one of ours, or None: the share of the whole job, which never goes back."""
    share = 0
    if m := re.fullmatch(r'== (.+) @([\d.]+)-([\d.]+)!?', line):
        shown.update({'step': m[1], 'from': float(m[2]) / 100, 'to': float(m[3]) / 100})
    elif (m := re.search(r'(?<!\d)(\d+)(?:/| of )(\d+)', line)) and 0 < int(m[2]) >= int(m[1]):
        share = int(m[1]) / int(m[2])
    else:
        return None
    shown['part'] = max(shown['part'], shown['from'] + (shown['to'] - shown['from']) * share)
    return f'progress {shown["part"]:.2f} {shown["step"]}'


def say(line):
    print(line, flush=True)
    if MANAGED and (p := progress(line)) and p != shown['line']:
        shown['line'] = p
        print(p, flush=True)


# ---- the PC

def graphics_cards():
    """(name, major, minor of its Vulkan version) of every graphics card."""
    try:
        vk = ctypes.WinDLL('vulkan-1.dll')
    except OSError:
        return []
    info, instance, n = (ctypes.c_uint32 * 16)(1), ctypes.c_void_p(), ctypes.c_uint32()   # an empty VkInstanceCreateInfo
    if vk.vkCreateInstance(info, None, ctypes.byref(instance)):
        return []
    cards = []
    if not vk.vkEnumeratePhysicalDevices(instance, ctypes.byref(n), None) and n.value:
        devices = (ctypes.c_void_p * n.value)()
        vk.vkEnumeratePhysicalDevices(instance, ctypes.byref(n), devices)
        for d in devices[:n.value]:
            p = ctypes.create_string_buffer(2048)   # VkPhysicalDeviceProperties: the version first, the name at 20
            vk.vkGetPhysicalDeviceProperties(ctypes.c_void_p(d), p)
            v = struct.unpack_from('<I', p)[0]
            cards.append((p.raw[20:276].split(b'\0')[0].decode(errors='replace'), v >> 22 & 127, v >> 12 & 1023))
    vk.vkDestroyInstance(instance, None)
    return cards


def check_pc(need):
    say('== Checking this PC @0-1')
    if not str(ROOT).isascii() or len(str(ROOT)) > 100:
        raise Problem(f'{"Install the game in a library folder with" if MANAGED else "Move this folder to"} a short path with '
                      f'plain letters, for example C:\\Games\\TacticBunnies. '
                      f'It is now in {ROOT}.')
    if not ctypes.windll.kernel32.IsProcessorFeaturePresent(40):   # PF_AVX2_INSTRUCTIONS_AVAILABLE
        raise Problem('This processor is too old: the game needs one with AVX2 (from about 2015 on).')
    cards = graphics_cards()
    for name, major, minor in cards:
        say(f'graphics card: {name}, Vulkan {major}.{minor}')
    if not any((major, minor) >= (1, 3) for _, major, minor in cards):
        raise Problem('No graphics card with Vulkan 1.3 was found. Install the newest driver from its maker and try again.')
    try:
        shutil.rmtree(PART, ignore_errors=True)
        PART.mkdir(exist_ok=True)
    except OSError:
        raise Problem(f'Windows does not allow writing to {ROOT}. Move this folder elsewhere, for example C:\\Games.') from None
    free = shutil.disk_usage(ROOT).free
    if free < need:
        raise Problem(f'Not enough space on drive {ROOT.drive}: {need >> 30} GB are needed, {free / (1 << 30):.1f} GB are free.')


# ---- the game

def file_sha256(path):
    with open(path, 'rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def wrong_exefs(exefs):
    """The first of the game's program files that is not the expected one, or None."""
    for name, sha in EXPECTED['exefs_sha256'].items():
        if not (exefs / name).is_file() or file_sha256(exefs / name) != sha:
            return name
    return None


def unpacked():
    try:
        index = json.loads((TARGETS / 'romfs/index.json').read_text(encoding='utf-8'))
        size = (TARGETS / 'romfs/romfs.bin').stat().st_size
    except (OSError, ValueError):
        return False
    want = EXPECTED['romfs']
    return index.get('romfs_sha256') == want['sha256'] and size == want['size'] and not wrong_exefs(TARGETS / 'exefs')


def nxextract(*args):
    """Runs the extractor and shows its lines; returns (exit code, lines)."""
    p = subprocess.Popen([ROOT / 'toolchain/bin/nxextract.exe', *map(str, args)], stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, encoding='utf-8', errors='replace')
    lines = []
    for line in p.stdout:
        lines.append(line.rstrip())
        say(lines[-1])
    return p.wait(), lines


def from_packages(game, update, keys):
    files = [f for f in (game, update) if f]
    for f in (*files, keys):
        if not f.is_file():
            raise Problem(f'This file is not there: {f}')
    for f in files:
        if f.suffix.lower() in ('.nsz', '.xcz'):
            raise Problem(f'{f.name} is compressed. Turn it into an NSP or XCI first.', 'game' if f == game else 'update')
    say('== Checking your game @1-1')
    code, lines = nxextract('extract', *files, '--keys', keys, '--out', PART, '--no-romfs')
    titles = set(re.findall(r' title ([0-9A-F]{16}) ', '\n'.join(lines)))
    if titles and not any(t[:13] == TITLE[:13] for t in titles):
        raise Problem('This is another game. TacticBunnies needs Mario + Rabbids Kingdom Battle.', 'game')
    if code:
        raise Problem('The game could not be read. Check that the first file is the game itself, and that prod.keys comes '
                      f'from your own console and is complete. ({lines[-1].removeprefix("nxextract: ") if lines else code})',
                      'keys' if lines and ': prod.keys ' in lines[-1] else None)
    if any('base game NCA, which is missing' in line for line in lines):
        raise Problem('This is only the update. Choose the game itself as the game file, and this one as the update file.', 'game')
    if wrong_exefs(PART / 'exefs'):
        try:
            found = (PART / 'control/control.nacp').read_bytes()[0x3060:0x3070].split(b'\0')[0].decode()
        except (OSError, ValueError):
            found = ''
        if found == VERSION:
            raise Problem(f'This is version {VERSION}, but its program files are damaged or modified. Dump the game again.', 'game')
        raise Problem(f'This is version {found or "unknown"} of the game. Version {VERSION} is needed: '
                      f'{"choose its update file too" if not update else "choose the update " + VERSION}.', 'update' if update else None)
    say(f'== Unpacking the game data @1-{COPIED}')
    code, lines = nxextract('extract', *files, '--keys', keys, '--out', PART, '--romfs-image')
    if code:
        raise Problem(f'The game data could not be unpacked. ({lines[-1] if lines else code})')
    index = json.loads((PART / 'romfs/index.json').read_text(encoding='utf-8'))
    check_romfs(index['romfs_sha256'])


def check_romfs(sha):
    if sha != EXPECTED['romfs']['sha256']:
        raise Problem('The game data is damaged, modified or incomplete. Dump the game again.', 'game')


def buckets(n):
    """The size of a RomFS hash table for n entries."""
    if n < 3:
        return 3
    if n < 19:
        return n | 1
    while any(n % k == 0 for k in (2, 3, 5, 7, 11, 13, 17)):
        n += 1
    return n


def romfs_layout(files):
    """The header and [(path, offset, size)] of the image that holds files, [(path, size)] in the image's order."""
    rows, end, folders = [], FILE_DATA, {''}
    for path, size in files:
        at = (end + 15) & ~15
        rows.append((path, at, size))
        end = at + size
        parts = path.split('/')[:-1]
        folders.update('/'.join(parts[:i + 1]) for i in range(len(parts)))
    sizes = [4 * buckets(len(folders)), sum(0x18 + (len(p.split('/')[-1].encode()) + 3 & ~3) for p in folders),
             4 * buckets(len(files)), sum(0x20 + (len(p.split('/')[-1].encode()) + 3 & ~3) for p, _ in files)]
    header, at = [0x50], (end + 15) & ~15
    for size in sizes:
        header += [at, size]
        at += size
    return struct.pack('<10Q', *header, FILE_DATA).ljust(FILE_DATA, b'\0'), rows, end


def from_folder(folder):
    if folder.name.lower() in ('exefs', 'romfs'):
        folder = folder.parent
    exefs, romfs = folder / 'exefs', folder / 'romfs'
    if not exefs.is_dir() or not romfs.is_dir():
        raise Problem(f'Choose the folder that holds the folders "exefs" and "romfs". {folder} does not.', 'game')
    say('== Checking your game @1-1')
    bad = wrong_exefs(exefs)
    if bad and not (exefs / bad).is_file():
        raise Problem(f'The file exefs/{bad} is missing. Extract the game again.', 'game')
    if bad:
        npdm = exefs / 'main.npdm'
        if npdm.is_file() and bytes.fromhex(TITLE)[::-1] not in npdm.read_bytes():
            raise Problem('This is another game. TacticBunnies needs Mario + Rabbids Kingdom Battle.', 'game')
        raise Problem(f'This is not version {VERSION} of the game. Extract it again with the update {VERSION} applied.', 'game')
    files = sorted((p.relative_to(romfs).as_posix(), p.stat().st_size) for p in romfs.rglob('*') if p.is_file())
    header, rows, size = romfs_layout(files)
    if size != EXPECTED['romfs']['size']:
        raise Problem(f'The romfs folder is incomplete, has extra files or is not version {VERSION}. Extract it again with '
                      f'the update {VERSION} applied.', 'game')
    say(f'== Copying the game data @1-{COPIED}')
    (PART / 'exefs').mkdir()
    for name in EXPECTED['exefs_sha256']:
        shutil.copyfile(exefs / name, PART / 'exefs' / name)
    (PART / 'romfs').mkdir()
    sha, done, shown = hashlib.sha256(header), 0, 0
    with open(PART / 'romfs/romfs.bin', 'wb') as out:
        out.write(header)
        for path, offset, _ in rows:
            pad = b'\0' * (offset - out.tell())
            sha.update(pad)
            out.write(pad)
            with open(romfs / path, 'rb') as f:
                while block := f.read(4 << 20):
                    sha.update(block)
                    out.write(block)
            done = out.tell()
            if done - shown >= 64 << 20 or done == size:
                shown = done
                say(f'{done >> 20} of {size >> 20} MB')
    check_romfs(sha.hexdigest())
    (PART / 'romfs/index.json').write_text(json.dumps({
        'status': 'complete', 'romfs_size': size, 'romfs_sha256': sha.hexdigest(),
        'files': [{'path': p, 'offset': o, 'size': n} for p, o, n in rows]}), encoding='utf-8')


# ---- the build

def release_files(path):
    try:
        return update.listed(path.read_text(encoding='utf-8'))
    except (OSError, update.Problem):
        return {}


def take_over(before, now):
    """Another release was unpacked over this one, by RecompLauncher or by hand: makes the build see what changed, whatever
    dates the unpacked files have. Returns whether everything has to be made again."""
    changed = [n for n, sha in now.items() if before.get(n) != sha]
    gone = [n for n in before if n not in now]
    if before:
        for n in gone:      # a source file that is no longer part of the game would still be compiled
            (ROOT / n).unlink(missing_ok=True)
        for n, sha in now.items():
            if (ROOT / n).is_file():
                t = time.time() if before.get(n) != sha else 946684800   # the same as before: the year 2000
                os.utime(ROOT / n, (t, t))
    return not before or any(n.startswith(update.FULL) for n in changed + gone)


def build(ready):
    exe, part = ROOT / 'build/mrkb/tacticbunnies.exe', ROOT / 'build/update.part'
    now, before = release_files(ROOT / update.LIST), release_files(BUILT)
    full = not ready or not exe.exists() or (ROOT / 'build/full-build.part').exists()
    if now and now != before:
        if exe.exists():
            full |= take_over(before, now)
            part.write_text('full' if full else '')
        BUILT.parent.mkdir(exist_ok=True)
        shutil.copyfile(ROOT / update.LIST, BUILT)
    elif MANAGED and now and not full and not part.exists():
        print('progress 1 Already built', flush=True)
        return 0
    p = subprocess.Popen([sys.executable, '-u', ROOT / 'tools/dev_build.py', '--progress', f'--begin={0 if ready else COPIED}',
                          *(['--full'] if full else [])], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                         encoding='utf-8', errors='replace')
    for line in p.stdout:
        say(line.rstrip())
    if p.wait() and MANAGED:
        say('The game was not built to the end. Start the setup again: it goes on where it was.')
    return p.returncode


def upscalers(names):
    for name in names:
        say(f'== Downloading the {name.upper()} files @99-100')
        if subprocess.call([sys.executable, '-u', ROOT / 'tools/upscaler_files.py', name, ROOT / 'build/mrkb'], stderr=subprocess.STDOUT):
            raise Problem(f'The game is built, but the {name.upper()} files could not be downloaded. Check the internet connection and '
                          'start the setup again, or go on without them.')


def main():
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    ap = argparse.ArgumentParser()
    for name in ('folder', 'game', 'update', 'keys'):
        ap.add_argument('--' + name, type=lambda s: Path(s) if s else None)
    ap.add_argument('--upscaler', action='append', default=[], choices=('nvidia', 'intel', 'amd'),
                    help="also download its files; the player accepted the maker's licence")
    a = ap.parse_args()
    if a.game and a.game.is_dir():
        a.folder = a.game
    ready = unpacked()
    check_pc(NEED - (3 << 30) if ready else NEED)
    if ready:
        say('The game data is already here.')
    elif a.folder:
        from_folder(a.folder)
    elif a.game and not a.keys:
        raise Problem('An XCI or NSP file needs the prod.keys of your console too.')
    elif a.game:
        from_packages(a.game, a.update, a.keys)
    else:
        raise Problem('Choose your game first.')
    if not ready:
        shutil.rmtree(TARGETS, ignore_errors=True)
        PART.rename(TARGETS)
    shutil.rmtree(PART, ignore_errors=True)
    code = build(ready)
    if not code:
        upscalers(a.upscaler)
    return code


if __name__ == '__main__':
    try:
        sys.exit(main())
    except Problem as e:
        shutil.rmtree(PART, ignore_errors=True)
        print(f'!! {e}' if not MANAGED else f'wrong-input {e.wrong} {e}' if e.wrong else e, flush=True)
        sys.exit(1)
    except OSError as e:
        shutil.rmtree(PART, ignore_errors=True)
        say(f'{"" if MANAGED else "!! "}Windows could not read or write a file: {e.strerror or e}. ({e.filename or ""})')
        sys.exit(1)
