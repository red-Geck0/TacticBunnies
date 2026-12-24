"""Our rows in the game's own options page (pause menu, OPTIONS): the frame rate, and the way into our settings.

    python tools/make_menu.py <romfs.bin> <romfs-index.bin> <out dir>

Writes <out dir>/romfs-patches-menu, an overlay folder as tools/make_prompts.py makes: a copy of the archive the pause
menu's two graphs are in (sdf-B-1087.sdfdata, from the player's own game) with the rows added, and a manifest.tsv.
What a row says and does is the runtime's (runtime/game_menu.c), which knows them by the text "tb:<row>" and by the
number an action gets.

A .muigraph is one BVM value: ff 'BVM', a table of strings, then the value. Its graph is a list of nodes, sorted by group
(-4: constants, -3: values every group may use, then one group per executed node, its values before it), and a list of
links from an output to the inputs it feeds; an execute link leads from the executed node back to the one that runs it."""
import hashlib
import struct
import sys
from pathlib import Path

from make_prompts import frame
from sdf_list import Sdf

DIR = 'moria/ui/graphs/pause_menu_'
VALUES, ACTIONS = 1, 1   # rows with a value to change, then the one that opens our pages, as in runtime/game_menu.c
ROWS = 6   # as many as the page has room for


class Bvm:   # reads one value; a number's top two bits give its size (1, 2, 4, 8 bytes)
    def __init__(self, d):
        assert d[:4] == b'\xffBVM'
        self.d, self.p = d, 4
        self.text = [self.take(self.count()).decode('utf8', 'surrogateescape') for _ in range(self.count())]

    def take(self, n):
        self.p += n
        return self.d[self.p - n:self.p]

    def count(self):
        x = int.from_bytes(self.take(1 << (self.d[self.p] >> 6)), 'little')
        return x & 63 | x >> 8 << 6

    def int(self):
        bits = (8 << (self.d[self.p] >> 6)) - 2
        x = self.count()
        return x - (1 << bits) if x >> bits - 1 else x

    def value(self):
        t = self.take(1)[0]
        if t == 1:
            a, k = self.count(), self.count()
            return [self.value() for _ in range(a)], [(self.value(), self.value()) for _ in range(k)]
        if t in (0, 2, 3): return (t,)
        if t == 4: return self.int()
        if t in (13, 14): return (t, self.text[self.count()])
        if t in (8, 10, 12): return t, [self.int() for _ in range({8: 4, 10: 3, 12: 2}[t])]
        return t, self.take({5: 8, 6: 4, 7: 16, 9: 12, 11: 8, 15: 16, 16: 16}[t])


def number(v, signed):
    for k in range(4):
        bits = (8 << k) - 2
        if (-(1 << bits - 1) <= v < 1 << bits - 1) if signed else 0 <= v < 1 << bits:
            v &= (1 << bits) - 1
            return (v >> 6 << 8 | k << 6 | v & 63).to_bytes(1 << k, 'little')


def write(v):
    text, o = {}, bytearray()

    def w(v):
        if isinstance(v, int): o.extend(b'\4' + number(v, True))
        elif isinstance(v[0], list):
            o.extend(b'\1' + number(len(v[0]), False) + number(len(v[1]), False))
            for x in v[0]: w(x)
            for k, x in v[1]: w(k), w(x)
        else:
            o.append(v[0])
            if v[0] in (13, 14): o.extend(number(text.setdefault(v[1], len(text)), False))
            elif v[0] in (8, 10, 12): o.extend(b''.join(number(x, True) for x in v[1]))
            else: o.extend(b''.join(v[1:]))
    w(v)
    names = [x.encode('utf8', 'surrogateescape') for x in text]
    return b'\xffBVM' + number(len(names), False) + b''.join(number(len(x), False) + x for x in names) + bytes(o)


def S(x): return 13, x
def flag(x): return (3 if x else 2,)
def table(**k): return [], [(S(n), x) for n, x in k.items()]


def get(t, name): return next((x for k, x in t[1] if k == S(name)), None)


