"""H.264's prediction from other pictures (ITU-T H.264, 8.4.2.2, 8.4.2.3) on the graphics chip, with the residual added.

Weights as in xenon/gpu/shaders/luma_mc.hlsl and chroma_mc.hlsl of https://github.com/GOffrier-DEV/FFmpeg (d53f852), used
with its author's permission; the filters read rows here and are this library's.

A point is a block. References are planes of rows with samples repeated around the picture. Entries, in dwords, made by
h264_lists.h:
    luma         word of the reference two samples up and left of the block | first element written, JX_SOME
    chroma 8x8   word | first element from chroma's on, JX_SOME | the fraction, x << 16 and y
    chroma fine  four vectors' x fractions, a byte each | first element | y fractions | four places in samples
What becomes of the prediction (h264_lists.h): PLAIN and RESIDUAL are all there is to do; WEIGHTED reads its weights
and adds the residual where there is some; AVERAGE and WEIGHTED_AVERAGE do so with what the first reference left.
"""
from compute import Shader, choose, dot, dots, equal, floor, pack
from h264_common import (PICTURE, PLANES, REFERENCE, ROWS, SIZE, UNITS, WEIGHTS, WEIGHT_OF, flagged, half, lanes, put,
    residual, sample, samples, split)
from compute import C

PLAIN, RESIDUAL, WEIGHTED, AVERAGE, WEIGHTED_AVERAGE = range(5)
TAPS = (1, -5, 20, 20, -5, 1)


def weight_row(s, block):
    pair, odd = split(block, 2)
    return half(s.fetch(WEIGHT_OF, pair, "16_16", 1), odd)


