"""Our rows in the game's own menus, the pause menu and the title's: the way into our settings, and Quit Game.
And <out dir>/romfs-patches-intro, loaded over it with TB_SKIP_INTRO: the start without the warning and the logos.

    python tools/make_menu.py <romfs.bin> <romfs-index.bin> <out dir>

Writes <out dir>/romfs-patches-menu, an overlay folder as tools/make_prompts.py makes: copies of the archives the menus'
graphs are in (from the player's own game) with the rows added, and a manifest.tsv. What a row says and does is the
runtime's (runtime/game_menu.c), which knows them by their text "tb:<what>" and by the number an action gets.

A .muigraph is one BVM value: ff 'BVM', a table of strings, then the value. Its graph is a list of nodes, sorted by group
(-4: constants, -3: values every group may use, then one group per executed node, its values before it), and a list of
links from an output to the inputs it feeds; an execute link leads from the executed node back to the one that runs it."""
import copy
import hashlib
import struct
import sys
from pathlib import Path

from make_prompts import frame
from sdf_list import Sdf

DIR = 'moria/ui/graphs/'
ROWS = 8   # as many as the page has room for, as in runtime/game_menu.c
SETTINGS, QUIT = -100, -101   # the actions, as in runtime/game_menu.c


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


def write(v, spare=0):   # spare: bytes of a text nobody reads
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
    names = [x.encode('utf8', 'surrogateescape') for x in text] + [bytes(spare)] * (spare > 0)
    return b'\xffBVM' + number(len(names), False) + b''.join(number(len(x), False) + x for x in names) + bytes(o)


def S(x): return 13, x
def flag(x): return (2 if x else 3,)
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

    def bytes(self, spare=0):
        at, size, info, groups, p = {id(x): i for i, x in enumerate(self.nodes)}, 0, [], [], 0
        slot = {c: i for i, c in enumerate(sorted({-1, *(x.context for x in self.nodes)}), -1)}   # no gaps
        for x in self.nodes:
            info.append((8, [size, x.group, slot[x.context], x.pins]))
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
        return write(self.root, spare)

    def constant(self, value, kind):
        data = table(type=S('native:Constant'), value=value, valueType=S(kind))
        n = [x for x in self.nodes if x.group == -4]
        for x in n:
            if x.data == data: return x
        self.nodes.insert(len(n), Node(data, -4, -1, 1))
        self.first[0] = (len(n) + 1,) * 2
        return self.nodes[len(n)]

    def context(self, like): return -1 if like.context < 0 else 1 + max(x.context for x in self.nodes)

    def copy(self, *like):   # nodes of the same kinds in a new group, the last one the executed node
        new = []
        for x in like:
            new.append(Node(copy.deepcopy(x.data), len(self.first) - 4, self.context(x), x.pins))
            self.nodes.append(new[-1])
        self.first.append((len(like) - 1, len(like)))
        return new if len(new) > 1 else new[0]

    def text(self, t):
        return self.constant(table(contextComment=S(''), description=S(''), enabled=flag(1), guid=(15, bytes(16)),
                                   lineVersion=0, maxLength=0, text=S(t)), 'loc-string')

    def value(self, before, like, *pins):   # a new value node as like in the group of before, evaluated ahead of it
        if isinstance(like, str): like = Node(table(type=S(like)), 0, -1, 0)
        i = next(i for i, x in enumerate(self.nodes) if x is before)
        k, (a, b) = before.group + 4, self.first[before.group + 4]
        if i - next(i for i, x in enumerate(self.nodes) if x.group == before.group) <= a: self.first[k] = a + 1, b + 1
        x = Node(copy.deepcopy(like.data), before.group, self.context(like), 1 + len(pins))
        self.nodes.insert(i, x)
        for p, (src, pin, kind) in enumerate(pins, 1): self.link(x, p, src, pin, kind)
        return x

    def whole(self, x): return self.constant(x, 'integer'), 0, 'integer'

    def ours(self, before, t): return self.value(before, 'native:LocStringtoString', (self.text(t), 0, 'loc-string'))   # the runtime's text

    def pages(self, before):   # how many rows the runtime's own page shows, and whether there is one
        rows = self.value(before, 'native:StringToInt', (self.ours(before, 'tb:n'), 0, 'string'))
        return rows, self.value(before, 'native:LessInt', self.whole(0), (rows, 0, 'integer'))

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
            if l[0].group == -4 and not any(x[0] is l[0] for x in self.links):   # the game crashes on a constant nobody reads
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

    def share(self):   # one node for equal constants (and variables among them): room for what is added
        seen = {}
        for x in [x for x in self.nodes if x.group == -4 and x.pins == 1][::-1]:
            one = seen.setdefault(repr(x.data), x)
            if one is x: continue
            for l in [l for l in self.links if l[0] is x]:
                for n, p in list(l[2]): self.link(n, p, one)


