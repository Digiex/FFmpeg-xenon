"""H.264's intra prediction (ITU-T H.264, 8.3) with the residual added, on the graphics chip. The blocks go level by level:
one level reads only what those before it wrote.

After xenon/gpu/shaders/intra.hlsl of https://github.com/GOffrier-DEV/FFmpeg (d53f852), used with its author's permission.
Theirs reads neighbours from records of edges, this one from the picture, which lies in blocks (h264_common.py).

Entries, in dwords, made by h264_lists.h:
    luma     8x8 block, which neighbours it has << 16 (left 1, above 2, above right 4, above left 8), whether it has a
             residual << 24 | mode: Intra8x8's or Intra16x16's; four of Intra4x4, a byte each; PCM's first cell
    chroma   the same of a macroblock, its quarters with a residual << 24 | mode, or PCM's first cell. Four points each.
"""
from compute import Shader, above, choose, dot, equal, floor, high, pack
from h264_common import CELLS, SIZE, UNITS, bits, columns, lanes, put, residual, sample, samples, split


def third(a, b, c):
    return floor((a + c) * 0.25 + b * 0.5 + 0.5)


def middle(a, b):
    return floor((a + b) * 0.5 + 0.5)


def runs(v):
    """A list of lanes as vectors of four."""
    return [pack(*v[i:i + 4]) for i in range(0, len(v), 4)]


def average(left, up, has_left, has_up, count):
    """DC: of the sums of count samples on those sides that are there."""
    total = left * has_left + up * has_up
    one = choose(has_left + has_up, floor(total * (1 / count) + 0.5), 128)
    return choose(has_left * has_up, floor(total * (0.5 / count) + 0.5), one).xxxx


def directional(size, mode, left, corner, up, dc):
    """Rows of vectors for a block of size x size, from lists of lanes: left size, up 2 * size of them."""
    # The edge as one line, from the lowest left sample over the corner to the last one above; three samples smoothed,
    # and two.
    line = left[::-1] + [corner] + up
    first, line = line[0], line + [line[-1]] * (-len(line) % 4)
    now, last = runs(line), len(line)
    before, after = runs([line[0]] + line[:-1]), runs(line[1:] + [line[-1]])
    smooth = [n for a, b, c in zip(before, now, after) for n in lanes(third(a, b, c))]
    two = [n for b, c in zip(now, after) for n in lanes(middle(b, c))]
    m = size

    def pick(kind, x, y):
        if kind == 0:
            return up[x]
        if kind == 1:
            return left[y]
        if kind == 3:
            return smooth[m + 2 + x + y]
        if kind == 4:
            return smooth[m + x - y]
        if kind == 5:
            z = 2 * x - y
            return smooth[m + 1 + z] if z < -1 else (smooth if z & 1 else two)[m + x - (y >> 1)]
        if kind == 6:
            z = 2 * y - x
            return smooth[m - 1 - z] if z < -1 else smooth[m - y + (x >> 1)] if z & 1 else two[m - 1 - y + (x >> 1)]
        if kind == 7:
            return smooth[m + 2 + x + (y >> 1)] if y & 1 else two[m + 1 + x + (y >> 1)]
        at = size - 2 - y - (x >> 1)
        return first if at < 0 else (smooth if x & 1 else two)[at]

    is_mode = lanes(equal(mode, (0, 1, 3, 4))) + lanes(equal(mode, (5, 6, 7, 8)))
    rows = []
    for y in range(size):
        row = []
        for x in range(0, size, 4):
            v = dc
            for test, kind in zip(is_mode, (0, 1, 3, 4, 5, 6, 7, 8)):
                v = choose(test, pack(*(pick(kind, x + i, y) for i in range(4))), v)
            row.append(v)
        rows.append(row)
    return rows


def unit(s):
    block = s.fetch(UNITS, s.index, "16_16", 2).x
    flags = s.fetch(UNITS, s.index, "8_8_8_8", 2)
    return block, bits(flags.z), flags.w


def around(s, block):
    """An 8x8 block's neighbours, as fetched: two vectors above and two above right, eight samples left, the corner."""
    quarter = split(block, 4)[1]
    row = SIZE.y * 4
    here = equal((0, 1, 2, 3), quarter)
    upper = here.x + here.y
    left = high(block + dot(here, (-3, -1, -3, -1)), 0)
    up = high(block + dot(here, (2, 2, -2, -2)) - upper * row, 0)
    right = high(block + dot(here, (3, 5, -1, 0)) - upper * row, 0)
    corner = high(block + dot(here, (-1, 1, -5, -3)) - upper * row, 0)
    return ([samples(s, up, 7, 16), samples(s, up, 15, 16)], [samples(s, right, 7, 16), samples(s, right, 15, 16)],
        [samples(s, left, 8 + r, 16).w for r in range(8)], samples(s, corner, 15, 16).w)