def row_at(first, row):
    """The first word of a plane's row."""
    return first + getattr(C(ROWS + row // 4), "xyzw"[row % 4])


def six(a, b, c, d, e, f):
    return (a + f) + (b + e) * -5 + (c + d) * 20


def luma_rows(s, source, mx, my, align, size):
    """The prediction: rows of size / 4 vectors."""
    memory, index = {}, {}

    def word(row, w):
        if (row, w) not in memory:
            if row not in index:
                index[row] = row_at(source, row)
            memory[row, w] = samples(s, index[row], w, stream=REFERENCE)
        return memory[row, w]

    downs = {}

    def down(y, w):
        """Column sums of the six rows around y + 1/2."""
        if (y, w) not in downs:
            downs[y, w] = six(*(word(y + k, w) for k in range(6)))
        return downs[y, w]

    def run(of, y, start):
        """Four neighbours from sample start on; of gives a row's words."""
        first, shift = divmod(align + start, 4)
        if not shift:
            return of(y, first)
        both = lanes(of(y, first)) + lanes(of(y, first + 1))
        return pack(*both[shift:shift + 4])

    def across(of, y, x):
        """Sums of the six samples around each of the four from x + 1/2 on."""
        parts = []
        for i in range(4):
            start = align + x + i
            for n, w in enumerate(range(start // 4, (start + 5) // 4 + 1)):
                if n == len(parts):
                    parts.append([None] * 4)
                taps = tuple(TAPS[4 * w + k - start] if 0 <= 4 * w + k - start < 6 else 0 for k in range(4))
                parts[n][i] = (of(y, w), taps)
        total = dots(parts[0])
        for part in parts[1:]:
            total = total + dots(part)
        return total

    def rounded(v, shift):
        return sample(floor(v * 0.5 ** shift + 0.5))

    rows = []
    for y in range(size):
        row = []
        for x in range(0, size, 4):
            values = []
            if mx == 2 and my or my == 2 and mx:                # j, alone or with b, h, m or s
                values.append(rounded(across(down, y, x), 10))
            if mx and not my or mx == 2 and my & 1 or mx & 1 and my & 1:
                values.append(rounded(across(word, y + 2 + (my == 3), x), 5))
            if my and not mx or my == 2 and mx & 1 or mx & 1 and my & 1:
                values.append(rounded(run(down, y, x + 2 + (mx == 3)), 5))
            if not mx and not my or not my and mx & 1 or not mx and my & 1:
                values.append(run(word, y + 2 + (my == 3), x + 2 + (mx == 3)))
            row.append(values[0] if len(values) == 1 else floor((values[0] + values[1]) * 0.5 + 0.5))
        rows.append(row)
    return rows


def finish(s, what, v, at, offset, some, weights):
    """The samples to write, from a prediction v for element at + offset. weights: of either list and what to add."""
    if what == AVERAGE:
        v = floor((v + samples(s, at, offset)) * 0.5 + 0.5)
    elif what == WEIGHTED:
        v = sample(floor(v * weights[0] + weights[2]))
    elif what == WEIGHTED_AVERAGE:
        v = sample(floor(v * weights[1] + (samples(s, at, offset) * weights[0] + weights[2])))
    if what == RESIDUAL:
        v = sample(v + residual(s, at, offset))
    elif what != PLAIN:
        v = sample(v + residual(s, at, offset) * some)
    return v


def luma(size, what, mx, my, align):
    s = Shader()
    entry = s.fetch(UNITS, s.index, "32_32", 2)
    target, some = flagged(entry.y)
    rows = luma_rows(s, entry.x, mx, my, align, size)
    weights = None
    if what in (WEIGHTED, WEIGHTED_AVERAGE):
        w = s.fetch(WEIGHTS, weight_row(s, floor(target * (1 / 16))), "32_32_32_32_FLOAT", 12)
        weights = w.x, w.y, w.z
    for y in range(0, size, 4):
        for x in range(size // 4):
            offset = 8 * x + y
            put(s, target + offset, [finish(s, what, rows[y + r][x], target, offset + r, some, weights) for r in range(4)])
    return s


def chroma_weights(s, what, block):
    if what not in (WEIGHTED, WEIGHTED_AVERAGE):
        return [None, None]
    row = weight_row(s, block)
    w = s.fetch(WEIGHTS, row, "32_32_32_32_FLOAT", 12, 4)
    add = s.fetch(WEIGHTS, row, "32_32_FLOAT", 12, 8)
    return [(w.x, w.y, add.x), (w.z, w.w, add.y)]


def chroma_put(s, what, planes, target, some):
    at = target + SIZE.x
    weights = chroma_weights(s, what, floor(target * (1 / 8)))
    for plane in (0, 1):
        put(s, at + 4 * plane, [finish(s, what, v, at, 4 * plane + r, some, weights[plane]) for r, v in enumerate(planes[plane])])


def chroma(what, align):
    s = Shader()
    entry = s.fetch(UNITS, s.index, "32_32", 3)
    fraction = s.fetch(UNITS, s.index, "16_16", 3, 2)
    target, some = flagged(entry.y)
    x, y = fraction.y * (1 / 8), fraction.x * (1 / 8)
    planes = []
    for plane in (0, 1):
        first = entry.x + PLANES.x if plane else entry.x
        across = []
        for r in range(5):
            at = row_at(first, r)
            both = lanes(samples(s, at, 0, stream=REFERENCE)) + lanes(samples(s, at, 1, stream=REFERENCE))
            left, right = pack(*both[align:align + 4]), pack(*both[align + 1:align + 5])
            across.append(left + (right - left) * x)
        planes.append([floor(a + (b - a) * y + 0.5) for a, b in zip(across, across[1:])])
    chroma_put(s, what, planes, target, some)
    return s


def chroma_fine(what):
    s = Shader()
    xs = s.fetch(UNITS, s.index, "8_8_8_8", 7, 0, swizzle="wzyx") * (1 / 8)
    target, some = flagged(s.fetch(UNITS, s.index, "32", 7, 1).x)
    ys = s.fetch(UNITS, s.index, "8_8_8_8", 7, 2, swizzle="wzyx") * (1 / 8)
    places = s.fetch(UNITS, s.index, "32_32_32_32", 7, 3)
    words, starts = split(places, 4)
    parts = [[], []]
    for k in range(4):
        first, start, x, y = (lanes(v)[k] for v in (words, starts, xs, ys))
        picks = [(equal((0, 1, 2, 3), start + i), equal((4, 5, 6, 7), start + i)) for i in range(3)]
        for plane in (0, 1):
            base = first + PLANES.x if plane else first
            across = []
            for r in range(3):
                at = row_at(base, r)
                a, b = samples(s, at, 0, stream=REFERENCE), samples(s, at, 1, stream=REFERENCE)
                three = dots([(a, p[0]) for p in picks]) + dots([(b, p[1]) for p in picks])
                across.append(three.xyxy + (three.yzyz - three.xyxy) * x)
            parts[plane].append([floor(a + (b - a) * y + 0.5) for a, b in zip(across, across[1:])])
    planes = []
    for plane in (0, 1):
        rows = []
        for r in range(4):
            a, b = parts[plane][r // 2 * 2][r % 2], parts[plane][r // 2 * 2 + 1][r % 2]
            rows.append(pack(a.x, a.y, b.x, b.y))
        planes.append(rows)
    chroma_put(s, what, planes, target, some)
    return s


def shaders():
    """Name and shader; the names end in h264_lists.h's keys."""
    for fine in (0, 1):
        for what in (PLAIN, WEIGHTED, WEIGHTED_AVERAGE) if fine else range(5):
            for key in range(64):
                yield f"luma{fine}_{what << 6 | key}", luma(4 if fine else 8, what, key >> 2 & 3, key >> 4, key & 3)
            for align in range(1 if fine else 4):
                yield f"chroma{fine}_{what << 2 | align}", chroma_fine(what) if fine else chroma(what, align)
