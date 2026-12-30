"""H.264's deblocking filter (ITU-T H.264, 8.7) on the graphics chip, and the finished picture's way into rows.

The filter's arithmetic and its order, by diagonals of macroblocks (x + 2 y), are those of xenon/gpu/shaders/waves.hlsl,
params.hlsl and params_side.hlsl of https://github.com/GOffrier-DEV/FFmpeg (d53f852), used with its author's permission.

First every macroblock's strengths, vertical edges and horizontal ones. Streams: 0 h264_lists.h's filter records, 1 the
vectors, 2 the tables by QP. Written, bytes, 24 elements a macroblock, 12 a direction:
    0-3   for each fourth of the edges, tc0 + 1 of edges 0 to 3; 0 is off and 255 the strong filter
    4-7   Cb's first edge, a byte a fourth; its middle one; Cr's two
    8-10  luma's alpha and beta inside, then at the first edge; chroma's at the first edge, Cb's and Cr's; inside
Then for each diagonal the vertical edges and, once those are written, the horizontal ones.
"""
from compute import Shader, above, absolute, at_least, choose, clamp, dot, equal, floor, high, low, pack
from compute import C
from h264_common import OUT, PICTURE, PLANES, SIZE, UNITS, bits, columns, lanes, put, samples, sample, split

RECORDS, VECTORS, TABLES = 0, 1, 2
RECORD = 6
PARAMETERS = 1
STRONG = 255


def below(a, b):
    return above(b, a)


def order(row, column):
    """A 4x4 block's number in decoding order."""
    return (row >> 1) * 8 + (column >> 1) * 4 + (row & 1) * 2 + (column & 1)


def coded(v, blocks):
    from compute import fract
    return at_least(fract(v.xxxx * tuple(0.5 ** (b + 1) for b in blocks)), 0.5)