def put(t, name, x):
    i = next(i for i, (k, _) in enumerate(t[1]) if k == S(name))
    t[1][i] = t[1][i][0], x


class Node:
    def __init__(self, data, group, context, pins): self.data, self.group, self.context, self.pins = data, group, context, pins
    def type(self): return get(self.data, 'type')[1]


class Graph:
    def __init__(self, d):
        self.root = Bvm(d).value()
        self.run = get(self.root, 'runner')
        self.exec = get(self.run, 'exec')
        self.nodes = [Node(x, *i[1][1:]) for x, i in zip(get(self.run, 'nodes')[0], get(self.exec, 'execInfo')[0])]
        self.first = [(b - a, c - a) for _, (a, b, c, _) in get(self.exec, 'groupInfo')[0]]   # a group's executed node
        self.links = []   # [source node, its pin, [(node, pin)...], type]
        for l in get(self.run, 'data')[0]:
            (n, p), to = get(l, 'source')[1], get(l, 'dests')
            to = [x[1] for x in to[0]] if to else [get(l, 'dest')[1]]
            self.links.append([self.nodes[n], p, [(self.nodes[a], b) for a, b in to], get(l, 'type')])

    def bytes(self):
        at, size, info, groups, p = {id(x): i for i, x in enumerate(self.nodes)}, 0, [], [], 0
        for x in self.nodes:
            info.append((8, [size, x.group, x.context, x.pins]))
            size += 14 + 2 * x.pins
        for g, (a, b) in enumerate(self.first, -4):
            n = sum(x.group == g for x in self.nodes)
            groups.append((8, [p, p + a, p + b, p + n] if n else [0] * 4))
            p += n
        rows = []
        for n, p, to, t in self.links:
            to = [(12, [at[id(a)], b]) for a, b in to]
            to = {'dests': (to, [])} if len(to) != 1 else {'dest': to[0]}
            rows.append(table(**to, source=(12, [at[id(n)], p]), type=t))
        put(self.run, 'data', (rows, []))
        put(self.run, 'nodes', ([x.data for x in self.nodes], []))
        put(self.exec, 'execInfo', (info, []))
        put(self.exec, 'groupInfo', (groups, []))
        for name, n in (('execInfoSize', size), ('impulseStart', len(rows)),
                        ('numConstants', sum(l[3] == S('execute') or l[0].group == -4 for l in self.links)),
                        ('numContextData', sum(x.context >= 0 for x in self.nodes))):
            put(self.exec, name, n)
        return write(self.root)

    def constant(self, value, kind):
        data = table(type=S('native:Constant'), value=value, valueType=S(kind))
        n = [x for x in self.nodes if x.group == -4]
        for x in n:
            if x.data == data: return x
        self.nodes.insert(len(n), Node(data, -4, -1, 1))
        self.first[0] = (len(n) + 1,) * 2
        return self.nodes[len(n)]

    def copy(self, *like):   # nodes of the same kinds in a new group, the last one the executed node
        assert all(x.context < 0 for x in like)
        new = [Node(x.data, len(self.first) - 4, -1, x.pins) for x in like]
        self.nodes += new
        self.first.append((len(like) - 1, len(like)))
        return new if len(new) > 1 else new[0]

    def value(self, before, data, pins):   # a new value node in the group of before, evaluated ahead of it
        i = next(i for i, x in enumerate(self.nodes) if x is before)
        k, (a, b) = before.group + 4, self.first[before.group + 4]
        if i - next(i for i, x in enumerate(self.nodes) if x.group == before.group) <= a: self.first[k] = a + 1, b + 1
        self.nodes.insert(i, Node(data, before.group, -1, pins))
        return self.nodes[i]

    def prune(self):   # without the nodes nobody reads any more
        while True:
            read = {id(l[0]) for l in self.links}
            gone = [x for x in self.nodes if id(x) not in read and x.type() != 'UI:Root']
            if not gone: return
            for x in gone:
                i = [id(y) for y in self.nodes if y.group == x.group].index(id(x))
                a, b = self.first[x.group + 4]
                self.first[x.group + 4] = a - (i < a), b - (i < b)
                self.nodes = [y for y in self.nodes if y is not x]
                for l in self.links: l[2] = [q for q in l[2] if q[0] is not x]
                self.links = [l for l in self.links if l[2]]

    def source(self, node, pin): return next(l for l in self.links if (node, pin) in l[2])

    def link(self, node, pin, src, src_pin=0, kind=None):   # the input pin of node now comes from src
        kind = S(kind) if kind else self.source(node, pin)[3]
        for l in [l for l in self.links if (node, pin) in l[2]]:
            l[2].remove((node, pin))
            if l[2]: continue
            self.links = [x for x in self.links if x is not l]
            if l[0].group == -4:   # the game crashes on a constant nobody reads
                self.nodes.remove(l[0])
                self.first[0] = (self.first[0][0] - 1,) * 2
        assert any(x is src for x in self.nodes)
        at = {id(x): i for i, x in enumerate(self.nodes)}
        for l in self.links:
            if l[0] is src and l[1] == src_pin:
                l[2].append((node, pin))
                l[2].sort(key=lambda q: (at[id(q[0])], q[1]))
                return

        def rank(n, k): return 0 if k == S('execute') else 1 if n.group == -4 else 2, at[id(n)]
        k = max((i + 1 for i, l in enumerate(self.links) if rank(l[0], l[3]) <= rank(src, kind)), default=0)
        self.links.insert(k, [src, src_pin, [(node, pin)], kind])

    def share(self, kind, most=999):   # one node for equal constants, at most this many less: room for what is added
        seen, less = {}, 0
        for x in [x for x in self.nodes if x.group == -4 and get(x.data, 'valueType') == S(kind)][::-1]:
            one = seen.setdefault(repr(x.data), x)
            if one is x or less == most: continue
            less += 1
            for l in [l for l in self.links if l[0] is x]:
                for n, p in list(l[2]): self.link(n, p, one)


