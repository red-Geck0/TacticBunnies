"""Prepare every shader of the player's game before play, so no picture waits for one to be translated.

    python tools/prepare_shaders.py <romfs.bin> <romfs-index.bin> <build dir>

The game keeps its 11,368 compiled shaders in moria/shadercache/nvn. Each .mcache file is a 20-byte header (magic, kind,
0, size, packed size) and a zlib stream; in it stands, for every stage, an NVN control section of 0x838 bytes with the
code right behind it. They are written next to tacticbunnies.exe in the record layouts of runtime/gfx_shader.c, each with
the bind states play most often has (the textures a shader asks the kind of are buffers, or all 2D in a fragment or
compute shader, and the vertex attributes floats, or uints where int_attrs in gfx_shader.c finds them; a shader met in
another state is translated in play):

    seed-programs.bin  "ACSPRG": stage, length, c1 length, code hash, control section, code, c1
    seed-answers.bin   "ACSANS": stage, code hash, input id (zero: the runtime computes it), answers, priority

Then `tacticbunnies.exe --prepare-shaders` translates them into the shader cache, writes shader-prepared.bin and builds
each once, so the graphics driver's own cache holds them (vk_pipeline.c "stage library prebuild"). A driver whose shader
compiler crashes on a shader crashes on it in every run: the journal the run leaves names what it was building
(vk_pipeline.c skip_init), so the driver step runs again (`--warm-shaders`), up to RETRIES times, and skips it. In the
end the cache's 48,000 files are folded into one (tools/pack_shader_cache.py). It prints "N of 100" as it goes on."""
import ctypes
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path

import pack_shader_cache
from sdf_list import Sdf

STAGES = {0: 0, 1: 4, 5: 5}          # NVN's stage at control + 0x714 -> runtime/gfx.h GFX_STAGE_*
CONTROL = 0x838                      # runtime/gfx_shader.c CONTROL_SIZE
MAGIC = bytes.fromhex('34127698')    # of a control section
ANS_VERSION, ANS_REC, PRG_VERSION = 3, 221, 2
RETRIES = 3
VERSION = 1                          # raise it to prepare again: the seeds, or gfx_shader.c's IN_VERSION or KEY_VERSION changed
TRANSLATED, DRIVER = 60, 75          # percent of the work after which these are done


def programs(data):
    """(stage, control section, code) of every program in an unpacked .mcache file."""
    for m in re.finditer(re.escape(MAGIC), data):
        control = data[m.start():m.start() + CONTROL]
        size, = struct.unpack_from('<I', control, 0x20)
        length, = struct.unpack_from('<I', control, 0x704)
        code = data[m.start() + CONTROL:m.start() + CONTROL + length]
        assert size == CONTROL and len(code) == length > 0, 'the shader files are not as expected'
        yield STAGES[struct.unpack_from('<I', control, 0x714)[0]], control, code


def seed(romfs, index, out):
    """Writes the two seed files; returns the number of shaders."""
    s = Sdf(romfs, index)
    seen = set()
    with open(out / 'seed-programs.bin', 'wb') as prg, open(out / 'seed-answers.bin', 'wb') as ans:
        prg.write(b'ACSPRG\0\0' + struct.pack('<II', PRG_VERSION, 0))
        ans.write(b'ACSANS\0\0' + struct.pack('<II', ANS_VERSION, ANS_REC))
        for name in sorted(k for k in s.files if k.startswith('moria/shadercache/nvn/') and k.endswith('.mcache')):
            packed = b''.join(s.data(name))
            for stage, control, code in programs(zlib.decompress(packed[20:])):
                c1 = code[struct.unpack_from('<I', control, 0x700)[0]:]
                h = hashlib.sha256(struct.pack('<I', stage) + control + struct.pack('<Q', len(code)) + code
                                   + struct.pack('<I', len(c1)) + c1).digest()
                if h in seen:
                    continue
                seen.add(h)
                prg.write(struct.pack('<III', stage, len(code), len(c1)) + h + control + code + c1)
                local = [max(1, n) for n in struct.unpack_from('<3I', control, 0x748)] if stage == 5 else [0, 0, 0]
                for kind in (3, 4) if stage else (3,):   # tex_names: buffer, 2d
                    answers = bytes([kind] * 32) + bytes(104) + struct.pack('<3H', *local) + bytes(10)
                    record = struct.pack('<I', stage) + h + bytes(32) + answers + bytes(1)
                    assert len(record) == ANS_REC
                    ans.write(record)
    assert len(seen) > 5000, f'only {len(seen)} shaders found'
    return len(seen)


