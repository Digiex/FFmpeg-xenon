"""HEVC's prediction from other pictures (H.265, 8.5.3.3), on the graphics chip. A kind is which of a reference's two filters are
needed, bit 0 across and bit 1 down, so there are 4 for one reference and 16 for two; the taps come from a table.

Entries, in dwords, made by hevc_lists.h. How: a byte each, from the highest, for the first reference's filter across, a row
of TAPS and 128 if it starts at a dword's second sample, its filter down, and the same for the second reference.
    luma, chroma   the first dword read of each reference | block | how; 8x8 luma samples
    weighted       the same | the rows of WEIGHTS, the first reference's in the low half
    small          the same for 4x4 luma samples or 2x2 of each chroma plane; the place written instead of the block, an element
                   or, for chroma, one of two samples. Always both filters, as that gives the same as fewer.
Luma has a point an entry, or two of 4x8 samples; chroma two, Cb and Cr.

Weights, 8 floats a row: a factor and what is added for luma, Cb and Cr; for one reference, half's rounding with it. For two the
mean is taken. So whoever has no weights has one row, 2^-(14 - bits) and 0.5.
"""
from compute import C, Shader, choose, floor, pack
from hevc_common import DEPTH, NARROW, PLANES, ROWS, SHIFTS, SIZE, lanes, put, sample, shorts, split

UNITS, TAPS, REFERENCE, WEIGHTS = range(4)