def page(g, n):   # pause_menu_generic: the drawing of the list. The option rows were 0 camera, 1 vibration, 2 credits
    g.share('string'), g.share('texture', 60)   # more of these pack worse: the first 64 KiB must fit their old room
    index, label, on, off, which, name_only, arrows = (n[i] for i in (1963, 1969, 1974, 1975, 1990, 1977, 1979))
    assert [x.type() for x in (index, label, on, off, which)] == ['native:ForLoopIndex'] + ['native:MultiSelect'] * 4

    def text(t):
        return g.constant(table(contextComment=S(''), description=S(''), enabled=flag(0), guid=(15, bytes(16)),
                                lineVersion=0, maxLength=0, text=S(t)), 'loc-string')
    rows = VALUES + ACTIONS   # on the game's own page: ours stand before the credits
    credits_text = g.source(label, 4)
    label.pins += rows
    g.link(label, 4 + rows, credits_text[0], credits_text[1], 'loc-string')
    for r in range(rows): g.link(label, 4 + r, text(f'tb:{r + 2}'), 0, 'loc-string')
    for x in (on, off, which): x.pins += VALUES
    for r in range(2, 2 + VALUES):
        for x in (on, off): g.link(x, 2 + r, text(f'tb:{r}='), 0, 'loc-string')
        g.link(which, 2 + r, g.constant(flag(1), 'bool'), 0, 'bool')

    # Our own pages are drawn by the same list. Numbers of the runtime's, as texts: how many rows (0: the game's page), the
    # chosen one, how many have a value
    like = {k: n[i] for k, i in (('text', 1983), ('int', 1753), ('less', 1979), ('string', 1987), ('float2', 1989))}

    def value(before, data, *pins):
        x = g.value(before, data, 1 + len(pins))
        for p, (src, pin, kind) in enumerate(pins, 1): g.link(x, p, src, pin, kind)
        return x

    def ours(before, t): return value(before, like['text'].data, (text(t), 0, 'loc-string'))
    def number(before, t): return value(before, table(type=S('native:StringToInt')), (ours(before, t), 0, 'string'))
    count, inputs, zero = n[1753], n[1748], g.constant(0, 'integer')
    rows, chosen, values = (number(count, t) for t in ('tb:n', 'tb:s', 'tb:k'))
    open_ = value(count, like['less'].data, (zero, 0, 'integer'), (rows, 0, 'integer'))
    game = g.source(count, 3)
    g.link(count, 3, value(count, like['int'].data, (open_, 0, 'bool'), (rows, 0, 'integer'), (*game[:2], 'integer')))
    at = value(count, like['int'].data, (open_, 0, 'bool'), (chosen, 0, 'integer'), (inputs, 3, 'integer'))
    g.link(n[1966], 1, at)
    for node, pin, kind, i in ((n[1987], 2, '', g.source(label, 1)[0]), (n[2014], 3, '=', index)):
        line = value(node, label.data, (i, 0, 'integer'), *((text(f'tb:{r}{kind}'), 0, 'loc-string') for r in range(ROWS)))
        line, game = value(node, like['text'].data, (line, 0, 'loc-string')), g.source(node, pin)
        g.link(node, pin, value(node, like['string'].data, (open_, 0, 'bool'), (line, 0, 'string'), (*game[:2], 'string')))
    title = n[1913]
    game = g.source(title, 23)
    g.link(title, 23, value(title, like['string'].data, (open_, 0, 'bool'), (ours(title, 'tb:t'), 0, 'string'), (*game[:2], 'string')))

    # Every row as thin as those of the pause menu itself, the value on the line of its name
    for x in (arrows, name_only): x.data = like['less'].data
    g.link(name_only, 2, values)
    g.link(arrows, 2, values)
    shown = n[2014]
    g.link(shown, 2, g.source(shown, 3)[0]), g.link(shown, 3, g.constant(S(''), 'string'))
    g.link(n[1978], 2, g.constant((6, struct.pack('<f', 0)), 'float'))   # the distance the two-line rows add
    g.link(n[2022], 2, n[2034])   # the thin rows' background
    float2 = lambda x, y: g.constant((11, struct.pack('<2f', x, y)), 'float2')
    side = n[1986]   # options, and a row with a value: its name ends before it
    g.link(side, 2, arrows)
    g.link(n[1989], 2, float2(19.2, 3.8))
    g.link(n[2039], 12, value(n[1989], like['float2'].data, (side, 0, 'bool'), (float2(470, 50), 0, 'float2'),
                              (*g.source(n[2039], 12)[:2], 'float2')))
    for pin in (2, 3): g.link(n[1973], pin, float2(531, 3.8))
    g.link(n[2032], 12, float2(260, 50))
    put(n[2031].data, 'myDesiredFontSize', 35)
    # the chosen row's larger letters, not for a long name of ours: it would reach the value
    line, whole = n[1989], lambda x: (g.constant(x, 'integer'), 0, 'integer')
    length = value(line, table(type=S('native:GetStringLengthNode')), (n[1987], 0, 'string'))
    most = value(line, like['int'].data, (open_, 0, 'bool'), whole(19), whole(99))
    short = value(line, like['less'].data, (length, 0, 'integer'), (most, 0, 'integer'))
    g.link(n[2037], 1, value(line, n[1986].data, (n[1966], 0, 'bool'), (short, 0, 'bool')))
    g.link(n[2003], 1, float2(687, 3.8))
    g.link(n[2004], 1, float2(375, 3.8))
    g.prune()


