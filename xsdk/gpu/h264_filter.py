"""H.264's deblocking filter (ITU-T H.264, 8.7) on the graphics chip, and the finished picture's way into rows.

The filter's arithmetic is that of xenon/gpu/shaders/waves.hlsl, params.hlsl and params_side.hlsl of
https://github.com/GOffrier-DEV/FFmpeg (d53f852), and what lets it take the whole picture at once that of
xenon/gpu/fast/luma_filter.hlsl there, used with its author's permission.

First every macroblock's strengths, vertical edges and horizontal ones. Streams: 0 h264_lists.h's filter records, 1 the
vectors, 2 the tables by QP. Written, bytes, 24 elements a macroblock, 12 a direction:
    0-3   for each fourth of the edges, tc0 + 1 of edges 0 to 3; 0 is off and 255 the strong filter
    4-7   Cb's first edge, a byte a fourth; its middle one; Cr's two
    8-10  luma's alpha and beta inside, then at the first edge; chroma's at the first edge, Cb's and Cr's; inside

Then the whole picture in six passes, in place and in memory's order, as the GPU's time goes into reads and writes that are far
apart. The standard goes macroblock by macroblock, each one's vertical edges and then its horizontal ones, so that a macroblock's last
columns are filtered across the horizontal edges before the next macroblock's first edge changes them. But below strength 4,
which only a macroblock's first edge can have, the filter changes two samples a side, and q1 whatever p2 is. So what edge 3 needs of
edge 2, q1, comes from samples no other edge changes, and it can go first:
    1  edge 3 of the vertical ones                                                          chroma's middle one
    2  columns 12-15: horizontal edge 3, then the next macroblock's first edge in rows 12-15    likewise, rows 4-7
    3  columns 12-15: horizontal edges 0-2, then the next macroblock's first edge, rows 0-11    likewise, rows 0-3
    4  vertical edges 1 and 2                                                               columns 0-3: horizontal middle edge
    5  columns 0-11: horizontal edge 3                                                      columns 0-3: horizontal first edge
    6  columns 0-11: horizontal edges 0-2
Edge 3 changes two samples on its near side, which edge 2 still has to see as they were: those wait in SCRATCH.
"""
from compute import Shader, above, absolute, at_least, choose, clamp, dot, equal, floor, high, low, pack
from compute import C
from h264_common import OUT, PICTURE, PLANES, SIZE, UNITS, bits, columns, lanes, put, samples, sample, split

RECORDS, VECTORS, TABLES = 0, 1, 2
RECORD = 6
PARAMETERS = 1
SCRATCH = 4
SCRATCH_OUT = C(2)  # where rows' offsets are for other stages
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


def second(p1, p0, q0, q1, q2, alpha, beta, t):
    """What normal() makes of q1."""
    on = below(absolute(p0 - q0), alpha) * below(absolute(p1 - p0), beta) * below(absolute(q1 - q0), beta) * above(t, 0)
    tq = (t - 1) * on * below(absolute(q2 - q0), beta)
    return q1 + clamp(floor((floor((p0 + q0) * 0.5 + 0.5) + q2) * 0.5 - q1), -tq, tq)


class Around:
    """A macroblock and its neighbours: the spare one, which has no strengths, where there is none."""

    def __init__(self, s, at):
        y = floor((at + 0.5) * SIZE.w)
        self.s, self.at, self.y, self.x = s, at, y, at - y * SIZE.y
        self.after = choose(above(SIZE.y - 1.5, self.x), at + 1, SIZE.z).x
        self.over = choose(y, at - SIZE.y, SIZE.z).x


def edges(s, at, direction, segment):
    """Luma's four strengths in a fourth, and alpha and beta."""
    base = at * 24 + 12 * direction
    return s.fetch(PARAMETERS, base + segment, "8_8_8_8", 1), s.fetch(PARAMETERS, base, "8_8_8_8", 1, 8)


def block(column, row):
    return row // 2 * 32 + column // 2 * 16 + column % 2 * 8 + row % 2 * 4


def rows_of(s, at, stream=PICTURE):
    return [samples(s, at, r, stream=stream) for r in range(4)]


