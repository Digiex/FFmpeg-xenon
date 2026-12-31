"""HEVC's residual from scaled coefficients, on the graphics chip: the inverse transforms (H.265, 8.6.4).

Blocks of 4x4 and 8x8 take one shader. Larger ones take two, columns and then rows, and what is between lies where the block's
residual will: a column's shader writes four columns, whole, and the rows' reads them and writes four rows.

A sum of 32 products doesn't fit a float: coefficients go to 2^15, the matrix to 90. Four products do, so sums of more are kept
in two parts, what is above the shift that follows and what is below.

The last shader of a block writes the residual, for intra prediction to add, or, _add, adds it to the picture, predicted before.

Entries, in dwords, made by hevc_lists.h. A place: an element's number, 1 << 24 for chroma.
    t4, t8     first cell | place
    column     first cell | place of the block's top row there
    row        place of the four rows' left end
    dc4, dc8   the value + 32768 | place; 4x4 of any plane, 8x8 of luma
"""
from compute import Shader, choose, clamp, floor, transpose
from hevc_common import SHIFTS, SIZE, element, place, put, sample, shorts

UNITS, CELLS, RESIDUAL, PICTURE = range(4)

COSINES = [64, 90, 90, 90, 89, 88, 87, 85, 83, 82, 80, 78, 75, 73, 70, 67, 64, 61, 57, 54, 50, 46, 43, 38, 36, 31, 25, 22, 18,
    13, 9, 4, 0]
SINES = ((29, 55, 74, 84), (74, 74, 0, -74), (84, -29, -74, 55), (55, -84, 74, -29))