def page(g, n):   # pause_menu_generic: the drawing of a list. The runtime's pages are drawn by it as well
    index, label, name_only, arrows = (n[i] for i in (1963, 1969, 1977, 1979))
    assert [x.type() for x in (index, label)] == ['native:ForLoopIndex', 'native:MultiSelect']
    count, inputs, value, text = n[1753], n[1748], g.value, lambda t: (g.text(t), 0, 'loc-string')

    def either(before, mine, node, pin, kind='string'):   # what node's pin gets: mine on the runtime's pages, else the game's
        like = {'string': 'native:SelectString', 'integer': 'native:SelectInt'}[kind]
        g.link(node, pin, value(before, like, (open_, 0, 'bool'), (mine, 0, kind), (*g.source(node, pin)[:2], kind)), 0, kind)

    rows, open_ = g.pages(count)
    chosen, values = (value(count, 'native:StringToInt', (g.ours(count, t), 0, 'string')) for t in ('tb:s', 'tb:k'))
    either(count, rows, count, 3, 'integer')
    g.link(n[1966], 1, value(count, 'native:SelectInt', (open_, 0, 'bool'), (chosen, 0, 'integer'), (inputs, 3, 'integer')))
    options = value(count, 'native:Or', (open_, 0, 'bool'), (inputs, 18, 'bool'))
    for x in (1985, 1987, 2021): g.link(n[x], 1, options)
    for node, pin, kind, i in ((n[1987], 2, '', g.source(label, 1)[0]), (n[2014], 3, '=', index)):
        line = value(node, label, (i, 0, 'integer'), *(text(f'tb:{r}{kind}') for r in range(ROWS)))
        either(node, value(node, 'native:LocStringtoString', (line, 0, 'loc-string')), node, pin)
    heading = g.ours(n[1907], 'tb:h')
    for x in (1909, 1910): either(n[1907], heading, n[x], 23)
    either(n[1913], g.ours(n[1913], 'tb:t'), n[1913], 23)
    for x, button in ((2529, 'tb:a'), (2580, 'tb:b')): either(n[x], g.ours(n[x], button), n[x], 23)
    g.link(n[2531], 1, value(n[2531], 'native:Or', (open_, 0, 'bool'), (inputs, 10, 'bool')))   # B is there on every page of ours

    # The world's picture makes room for what the chosen row does, on a dark panel
    float1, float2 = lambda x: g.constant((6, struct.pack('<f', x)), 'float'), lambda x, y: g.constant((11, struct.pack('<2f', x, y)), 'float2')
    float4 = lambda *x: g.constant((7, struct.pack('<4f', *x)), 'float4')
    either_, both, panel, font, words = (g.copy(n[i]) for i in (2478, 2456, 1900, 1911, 1913))
    g.link(n[2456], 1, either_)
    for x, pin, to, out in ((either_, 2, both, 0), (either_, 3, n[2477], 0), (both, 1, panel, 0), (both, 2, font, 1), (font, 0, words, 0)):
        g.link(x, pin, to, out, 'execute')
    g.link(either_, 1, open_, 0, 'bool')
    put(font.data, 'myDesiredFontSize', 34)
    put(words.data, 'myMultiLine', flag(1))
    for x, like in ((panel, n[1900]), (words, n[1913])):
        for pin in range(1, x.pins):
            l = next((l for l in g.links if (like, pin) in l[2]), None)
            if l and l[0].group < 0: g.link(x, pin, l[0], l[1], l[3][1])
        g.link(x, 15, float2(575, -50), 0, 'float2')
    g.link(panel, 3, float4(0, 0, 0, .6), 0, 'float4')
    g.link(panel, 12, float2(680, 580), 0, 'float2')
    g.link(words, 3, float4(1, 1, 1, 1), 0, 'float4')
    g.link(words, 12, float2(620, 530), 0, 'float2')
    g.link(words, 23, g.ours(words, 'tb:d'), 0, 'string')
    g.link(words, 26, float1(1), 0, 'float')   # from the top

    # More than six rows, which the page was made for, stand closer and are thinner
    after = n[1754]
    many = g.value(after, 'native:ExplicitIntToFloat', (g.value(after, 'native:MaxInt', (count, 0, 'integer'), g.whole(6)), 0, 'integer'))
    less = g.value(after, 'native:DivideFloat', (float1(6), 0, 'float'), (many, 0, 'float'))
    times = lambda x: (g.value(after, 'native:MultiplyFloat', (less, 0, 'float'), (float1(x), 0, 'float')), 0)
    g.link(n[1919], 12, *times(100))
    g.link(n[1984], 2, *times(-9))
    g.link(n[1992], 2, g.value(n[1992], 'native:MultiplyFloat2', (n[1970], 0, 'float2'),
                               (g.value(n[1992], 'native:Combine2', (float1(1), 0, 'float'), (less, 0, 'float')), 0, 'float2')))

    # Every row as thin as those of the pause menu itself, the value on the line of its name
    for x in (arrows, name_only): x.data = n[1979].data
    g.link(name_only, 2, values)
    g.link(arrows, 2, values)
    shown = n[2014]
    g.link(shown, 2, g.source(shown, 3)[0]), g.link(shown, 3, g.constant(S(''), 'string'))
    g.link(n[1978], 2, float1(0))   # the distance the two-line rows add
    g.link(n[2022], 2, n[2034])   # the thin rows' background
    side = n[1986]   # options, and a row with a value: its name ends before it
    g.link(side, 1, options)
    g.link(side, 2, arrows)
    g.link(n[1989], 2, float2(19.2, 3.8))
    g.link(n[2039], 12, value(n[1989], n[1989], (side, 0, 'bool'), (float2(470, 50), 0, 'float2'), (*g.source(n[2039], 12)[:2], 'float2')))
    for pin in (2, 3): g.link(n[1973], pin, float2(531, 3.8))
    g.link(n[2032], 12, float2(260, 50))
    put(n[2031].data, 'myDesiredFontSize', 35)
    size, small = g.copy(n[2037]), g.copy(n[2031])   # smaller letters for a long value, between the arrows
    put(small.data, 'myDesiredFontSize', 23)
    g.link(size, 1, value(n[2015], 'native:LessInt', (value(n[2015], 'native:GetStringLengthNode', (shown, 0, 'string')), 0, 'integer'), g.whole(13)), 0, 'bool')
    for x, pin, to, out in ((n[2030], 1, size, 0), (size, 2, n[2031], 1), (size, 3, small, 1), (small, 0, n[2032], 0)):
        g.link(x, pin, to, out, 'execute')
    # the chosen row's larger letters, not for a long name of ours: it would reach the value
    line = n[1989]
    length = value(line, 'native:GetStringLengthNode', (n[1987], 0, 'string'))
    most = value(line, 'native:SelectInt', (open_, 0, 'bool'), g.whole(18), g.whole(99))
    short = value(line, 'native:LessInt', (length, 0, 'integer'), (most, 0, 'integer'))
    g.link(n[2037], 1, value(line, 'native:And', (n[1966], 0, 'bool'), (short, 0, 'bool')))
    g.link(n[2003], 1, float2(687, 3.8))
    g.link(n[2004], 1, float2(375, 3.8))
    g.prune()


