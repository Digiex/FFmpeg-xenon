"""HEVC's intra prediction (H.265, 8.4.4.2) with the residual added, on the graphics chip. The blocks go level by level: one
level reads only what those before it wrote.

A block's neighbours are one line: 0 the corner, 1 and on those above from the left, -1 and on those beside from the top. The
ones that aren't there have the nearest's value that is, towards the lower left end, so where all that are there follow each
other, which hevc_lists.h makes sure of, a neighbour is found by limiting its number.

A point makes 8x8 samples of luma, or 4x4: blocks of that size, and chroma, an entry's first point Cb and its second Cr. Entries,
in dwords, made by hevc_lists.h:
    x | y << 16             the block's place in its plane, in samples
    bytes from the lowest   the point's place in the block, x and y; the block's size; HX_* flags
    the same                64 + the lowest neighbour there is, 64 + the highest; 32 + the mode's angle; 1 for modes from 18 on
    8192 / angle, rounded, or 0; planar: 8192 / size
"""
from compute import Shader, absolute, above, as_value, at_least, choose, dot, equal, floor, high, low, pack, transpose
from hevc_common import DEPTH, SIZE, lanes, put, runs, sample, shorts, split

UNITS, _, RESIDUAL, PICTURE = range(4)
STRIDE = 4


class Block:
    """An entry, and the block's neighbours."""

    def __init__(self, chroma):
        s = self.s = Shader()
        self.chroma = chroma
        entry, self.plane = split(s.index, 2) if chroma else (s.index, None)
        self.entry = entry
        at = s.fetch(UNITS, entry, "16_16", STRIDE)
        more = s.fetch(UNITS, entry, "8_8_8_8", STRIDE, 1)
        ends = s.fetch(UNITS, entry, "8_8_8_8", STRIDE, 2)
        self.x, self.y, self.sx, self.sy, self.size = at.x, at.y, more.x, more.y, more.z
        flags = pack(more.w, more.w * 0.5, more.w * 0.25, more.w * 0.125)
        self.flags = floor(flags) - floor(flags * 0.5) * 2      # residual, Cr's, no corner, nothing there
        self.lowest, self.highest = ends.x - 64, ends.y - 64
        self.angle, self.upright = ends.z - 32, ends.w
        self.smoothed = None

    def inverse(self):
        return self.s.fetch(UNITS, self.entry, "32", STRIDE, 3).x

    def element_at(self, px, py):
        """Of the picture, for samples' places."""
        across = floor(px * 0.25)
        if self.chroma:
            down = floor(py * 0.25)
            return across * 8 + down * SIZE.zzzz + (py - down * 4) + (SIZE.x + self.plane * 4).xxxx, px - across * 4
        down = floor(py * 0.125)
        return across * 8 + down * SIZE.wwww + (py - down * 8), px - across * 4

    def raw(self, i):
        """The neighbours of four numbers."""
        s = self.s
        i = low(high(i, self.lowest.xxxx), self.highest.xxxx)
        i = i - equal(i, 0) * self.flags.zzzz
        px = high(self.x.xxxx - 1 + high(i, 0), 0)
        py = high(self.y.xxxx - 1 + high(-i, 0), 0)
        at, lane = self.element_at(px, py)
        found = pack(*(dot(shorts(s, PICTURE, getattr(at, k), 0, 2), equal((0, 1, 2, 3), getattr(lane, k).xxxx)) for k in "xyzw"))
        return choose(self.flags.wwww, DEPTH.wwww, found)

    def smooth(self, i):
        """The same after the filter of the neighbours."""
        if self.smoothed is None:
            return self.raw(i)
        total = self.raw(i - 1)
        self.s.want(total)
        middle = self.raw(i)
        total = total + middle * 2
        self.s.want(total)
        total = total + self.raw(i + 1)
        self.s.want(total)
        v = choose(at_least(absolute(i), self.size.xxxx * 2), middle, floor(total * 0.25 + 0.5))
        if self.smoothed == "strong":
            corner, up, side, flat = self.strong()
            far = choose(above(i, 0), up.xxxx, side.xxxx)
            line = floor((corner.xxxx * (64 - absolute(i)) + far * absolute(i)) * (1 / 64) + 0.5)
            v = choose(flat.xxxx, line, v)
        self.s.want(v)
        return v

    def strong(self):
        if not hasattr(self, "ends"):
            a, b = self.raw(as_four(0, 32, 64, -32)), self.raw(as_four(-64, -64, -64, -64))
            near = floor((DEPTH.w * (1 / 16)))
            flat = above(near, absolute(a.x + a.z - a.y * 2)) * above(near, absolute(a.x + b.x - a.w * 2))
            self.ends = a.x, a.z, b.x, flat.x
            for v in self.ends:
                self.s.want(v)
        return self.ends

    def neighbours(self, first, step, count, smooth=True):
        """A list of lanes: those first, first + step and so on."""
        out = []
        for k in range(0, count, 4):
            v = (self.smooth if smooth else self.raw)(first.xxxx + tuple(step * (k + j) for j in range(4)))
            self.s.want(v)
            out += lanes(v)
        return out[:count]

    def finish(self, rows):
        """rows: vectors of four, a list for each row; adds the residual."""
        s = self.s
        at, _ = self.element_at((self.x + self.sx).xxxx, (self.y + self.sy).xxxx)
        some = choose(self.plane, self.flags.y, self.flags.x) if self.chroma else self.flags.x
        for q in range(len(rows[0])):
            for r in range(0, len(rows), 4):
                put(s, at.x + 8 * q + r, [sample(rows[r + k][q] + shorts(s, RESIDUAL, at.x, 2 * (8 * q + r + k), 2, signed=True) * some.xxxx)
                    for k in range(4)])