def last_edge(g1, g2, g3, ab, t):
    """Edge 3, before the others: what it leaves of the four samples before it and after it."""
    changed = second(g1[2], g1[3], g2[0], g2[1], g2[2], ab.x, ab.y, t.z)
    p1, p0, q0, q1 = normal(changed, g2[2], g2[3], g3[0], g3[1], g3[2], ab.x, ab.y, t.w)
    return [g2[0], g2[1], p1, p0], [q0, q1, g3[2], g3[3]]


def middle_edges(g0, g1, g2, kept, ab, t):
    """Edges 1 and 2; kept: the samples before edge 3 as that left them."""
    g0, g1, g2 = list(g0), list(g1), list(g2)
    g0[2], g0[3], g1[0], g1[1] = normal(g0[1], g0[2], g0[3], g1[0], g1[1], g1[2], ab.x, ab.y, t.y)
    g1[2], g1[3], g2[0], g2[1] = normal(g1[1], g1[2], g1[3], g2[0], g2[1], g2[2], ab.x, ab.y, t.z)
    return g0, g1, [g2[0], g2[1], kept[2], kept[3]]


def first_edge(p, q, ab, t):
    p, q = list(p), list(q)
    p[1], p[2], p[3], q[0], q[1], q[2] = outer(*p, *q, ab.z, ab.w, t.x)
    return p, q


def scratch(s, at, rows):
    s.export4(at, SCRATCH_OUT, [v.wzyx for v in rows])


def luma_last(direction, per):
    """Edge 3 of a fourth: of the vertical ones, all four; of the horizontal ones, the first three."""
    s = Shader()
    at, k = split(s.index, per)
    half_, odd = split(k, 2)
    t, ab = edges(s, at, direction, k)
    turn = (lambda rows: rows) if direction else columns
    first = at * 64 + (half_ * 16 + odd * 8 if direction else half_ * 32 + odd * 4)
    places = [first + (block(0, e) if direction else block(e, 0)) for e in range(4)]
    before, after = last_edge(*(turn(rows_of(s, places[e])) for e in (1, 2, 3)), ab, t)
    scratch(s, places[2], turn(before))
    put(s, places[3], turn(after))
    return s


def luma_rest(direction, per):
    """The other edges, but the first of the vertical ones."""
    s = Shader()
    at, k = split(s.index, per)
    half_, odd = split(k, 2)
    t, ab = edges(s, at, direction, k)
    turn = (lambda rows: rows) if direction else columns
    within = half_ * 16 + odd * 8 if direction else half_ * 32 + odd * 4
    places = [at * 64 + within + (block(0, e) if direction else block(e, 0)) for e in range(3)]
    g = [turn(rows_of(s, p)) for p in places]
    if direction:
        over = Around(s, at).over * 64 + within + block(0, 3)
        p, g[0] = first_edge(rows_of(s, over), g[0], ab, t)
        put(s, over, p)
    g = middle_edges(*g, turn(rows_of(s, places[2], SCRATCH)), ab, t)
    for where, rows in zip(places, g):
        put(s, where, turn(rows))
    return s


def next_edge(s, around, row, rows):
    """The next macroblock's first edge in a fourth, across this one's finished rows."""
    t, ab = edges(s, around.after, 0, row)
    there = around.after * 64 + block(0, row)
    p, q = first_edge(columns(rows), columns(rows_of(s, there)), ab, t)
    put(s, around.at * 64 + block(3, row), columns(p))
    put(s, there, columns(q))


def luma_corner():
    s = Shader()
    around = Around(s, s.index)
    base = s.index * 64
    t, ab = edges(s, s.index, 1, 3)
    before, after = last_edge(*(rows_of(s, base + block(3, r)) for r in (1, 2, 3)), ab, t)
    scratch(s, base + block(3, 2), before)
    next_edge(s, around, 3, after)
    return s


