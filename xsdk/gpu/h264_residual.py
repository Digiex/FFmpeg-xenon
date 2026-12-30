"""H.264's residual from coefficient levels, on the graphics chip: scaling and the inverse transforms (ITU-T H.264, 8.5),
one shader for each kind of entry h264_lists.h makes.

Ported from xenon/gpu/shaders/residual.hlsl of https://github.com/GOffrier-DEV/FFmpeg (d53f852), used under the LGPL
2.1 or later with its author's permission; the picture's layout here is rows, not columns.

Streams: 0 the list, 1 the coefficient cells (16 values, 4 * column + row), 2 the scales of 4x4 blocks and 3 of 8x8 ones.
A scale has the weight, the norm and 2^(QP / 6) in it, so one multiplication serves every QP.

Written, through c0: four s16 an element, a row of four. Luma has 16 elements an 8x8 block, its 4x4 blocks in the order
top left, bottom left, top right, bottom right; chroma 8 from c1.x on, four rows of Cb and four of Cr.

Entries, in dwords:
    t4     a 4x4 block: cell | 4 * scale row + 4x4 block, 8x8 block << 16
    t4dc   the same and a finished DC value: 16 * cell + place
    t4one  a 4x4 block with its first level alone, as t4
    t4val  a 4x4 block with a finished DC alone: 16 * cell + place | 4 * 8x8 block + 4x4 block
    t8     an 8x8 block of four cells: cell | scale row, 8x8 block << 16
    t8dc   an Intra16x16 quarter with DCs alone: their cell | 8x8 block
    c4     a quarter's Cb and Cr: cell of Cb | of Cr | of the DCs | 8x8 block, scale row of Cb << 16, of Cr << 24
    c4dc   the same with DCs alone: their cell | 8x8 block
"""
from compute import C, Shader, dot, equal, floor, pack, transpose

QPS = 52
OUT, BASE = C(0), C(1)


def cell(s, at, count=4):
    """A cell's vectors: its columns."""
    return [s.fetch(1, at, "16_16_16_16", 8, 2 * i, signed=True, swizzle="yxwz") for i in range(count)]


def scales(s, row, weighted):
    return [s.fetch(2, row, "32_32_32_32_FLOAT", 16, 4 * (i if weighted else i % 2)) for i in range(4)]


def scaled(v, by):
    return floor(v * by + 0.5)


def inverse4(a, b, c, d):
    e, f, g, h = a + c, a - c, floor(b * 0.5) - d, b + floor(d * 0.5)
    return [e + h, f + g, f - g, e - h]


def residual4(columns):
    """The rows of a 4x4 block's residual."""
    rows = transpose(*inverse4(*columns))
    rows[0] = rows[0] + 32
    return [floor(v * (1 / 64)) for v in inverse4(*rows)]


def inverse8(v0, v1, v2, v3, v4, v5, v6, v7):
    a0, a4, a2, a6 = v0 + v4, v0 - v4, floor(v2 * 0.5) - v6, v2 + floor(v6 * 0.5)
    b0, b2, b4, b6 = a0 + a6, a4 + a2, a4 - a2, a0 - a6
    a1 = v5 - v3 - v7 - floor(v7 * 0.5)
    a3 = v1 + v7 - v3 - floor(v3 * 0.5)
    a5 = v7 - v1 + v5 + floor(v5 * 0.5)
    a7 = v3 + v5 + v1 + floor(v1 * 0.5)
    b1, b7 = a1 + floor(a7 * 0.25), a7 - floor(a1 * 0.25)
    b3, b5 = a3 + floor(a5 * 0.25), floor(a3 * 0.25) - a5
    return [b0 + b7, b2 + b5, b4 + b3, b6 + b1, b6 - b1, b4 - b3, b2 - b5, b0 - b7]


def put(s, at, rows):
    """Rows as s16, in the order the CPU reads them."""
    s.export4(at, OUT, [v.yxwz for v in rows])


def place4(block, inner):
    """The first element of 4x4 block inner of an 8x8 block."""
    down = floor(inner * 0.5)
    return block * 16 + (inner - down * 2) * 8 + down * 4


def with_dc(first, dc):
    return pack(dc, first.y, first.z, first.w)


def finished_dc(s, halves):
    """The DC at 16 * cell + place, given as its two halves so that floats hold it."""
    group = floor(halves.x * 0.25)
    values = s.fetch(1, halves.y * 16384 + group, "16_16_16_16", 2, 0, signed=True, swizzle="yxwz")
    return dot(values, equal((0, 1, 2, 3), halves.x - group * 4))


def split(entry):
    row = floor(entry.x * 0.25)
    return row, entry.x - row * 4


def t4(weighted, dc):
    s = Shader()
    stride = 3 if dc else 2
    first = s.fetch(0, s.index, "32", stride)
    entry = s.fetch(0, s.index, "16_16", stride, 1)
    row, inner = split(entry)
    columns = [scaled(v, by) for v, by in zip(cell(s, first.x), scales(s, row, weighted))]
    if dc:
        columns[0] = with_dc(columns[0], finished_dc(s, s.fetch(0, s.index, "16_16", stride, 2)))
    put(s, place4(entry.y, inner), residual4(columns))
    return s


