"""Makes a copy of a test profile whose first slot stands at any story unit of the game (developer tool).

    python tools/level_save.py list [text]                        names of the units, e.g. W02_C05_E01
    python tools/level_save.py <from profile> <new profile> <unit>
    python tools/level_save.py export <levels.tsv>               the level selector's list (runtime/levels.c)

The names and ids are read from the player's own game (worldlogic_regions). The source profile is only read."""
import csv
import json
import re
import shutil
import sys
from pathlib import Path

from sdf_list import Sdf

ROOT = Path(__file__).resolve().parent.parent
REGIONS = {'W01': 'F7B4C52556D5C0A100000001750F7170', 'W02': 'C7426213570CA94B0000264C676DE05E',
           'W03': 'C7426213570CB009000027516A71FD6F', 'W04': 'C7426213570CB00F0000275319622715'}


def chapters():
    """The game's files and (world 'W01', text) per chapter file in the order of the story."""
    s = Sdf(ROOT / 'targets/romfs/romfs.bin', ROOT / 'build/mrkb/romfs-index.bin')
    files = sorted(k for k in s.files if 'worldlogic_regions' in k and '/chapters/w0' in k)
    return s, [(k.rsplit('/', 1)[1][:3].upper(), b''.join(s.data(k)).decode().replace('\r', '')) for k in files]


def units():
    return {name: uid for _, text in chapters()[1]
            for name, uid in re.findall(r'^\w+Unit (\w+) < uid=(\w+) >', text, re.M)}


def label(unit):
    """W02_C05_B01_MidBoss: Battle 1 (Mid Boss). T units are the way to the chapter, C units the chapter."""
    m = re.fullmatch(r'W\d\d_([CT])\d\d_(B|E|TP)(\d+)_?(.*)', unit)
    if not m:
        return re.sub(r'^W\d\d_', '', unit).replace('_', ' ')
    note = re.sub(r'(?<=[a-z])(?=[A-Z])', ' ', m[4]).replace('_', ' ').replace('BIS', 'alternative')
    kind = {'B': 'Battle', 'E': 'Exploration', 'TP': 'Teleport'}[m[2]]
    return ('Way there: ' if m[1] == 'T' else '') + f'{kind} {int(m[3])}' + (f' ({note})' if note else '')


def export(path):
    s, files = chapters()
    pack = b''.join(s.data('moria/localization/packages/english/menus.locpack')).decode()
    titles = {r[0]: r[2] for r in csv.reader(pack.splitlines(True)) if len(r) > 2}
    out, door = [], None   # door: the checkpoint in front of the next battle
    for world, text in files:
        head = re.search(r'^ChapterUnit W\d\d_C(\d\d) .*?guid = #(\w+)', text, re.M | re.S)
        title = f'World {int(world[1:])}, Epilogue'
        if head:
            name = titles.get(head[2], '').title().replace("'S", "'s")
            title = f'World {int(world[1:])}, Chapter {int(head[1])}' + (f': {name}' if name not in ('', 'Placeholder') else '')
        units = {u[1]: u for u in re.findall(r'^(\w+)Unit (\w+) < uid=(\w+) >\n\{(.*?)^\}', text, re.M | re.S)}
        # in the order of the way there (Group) and the chapter; a unit neither names is unused and can stop the game
        story = [n for u in units.values() if u[0] in ('Group', 'Chapter')
                 for n in re.findall(r'Unit \w+ < uid=\w+ > = (\w+)', u[3])]
        for kind, name, uid, body in (units[n] for n in story):
            # the game has checkpoints in explorations only: 1 at the start, 2 at the end, in front of a battle. Scenes and
            # battles right after another battle have none. One without its spawn location stops the game; an
            # exploration that has only the start begins in front of its battle.
            at = None
            if kind == 'Exploration' and 'myIsPassthroughUnit TRUE' not in body:
                start, end = 'myStartSpawnLocation' in body, 'myEndSpawnLocation' in body
                at, door = start and (uid, '1'), (start or end) and (uid, '2' if end else '1')
            elif kind == 'Combat':
                at, door = door, None
            if at:
                out.append('\t'.join((name, *at, REGIONS[world], title, label(name))) + '\n')
    assert len(out) > 150, f'only {len(out)} levels found'
    Path(path).write_text(''.join(out), encoding='utf-8', newline='')
    print(f'{len(out)} levels')


def edit(path, namespace, change):
    d = json.loads(path.read_bytes().rstrip(b'\0'))
    change(next(e['myData'] for e in d['myElements'] if e['myNamespace'] == namespace))
    path.write_text(json.dumps(d, separators=(',', ':')), encoding='utf-8', newline='')


def main():
    assert label('W02_C05_B01_MidBoss') == 'Battle 1 (Mid Boss)' and label('W01_T03_E01') == 'Way there: Exploration 1'
    if sys.argv[1] == 'export':
        return export(sys.argv[2])
    u = units()
    if sys.argv[1] == 'list':
        print('\n'.join(n for n in sorted(u) if len(sys.argv) < 3 or sys.argv[2] in n))
        return
    src, dst, unit = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3]
    region, uid = REGIONS[unit[:3]], u[unit]
    shutil.copytree(src, dst)  # refuses a folder that exists, so no profile is ever overwritten
    user = next(dst.glob('save/*/user'))

    def world(data):
        for r in data['RegionsSaveData']:
            if r['myRegionUID'] in REGIONS.values():
                for k in ('myUnitUID', 'myUnitEvent'):
                    r.pop(k, None)
                r['myType'] = 0.0
            if r['myRegionUID'] == region:
                r.update(myType=1.0, visitPurposeStr='Story', myUnitUID=uid, myUnitEvent=1.0)  # explorations only, see export
        data['World Story Current Step'] = float(unit[1:3])

    def summary(data):
        slots = data['mySlotsInfos'][0]
        slots['LastUsedSlot']['myIndex'] = 0.0
        slots['SlotsSummaries'][0]['Region With Inside Chapter Checkpoint'] = region

    for name in ('RKB1_ChapterProgress.SAVE', 'RKB1_WorldProgress.SAVE'):
        edit(user / name, 'WorldLogic', world)
    edit(user / 'RKB_Profile.SAVE', 'ProfileSummary', summary)


if __name__ == '__main__':
    main()