def with_residual(s, block, rows, some, first=0):
    return [sample(v + residual(s, block * 16, first + r) * some) for r, v in enumerate(rows)]


def i4():
    s = Shader()
    block, has, some = unit(s)
    modes = s.fetch(UNITS, s.index, "8_8_8_8", 2, 1)
    up, right, left, corner = around(s, block)
    beyond = choose(has.z, right[0], up[1].wwww)
    up = [lanes(v) for v in up]
    one = has.x * 0 + 1

    def block4(mode, left, corner, up, has_left, has_up, first):
        dc = average(dot(pack(*left), 1), dot(pack(*up[:4]), 1), has_left, has_up, 4)
        rows = [row[0] for row in directional(4, mode.xxxx, left, corner, up, dc)]
        return with_residual(s, block, rows, some, first)
    a = block4(modes.x, left[:4], corner, up[0] + up[1], has.x, has.y, 0)
    b = block4(modes.y, [v.w for v in a], up[0][3], up[1] + lanes(beyond), one, has.y, 8)
    c = block4(modes.z, left[4:], left[3], lanes(a[3]) + lanes(b[3]), has.x, one, 4)
    d = block4(modes.w, [v.w for v in c], a[3].w, lanes(b[3]) + [b[3].w] * 4, one, one, 12)
    for i, rows in enumerate((a, c, b, d)):
        put(s, block * 16 + 4 * i, rows)
    return s


def i8():
    s = Shader()
    block, has, some = unit(s)
    mode = s.fetch(UNITS, s.index, "32", 2, 1).x
    up, right, left, corner = around(s, block)
    # The edge's samples smoothed first (8.3.2.2.1), with the nearest in the place of those that aren't there.
    line = lanes(up[0]) + lanes(up[1]) + lanes(choose(has.z, right[0], up[1].wwww)) + lanes(choose(has.z, right[1], up[1].wwww))
    first = choose(has.w, corner, line[0]).x
    above_line = [n for a, b, c in zip(runs([first] + line[:-1]), runs(line), runs(line[1:] + line[-1:])) for n in lanes(third(a, b, c))]
    first = choose(has.w, corner, left[0]).x
    left_line = [n for a, b, c in zip(runs([first] + left[:-1]), runs(left), runs(left[1:] + left[-1:])) for n in lanes(third(a, b, c))]
    corner = third(line[0], corner, left[0]).x
    dc = average(dot(pack(*left_line[:4]), 1) + dot(pack(*left_line[4:]), 1),
        dot(pack(*above_line[:4]), 1) + dot(pack(*above_line[4:8]), 1), has.x, has.y, 8)
    rows = directional(8, mode.xxxx, left_line, corner, above_line, dc)
    for i in range(4):
        x, y = i // 2, i % 2 * 4
        put(s, block * 16 + 4 * i, with_residual(s, block, [rows[y + r][x] for r in range(4)], some, 4 * i))
    return s


def ramp(start, across, down, x, y):
    """A row of a plane, or of what is the same all over: start + across * (x..x + 3) + down * y, in 1/32."""
    return sample(floor((start + down * y + across * (x, x + 1, x + 2, x + 3)) * (1 / 32)))


def i16():
    s = Shader()
    block, has, some = unit(s)
    mode = s.fetch(UNITS, s.index, "32", 2, 1).x
    at, quarter = split(block, 4)
    lower, right = split(quarter, 2)
    over = high(at - SIZE.y, 0)
    beside = high(at - 1, 0)
    left = [samples(s, beside, 16 * q + 8 + r, 64).w for q in (1, 3) for r in range(8)]
    up = [samples(s, over, 16 * q + r, 64) for q in (2, 3) for r in (7, 15)]
    corner = samples(s, high(at - SIZE.y - 1, 0), 63, 64).w
    sides = runs(left)

    def slope(v):
        return dot(v[2], (1, 2, 3, 4)) + dot(v[3], (5, 6, 7, 8)) - dot(v[1], (3, 2, 1, 0)) - dot(v[0], (7, 6, 5, 4)) - corner * 8
    b, c = floor((slope(up) * 5 + 32) * (1 / 64)), floor((slope(sides) * 5 + 32) * (1 / 64))
    plane = equal(mode, 3)
    dc = average(dot(sides[0] + sides[1] + sides[2] + sides[3], 1), dot(up[0] + up[1] + up[2] + up[3], 1), has.x, has.y, 16)
    start = (left[15] + up[3].w) * 16 + 16 + b * (right * 8 - 7) + c * (lower * 8 - 7)
    start = choose(plane, start, dc * 32).xxxx
    b, c = (b * plane).xxxx, (c * plane).xxxx
    vertical, horizontal = equal(mode, 0).xxxx, equal(mode, 1).xxxx
    tops = [choose(right.xxxx, up[2 + x], up[x]) for x in (0, 1)]
    beside = [choose(lower.xxxx, sides[2 + y], sides[y]) for y in (0, 1)]
    for i in range(4):
        x, y = i // 2, i % 2
        rows = [choose(vertical, tops[x], choose(horizontal, lanes(beside[y])[r].xxxx, ramp(start, b, c, 4 * x, 4 * y + r)))
            for r in range(4)]
        put(s, block * 16 + 4 * i, with_residual(s, block, rows, some, 4 * i))
    return s


