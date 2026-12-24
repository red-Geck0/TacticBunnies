"""tacticbunnies.exe --settings, which the launcher's settings page is made of: every page comes with its rows, a step
changes the setting in tacticbunnies.ini, and a row that is not there changes nothing. Run after tools/dev_build.py.

    python tests/settings_pages_test.py [tacticbunnies.exe]
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

EXE = Path(sys.argv[1] if len(sys.argv) > 1 else Path(__file__).resolve().parent.parent / 'build/mrkb/tacticbunnies.exe')

with tempfile.TemporaryDirectory(dir=EXE.parent) as tmp:
    exe, ini = Path(tmp) / EXE.name, Path(tmp) / 'tacticbunnies.ini'
    os.link(EXE, exe)   # it reads and writes the settings beside itself
    ini.write_text('[frame rate]\nfps = 60\n')
    env = {k: v for k, v in os.environ.items() if not k.startswith('TB_')} | {'PATH': f'{EXE.parent};' + os.environ['PATH']}   # its DLLs
    p = subprocess.Popen([exe, '--settings'], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env)

    def ask(line):
        p.stdin.write(line.encode() + b'\n')
        p.stdin.flush()
        b = b''
        while (c := p.stdout.read(1)) not in (b'\0', b''): b += c
        assert b[:1] == b'1', 'not saved'
        pages = [[row.split('\x1f') for row in page.split('\x1e')[:-1]] for page in b[1:].decode().split('\x1d')[:-1]]
        return [(page[0][0], page[1:]) for page in pages]

    try:
        pages = ask('0 0 0 0')
        assert [name for name, _ in pages] == ['Display', 'Graphic', 'HDR & colour', 'Game', 'Sound', 'Controls'], pages
        for name, rows in pages:
            assert rows, name
            for key, label, value, desc, off, _ in rows: assert key.startswith('TB_') and label and value and desc and off in '01', (name, key)
        at = [row[0] for row in pages[1][1]].index('TB_FPS')
        assert ask(f'1 {at} 1 0')[1][1][at][2] == '90 FPS' and 'fps = 90' in ini.read_text()
        before = ini.read_bytes()
        for bad in ('1 99 1 0', '9 0 1 0', '-1 -1 -1 0', 'x'): ask(bad)
        assert ini.read_bytes() == before
    finally:
        p.stdin.close()
        p.wait(20)
print('settings pages: ok,', sum(len(rows) for _, rows in pages), 'rows')