def basis(size, k, i):
    m = k * (32 // size) * (2 * i + 1) % 128
    m = 128 - m if m > 64 else m
    return -COSINES[64 - m] if m > 32 else COSINES[m]


class First:
    """The first stage's shift, 7."""
    ONE, OVER = 128, 1 / 128


class Second:
    ONE, OVER = SHIFTS.zzzz, SHIFTS.yyyy


def shifted(total, by):
    """A sum of at most four products, rounded and shifted."""
    return clamp(floor(total * by.OVER + 0.5), -32768, 32767)


def inverse(s, v, size, wanted, by):
    """Rows `wanted` of the inverse transform of v, its first rows; they come as a dict. Rows i and size - 1 - i differ in the
    sign of the odd half alone."""
    def split(which, i):
        """The sum of the products in two parts: whole * by.ONE + rest."""
        whole = rest = None
        for at in range(0, len(which), 4):
            total = None
            for k in which[at:at + 4]:
                total = v[k] * basis(size, k, i) if total is None else total + v[k] * basis(size, k, i)
            up = floor(total * by.OVER)
            low = total - up * by.ONE
            whole, rest = (up, low) if whole is None else (whole + up, rest + low)
            s.want(whole)
            s.want(rest)
        return whole, rest
    out = {}
    for i in wanted:
        if i in out:
            continue
        other = size - 1 - i
        if len(v) <= 4:
            even = v[0] * basis(size, 0, i) + v[2] * basis(size, 2, i)
            odd = v[1] * basis(size, 1, i) + v[3] * basis(size, 3, i)
            out[i], out[other] = shifted(even + odd, by), shifted(even - odd, by)
            continue
        even, odd = split(range(0, len(v), 2), i), split(range(1, len(v), 2), i)
        for row, sign in ((i, 1), (other, -1)):
            whole, rest = (even[n] + odd[n] if sign > 0 else even[n] - odd[n] for n in (0, 1))
            out[row] = clamp(whole + floor(rest * by.OVER + 0.5), -32768, 32767)
            s.want(out[row])
    return out


def sines(v, by):
    out = []
    for i in range(4):
        total = v[0] * SINES[0][i]
        for k in (1, 2, 3):
            total = total + v[k] * SINES[k][i]
        out.append(shifted(total, by))
    return out


def finish(s, at, rows, add):
    """The last shader's export of a 4x4 cell."""
    if add:
        rows = [sample(v + element(s, PICTURE, at, r)) for r, v in enumerate(rows)]
    put(s, at, rows)


def cell(s, at, number=0):
    return [shorts(s, CELLS, at, 8 * number + 2 * r, 8, signed=True) for r in range(4)]


def t4(kind, add):
    s = Shader()
    first = s.fetch(UNITS, s.index, "32", 2)
    at, _ = place(s, UNITS, s.index, 2, 1)
    v = cell(s, first.x)
    if kind == "skip":
        rows = [floor(r * 128 * SHIFTS.yyyy + 0.5) for r in v]
    else:
        def one(v, by):
            if kind == "dst":
                return sines(v, by)
            out = inverse(s, v, 4, range(4), by)
            return [out[i] for i in range(4)]
        rows = transpose(*one(transpose(*one(v, First)), Second))
    finish(s, at, rows, add)
    return s


def t8(cells, add):
    s = Shader()
    first = s.fetch(UNITS, s.index, "32", 2)
    at, chroma = place(s, UNITS, s.index, 2, 1)
    below = choose(chroma, SIZE.z, 4).x
    middle = []
    for column in range(2 if cells == 4 else 1):
        v = [r for row in range(2 if cells == 4 else 1) for r in cell(s, first.x, 2 * column + row)]
        middle.append(inverse(s, v, 8, range(8), First))
    rows = []
    for half in (0, 1):
        v = [c for m in middle for c in transpose(*(m[4 * half + r] for r in range(4)))]
        out = inverse(s, v, 8, range(8), Second)
        rows.append([transpose(*(out[4 * x + i] for i in range(4))) for x in (0, 1)])
    for x in (0, 1):
        for half in (0, 1):
            finish(s, at + x * 8 + (below if half else 0), rows[half][x], add)
    return s


def column(size, count):
    """count: cells from the top on."""
    s = Shader()
    first = s.fetch(UNITS, s.index, "32", 2)
    at, chroma = place(s, UNITS, s.index, 2, 1)
    v = [r for i in range(count) for r in cell(s, first.x, i)]
    odd = choose(chroma, SIZE.z, 4).x
    for g in range(size // 8):
        out = inverse(s, v, size, range(4 * g, 4 * g + 4), First)
        for group in (g, size // 4 - 1 - g):
            where = at + SIZE.w * (group // 2)
            put(s, where + odd if group % 2 else where, [out[4 * group + i] for i in range(4)])
    return s


def row(size, count, add):
    """count: how many of its columns of cells have something."""
    s = Shader()
    at, _ = place(s, UNITS, s.index, 1, 0)
    v = [c for q in range(count) for c in transpose(*(element(s, RESIDUAL, at, 8 * q + r, signed=True) for r in range(4)))]
    for g in range(size // 8):
        out = inverse(s, v, size, range(4 * g, 4 * g + 4), Second)
        for group in (g, size // 4 - 1 - g):
            finish(s, at + 8 * group, transpose(*(out[4 * group + i] for i in range(4))), add)
    return s


def dc(cells, add):
    s = Shader()
    v = (s.fetch(UNITS, s.index, "32", 2).x - 32768).xxxx
    at, _ = place(s, UNITS, s.index, 2, 1)
    for i in range(cells):
        finish(s, at + 4 * i, [v] * 4, add)
    return s


def shaders():
    for size in (16, 32):
        for count in (1, 2, 4, 8)[:3 if size == 16 else 4]:
            yield f"column{size}_{count}", column(size, count)
    for add in (0, 1):
        end = "_add" if add else ""
        for kind in ("dct", "dst", "skip"):
            yield f"t4{kind}{end}", t4(kind, add)
        for cells in (1, 4):
            yield f"t8_{cells}{end}", t8(cells, add)
        for size in (16, 32):
            for count in (1, 2, 4, 8)[:3 if size == 16 else 4]:
                yield f"row{size}_{count}{end}", row(size, count, add)
        yield "dc4" + end, dc(1, add)
        yield "dc8" + end, dc(4, add)