def one(s, first, align, across, down, ntaps, wide, high):
    """The 14-bit prediction, rows of vectors, of a block that begins at dword `first`, a sample later if align."""
    sums = {}
    count = high + (ntaps - 1 if down else 0)
    quads = -(-(1 + wide + (ntaps - 1 if across else 0)) // 4)
    for r in range(count):
        at = first + getattr(C(ROWS + r // 4), "xyzw"[r % 4])
        raw = [shorts(s, REFERENCE, at, 2 * q) for q in range(quads)]
        flat = [l for q in raw for l in lanes(q)]
        moved = [q + (pack(*flat[4 * i + 1:4 * i + 5]) - q) * align for i, q in enumerate(raw)]
        flat = [l for q in moved for l in lanes(q)]
        for q in range((wide + 3) // 4):
            if across:
                v = None
                for j in range(ntaps):
                    from_here = moved[q + j // 4] if j % 4 == 0 else pack(*flat[4 * q + j:4 * q + j + min(4, wide)])
                    tap = lanes(across[j // 4])[j % 4]
                    v = from_here * tap if v is None else v + from_here * tap
                v = floor(v * DEPTH.zzzz)
            else:
                v = moved[q]
            if not down:
                sums[r, q] = v if across else v * SHIFTS.xxxx
                s.want(sums[r, q])
                continue
            for y in range(max(0, r - ntaps + 1), min(high, r + 1)):
                part = v * lanes(down[(r - y) // 4])[(r - y) % 4]
                sums[y, q] = sums[y, q] + part if (y, q) in sums else part
                s.want(sums[y, q])
    if down:
        for k in sums:
            sums[k] = floor(sums[k] * (1 / 64 if across else DEPTH.zzzz))
            s.want(sums[k])
    return sums


def predictions(s, classes, entry, how, second, ntaps, wide, high):
    """Both references', second: dwords from an entry's first point to its second."""
    out = []
    for k, c in enumerate(classes):
        first = entry.x if k == 0 else entry.y
        if second is not None:
            first = first + second
        packed, vertical = (how.x, how.y) if k == 0 else (how.z, how.w)
        align = floor(packed * (1 / 128))
        across = down = None
        if c & 1:
            across = [shorts(s, TAPS, (packed - align * 128) * 4, 2 * i, signed=True) for i in range(ntaps // 4)]
        if c & 2:
            down = [shorts(s, TAPS, vertical * 4, 2 * i, signed=True) for i in range(ntaps // 4)]
        out.append(one(s, first, align, across, down, ntaps, wide, high))
    return out


def together(s, parts, weights):
    """The samples of one or two predictions; weights: a factor and what is added, for each."""
    if weights is None:
        total = parts[0] if len(parts) == 1 else {n: parts[0][n] + parts[1][n] for n in parts[0]}
        return {n: sample(floor(v * (OVER.xxxx if len(parts) == 1 else OVER.yyyy) + 0.5)) for n, v in total.items()}
    out = {}
    for n in parts[0]:
        v = parts[0][n] * weights[0][0].xxxx + weights[0][1].xxxx
        if len(parts) == 2:
            v = (v + parts[1][n] * weights[1][0].xxxx + weights[1][1].xxxx) * 0.5
        out[n] = sample(floor(v))
    return out


OVER = C(11)    # 2^-(14 - n), 2^-(15 - n)


def weights_of(s, entry_index, count, plane):
    """plane: None for luma, else 0 for Cb, 1 for Cr."""
    rows = s.fetch(UNITS, entry_index, "16_16", 5, 4)
    out = []
    for k in range(count):
        row = rows.x if k == 0 else rows.y
        if plane is None:
            v = s.fetch(WEIGHTS, row, "32_32_FLOAT", 8)
        else:
            both = s.fetch(WEIGHTS, row, "32_32_32_32_FLOAT", 8, 2)
            v = choose(plane.xxxx, both.zwzw, both)
        out.append((v.x, v.y))
    return out


def motion(chroma, classes, wide, weighted):
    s = Shader()
    stride = 5 if weighted else 4
    two_points = chroma or wide == 4
    entry_index, part = split(s.index, 2) if two_points else (s.index, None)
    entry = s.fetch(UNITS, entry_index, "32_32_32_32", stride)
    how = s.fetch(UNITS, entry_index, "8_8_8_8", stride, 3, swizzle="wzyx")
    size, ntaps = (4, 4) if chroma else (8, 8)
    weights = weights_of(s, entry_index, len(classes), part if chroma else None) if weighted else None
    second = None if not two_points else part * (PLANES.x if chroma else 2)
    out = together(s, predictions(s, classes, entry, how, second, ntaps, wide, size), weights)
    at = entry.z * (8 if chroma else 16)
    if chroma:
        at = at + SIZE.x + part * 4
    elif two_points:
        at = at + part * 8
    for q in range(wide // 4):
        for y in range(0, size, 4):
            put(s, at + 8 * q + y, [out[y + r, q] for r in range(4)])
    return s


def small(chroma, references):
    s = Shader()
    entry_index, part = split(s.index, 2) if chroma else (s.index, None)
    entry = s.fetch(UNITS, entry_index, "32_32_32_32", 5)
    how = s.fetch(UNITS, entry_index, "8_8_8_8", 5, 3, swizzle="wzyx")
    weights = weights_of(s, entry_index, references, part)
    second = part * PLANES.x if chroma else None
    side, ntaps = (2, 4) if chroma else (4, 8)
    out = together(s, predictions(s, [3] * references, entry, how, second, ntaps, side, side), weights)
    if chroma:
        for y in range(2):
            s.export4(entry.z + part * 8 + 2 * y, NARROW, [out[y, 0].yxwz])
    else:
        put(s, entry.z, [out[y, 0] for y in range(4)])
    return s


def shaders():
    """In the order of hevc_lists.h's kinds: luma's 20, chroma's 20, the same with weights, and the small ones."""
    for weighted in (0, 1):
        end = "_w" if weighted else ""
        for chroma in (0, 1):
            for k in range(20):
                classes = (k,) if k < 4 else ((k - 4) & 3, (k - 4) >> 2)
                yield f"{'chroma' if chroma else 'luma'}{k}{end}", motion(chroma, classes, 4 if chroma or k >= 4 else 8, weighted)
    for chroma in (0, 1):
        for references in (1, 2):
            yield f"small_{'chroma' if chroma else 'luma'}{references}", small(chroma, references)