def luma_strip():
    s = Shader()
    around = Around(s, s.index)
    base, over = s.index * 64, around.over * 64 + block(3, 3)
    t, ab = edges(s, s.index, 1, 3)
    g = [rows_of(s, base + block(3, r)) for r in range(3)]
    p, g[0] = first_edge(rows_of(s, over), g[0], ab, t)
    put(s, over, p)
    g = middle_edges(*g, rows_of(s, base + block(3, 2), SCRATCH), ab, t)
    for row, rows in enumerate(g):
        next_edge(s, around, row, rows)
    return s


def chroma_edge(p1, p0, q0, q1, alpha, beta, t):
    on = below(absolute(p0 - q0), alpha) * below(absolute(p1 - p0), beta) * below(absolute(q1 - q0), beta)
    tc = t * on
    delta = clamp(floor((p1 - q1) * 0.125 - (p0 - q0) * 0.5 + 0.5), -tc, tc)
    strong = above(t, 200) * on
    return (choose(strong, floor((p1 * 2 + p0 + q1) * 0.25 + 0.5), sample(p0 + delta)),
        choose(strong, floor((q1 * 2 + q0 + p1) * 0.25 + 0.5), sample(q0 - delta)))


def chroma_across(s, at, direction, edge, plane, half_, p, q):
    """An edge, 0 or the middle one, of a macroblock, across four lines: half_ 1 for the last four."""
    base = at * 24 + 12 * direction
    t = s.fetch(PARAMETERS, base, "8_8_8_8", 1, 4 + 2 * plane + edge)
    ab = s.fetch(PARAMETERS, base, "8_8_8_8", 1, 9 + edge)
    t = choose(half_.xxxx, t.zzww, t.xxyy) if not isinstance(half_, int) else t.zzww if half_ else t.xxyy
    p, q = list(p), list(q)
    p[3], q[0] = chroma_edge(p[2], p[3], q[0], q[1], *lanes(ab)[2 * plane:2 * plane + 2], t)
    return p, q


def quarter(at, column, row, plane):
    return SIZE.x + at * 32 + row * 16 + column * 8 + 4 * plane


def chroma_middle_vertical():
    s = Shader()
    at, k = split(s.index, 2)
    for plane in (0, 1):
        places = [quarter(at, c, 0, plane) + k * 16 for c in (0, 1)]
        for where, v in zip(places, chroma_across(s, at, 0, 1, plane, k, *(columns(rows_of(s, p)) for p in places))):
            put(s, where, columns(v))
    return s


def chroma_right(edge):
    """Columns 4 to 7: a horizontal edge, then the next macroblock's first one across the rows from that edge on."""
    s = Shader()
    around = Around(s, s.index)
    for plane in (0, 1):
        before = quarter(s.index, 1, 0, plane) if edge else quarter(around.over, 1, 1, plane)
        own, there = quarter(s.index, 1, edge, plane), quarter(around.after, 0, edge, plane)
        p, q = chroma_across(s, s.index, 1, edge, plane, 1, rows_of(s, before), rows_of(s, own))
        put(s, before, p)
        p, q = chroma_across(s, around.after, 0, 0, plane, edge, columns(q), columns(rows_of(s, there)))
        put(s, own, columns(p))
        put(s, there, columns(q))
    return s


def chroma_left(edge):
    s = Shader()
    around = Around(s, s.index)
    for plane in (0, 1):
        places = [quarter(s.index, 0, 0, plane) if edge else quarter(around.over, 0, 1, plane), quarter(s.index, 0, edge, plane)]
        for where, v in zip(places, chroma_across(s, s.index, 1, edge, plane, 0, *(rows_of(s, p) for p in places))):
            put(s, where, v)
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
    # The six passes, in order.
    yield "filter_1", luma_last(0, 4)
    yield "filter_1c", chroma_middle_vertical()
    yield "filter_2", luma_corner()
    yield "filter_2c", chroma_right(1)
    yield "filter_3", luma_strip()
    yield "filter_3c", chroma_right(0)
    yield "filter_4", luma_rest(0, 4)
    yield "filter_4c", chroma_left(1)
    yield "filter_5", luma_last(1, 3)
    yield "filter_5c", chroma_left(0)
    yield "filter_6", luma_rest(1, 3)
    yield "place_luma", place_luma()
    yield "place_chroma", place_chroma()
    yield "border", border()