def chroma():
    s = Shader()
    entry, quarter = split(s.index, 4)
    at = s.fetch(UNITS, entry, "16_16", 2).x
    flags = s.fetch(UNITS, entry, "8_8_8_8", 2)
    mode = s.fetch(UNITS, entry, "32", 2, 1).x
    has = bits(flags.z)
    some = dot(bits(flags.w), equal((0, 1, 2, 3), quarter))
    lower, right = split(quarter, 2)
    first = SIZE.x + at * 32
    over, beside, far = high(first - SIZE.y * 32, 0), high(first - 32, 0), high(first - SIZE.y * 32 - 32, 0)
    # The quarters whose mean is of one side alone, where that is there.
    odd = above(right + lower, 0) * (1 - right * lower)
    use_left = has.x * (1 - odd * right * has.y)
    use_up = has.y * (1 - odd * lower * has.x)
    vertical, horizontal, plane = equal(mode, 2).xxxx, equal(mode, 1).xxxx, equal(mode, 3)
    target = first + quarter * 8
    for p in (0, 1):
        left = [samples(s, beside, 16 * q + 8 + 4 * p + r).w for q in (0, 1) for r in range(4)]
        sides = runs(left)
        up = [samples(s, over, 16 + 8 * q + 4 * p + 3) for q in (0, 1)]
        corner = samples(s, far, 24 + 4 * p + 3).w

        def slope(v):
            return dot(v[1], (1, 2, 3, 4)) - dot(v[0], (3, 2, 1, 0)) - corner * 4
        b, c = floor((slope(up) * 34 + 32) * (1 / 64)), floor((slope(sides) * 34 + 32) * (1 / 64))
        top, side = choose(right.xxxx, up[1], up[0]), choose(lower.xxxx, sides[1], sides[0])
        dc = average(dot(side, 1), dot(top, 1), use_left, use_up, 4)
        start = (left[7] + up[1].w) * 16 + 16 + b * (right * 4 - 3) + c * (lower * 4 - 3)
        start = choose(plane, start, dc * 32).xxxx
        b, c = (b * plane).xxxx, (c * plane).xxxx
        rows = [choose(vertical, top, choose(horizontal, lanes(side)[r].xxxx, ramp(start, b, c, 0, r))) for r in range(4)]
        put(s, target + 4 * p, [sample(v + residual(s, target, 4 * p + r) * some) for r, v in enumerate(rows)])
    return s


def pcm():
    s = Shader()
    block, _, _ = unit(s)
    lower, right = split(split(block, 4)[1], 2)
    first = s.fetch(UNITS, s.index, "32", 2, 1).x * 8 + lower * 32 + right * 2
    for i in range(4):
        put(s, block * 16 + 4 * i, [samples(s, first, 4 * (i % 2 * 4 + r) + i // 2, stream=CELLS) for r in range(4)])
    return s


def pcm_chroma():
    s = Shader()
    entry, quarter = split(s.index, 4)
    lower, right = split(quarter, 2)
    at = s.fetch(UNITS, entry, "16_16", 2).x
    first = s.fetch(UNITS, entry, "32", 2, 1).x * 8 + 64 + lower * 8 + right
    for p in (0, 1):
        put(s, SIZE.x + at * 32 + quarter * 8 + 4 * p, [samples(s, first, 16 * p + 2 * r, stream=CELLS) for r in range(4)])
    return s


def shaders():
    """Name and shader, in h264_lists.h's order of a level's blocks."""
    yield "i4", i4()
    yield "i8", i8()
    yield "i16", i16()
    yield "pcm", pcm()
    yield "ic", chroma()
    yield "pcm_chroma", pcm_chroma()
