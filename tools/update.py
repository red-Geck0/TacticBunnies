"""Looks for a newer release of this project on GitHub and installs it over this one. For a release only: a copy of the
repository is updated with git.

    toolchain/python/python.exe tools/update.py check     asks; changes nothing
    toolchain/python/python.exe tools/update.py install   downloads, puts the new files in place, compiles what changed
    toolchain/python/python.exe tools/update.py test

The launcher runs both and reads their lines: "current", or "version", "size", "page" and "note" of the newer release;
then those of tools/install.py ("== step @from-to", with a last "!" where it must not be stopped; "!! what to do").

Only files that the release lists in tools/data/files.txt are replaced or removed, so the game data, the build, saves and
settings stay. VERSION is replaced last: when the PC goes off before that, the update is offered again and goes on.
build/update.part says that the new files are there but the game is not compiled with them yet ("swap": not all of them
are there); the next tools/dev_build.py does that and removes it.
"""
import hashlib
import http.client
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import zipfile
from pathlib import Path, PurePosixPath

ROOT = Path(__file__).resolve().parent.parent
HOME = 'https://github.com/red-Geck0/TacticBunnies/releases/'
API = os.environ.get('TB_UPDATE_URL')   # a test's own answer (docs/building.md)
LIST = 'tools/data/files.txt'           # "sha256  path" of every file of a release (tools/make_release.py)
TOP = 'TacticBunnies/'                  # the folder in the zip
FULL = ('recomp/', 'toolchain/llvm-mingw/', 'toolchain/deps-mingw/')   # a change here makes every object out of date
MINE = ('build', 'generated', 'saves', 'targets')   # never part of a release
NEED = 2 << 30


class Problem(Exception):
    """Something the player can do something about."""


def say(line):
    print(line, flush=True)


def number(version):
    m = re.fullmatch(r'v?(\d+)\.(\d+)\.(\d+)', version.strip())
    return tuple(map(int, m.groups())) if m else None


def notes(text):
    """The first lines of the release's description, without its markup, short enough for the launcher's card."""
    text = re.sub(r'\[([^\]]*)\]\([^)]*\)', r'\1', text or '')
    lines = [re.sub(r'^\s*[*+-]\s*', '', re.sub(r'[*`_]{1,3}(?=\S)|(?<=\S)[*`_]{1,3}', '', x)).strip()
             for x in text.splitlines() if not x.lstrip().startswith('#')]   # headings say nothing on a card
    lines = [x for x in lines if x]
    return [x if len(x) <= 48 else x[:47].rsplit(' ', 1)[0] + '...' for x in lines[:4]]


def newest():
    """The newest release when it is newer than this one, as a dict, else None."""
    try:
        request = urllib.request.Request(API or 'https://api.github.com/repos/red-Geck0/TacticBunnies/releases/latest',
                                         headers={'Accept': 'application/vnd.github+json'})
        with urllib.request.urlopen(request, timeout=15) as r:
            answer = json.loads(r.read(4 << 20))
    except urllib.error.HTTPError as e:
        if e.code == 404:       # no release yet
            return None
        raise Problem('GitHub is busy or refused the question. Try again later.' if e.code in (403, 429) or e.code >= 500
                      else f'GitHub answered with error {e.code}. Try again later.') from None
    except (OSError, ValueError):
        raise Problem('GitHub could not be reached. Check the internet connection and try again.') from None
    version = number(str(answer.get('tag_name', '')))
    if not version or version <= number((ROOT / 'VERSION').read_text()):
        return None
    name = '.'.join(map(str, version))
    for a in answer.get('assets', []):
        if a.get('name') == f'TacticBunnies-{name}-windows.zip':
            url, digest = str(a.get('browser_download_url')), str(a.get('digest'))
            if re.fullmatch('sha256:[0-9a-f]{64}', digest) and (API or url.startswith(HOME + 'download/')):
                return {'version': name, 'size': int(a['size']), 'url': url, 'sha256': digest[7:],
                        'page': HOME + 'tag/' + answer['tag_name'], 'notes': notes(answer.get('body'))}
    return None                 # not complete yet: the zip is uploaded after the release was made