def logic(g, n):   # pause_menu_manager: what the buttons do on each page
    g.share('matrix44'), g.share('string')
    rows = VALUES + ACTIONS
    left, right, confirm, count, chosen, nothing, is_credits, credits = (n[i] for i in (272, 273, 219, 308, 439, 440, 441, 442))
    row, sequence, branch, changed, sound, credits_row, action = (n[i] for i in (676, 661, 678, 682, 683, 693, 701))
    for x, want in ((left, 'PauseLeft'), (right, 'PauseRight'), (confirm, 'PauseConfirm')):
        assert get(x.data, 'myGameActionType')[1] == want
    assert get(action.data, 'myActionList')[1] == 'SetOptions'
    on_options, pressed, selected, confirmed, inverse = (n[i] for i in (222, 695, 203, 696, 680))
    assert on_options.type() == 'native:LessInt' and inverse.type() == 'native:Not'
    g.link(on_options, 2, g.constant(2 + rows, 'integer'))   # A keeps the page's values and leaves it, B drops them
    ours, other, stay = g.copy(is_credits, inverse, branch)   # but the page stays when A opens something
    g.link(ours, 1, selected, 0, 'integer')
    g.link(ours, 2, g.constant(2 + VALUES, 'integer'), 0, 'integer')
    g.link(other, 1, ours, 0, 'bool')
    g.link(stay, 1, other, 0, 'bool')
    g.link(stay, 2, confirmed, 0, 'execute')
    stay.pins = 3
    g.link(pressed, 2, stay, 0, 'execute')
    g.link(count, 1, g.constant(2 + rows, 'integer'))
    g.link(is_credits, 2, g.constant(3 + rows, 'integer'))
    g.link(chosen, 6 + rows, credits, 0, 'execute')
    g.link(row, 5 + rows, credits_row, 0, 'execute')
    for x in (chosen, row): x.pins += rows

    def when(button, number, *also):   # on a press of button: the action with this number, and the page's own nodes
        c, a = g.copy(branch), g.copy(action)
        g.link(c, 1, button, 0, 'bool')
        for pin, x in enumerate((a, *also), 2): g.link(c, pin, x, 0, 'execute')
        c.pins = 3 + len(also)
        for pin in (1, 2): g.link(a, pin, g.constant(flag(0), 'bool'), 0, 'bool')
        g.link(a, 3, g.constant(number, 'integer'), 0, 'integer')
        return c
    for r in range(rows):
        g.link(chosen, 6 + r, nothing, 0, 'execute')
        if r < VALUES:
            both = g.copy(sequence)
            both.pins = 3
            g.link(both, 1, when(left, -100 - 2 * r, changed, sound), 0, 'execute')
            g.link(both, 2, when(right, -101 - 2 * r, changed, sound), 0, 'execute')
        else:
            both = when(confirm, -100 - 2 * r)
        g.link(row, 5 + r, both, 0, 'execute')


