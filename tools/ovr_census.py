"""Which HOST_OVERRIDE names of the runtime the player's sdk / main export, and which SDK functions the game imports
run lifted: ovr_census.py <exefs dir>"""
import re, sys, subprocess
from pathlib import Path
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'recomp'))
from nso import Nso
ex = Path(sys.argv[1])
mods = {n: Nso(str(ex / n)) for n in ('main', 'subsdk0', 'sdk') if (ex / n).exists()}
defs = {}
for n, m in mods.items():
    for name, info, shndx, value, size in m.syms:
        if name and shndx: defs.setdefault(name, (n, value))
ov = {}
for f in (ROOT / 'runtime').glob('*.c'):
    if f.name.endswith('_probe.c'): continue
    for m in re.finditer(r'HOST_(OVERRIDE|OBSERVER)\(\s*((?:"[^"]*"\s*)+)', f.read_text(encoding='utf-8')):
        ov[''.join(re.findall(r'"([^"]*)"', m[2]))] = (f.name, m[1])
miss = sorted(k for k in ov if k not in defs)
print(f'{len(ov)} overrides, {len(miss)} not exported by this sdk:')
dem = lambda l: subprocess.run([str(ROOT / 'toolchain/llvm-mingw/bin/llvm-nm.exe'), '--version'], capture_output=True) and l
for k in miss: print('  missing', ov[k][0], k)
imp = [s[0] for s in mods['main'].imports()]
print('main imports not overridden (run lifted):')
for k in sorted(imp):
    if k not in ov: print('  lifted', defs.get(k, ('?',))[0], k)
