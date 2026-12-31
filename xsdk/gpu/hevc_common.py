"""What the stages of hevc_*.py share: the constants the program sets and the picture's layout.

The picture being decoded and the residual lie in blocks of 8x8 luma samples, in rows of blocks: an element is a row of four
samples of 16 bits, a block's left four columns are its elements 0 to 7, the right ones 8 to 15. Chroma follows for the whole
picture, 8 elements a block: four rows of Cb, four of Cr. So one 4x4 cell further right is 8 elements on, in all planes.
"""
from compute import C, at_least, choose, clamp, floor, pack

OUT = C(0)      # the stream written
SIZE = C(1)     # chroma's first element, blocks a row, 8 * blocks a row, 16 * blocks a row
ROWS = 2        # from here on, rows 0 to 15 of a plane read: how many dwords down, four a register
PLANES = C(6)   # of the plane read or written: dwords to the other chroma plane; elements a row, and to the first sample; -
DEPTH = C(7)    # for samples of n bits: the highest, 2^(n - 8), 2^-(n - 8), 2^(n - 1)
SHIFTS = C(8)   # 2^(14 - n), 2^-(20 - n), 2^(20 - n), 2^-(n - 5)
EXTENT = C(9)   # the plane's width and height in samples, blocks an SAO block's side ^ -1, SAO blocks a row
NARROW = C(10)  # the stream written, as elements of two samples

SAMPLES = "16_16_16_16"


def shorts(s, stream, at, offset=0, stride=1, signed=False):
    """Four of 16 bits in their order."""
    return s.fetch(stream, at, SAMPLES, stride, offset, signed=signed, swizzle="yxwz")


def element(s, stream, at, offset=0, signed=False):
    return shorts(s, stream, at, 2 * offset, 2, signed)


def put(s, at, rows, stream=OUT, groups=1):
    s.export4(at, stream, [v.yxwz for v in rows], groups)


def sample(v):
    return clamp(v, 0, DEPTH.x)


def lanes(v):
    return [v.x, v.y, v.z, v.w]


def runs(v):
    """A list of lanes as vectors of four."""
    return [pack(*v[i:i + 4]) for i in range(0, len(v), 4)]


def split(v, by):
    """v / by, a power of two, and what is left."""
    whole = floor(v * (1 / by))
    return whole, v - whole * by


def place(s, stream, index, stride, offset):
    """A dword with an element's number in its low 24 bits: that, and the byte above."""
    low = s.fetch(stream, index, "16_16", stride, offset)
    high = s.fetch(stream, index, "8_8_8_8", stride, offset)
    return low.x + high.z * 65536, high.w