def when(g, condition, branch, action, number, *also):   # an execute node: the runtime's action, and the page's own nodes
    c, a = g.copy(branch), g.copy(action)
    g.link(c, 1, condition, 0, 'bool')
    for pin, x in enumerate((a, *also), 2): g.link(c, pin, x, 0, 'execute')
    c.pins = 3 + len(also)
    for pin in (1, 2): g.link(a, pin, g.constant(flag(0), 'bool'), 0, 'bool')
    g.link(a, 3, *g.whole(number))
    return c


def logic(g, n):   # pause_menu_manager: its first page ends with OPTIONS, QUIT TO MAIN MENU in every place of the game
    lists = [n[i] for i in (282, 283, 284, 292, 303, 309, 316, 318, 321, 322)]
    does = [n[i] for i in (347, 482, 497, 498, 509, 534, 588, 589, 600, 601)]
    to_title, nothing, confirm, selector, page_, entries, accept = (n[i] for i in (458, 440, 219, 194, 197, 629, 749))
    assert get(n[219].data, 'myGameActionType')[1] == 'PauseConfirm' and get(n[701].data, 'myActionList')[1] == 'SetOptions'
    settings, quit_ = (g.ours(lists[0], t) for t in ('tb:S', 'tb:Q'))
    for x in lists:   # OPTIONS, ours, QUIT TO MAIN MENU, Quit Game
        assert x.type() == 'native:ArrayCreate'
        last, x.pins = x.pins - 1, x.pins + 2
        g.link(x, last + 1, *g.source(x, last)[:2], 'string')
        g.link(x, last, settings), g.link(x, last + 2, quit_, 0, 'string')
    for x in does:   # what the page a row opens is: ours have none
        last, x.pins = x.pins - 1, x.pins + 2
        assert g.source(x, last)[0] is to_title
        g.link(x, last + 1, to_title, 0, 'execute')
        g.link(x, last, nothing), g.link(x, last + 2, nothing, 0, 'execute')
    g.link(n[783], 2, g.whole(3)[0])   # the row OPTIONS, counted from the end

    before = lists[0]
    total = g.value(before, entries)
    first = g.value(before, 'native:EqualInt', (page_, 0, 'integer'), g.whole(1))
    pressed = []
    for behind in (3, 1):
        row = g.value(before, 'native:SubtractInt', (total, 0, 'integer'), g.whole(behind))
        on = g.value(before, 'native:EqualInt', (selector, 0, 'integer'), (row, 0, 'integer'))
        pressed.append(g.value(before, 'native:MultiAnd', (confirm, 0, 'bool'), (first, 0, 'bool'), (on, 0, 'bool')))
    other = g.value(before, 'native:Not', (g.value(before, 'native:Or', *((x, 0, 'bool') for x in pressed)), 0, 'bool'))
    accept.pins += 1
    g.link(accept, 4, other, 0, 'bool')
    on_first = n[781]
    for x, number in zip(pressed, (SETTINGS, QUIT)):
        on_first.pins += 1
        g.link(on_first, on_first.pins - 1, when(g, x, n[678], n[701], number, n[365]), 0, 'execute')