GRAPHS = {'generic': (page, '7a06579d9464c130d6c9a0b23bf3e6c51603412f6d4cc0fc57399ab79bbdc41b'), 'manager': (logic, 'e39d6dea86033f47c99ee8c9db48d813067e6465600e82edbb6fb9d1e79e9069')}


def main():
    sdf, folder = Sdf(sys.argv[1], sys.argv[2]), Path(sys.argv[3]) / 'romfs-patches-menu'
    archive = None
    for name, (edit, sha) in GRAPHS.items():
        file = f'{DIR}{name}.muigraph'
        (pack, off, full, _, _, pages), = sdf.files[file][1]
        old, = sdf.data(file)
        if hashlib.sha256(old).hexdigest() != sha: raise SystemExit(f'make_menu: {file} is not the one of game version 1.9.5')
        g = Graph(old)
        assert g.bytes() == old   # nothing changed, nothing different
        edit(g, list(g.nodes))
        assert len(g.nodes) - len({id(l[0]) for l in g.links}) == 1   # only the root is read by nobody
        new = g.bytes()
        if len(new) > full: raise SystemExit(f'make_menu: {file} grew to {len(new)} bytes, over {full}')
        new += bytes(full - len(new))
        archive = archive or bytearray(sdf.read(*sdf.slices[pack]))
        for i, size in enumerate(pages):   # 64 KiB each
            archive[off:off + size] = frame(new[i << 16:i + 1 << 16], size)
            off += size
    rel = next(k for k, v in sdf.at.items() if v == sdf.slices[pack])
    (folder / rel).parent.mkdir(parents=True, exist_ok=True)
    (folder / rel).write_bytes(archive)
    orig = hashlib.sha256(sdf.read(*sdf.slices[pack])).hexdigest()
    (folder / 'manifest.tsv').write_text(f'{rel}\t{len(archive)}\t{hashlib.sha256(archive).hexdigest()}\t{orig}\n', newline='\n')
    print(f'{folder.name}: {VALUES + ACTIONS} rows')


if __name__ == '__main__':
    main()