def as_four(*n):
    return as_value(n) + 0


def turned(b, rows):
    """rows as they are for the upright modes, else with x and y changed."""
    count = len(rows)
    if count == 4:
        other = [[v] for v in transpose(*(r[0] for r in rows))]
    else:
        parts = [[transpose(*(rows[4 * i + k][q] for k in range(4))) for i in (0, 1)] for q in (0, 1)]
        other = [[parts[r // 4][0][r % 4], parts[r // 4][1][r % 4]] for r in range(8)]
    return [[choose(b.upright.xxxx, v, w) for v, w in zip(r, o)] for r, o in zip(rows, other)]


def angular(chroma, n, smoothed):
    """n: samples a side of a point's."""
    b = Block(chroma)
    b.smoothed = smoothed
    s = b.s
    way = b.upright * 2 - 1
    along = choose(b.upright, b.sx, b.sy)       # the point's place along the line it is predicted from, and away from it
    away = choose(b.upright, b.sy, b.sx)
    steps = [(away.xxxx + tuple(k + j + 1 for j in range(4))) * b.angle.xxxx for k in range(0, n, 4)]
    whole = [floor(v * (1 / 32)) for v in steps]
    part = [n1 for v, w in zip(steps, whole) for n1 in lanes(v - w * 32)]
    whole = [n1 for w in whole for n1 in lanes(w)]
    start = low(whole[0], whole[n - 1])
    inverse = b.inverse()
    line = []       # 2 * n + 1 neighbours from along + 1 + start on; before the corner the other side's stand in
    for k in range(0, 2 * n + 1, 4):
        j = (along + 1 + start).xxxx + tuple(k + m for m in range(4))
        other = -floor((-j * inverse.xxxx + 128) * (1 / 256))
        v = b.smooth(choose(at_least(j, 0), j, other) * way.xxxx)
        s.want(v)
        line += lanes(v)
    line = line[:2 * n + 1]
    rows = []
    for k in range(n):
        left, now = whole[k] - start, line
        for by in (8, 4, 2, 1)[0 if n == 8 else 1:]:
            test = at_least(left, by)
            left = left - test * by
            keep = n + by       # lanes the steps after this one read, and this one's
            now = [l for v, w in zip(runs(now[:keep]), runs((now[by:] + now[-1:] * by)[:keep])) for l in lanes(choose(test.xxxx, w, v))][:keep]
        a, c = runs(now[:n]), runs(now[1:n + 1])
        f = part[k].xxxx
        rows.append([floor((v * 32 + (w - v) * f) * (1 / 32) + 0.5) for v, w in zip(a, c)])
        for v in rows[-1]:
            s.want(v)
    b.finish(turned(b, rows))
    return s


def straight(chroma, n):
    """Modes 10 and 26; the first line across them is smoothed in luma's blocks below 32."""
    b = Block(chroma)
    s = b.s
    way = b.upright * 2 - 1
    along, away = choose(b.upright, b.sx, b.sy), choose(b.upright, b.sy, b.sx)
    main = []
    for k in range(0, n, 4):
        main += lanes(b.raw(((along + 1).xxxx + tuple(k + j for j in range(4))) * way.xxxx))
    rows = [runs(main)] * n
    if not chroma:
        first = equal(along, 0) * above(32, b.size)
        ends = b.raw(pack(as_four(0, 0, 0, 0).x, way))
        rows = []
        for k in range(0, n, 4):
            side = b.raw(-(away.xxxx + tuple(k + j + 1 for j in range(4))) * way.xxxx)
            edge = sample(ends.yyyy + floor((side - ends.xxxx) * 0.5))
            for e in lanes(edge):
                rows.append([pack(choose(first, e, main[0]), *main[1:4])] + runs(main)[1:])
    b.finish(turned(b, rows))
    return s


def planar(chroma, n, smoothed):
    b = Block(chroma)
    b.smoothed = smoothed
    size = b.size
    left, up = b.neighbours(-b.sy - 1, -1, n), b.neighbours(b.sx + 1, 1, n)
    ends = b.smooth(pack(size + 1, -size - 1))
    over = b.inverse() * (0.5 / 8192)
    rows = []
    for y in range(n):
        row = []
        for q, top in enumerate(runs(up)):
            x = b.sx.xxxx + tuple(4 * q + j for j in range(4))
            down = (b.sy + y).xxxx
            total = (size.xxxx - 1 - x) * left[y].xxxx + (x + 1) * ends.xxxx + (size.xxxx - 1 - down) * top + (down + 1) * ends.yyyy
            row.append(floor(total * over.xxxx + 0.5))
        rows.append(row)
    b.finish(rows)
    return b.s


def dc(chroma, n, size):
    b = Block(chroma)
    s = b.s
    total = None
    for side in (1, -1):
        for k in range(0, size, 4):
            v = dot(b.raw(as_four(*(side * (k + j + 1) for j in range(4)))), 1)
            total = v if total is None else total + v
            s.want(total)
    mean = floor(total * (0.5 / size) + 0.5)
    flat = [[mean.xxxx] * (n // 4) for _ in range(n)]
    if not chroma and size < 32:
        left, up = b.neighbours(-b.sy - 1, -1, n), b.neighbours(b.sx + 1, 1, n)
        top, beside = equal(b.sy, 0), equal(b.sx, 0)
        first = [choose(top.xxxx, floor((v + mean.xxxx * 3) * 0.25 + 0.5), mean.xxxx) for v in runs(up)]
        rows = [first] + flat[1:]
        out = []
        for y, row in enumerate(rows):
            edge = floor((left[y] + mean * 3) * 0.25 + 0.5)
            if y == 0:
                edge = choose(top, floor((left[0] + mean * 2 + up[0]) * 0.25 + 0.5), edge)
            out.append([pack(choose(beside, edge, row[0].x), row[0].y, row[0].z, row[0].w)] + row[1:])
        flat = out
    b.finish(flat)
    return s


def shaders():
    """In the order of hevc_lists.h's kinds."""
    yield "i4_angular", angular(False, 4, None)
    yield "i4_straight", straight(False, 4)
    yield "i4_planar", planar(False, 4, None)
    yield "i4_dc", dc(False, 4, 4)
    yield "i8_angular", angular(False, 8, None)
    yield "i8_angular_smooth", angular(False, 8, "plain")
    yield "i8_angular_strong", angular(False, 8, "strong")
    yield "i8_straight", straight(False, 8)
    yield "i8_planar", planar(False, 8, "plain")
    yield "i8_planar_strong", planar(False, 8, "strong")
    for size in (8, 16, 32):
        yield f"i8_dc{size}", dc(False, 8, size)
    yield "ic_angular", angular(True, 4, None)
    yield "ic_straight", straight(True, 4)
    yield "ic_planar", planar(True, 4, None)
    for size in (4, 8, 16):
        yield f"ic_dc{size}", dc(True, 4, size)