def sha256(path):
    with open(path, 'rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def download(new, path):
    """The zip at path; a stopped download goes on where it was."""
    have = path.stat().st_size if path.exists() else 0
    if have > new['size']:
        path.unlink()
        have = 0
    if have < new['size']:
        try:
            request = urllib.request.Request(new['url'], headers={'Range': f'bytes={have}-'} if have else {})
            with urllib.request.urlopen(request, timeout=30) as r:
                if have and getattr(r, 'status', 200) != 206:
                    have = 0
                shown = 0
                with open(path, 'ab' if have else 'wb') as f:
                    while have <= new['size'] and (block := r.read(1 << 18)):
                        f.write(block)
                        have += len(block)
                        if time.monotonic() - shown > 0.2 or have == new['size']:
                            shown = time.monotonic()
                            say(f'{have >> 10} of {new["size"] >> 10} KB')
        except urllib.error.URLError:
            raise Problem('The download failed. Check the internet connection and try again: it goes on where it was.') from None
        except (TimeoutError, ConnectionError, http.client.HTTPException):
            have = 0
        if have < new['size']:
            raise Problem('The download was interrupted. Try again: it goes on where it was.') from None
    if sha256(path) != new['sha256']:
        path.unlink()
        raise Problem('The downloaded file is damaged, nothing was changed. Try again.')


def listed(text):
    """{path: sha256} of a release's file list; refuses a path outside what a release may hold."""
    files = {}
    for line in text.splitlines():
        sha, _, name = line.partition('  ')
        parts = PurePosixPath(name).parts
        if not re.fullmatch('[0-9a-f]{64}', sha) or not parts or '..' in parts or re.search(r'[\\:]', name) or \
                name.startswith('/') or parts[0].lower() in MINE:
            raise Problem('The downloaded release is not as expected, nothing was changed.')
        files[name] = sha
    return files


def unpack(path, stage):
    """The files of the zip that are not here already, checked, in stage; returns (the new list, their names, those to replace last)."""
    with zipfile.ZipFile(path) as z:
        text = z.read(TOP + LIST).decode()
        files = listed(text)
        changed = [n for n, sha in files.items() if not (ROOT / n).is_file() or sha256(ROOT / n) != sha]
        for i, n in enumerate(changed, 1):
            data = z.read(TOP + n)
            if hashlib.sha256(data).hexdigest() != files[n]:
                raise Problem('The downloaded release is not as expected, nothing was changed.')
            (stage / n).parent.mkdir(parents=True, exist_ok=True)
            (stage / n).write_bytes(data)
            if i % 50 == 0 or i == len(changed):
                say(f'{i} of {len(changed)} files')
    (stage / LIST).parent.mkdir(parents=True, exist_ok=True)
    (stage / LIST).write_text(text, encoding='utf-8', newline='\n')
    last = [n for n in changed if n == 'VERSION']
    return files, [n for n in changed if n != 'VERSION'], [LIST, *last]


def swap(stage, old, names, gone, last=()):
    """Puts the files in place, or everything back when one cannot be. A program in use can be renamed, not overwritten."""
    done, remove = [], set(gone)
    try:
        for n in [*names, *gone, *last]:
            here = ROOT / n
            if here.exists():
                (old / n).parent.mkdir(parents=True, exist_ok=True)
                os.rename(here, old / n)
                done.append((old / n, here))
            if n not in remove:
                here.parent.mkdir(parents=True, exist_ok=True)
                os.rename(stage / n, here)
                done.append((here, stage / n))
    except OSError as e:
        for now, before in reversed(done):
            os.rename(now, before)
        raise Problem(f'Windows did not allow replacing {n}, nothing was changed. Close programs that use this folder and '
                      f'try again. ({e.strerror})') from None


def install():
    if not (ROOT / LIST).is_file():
        raise Problem('This copy is not a release. Update it with git.')
    if os.environ.get('RECOMPLAUNCHER') == '1':
        raise Problem('RecompLauncher updates this copy.')
    exe, part = ROOT / 'build/mrkb/tacticbunnies.exe', ROOT / 'build/update.part'
    try:
        if exe.exists():
            open(exe, 'r+b').close()
    except PermissionError:
        raise Problem('The game is running. Close it first, then try again.') from None
    say('== Looking for the newest version @0-1')
    new = newest()
    if not new:
        raise Problem('There is no newer version.')
    if shutil.disk_usage(ROOT).free < NEED:
        raise Problem(f'Not enough space on drive {ROOT.drive}: {NEED >> 30} GB are needed.')
    zipped, stage, old = ROOT / f'update-{new["version"]}.zip', ROOT / 'update.new', ROOT / 'update.old'
    for f in ROOT.glob('update-*.zip'):   # of a version that is not the newest any more
        if f != zipped:
            f.unlink()
    for d in (stage, old):
        shutil.rmtree(d, ignore_errors=True)
    say(f'== Downloading version {new["version"]} @1-15')
    download(new, zipped)
    say('== Unpacking @15-20')
    files, names, last = unpack(zipped, stage)
    before = listed((ROOT / LIST).read_text(encoding='utf-8'))
    gone = [n for n in before if n not in files and (ROOT / n).is_file()]
    full = any(n.startswith(FULL) for n in [*names, *gone]) or (part.exists() and 'full' in part.read_text())
    say('== Putting the new files in place @20-21!')
    if exe.exists():
        part.write_text('swap full' if full else 'swap')
    swap(stage, old, names, gone, last)
    if exe.exists():
        part.write_text('full' if full else '')
    say(f'{len(names) + len(last)} files replaced or added, {len(gone)} removed')
    say('== Cleaning up @21-21')
    zipped.unlink()
    for d in (stage, old):
        shutil.rmtree(d, ignore_errors=True)   # what is in use goes at the launcher's next start
    if not exe.exists():
        return 0
    return subprocess.call([sys.executable, '-u', ROOT / 'tools/dev_build.py', '--progress', '--begin=21'])


def main():
    if sys.argv[1:] == ['check']:
        new = newest()
        if not new:
            say('current')
            return 0
        for key in ('version', 'size', 'page'):
            say(f'{key} {new[key]}')
        for line in new['notes']:
            say(f'note {line}')
        return 0
    if sys.argv[1:] == ['install']:
        return install()
    if sys.argv[1:] == ['test']:
        return test()
    sys.exit(__doc__)


def test():
    global ROOT
    assert number('v0.10.0') > number('0.9.9') and not number('0.2.0-rc1')
    assert notes('# New\n\n* **Bold** [link](http://x)\n') == ['Bold link']
    sha = '0' * 64
    for bad in ('../x', 'a/../../x', '/x', 'C:/x', 'a\\x', 'build/x', 'Targets/x', ''):
        try:
            listed(f'{sha}  {bad}')
        except Problem:
            continue
        raise AssertionError(bad)
    with tempfile.TemporaryDirectory() as t:
        ROOT = Path(t)
        stage, old = ROOT / 'new', ROOT / 'old'
        for p, s in (('a', '1'), ('d/gone', '1'), ('mine', '1'), ('new/a', '2'), ('new/d/b', '2')):
            (ROOT / p).parent.mkdir(exist_ok=True)
            (ROOT / p).write_text(s)
        try:
            swap(stage, old, ['a', 'd/b', 'not there'], ['d/gone'])
        except Problem:
            assert (ROOT / 'a').read_text() == '1' and not (ROOT / 'd/b').exists() and (stage / 'a').read_text() == '2'
        else:
            raise AssertionError('a failed swap went through')
        swap(stage, old, ['a', 'd/b'], ['d/gone'])
        assert [(ROOT / n).read_text() for n in ('a', 'd/b', 'mine')] == ['2', '2', '1'] and not (ROOT / 'd/gone').exists()
    print('test: ok')
    return 0


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    try:
        sys.exit(main())
    except Problem as e:
        say(f'!! {e}')
        sys.exit(1)
    except (OSError, zipfile.BadZipFile, KeyError) as e:
        say(f'!! The update could not go on: {getattr(e, "strerror", None) or e}. ({getattr(e, "filename", None) or ""})')
        sys.exit(1)