def start(g, n, action, list_page):   # startpage: the title's list, whose last two rows are ours
    count, entry, label, texts, confirm, index = (n[i] for i in (752, 753, 869, 994, 1130, 853))
    assert count.type() == 'native:ArrayCount' and g.source(entry, 2)[0] is n[684]
    # room for ours: the languages the game compares with one after the other and then leaves out
    off = g.constant(flag(0), 'bool')
    for x in (n[955], n[956]):
        for pin in range(1, x.pins):
            if g.source(g.source(x, pin)[0], 2)[0] is off: g.link(x, pin, off)
    g.prune()
    size, selector = (count, 0, 'integer'), (n[684], 0, 'integer')
    last = g.value(entry, 'native:SubtractInt', size, g.whole(1))
    quit_ = g.value(entry, 'native:AddInt', size, g.whole(1))
    rows = g.value(entry, 'native:AddInt', size, g.whole(2))
    pressed = [g.value(entry, 'native:EqualInt', selector, (x, 0, 'integer')) for x in (count, quit_)]
    chosen = g.value(entry, 'native:Or', *((x, 0, 'bool') for x in pressed))
    g.link(entry, 2, g.value(entry, 'native:MinInt', selector, (last, 0, 'integer')))
    g.link(n[759], 1, rows), g.link(n[852], 1, rows)
    pitch = [(g.constant((6, struct.pack('<f', x)), 'float'), 0, 'float') for x in (-88, -76)]   # the DLC's story makes it seven rows
    few = g.value(entry, 'native:LessInt', size, g.whole(5))
    g.link(n[861], 2, g.value(entry, 'native:SelectFloat', (few, 0, 'bool'), *pitch))
    at = index, 0, 'integer'
    game_row, first = g.value(label, 'native:LessInt', at, size), g.value(label, 'native:EqualInt', at, size)
    g.link(label, 2, g.value(label, 'native:MinInt', at, (last, 0, 'integer')))
    after = n[871]   # in the loop's own group: the game works out those of the nodes under it for the first row only
    game = g.value(after, 'native:LocStringtoString', (*g.source(texts, 23)[:2], 'loc-string'))
    ours = g.value(after, 'native:SelectString', (first, 0, 'bool'), *((g.ours(after, t), 0, 'string') for t in ('tb:S', 'tb:Q')))
    g.link(texts, 23, g.value(after, 'native:SelectString', (game_row, 0, 'bool'), (game, 0, 'string'), (ours, 0, 'string')), 0, 'string')

    for x, number in zip(pressed, (SETTINGS, QUIT)):
        confirm.pins += 1
        g.link(confirm, confirm.pins - 1, when(g, x, n[1185], action, number), 0, 'execute')
    opens, drawn, spawn, leave = g.copy(n[983]), g.copy(n[983]), g.copy(list_page), g.copy(n[1188])
    opens.pins = drawn.pins = 4
    g.link(opens, 1, chosen, 0, 'bool')
    g.link(opens, 2, drawn, 0, 'execute')
    g.link(opens, 3, n[1145], 0, 'execute')
    g.link(n[1144], 2, opens)
    g.link(drawn, 1, g.pages(drawn)[1], 0, 'bool')
    g.link(drawn, 2, spawn, 0, 'execute')
    g.link(drawn, 3, leave, 0, 'execute')
    for pin, x in enumerate(get(spawn.data, 'pins')[0][1:], 1):   # it wants all of its inputs: a title and the button A, no more
        kind = get(x, 'type')[1]
        value = {'integer': 0, 'string': S(''), 'bool': flag(get(x, 'id') in (119, 106))}.get(kind)
        g.link(spawn, pin, g.source(n[1170], 1)[0] if kind == 'matrix44' else g.constant(value, kind), 0, kind)
    leave.pins = 3
    for pin, x in enumerate((n[1186], n[1137]), 1): g.link(leave, pin, x, 0, 'execute')


