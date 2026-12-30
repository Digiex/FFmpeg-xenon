"""What the stages of h264_*.py share: the constants the program sets, the picture's layout and the last steps of a
prediction.

The picture being decoded lies in the order of its blocks, not in rows: a macroblock has 64 elements of luma, 16 for each
8x8 block, whose 4x4 blocks come top left, bottom left, top right, bottom right, four rows each; an element is a row of
four samples. Chroma follows for the whole picture, 32 elements a macroblock: for each quarter four rows of Cb, then four
of Cr. The residual has the same order, so a place in one is the same in the other. One macroblock more, at the end of
each, takes what is written for neighbours that don't exist.
"""
from compute import C, at_least, choose, clamp, floor, fract, pack

OUT = C(0)      # the stream written
SIZE = C(1)     # chroma's first element, macroblocks a row, macroblocks, 0
ROWS = 2        # from here on, rows 0 to 15 of a plane read: how many words down, four a register
PLANES = C(6)   # the other plane's first word, words a row, of the place shaders: words before the picture's first

UNITS, CELLS, RESIDUAL, PICTURE, WEIGHT_OF, WEIGHTS = range(6)  # the streams
REFERENCE = CELLS
SOME = 1 << 20  # h264_lists.h's JX_SOME


def samples(s, at, offset=0, stride=1, stream=PICTURE):
    """Four samples in their order."""
    return s.fetch(stream, at, "8_8_8_8", stride, offset, swizzle="wzyx")


def residual(s, at, offset=0):
    return s.fetch(RESIDUAL, at, "16_16_16_16", 2, 2 * offset, signed=True, swizzle="yxwz")


def put(s, at, rows):
    s.export4(at, OUT, [v.wzyx for v in rows])


def sample(v):
    return clamp(v, 0, 255)


def split(v, by):
    """v / by and what is left."""
    whole = floor(v * (1 / by)) if by & (by - 1) == 0 else floor((v + 0.5) * (1 / by))
    return whole, v - whole * by


def bits(v, first=0):
    """Four bits of a whole number, from its bit first on."""
    return at_least(fract(v.xxxx * tuple(0.5 ** (first + i + 1) for i in range(4))), 0.5)


def flagged(target):
    """A target without JX_SOME, and whether it had it."""
    some = at_least(target, SOME)
    return target - some * SOME, some


def half(v, which):
    """One of the two u16 of a dword fetched as 16_16, in memory's order."""
    return choose(which, v.x, v.y).x


def lanes(v):
    return [v.x, v.y, v.z, v.w]


def columns(rows):
    return [pack(*(getattr(r, lane) for r in rows)) for lane in "xyzw"]
