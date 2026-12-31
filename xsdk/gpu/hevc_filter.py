"""HEVC's loop filter (H.265, 8.7.2.5), its sample adaptive offset (8.7.3) and the frame, on the graphics chip.

The edges are the parser's own words, hevc_records.h's HevcEdge; a point is an edge's four lines. All upright edges go first,
then all that lie: on the grid of 8x8 no two of a kind touch the same sample. The sample adaptive offset reads the filtered
picture and writes the frame, so it has no order.

Entries of the place shaders: x | y << 16, of an 8x8 block of luma, or of two 4x4 cells side by side of a chroma plane in cells,
with 1 << 15 for Cr. SAO's: hevc_records.h's HevcSao, three a block.
"""
from compute import Shader, above, absolute, choose, clamp, equal, floor, high, low, pack, transpose
from hevc_common import DEPTH, EXTENT, OUT, PLANES, SHIFTS, SIZE, element, put, sample, split

UNITS, OFFSETS, _, PICTURE = range(4)


def edge(s, down):
    """x and y of the edge in 4 samples, and its strengths' bits."""
    halves = s.fetch(UNITS, s.index, "16_16", 1)
    by = 1024 if down else 512
    high_part = floor(halves.x * (1 / by))
    x = halves.x - high_part * by
    upper = floor(halves.y * 0.125)
    y = high_part + (halves.y - upper * 8) * (65536 // by)
    return (x, y * 2, upper) if down else (x * 2, y, upper)


def lines(v, down):
    """Cells' rows as vectors along the edge, or back."""
    return v if down else transpose(*v)


def luma(down):
    s = Shader()
    x, y, upper = edge(s, down)
    up, odd = split(y, 2)
    at = x * 8 + up * SIZE.w + odd * 4
    before = at - SIZE.w + 4 if down else at - 8
    p3, p2, p1, p0 = lines([element(s, PICTURE, before, r) for r in range(4)], down)
    q0, q1, q2, q3 = lines([element(s, PICTURE, at, r) for r in range(4)], down)
    above_beta, low_beta = split(upper, 128)
    tc = above_beta - floor(above_beta * (1 / 32)) * 32
    beta, tc = (low_beta * DEPTH.y).xxxx, (tc * DEPTH.y).xxxx
    bend_p, bend_q = absolute(p2 - p1 * 2 + p0), absolute(q2 - q1 * 2 + q0)
    ends = bend_p + bend_q
    some = above(beta.x, ends.x + ends.w)
    smooth = above(floor(beta * 0.25), ends * 2) * above(floor(beta * 0.125), absolute(p3 - p0) + absolute(q0 - q3)) \
        * above(floor((tc * 5 + 1) * 0.5), absolute(p0 - q0))
    strong = (smooth.x * smooth.w).xxxx
    limit = floor((beta.x + floor(beta.x * 0.5)) * 0.125)
    more_p, more_q = above(limit, bend_p.x + bend_p.w).xxxx, above(limit, bend_q.x + bend_q.w).xxxx
    two = tc * 2

    def near(v, old):
        return clamp(v, old - two, old + two)
    strongly = [near(floor((p3 * 2 + p2 * 3 + p1 + p0 + q0) * 0.125 + 0.5), p2), near(floor((p2 + p1 + p0 + q0) * 0.25 + 0.5), p1),
        near(floor((p2 + (p1 + p0 + q0) * 2 + q1) * 0.125 + 0.5), p0), near(floor((p1 + (p0 + q0 + q1) * 2 + q2) * 0.125 + 0.5), q0),
        near(floor((p0 + q0 + q1 + q2) * 0.25 + 0.5), q1), near(floor((p0 + q0 + q1 + q2 * 3 + q3 * 2) * 0.125 + 0.5), q2)]
    delta = floor(((q0 - p0) * 9 - (q1 - p1) * 3) * (1 / 16) + 0.5)
    weak = above(tc * 10, absolute(delta))
    delta = clamp(delta, -tc, tc)
    half = floor(tc * 0.5)
    dp = clamp(floor((floor((p2 + p0) * 0.5 + 0.5) - p1 + delta) * 0.5), -half, half)
    dq = clamp(floor((floor((q2 + q0) * 0.5 + 0.5) - q1 - delta) * 0.5), -half, half)
    weakly = [p2, choose(weak * more_p, sample(p1 + dp), p1), choose(weak, sample(p0 + delta), p0),
        choose(weak, sample(q0 - delta), q0), choose(weak * more_q, sample(q1 + dq), q1), q2]
    r2, r1, r0, t0, t1, t2 = (choose(some.xxxx, choose(strong, a, b), old)
        for a, b, old in zip(strongly, weakly, (p2, p1, p0, q0, q1, q2)))
    put(s, before, lines([p3, r2, r1, r0], down))
    put(s, at, lines([t0, t1, t2, q3], down))
    return s


def chroma(down):
    s = Shader()
    x, y, upper = edge(s, down)
    at = SIZE.x + x * 8 + y * SIZE.z
    before = at - SIZE.z if down else at - 8
    rest, cb = split(upper, 32)
    cr = split(rest, 32)[1]
    for plane, tc in enumerate((cb, cr)):
        tc = (tc * DEPTH.y).xxxx
        p3, p2, p1, p0 = lines([element(s, PICTURE, before, 4 * plane + r) for r in range(4)], down)
        q0, q1, q2, q3 = lines([element(s, PICTURE, at, 4 * plane + r) for r in range(4)], down)
        delta = clamp(floor(((q0 - p0) * 4 + p1 - q1) * 0.125 + 0.5), -tc, tc)
        put(s, before + 4 * plane, lines([p3, p2, p1, choose(tc, sample(p0 + delta), p0)], down))
        put(s, at + 4 * plane, lines([choose(tc, sample(q0 - delta), q0), q1, q2, q3], down))
    return s


def place(chroma, kind):
    """kind: None copies, "bands", or an edge class' step to the later of a sample's two neighbours."""
    s = Shader()
    entry = s.fetch(UNITS, s.index, "16_16", 1)
    x = entry.x
    if chroma:
        plane, y = split(entry.y, 32768)
        at = SIZE.x + x * 8 + y * SIZE.z + plane * 4
        px, py, high_rows, down = x * 4, y * 4, 4, SIZE.z
    else:
        y = entry.y
        at = x * 16 + y * SIZE.w
        px, py, high_rows, down = x * 8, y * 8, 8, SIZE.w
    rows = [[element(s, PICTURE, at, 8 * q + r) for q in (0, 1)] for r in range(high_rows)]
    if kind is not None:
        side = 4 if chroma else 8       # samples of the plane an 8x8 block of luma has
        block = floor(px * (1 / side) * EXTENT.z) + floor(py * (1 / side) * EXTENT.z) * EXTENT.w
        head = s.fetch(OFFSETS, block * 3 + (1 + plane if chroma else 0), "8_8_8_8", 2, 0, signed=True, swizzle="wzyx")
        tail = s.fetch(OFFSETS, block * 3 + (1 + plane if chroma else 0), "8_8_8_8", 2, 1, signed=True, swizzle="wzyx")
        offsets = pack(head.z, head.w, tail.x, tail.y)
    if kind == "bands":
        def new(v):
            band = floor(v * SHIFTS.wwww) - head.yyyy
            band = band + above(0, band) * 32
            total = None
            for k, lane in enumerate(("xxxx", "yyyy", "zzzz", "wwww")):
                part = equal(band, k) * getattr(offsets, lane)
                total = part if total is None else total + part
            return sample(v + total)
        rows = [[new(v) for v in r] for r in rows]
    elif kind is not None:
        dx, dy = kind
        wide, tall = EXTENT.x, EXTENT.y
        # A field of samples with one more on every side that is read.
        field = {(q, r): rows[r][q] for r in range(high_rows) for q in (0, 1)}
        if dy:
            before, after = high(at - down, 0), at + down
            for q in range(-1 if dx else 0, 3 if dx else 2):
                if q in (0, 1):
                    field[q, -1] = element(s, PICTURE, before, 8 * q + high_rows - 1)
                    field[q, high_rows] = element(s, PICTURE, after, 8 * q)
        if dx:
            left, right = high(at - 8, 0), at + 16
            for r in range(high_rows):
                field[-1, r] = element(s, PICTURE, left, r)
                field[2, r] = element(s, PICTURE, right, r)
            if dy:
                field[-1, -1] = element(s, PICTURE, high(at - down - 8, 0), high_rows - 1)
                field[2, -1] = element(s, PICTURE, high(at - down + 16, 0), high_rows - 1)
                field[-1, high_rows] = element(s, PICTURE, high(at + down - 8, 0), 0)
                field[2, high_rows] = element(s, PICTURE, at + down + 16, 0)

        def beside(q, r, step):
            """The vector a sample further, step -1, 0 or 1."""
            v = field[q, r]
            if step == 0:
                return v
            if step > 0:
                return pack(v.y, v.z, v.w, field[q + 1, r].x)
            return pack(field[q - 1, r].w, v.x, v.y, v.z)
        out = []
        for r in range(high_rows):
            row = []
            for q in (0, 1):
                v = field[q, r]
                a, b = beside(q, r - dy, -dx), beside(q, r + dy, dx)
                k = above(v, a) - above(a, v) + above(v, b) - above(b, v)
                total = equal(k, -2) * offsets.xxxx + equal(k, -1) * offsets.yyyy + equal(k, 1) * offsets.zzzz + equal(k, 2) * offsets.wwww
                if dx:
                    here = px.xxxx + tuple(4 * q + j for j in range(4))
                    total = total * above(here, 0) * above(wide.xxxx - 1, here)
                if dy:
                    line = (py + r).xxxx
                    total = total * above(line, 0) * above(tall.xxxx - 1, line)
                row.append(sample(v + total))
            out.append(row)
        rows = out
    to = PLANES.z + x * (1 if chroma else 2) + py * PLANES.y
    if chroma:
        to = to + plane * PLANES.x
    for r, row in enumerate(rows):
        put(s, to + r * PLANES.y, row)
    return s


def border():
    """Four elements around a plane, from its own next to them. Entries: where to | from where | 0 those, 1 all the first's
    first sample, 2 the first's last."""
    s = Shader()
    entry = s.fetch(UNITS, s.index, "32_32", 3)
    kind = s.fetch(UNITS, s.index, "32", 3, 2).x
    v = [element(s, PICTURE, entry.y, k) for k in range(4)]
    put(s, entry.x, [choose(equal(kind, 0).xxxx, n, choose(equal(kind, 1).xxxx, v[0].xxxx, v[0].wwww)) for n in v], groups=2)     # half a group on where the width is no multiple of 16
    return s


def show():
    """32x4 samples of a frame's plane as 8 bits, rounded. Entries: the frame's element | the element of four bytes. PLANES: the two
    planes' elements a row."""
    s = Shader()
    entry = s.fetch(UNITS, s.index, "32_32", 2)
    for r in range(4):
        for half in (0, 4):
            v = [element(s, PICTURE, entry.x + r * PLANES.x, half + k) for k in range(4)]
            s.export4(entry.y + r * PLANES.y + half, OUT, [low(floor(n * DEPTH.zzzz + 0.5), 255).wzyx for n in v])
    return s


CLASSES = ((1, 0), (0, 1), (1, 1), (-1, 1))


def shaders():
    yield "edge_luma_across", luma(False)
    yield "edge_luma_down", luma(True)
    yield "edge_chroma_across", chroma(False)
    yield "edge_chroma_down", chroma(True)
    for c in (0, 1):
        name = "place_chroma" if c else "place_luma"
        yield name, place(c, None)
        yield name + "_bands", place(c, "bands")
        for k, step in enumerate(CLASSES):
            yield f"{name}_edges{k}", place(c, step)
    yield "border", border()
    yield "show", show()
