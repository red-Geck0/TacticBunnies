"""Packs the Windows release: this source tree, the build tools and the launcher, in one zip the player unpacks.

    toolchain/python/python.exe tools/make_release.py [out dir, default build/release]

Run it after tools/dev_build.py. Only what installing and playing needs goes in: the files git knows (or would add) that
KEEP names and the parts of toolchain/ that the build uses. So no game file, key or vendor DLL (DLSS, XeSS, FSR 4: the
player downloads those) can. The launcher stands at the top of the folder, where tools/install.py and tools/dev_build.py
work from. The rest of the source is what README.txt links to.
"""
import hashlib
import subprocess
import sys
import zipfile
from fnmatch import fnmatch
from pathlib import Path

import check_content
from update import LIST

ROOT = Path(__file__).resolve().parent.parent
VERSION = (ROOT / 'VERSION').read_text().strip()
BIN = ('ac_xlate.exe', 'ac_xlate.id', 'ninja.exe', 'nxextract.exe')
KEEP = ('VERSION', 'recomplauncher.json', 'lang/*.po', 'lang/*.pot', 'recomp/*', 'runtime/*', 'tools/data/expected-mrkb.json',
        *(f'tools/{n}.py' for n in ('build_game', 'build_shaders', 'check_content', 'dev_build', 'hostmem', 'install',
                                    'level_save', 'make_menu', 'make_prompts', 'pack_shader_cache', 'prepare_shaders',
                                    'romfs_index', 'sdf_list', 'ui_text_catalogs',
                                    'update', 'upscaler_files')))
DROP = ('runtime/third_party/ffx-vk-linux/*', '*_sdl.c', '*_sdl.h', 'runtime/platform/linux.c',   # Linux
        # Python packages and programs that no script of the build uses
        '*/__pycache__/*', '*/site-packages/numpy/*/tests/*', '*/site-packages/numpy/tests/*', '*/tcl/*', '*/tkinter/*', '*/_tkinter.pyd', '*/tcl9*.dll',
        '*/libtommath.dll', '*/pythonw.exe', '*/site-packages/cffi*', '*/site-packages/_cffi*', '*/site-packages/cryptography*',
        '*/site-packages/pycparser*', '*/site-packages/font[tT]ools*', '*/site-packages/share/*', '*/zstandard/_cffi*',
        *(f'*/llvm-mingw/bin/{n}*' for n in ('llvm-ar', 'llvm-dlltool', 'llvm-nm', 'llvm-objcopy', 'llvm-objdump', 'llvm-ranlib',
                                             'llvm-readobj', 'llvm-strip')))
LICENSES = [f'{n}.txt' for n in ('SDL3', 'libopus', 'libvpx', 'libvpx-PATENTS', 'zstd', 'vulkan', 'vma', 'ninja', 'dotnet', 'rust-crates')]
VENDOR = ('nvngx', 'libxess', 'amd_fidelityfx', 'hactool')


def main():
    if subprocess.call([sys.executable, ROOT / 'tools/check_content.py']):
        sys.exit('make_release: the source tree holds something that must not be shared')
    names = subprocess.run(['git', 'ls-files', '-z', '--cached', '--others', '--exclude-standard'], cwd=ROOT, check=True,
                           stdout=subprocess.PIPE).stdout.decode().split('\0')
    files = {n: ROOT / n for n in names if any(fnmatch(n, k) for k in KEEP) and (ROOT / n).is_file()}
    for d in ('deps-mingw', 'llvm-mingw', 'python'):
        if not (ROOT / 'toolchain' / d).is_dir():
            sys.exit(f'make_release: toolchain/{d} is missing')
        files |= {p.relative_to(ROOT).as_posix(): p for p in (ROOT / 'toolchain' / d).rglob('*')
                  if p.is_file()}
    files = {n: p for n, p in files.items() if not any(fnmatch(n, d) for d in DROP)}
    files |= {f'toolchain/bin/{n}': ROOT / 'toolchain/bin' / n for n in BIN}
    files |= {'licenses/GPL-3.0.txt': ROOT / 'LICENSE', 'licenses/MIT.txt': ROOT / 'LICENSE-MIT.txt',
              'licenses/THIRD_PARTY_NOTICES.txt': ROOT / 'THIRD_PARTY_NOTICES.md',
              'licenses/FidelityFX-SDK.txt': next((ROOT / 'toolchain/ffx-sdk').glob('*/LICENSE.txt'))}
    # the texts that have no copy beside their files in toolchain/
    texts = {f'licenses/{n}': ROOT / 'toolchain/licenses' / n for n in LICENSES}
    missing = [p.name for p in texts.values() if not p.is_file()]
    files |= {n: p for n, p in texts.items() if p.is_file()}
    files |= {'TacticBunnies.exe': ROOT / 'build/mrkb/TacticBunnies Launcher.exe', 'SDL3.dll': ROOT / 'toolchain/bin/SDL3.dll'}
    bad = [n for n in files if Path(n).name.lower().startswith(VENDOR) or Path(n).suffix.lower() in check_content.BLOCKED_SUFFIXES]
    if bad:
        sys.exit(f'make_release: must not be shared: {bad}')
    home = str(Path.home()).encode()   # a Rust or .NET build can keep the path of its sources, and the account's name with it
    named = [n for n in ('TacticBunnies.exe', 'toolchain/bin/nxextract.exe', 'toolchain/bin/ac_xlate.exe')
             if home in files[n].read_bytes().replace(b'/', b'\\')]
    if named:
        sys.exit(f'make_release: these hold your account name in a path: {named} (docs/building.md, Toolchain)')
    newest = max((ROOT / 'launcher/launcher.cpp').stat().st_mtime, *(p.stat().st_mtime for n, p in files.items() if n.startswith(('runtime/cfg', 'VERSION'))))
    if files['TacticBunnies.exe'].stat().st_mtime < newest:
        sys.exit('make_release: the launcher is older than its source: run tools/dev_build.py first')
    out = Path(sys.argv[1] if len(sys.argv) > 1 else ROOT / 'build/release')
    out.mkdir(parents=True, exist_ok=True)
    name = f'TacticBunnies-{VERSION}-windows'
    part = out / (name + '.part')
    readme = (ROOT / 'tools/release_readme.txt').read_text(encoding='utf-8').replace('VERSION', VERSION, 1)
    listed = []
    with zipfile.ZipFile(part, 'w', zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        def add(n, data):
            z.writestr(f'TacticBunnies/{n}', data, zipfile.ZIP_DEFLATED)
            listed.append(f'{hashlib.sha256(data).hexdigest()}  {n}\n')
        for n in sorted(files):
            data = files[n].read_bytes()
            if n.startswith('licenses/'):   # Notepad wants CRLF
                data = data.replace(b'\r\n', b'\n').replace(b'\n', b'\r\n')
            add(n, data)
        add('README.txt', readme.replace('\n', '\r\n').encode())
        z.writestr(f'TacticBunnies/{LIST}', ''.join(listed))   # what an update may replace or remove
    part.replace(out / (name + '.zip'))
    print(f'{out / (name + ".zip")}: {len(files)} files, {(out / (name + ".zip")).stat().st_size >> 20} MB')
    if missing:
        print(f'DO NOT PUBLISH this zip: toolchain/licenses lacks {", ".join(missing)}')


if __name__ == '__main__':
    main()