def driver_crashed(out):
    """tacticbunnies.exe died while the graphics driver built shaders: the journal it left names at least one."""
    p = out / 'shader-prepare-journal.bin'
    data = p.read_bytes() if p.is_file() else b''
    return any(any(data[i:i + 32]) for i in range(0, len(data), 64))


def ready(out):
    """Whether the shaders were prepared with this translator and this script's VERSION."""
    mark = out / 'shader-prepared.id'
    return mark.is_file() and mark.read_text() == identity(out)


def identity(out):
    return f'{(out / "ac_xlate.id").read_text().strip()} {VERSION}\n'


def drop_old(out):
    """Version 0.1.0 named every shader anew at each start: what it stored is never found again."""
    programs = out / 'shader-programs.bin'
    if programs.is_file():
        with open(programs, 'rb') as f:
            head = f.read(12)
        if head[8:] < struct.pack('<I', PRG_VERSION):
            shutil.rmtree(out / 'shader-cache', ignore_errors=True)
            programs.unlink()


def room(out, n):
    """Whether the drive holds the n shaders' files until they are one: each fills whole clusters (128 KiB on exFAT cards)."""
    sectors, size, free, total = (ctypes.c_ulong() for _ in range(4))
    if not ctypes.windll.kernel32.GetDiskFreeSpaceW(out.anchor, *(ctypes.byref(v) for v in (sectors, size, free, total))):
        return True
    cluster = sectors.value * size.value
    return shutil.disk_usage(out).free > n * (4 * cluster + 64 * 1024) + (1 << 29)


def run(out, mode):
    """Runs tacticbunnies.exe; its counts become ours. Returns the exit code and the cache's folder."""
    env = {'TB_PREWARM_XLATE': str(max(1, (os.cpu_count() or 4) - 2)), **os.environ}   # no game runs beside it
    p = subprocess.Popen([str(out / 'tacticbunnies.exe'), mode], cwd=out, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         text=True, encoding='utf-8', errors='replace')
    cache = None
    for line in p.stdout:
        if m := re.search(r'(\d+) of (\d+) (pairs|variants)', line):
            lo, hi = (0, TRANSLATED) if m[3] == 'pairs' else (TRANSLATED, DRIVER)
            tell(lo + (hi - lo) * int(m[1]) / int(m[2]))
        elif m := re.match(r'gfx_shader: prepared .*; cache (.+)', line):
            cache = Path(m[1])
        if not line.startswith('[host]'):
            print(line, end='', flush=True)
    return p.wait(), cache


def tell(percent):
    print(f'{percent:.0f} of 100', flush=True)


def main():
    romfs, index, out = (Path(a).resolve() for a in sys.argv[1:4])
    drop_old(out)
    n = seed(romfs, index, out)
    print(f'The game has {n} shaders', flush=True)
    if room(out, n):
        rc, cache = run(out, '--prepare-shaders')
    else:
        rc, cache = 1, None
        print('not enough free space to prepare the shaders now: the game makes each when it first appears', flush=True)
    for _ in range(RETRIES):
        if not rc or not driver_crashed(out):
            break
        print('the graphics driver stopped on a shader; going on without it', flush=True)
        rc, _ = run(out, '--warm-shaders')
    for name in ('seed-programs.bin', 'seed-answers.bin'):
        (out / name).unlink(missing_ok=True)
    if rc:
        return rc
    if cache:
        pack_shader_cache.pack(cache, told=lambda n, total: tell(DRIVER + (100 - DRIVER) * n / total))
    (out / 'shader-prepared.id').write_text(identity(out), newline='')
    return 0


if __name__ == '__main__':
    sys.exit(main())