def boot(g, n):   # its steps are the health warning, the Ubisoft and Snowdrop logos and the loading picture; the first three
    g.link(n[107], 4, n[125])                              # now only do what they end with: the profile's language is loaded,
    for pin in (5, 6): g.link(n[107], pin, n[114])         # and the next step
    g.prune()


GRAPHS = {
    'pause_menu_manager': (logic, 'e39d6dea86033f47c99ee8c9db48d813067e6465600e82edbb6fb9d1e79e9069'),
    'pause_menu_generic': (page, '7a06579d9464c130d6c9a0b23bf3e6c51603412f6d4cc0fc57399ab79bbdc41b'),
    'mainmenu/startpage': (start, '9138fb2df289831da5140c59cecb44b25b3bd88a41ac386a52d693f1575e1fdc'),
}

INTRO = {'boot/boot': (boot, '0874150e42662da6082e0ff795a3ebd1c6047f692f13a01bc4bfe0a2ffb0dc3c')}   # in an archive of the menus


def main():
    sdf, out, archives = Sdf(sys.argv[1], sys.argv[2]), Path(sys.argv[3]), {}
    edit_graphs(sdf, GRAPHS, archives)
    save(sdf, out / 'romfs-patches-menu', archives)
    changed = edit_graphs(sdf, INTRO, archives)
    save(sdf, out / 'romfs-patches-intro', {p: archives[p] for p in changed})


def edit_graphs(sdf, graphs, archives):   # into archives; the numbers of those that changed
    taken, changed = [], set()
    for name, (edit, sha) in graphs.items():
        file = f'{DIR}{name}.muigraph'
        (pack, off, full, _, _, pages), = sdf.files[file][1]
        old, = sdf.data(file)
        if hashlib.sha256(old).hexdigest() != sha: raise SystemExit(f'make_menu: {file} is not the one of game version 1.9.5')
        g = Graph(old)
        assert g.bytes() == old   # nothing changed, nothing different
        n = list(g.nodes)
        g.share()
        if edit is logic: taken = copy.deepcopy([n[701], n[344]])   # the action and the list page: the title's graph has none
        edit(g, n, *(taken if edit is start else []))
        assert len(g.nodes) - len({id(l[0]) for l in g.links}) == 1   # only the root is read by nobody
        for spare in range(0, full, 400):   # 64 KiB pages, each as large as it was: what is in front moves the border
            new = g.bytes(spare)
            if len(new) > full: raise SystemExit(f'make_menu: {file} has no room for our rows')
            new += bytes(full - len(new))
            try: packed = [frame(new[i << 16:i + 1 << 16], size) for i, size in enumerate(pages)]
            except SystemExit: continue
            break
        changed.add(pack)
        archive = archives.setdefault(pack, bytearray(sdf.read(*sdf.slices[pack])))
        archive[off:off + sum(pages)] = b''.join(packed)
    return changed


def save(sdf, folder, archives):
    rows = []
    for pack, archive in archives.items():
        rel = next(k for k, v in sdf.at.items() if v == sdf.slices[pack])
        (folder / rel).parent.mkdir(parents=True, exist_ok=True)
        (folder / rel).write_bytes(archive)
        orig = hashlib.sha256(sdf.read(*sdf.slices[pack])).hexdigest()
        rows.append(f'{rel}\t{len(archive)}\t{hashlib.sha256(archive).hexdigest()}\t{orig}\n')
    (folder / 'manifest.tsv').write_text(''.join(rows), newline='\n')
    print(f'{folder.name}: {len(rows)} archives')


if __name__ == '__main__':
    main()