class Macroblock:
    """What the strengths need of a macroblock."""

    def __init__(self, s, at, lists):
        self.s, self.lists = s, lists
        self.ids = [s.fetch(RECORDS, at, "8_8_8_8", RECORD, 1 + l) for l in range(lists)]
        base = s.fetch(RECORDS, at, "32", RECORD, 3).x
        self.fine = at_least(base, 1 << 20)
        self.base = base - self.fine * (1 << 20)
        self.coded = s.fetch(RECORDS, at, "16_16", RECORD, 4).x
        self.qp = s.fetch(RECORDS, at, "8_8_8_8", RECORD, 5)

    def vectors(self, l, blocks):
        """x and y of the vectors of four (row, column)."""
        whole = tuple(l * 4 + r // 2 * 2 + c // 2 for r, c in blocks)
        fine = tuple(l * 16 + r * 4 + c for r, c in blocks)
        at = self.base.xxxx + whole + self.fine.xxxx * tuple(f - w for f, w in zip(fine, whole))
        v = [self.s.fetch(VECTORS, i, "16_16", 1, signed=True) for i in lanes(at)]
        return pack(*(i.x for i in v)), pack(*(i.y for i in v))

    def pictures(self, l, blocks):
        return pack(*(lanes(self.ids[l])[r // 2 * 2 + c // 2] for r, c in blocks))


def shifted(before, own):
    """The other side of each edge: the neighbour's block, then this macroblock's own first three."""
    return pack(before, own.x, own.y, own.z)


def strengths(direction, lists):
    s = Shader()
    at = s.index
    own = Macroblock(s, at, lists)
    modes = s.fetch(RECORDS, at, "8_8_8_8", RECORD, 0)
    beta = s.fetch(RECORDS, at, "16_16", RECORD, 4).y
    other = Macroblock(s, high(at - SIZE.y if direction else at - 1, 0), lists)

    def place(segment, edge):
        return (edge, segment) if direction else (segment, edge)
    edge_of_other = [place(k, 3) for k in range(4)]
    others = [(*other.vectors(l, edge_of_other), other.pictures(l, edge_of_other)) for l in range(lists)]
    first, inside = modes.y if direction else modes.x, modes.z
    least = pack(choose(above(first, 3), 4, 0), *[choose(above(inside, 2), 3, 0)] * 3)
    on, whole = above(inside, 0), 1 - modes.w
    mask = pack(above(first, 0), on * whole, on, on * whole)
    outer = clamp(floor((own.qp + other.qp) * 0.5 + 0.5).xyz + own.qp.w - 12, 0, 51)
    inner = clamp(own.qp.xyz + own.qp.w - 12, 0, 51)
    outer_b = clamp(floor((own.qp + other.qp) * 0.5 + 0.5).xyz + beta - 12, 0, 51)
    inner_b = clamp(own.qp.xyz + beta - 12, 0, 51)
    a = [(s.fetch(TABLES, lanes(outer)[i], "32_32_32_32_FLOAT", 8), s.fetch(TABLES, lanes(inner)[i], "32_32_32_32_FLOAT", 8))
        for i in range(3)]
    b = [(s.fetch(TABLES, lanes(outer_b)[i], "32_FLOAT", 8, 4).x, s.fetch(TABLES, lanes(inner_b)[i], "32_FLOAT", 8, 4).x)
        for i in range(3)]

    def code(strength, t1, t2, t3):
        return choose(strength - 3, STRONG, choose(strength - 2, t3, choose(strength - 1, t2, choose(strength, t1, 0))))

    def differ(p, q):
        return high(high(at_least(absolute(p[0] - q[0]), 4), at_least(absolute(p[1] - q[1]), 4)), 1 - equal(p[2], q[2]))
    segments = []
    for k in range(4):
        blocks = [place(k, e) for e in range(4)]
        q = [(*own.vectors(l, blocks), own.pictures(l, blocks)) for l in range(lists)]
        p = [tuple(shifted(lanes(o)[k], v) for o, v in zip(others[l], q[l])) for l in range(lists)]
        far = differ(p[0], q[0])
        if lists == 2:
            far = high(far, differ(p[1], q[1])) * high(differ(p[0], q[1]), differ(p[1], q[0]))
        some = coded(own.coded, [order(*c) for c in blocks])
        near = coded(other.coded, [order(*edge_of_other[k])] * 4).x
        segments.append(high(high(far, high(some, shifted(near, some)) * 2), least) * mask)
    base = at * 24 + 12 * direction
    y0, yi = a[0]
    t = [pack(lanes(y0)[n], lanes(yi)[n], lanes(yi)[n], lanes(yi)[n]) for n in (1, 2, 3)]
    s.export4(base, OUT, [code(v, *t) for v in segments])
    outer_edge, middle_edge = pack(*(v.x for v in segments)), pack(*(v.z for v in segments))
    chroma = []
    for c0, ci in a[1:]:
        chroma += [code(outer_edge, c0.yyyy, c0.zzzz, c0.wwww), code(middle_edge, ci.yyyy, ci.zzzz, ci.wwww)]
    s.export4(base + 4, OUT, chroma)
    s.export4(base + 8, OUT, [pack(yi.x, b[0][1], y0.x, b[0][0]), pack(a[1][0].x, b[1][0], a[2][0].x, b[2][0]),
        pack(a[1][1].x, b[1][1], a[2][1].x, b[2][1]), as_zero()])
    return s


def as_zero():
    from compute import as_value
    return as_value(0)


def normal(p2, p1, p0, q0, q1, q2, alpha, beta, t):
    """An edge with strength below 4: p1, p0, q0 and q1 after it."""
    on = below(absolute(p0 - q0), alpha) * below(absolute(p1 - p0), beta) * below(absolute(q1 - q0), beta) * above(t, 0)
    ap, aq = below(absolute(p2 - p0), beta), below(absolute(q2 - q0), beta)
    tc0 = t - 1
    tc = (tc0 + ap + aq) * on
    delta = clamp(floor((p1 - q1) * 0.125 - (p0 - q0) * 0.5 + 0.5), -tc, tc)
    mean = floor((p0 + q0) * 0.5 + 0.5)
    tp, tq = tc0 * on * ap, tc0 * on * aq
    return (p1 + clamp(floor((mean + p2) * 0.5 - p1), -tp, tp), sample(p0 + delta), sample(q0 - delta),
        q1 + clamp(floor((mean + q2) * 0.5 - q1), -tq, tq))


def outer(p3, p2, p1, p0, q0, q1, q2, q3, alpha, beta, t):
    """A macroblock's edge: either filter."""
    n = normal(p2, p1, p0, q0, q1, q2, alpha, beta, t)
    apart = absolute(p0 - q0)
    on = below(apart, alpha) * below(absolute(p1 - p0), beta) * below(absolute(q1 - q0), beta)
    small = on * below(apart, floor(alpha * 0.25) + 2)
    fp, fq = small * below(absolute(p2 - p0), beta), small * below(absolute(q2 - q0), beta)
    both = p0 + q0
    u, w = p2 + p1 + both, q2 + q1 + both
    p = [choose(fp, floor((u + p1 + both + q1) * 0.125 + 0.5), choose(on, floor((p1 * 2 + p0 + q1) * 0.25 + 0.5), p0)),
        choose(fp, floor(u * 0.25 + 0.5), p1), choose(fp, floor(((p3 + p2) * 2 + u) * 0.125 + 0.5), p2)]
    q = [choose(fq, floor((w + q1 + both + p1) * 0.125 + 0.5), choose(on, floor((q1 * 2 + q0 + p1) * 0.25 + 0.5), q0)),
        choose(fq, floor(w * 0.25 + 0.5), q1), choose(fq, floor(((q3 + q2) * 2 + w) * 0.125 + 0.5), q2)]
    strong = above(t, 200)
    return (choose(strong, p[2], p2), choose(strong, p[1], n[0]), choose(strong, p[0], n[1]), choose(strong, q[0], n[2]),
        choose(strong, q[1], n[3]), choose(strong, q[2], q2))


def macroblock(s, entry, direction):
    """A diagonal's entry: the macroblock and the one before it across these edges, or the spare one."""
    word = s.fetch(UNITS, entry, "16_16", 1).x
    there = bits(s.fetch(UNITS, entry, "8_8_8_8", 1).z)
    before = word - (SIZE.y if direction else 1)
    return word, choose(there.y if direction else there.x, before, SIZE.z).x


def luma(direction):
    s = Shader()
    entry, k = split(s.index, 4)
    at, before = macroblock(s, entry, direction)
    lower, odd = split(k, 2)
    base = at * 24 + 12 * direction
    t = s.fetch(PARAMETERS, base + k, "8_8_8_8", 1)
    ab = s.fetch(PARAMETERS, base, "8_8_8_8", 1, 8)
    turn = (lambda rows: rows) if direction else columns
    within = lower * 16 + odd * 8 if direction else lower * 32 + odd * 4
    places = [before * 64 + within + (36 if direction else 24)] + [at * 64 + within + n for n in
        ((0, 4, 32, 36) if direction else (0, 8, 16, 24))]
    group = [turn([samples(s, p, r) for r in range(4)]) for p in places]
    p, q = group[0], group[1]
    p[1], p[2], p[3], q[0], q[1], q[2] = outer(*p, *q, ab.z, ab.w, t.x)
    for e in (1, 2, 3):
        p, q = group[e], group[e + 1]
        p[2], p[3], q[0], q[1] = normal(p[1], p[2], p[3], q[0], q[1], q[2], ab.x, ab.y, lanes(t)[e])
    for where, rows in zip(places, group):
        put(s, where, turn(rows))
    return s


def chroma_edge(p1, p0, q0, q1, alpha, beta, t):
    on = below(absolute(p0 - q0), alpha) * below(absolute(p1 - p0), beta) * below(absolute(q1 - q0), beta)
    tc = t * on
    delta = clamp(floor((p1 - q1) * 0.125 - (p0 - q0) * 0.5 + 0.5), -tc, tc)
    strong = above(t, 200) * on
    return (choose(strong, floor((p1 * 2 + p0 + q1) * 0.25 + 0.5), sample(p0 + delta)),
        choose(strong, floor((q1 * 2 + q0 + p1) * 0.25 + 0.5), sample(q0 - delta)))


def chroma(direction):
    s = Shader()
    entry, k = split(s.index, 2)
    at, before = macroblock(s, entry, direction)
    base = at * 24 + 12 * direction
    ab = [s.fetch(PARAMETERS, base, "8_8_8_8", 1, 9 + e) for e in (0, 1)]
    turn = (lambda rows: rows) if direction else columns
    within = SIZE.x + k * (8 if direction else 16)
    places = [before * 32 + within + (16 if direction else 8), at * 32 + within, at * 32 + within + (16 if direction else 8)]
    for plane in (0, 1):
        group = [turn([samples(s, p, 4 * plane + r) for r in range(4)]) for p in places]
        for e in (0, 1):
            t = s.fetch(PARAMETERS, base, "8_8_8_8", 1, 4 + 2 * plane + e)
            t = choose(k.xxxx, t.zzww, t.xxyy)
            alpha, beta = lanes(ab[e])[2 * plane:2 * plane + 2]
            p, q = group[e], group[e + 1]
            p[3], q[0] = chroma_edge(p[2], p[3], q[0], q[1], alpha, beta, t)
        for where, rows in zip(places, group):
            put(s, where + 4 * plane, turn(rows))
    return s


def place_luma():
    """Four rows of a macroblock into the frame."""
    s = Shader()
    at, k = split(s.index, 4)
    lower, odd = split(k, 2)
    y = floor((at + 0.5) * SIZE.w)
    x = at - y * SIZE.y
    from_ = at * 64 + lower * 32 + odd * 4
    to = (y * 16 + k * 4) * PLANES.y + x * 4 + PLANES.z
    for r in range(4):
        put(s, to + PLANES.y * r, [samples(s, from_, 8 * c + r) for c in range(4)])
    return s


def place_chroma():
    s = Shader()
    at, k = split(s.index, 4)
    plane, lower = split(k, 2)
    y = floor((at + 0.5) * SIZE.w)
    x = at - y * SIZE.y
    from_ = SIZE.x + at * 32 + lower * 16 + plane * 4
    to = (y * 8 + lower * 4) * PLANES.y + x * 2 + PLANES.z + plane * PLANES.x
    for r in range(4):
        put(s, to + PLANES.y * r, [samples(s, from_, 8 * c + r) for c in range(2)])
    return s


def border():
    """Four words around a picture: the frame's own words, or its first or last sample repeated. Entry: where to, from
    where, 0 for the words, 1 for the first sample, 2 for the last, 3 for two words and then the last of those."""
    s = Shader()
    entry = s.fetch(UNITS, s.index, "32_32", 3)
    kind = s.fetch(UNITS, s.index, "32", 3, 2).x
    v = [samples(s, entry.y, i) for i in range(4)]
    one = choose(kind.xxxx - 2, v[1].wwww, choose(kind.xxxx - 1, v[3].wwww, v[0].xxxx))
    repeats = above(kind, 0) * below(kind, 3)
    put(s, entry.x, [choose((repeats if i < 2 else kind).xxxx, one, word) for i, word in enumerate(v)])
    return s


def shaders():
    for lists in (1, 2):
        for direction in (0, 1):
            yield f"strengths{lists}_{direction}", strengths(direction, lists)
    for direction in (0, 1):
        yield f"filter_luma_{direction}", luma(direction)
        yield f"filter_chroma_{direction}", chroma(direction)
    yield "place_luma", place_luma()
    yield "place_chroma", place_chroma()
    yield "border", border()