def t4one():
    s = Shader()
    first = s.fetch(0, s.index, "32", 2)
    entry = s.fetch(0, s.index, "16_16", 2, 1)
    row, inner = split(entry)
    level = s.fetch(1, first.x, "16_16", 8, 0, signed=True).y
    v = floor(scaled(level, s.fetch(2, row, "32_FLOAT", 16).x) * (1 / 64) + 0.5)
    put(s, place4(entry.y, inner), [v.xxxx] * 4)
    return s


def t4val():
    s = Shader()
    where = s.fetch(0, s.index, "32", 2, 1)
    dc = finished_dc(s, s.fetch(0, s.index, "16_16", 2, 0))
    block = floor(where.x * 0.25)
    v = floor(dc * (1 / 64) + 0.5)
    put(s, place4(block, where.x - block * 4), [v.xxxx] * 4)
    return s


def t8(weighted):
    s = Shader()
    first = s.fetch(0, s.index, "32", 2)
    entry = s.fetch(0, s.index, "16_16", 2, 1)
    halves = [v for i in range(4) for v in [s.fetch(1, first.x, "16_16_16_16", 8, 8 * i + 2 * k, signed=True, swizzle="yxwz")
        for k in range(4)]]
    if weighted:
        by = [s.fetch(3, entry.x, "32_32_32_32_FLOAT", 64, 4 * i) for i in range(16)]
    else:   # six norms, the standard's 0 to 5: a has 0, 3, 4 and b 1, 5, 2
        a = s.fetch(3, entry.x, "32_32_32_32_FLOAT", 8, 0)
        b = s.fetch(3, entry.x, "32_32_32_32_FLOAT", 8, 4)
        n0, n1, n2 = a.xyzy, pack(a.y, b.x, b.y, b.x), pack(a.z, b.y, b.z, b.y)
        by = [n0, n0, n1, n1, n2, n2, n1, n1] * 2
    v = [scaled(x, y) for x, y in zip(halves, by)]
    upper, lower = inverse8(*v[0::2]), inverse8(*v[1::2])
    left = transpose(*upper[:4]) + transpose(*lower[:4])
    right = transpose(*upper[4:]) + transpose(*lower[4:])
    at = entry.y * 16
    for i, side in enumerate((left, right)):
        side[0] = side[0] + 32
        rows = [floor(x * (1 / 64)) for x in inverse8(*side)]
        put(s, at + 8 * i, rows[:4])
        put(s, at + 8 * i + 4, rows[4:])
    return s


def t8dc():
    s = Shader()
    entry = s.fetch(0, s.index, "32_32", 2)
    quarter = entry.y - floor(entry.y * 0.25) * 4
    v = floor(s.fetch(1, entry.x * 4 + quarter, "16_16_16_16", 2, 0, signed=True, swizzle="yxwz") * (1 / 64) + 0.5)
    for i, lane in enumerate((v.xxxx, v.zzzz, v.yyyy, v.wwww)):
        put(s, entry.y * 16 + 4 * i, [lane] * 4)
    return s


def chroma_dcs(s, at, quarter):
    lane = equal((0, 1, 2, 3), quarter)
    return [dot(s.fetch(1, at, "16_16_16_16", 8, 2 * i, signed=True, swizzle="yxwz"), lane) for i in range(2)]


def c4(weighted):
    s = Shader()
    entry = s.fetch(0, s.index, "32_32_32_32", 4)
    block = s.fetch(0, s.index, "16_16", 4, 3).x
    rows = s.fetch(0, s.index, "8_8_8_8", 4, 3)
    dcs = chroma_dcs(s, entry.z, block - floor(block * 0.25) * 4)
    for i, (at, row) in enumerate(((entry.x, rows.z + 2 * QPS), (entry.y, rows.w + 4 * QPS))):
        columns = [scaled(v, by) for v, by in zip(cell(s, at), scales(s, row, weighted))]
        columns[0] = with_dc(columns[0], dcs[i])
        put(s, BASE.x + block * 8 + 4 * i, residual4(columns))
    return s


def c4dc():
    s = Shader()
    entry = s.fetch(0, s.index, "32_32", 2)
    for i, dc in enumerate(chroma_dcs(s, entry.x, entry.y - floor(entry.y * 0.25) * 4)):
        put(s, BASE.x + entry.y * 8 + 4 * i, [floor(dc * (1 / 64) + 0.5).xxxx] * 4)
    return s


def shaders():
    """Name and shader, in the order of h264_lists.h's kinds; those with scales once more for scaling lists."""
    for weighted in (0, 1):
        end = "_w" if weighted else ""
        yield "t4" + end, t4(weighted, False)
        yield "t4dc" + end, t4(weighted, True)
        yield "t8" + end, t8(weighted)
        yield "c4" + end, c4(weighted)
    yield "t4one", t4one()
    yield "t4val", t4val()
    yield "t8dc", t8dc()
    yield "c4dc", c4dc()
