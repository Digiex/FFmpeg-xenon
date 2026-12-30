#!/usr/bin/env python3
"""Generates mcgpu's shaders: H.264's luma motion compensation (ITU-T H.264, 8.4.2.2.1) as vertex shaders that write to
memory, one for each quarter-pel position and alignment of the source in its 4-byte words, 64 in all.

    python3 gen_shaders.py <xsdk checkout> > shaders.h

A point is a 4x4 block. Its record (stream 0) holds two word indexes: the source's, of the word holding the pixel two up
and two left of the block's first, and the destination's. Records may cover more blocks than one: c1 has how many and how
many across, so a 16x16 partition is one record and 16 points. The pixels come from stream 1, as words of four.

Sums are of whole numbers below 2^24, which floats hold exactly, so the result is the standard's to the bit.
"""
import sys
from pathlib import Path

ROOT = Path(sys.argv[1])
sys.path.insert(0, str(ROOT / "tools"))
import gen_triangle_shaders as tri  # noqa: E402
from gen_triangle_shaders import ce  # noqa: E402
from xasm import textasm  # noqa: E402

# Float constants (mc.c sets them): c0-c3 the export stream for rows 0-3, c4 (1/points, points, 1/across, across) of a
# record, c5 (0, 1, 4 rows, 0), c6-c8 rows 0-11's word offsets, c9 (-5, 20, 1/32, 1/1024), c10 (0, 255, 0.5, 0), c11 the
# position, off the screen; from c12 the six-tap filter's weights, one vector for each word and start (weights()).
TAPS = (1, -5, 20, 20, -5, 1)
WEIGHTS = 12


def weights(word, start):
    """The constant with the taps of a filter that starts at pixel start, for the pixels of word."""
    return WEIGHTS + word * 8 + start


class Shader:
    def __init__(self):
        self.lines, self.count, self.kind, self.top, self.free, self.waiting = [], 0, None, 0, list(range(1, 64)), False

    def reg(self):
        self.free.sort()
        r = self.free.pop(0)
        self.top = max(self.top, r)
        return r

    def drop(self, *registers):
        self.free.extend(registers)

    def put(self, text, kind="alu"):
        limit = 4 if kind == "fetch" else 6
        if kind != self.kind or self.count == limit:
            self.lines.append("exec")
            self.count, self.kind = 0, kind
        if kind == "alu" and self.waiting:
            self.lines.append("serialize")
            self.waiting = False
        self.waiting = self.waiting or kind == "fetch"
        self.lines.append(text)
        self.count += 1

    def alloc(self, what):
        self.lines.append(f"alloc {what}")
        self.kind = None

    def op(self, name, *sources, mask=""):
        r = self.reg()
        self.put(f"{name} r{r}{mask}, " + ", ".join(sources))
        return r


def generate(mx, my, align):
    s = Shader()
    s.alloc("position")
    s.put("max oPos, c11, c11")
    s.alloc("interpolators")
    s.put("max o0, c11, c11")
    s.kind = None

    # The record, then the block within it: r.x across, r.y down.
    t = s.reg()
    s.put(f"mul r{t}.x___, r0.xxxx, c4.xxxx")
    s.put(f"floor r{t}._y__, r{t}.xxxx")
    s.put(f"mad r{t}.__z_, -r{t}.yyyy, c4.yyyy, r0.xxxx")
    s.put(f"mul r{t}.x___, r{t}.zzzz, c4.zzzz")
    s.put(f"floor r{t}.___w, r{t}.xxxx")
    s.put(f"mad r{t}.x___, -r{t}.wwww, c4.wwww, r{t}.zzzz")
    record = s.reg()
    s.put(f"vfetch_full r{record}.xy__, r{t}.y, vf0, DataFormat=FMT_32_32_FLOAT, Stride=2", "fetch")
    s.put(f"mad r{t}.x___, r{t}.wwww, c5.zzzz, r{t}.xxxx")
    s.put(f"add r{record}.xy__, r{record}.xyxy, r{t}.xxxx")
    s.drop(t)

    half_x, half_y = mx == 2, my == 2
    centre = (half_x and my) or (half_y and mx)           # j, and its averages with b, h, m or s
    diagonal = mx & 1 and my & 1                           # b or s with h or m
    need_vertical = bool(my) and not (half_x and False)    # raw sums down the columns
    raw_b = (mx and not my) or (half_x and my & 1) or diagonal
    b_row = 1 if my == 3 else 0                            # s is b one row down
    h_column = 1 if mx == 3 else 0                         # m is h one column right

    # Which pixels, counted from the first word: across, a filter starts at align; without one, the block at align + 2.
    first, last = (align, align + 8) if (centre or raw_b) else (align + 2, align + 5)
    if my and (diagonal or not mx):
        first, last = min(first, align + 2 + h_column), max(last, align + 5 + h_column)
    words = range(first // 4, last // 4 + 1)
    vertical_words = (words if centre else range((align + 2 + h_column) // 4, (align + 5 + h_column) // 4 + 1)) if my else ()
    rows_all = range(0, 9) if my else range(2, 6)
    raw_rows = range(2 + b_row, 6 + b_row)

    index = {}
    for v in range(rows_all[0] // 4, rows_all[-1] // 4 + 1):
        index[v] = s.op("add", f"r{record}.xxxx", f"c{6 + v}")
    p = {}
    for row in rows_all:
        for word in words:
            if not (word in vertical_words or row in raw_rows):
                continue
            p[row, word] = s.reg()
            s.put(f"vfetch_full r{p[row, word]}.wzyx, r{index[row // 4]}.{'xyzw'[row % 4]}, vf1, DataFormat=FMT_8_8_8_8, "
                  f"NumFormat=integer, Stride=1, Offset={word}", "fetch")
    s.drop(*index.values())

    def line(source, start):
        """The four pixels from start on, of a row whose words source gives."""
        word, shift = divmod(start, 4)
        if not shift:
            return source[word], False
        r = s.reg()
        for lanes, w in ((range(4 - shift), word), (range(4 - shift, 4), word + 1)):
            mask = "".join("xyzw"[i] if i in lanes else "_" for i in range(4))
            swizzle = "".join("xyzw"[(i + shift) % 4] for i in range(4))
            s.put(f"max r{r}.{mask}, r{source[w]}.{swizzle}, r{source[w]}.{swizzle}")
        return r, True

    def across(source):
        """The six-tap sums of the row's four pixels."""
        parts = {}
        for i in range(4):
            for n, word in enumerate(range((align + i) // 4, (align + i + 5) // 4 + 1)):
                r = parts.setdefault(n, None)
                if r is None:
                    r = parts[n] = s.reg()
                mask = "".join("xyzw"[k] if k == i else "_" for k in range(4))
                s.put(f"dp4 r{r}.{mask}, r{source[word]}, c{weights(word, align + i)}")
        total = parts[0]
        s.put(f"add r{total}, r{total}, r{parts[1]}")
        if 2 in parts:  # only the pixel whose filter starts at a word's last has a third
            i = next(i for i in range(4) if (align + i) % 4 == 3)
            mask = "".join("xyzw"[k] if k == i else "_" for k in range(4))
            s.put(f"add r{total}.{mask}, r{total}, r{parts[2]}")
            s.drop(parts[2])
        s.drop(parts[1])
        return total

    def rounded(r, shift):
        """The sum r as a pixel: rounded, shifted and clipped, in place."""
        s.put(f"mad r{r}, r{r}, c9.{shift}, c10.zzzz")
        s.put(f"floor r{r}, r{r}")
        s.put(f"max r{r}, r{r}, c10.xxxx")
        s.put(f"min r{r}, r{r}, c10.yyyy")
        return r

    out = []
    for y in range(4):
        down = {}
        for word in vertical_words:
            t = s.op("add", f"r{p[y, word]}", f"r{p[y + 5, word]}")
            u = s.op("add", f"r{p[y + 1, word]}", f"r{p[y + 4, word]}")
            s.put(f"mad r{t}, r{u}, c9.xxxx, r{t}")
            s.put(f"add r{u}, r{p[y + 2, word]}, r{p[y + 3, word]}")
            s.put(f"mad r{t}, r{u}, c9.yyyy, r{t}")
            s.drop(u)
            down[word] = t
        raw = {word: p.get((y + 2, word)) for word in words}
        below = {word: p.get((y + 2 + b_row, word)) for word in words}
        values = []
        if centre:
            values.append(rounded(across(down), "wwww"))
        if raw_b:
            values.append(rounded(across(below), "zzzz"))
        if my and (diagonal or not mx or (half_y and mx & 1)):
            r, own = line(down, align + 2 + h_column)
            if not own:  # rounded in a register of its own: a word's sums are this row's alone, so in place is fine
                down = {w: d for w, d in down.items() if d != r}
            values.append(rounded(r, "zzzz"))
        if not values or (not mx and my & 1) or (not my and mx & 1):
            # The whole pixel: alone, or averaged with b or h; one right or one down of it for 3.
            source = raw if not (my == 3 and not mx) else {word: p.get((y + 3, word)) for word in words}
            r, own = line(source, align + 2 + (h_column if not my else 0))
            if not own:
                r = s.op("max", f"r{r}", f"r{r}")
            values.append(r)
        s.drop(*down.values())
        if len(values) == 2:
            s.put(f"add r{values[0]}, r{values[0]}, r{values[1]}")
            s.put(f"mad r{values[0]}, r{values[0]}, c10.zzzz, c10.zzzz")
            s.put(f"floor r{values[0]}, r{values[0]}")
            s.drop(values[1])
        assert len(values) in (1, 2), (mx, my)
        out.append(values[0])
        for word in words:  # rows no later output reads
            if (y, word) in p:
                s.drop(p.pop((y, word)))
    for y, r in enumerate(out):
        s.alloc("export = 1")
        s.put(f"mad eA, r{record}.yyyy, c5.xyxx, c{y}")
        s.put(f"max eM0, r{r}.wzyx, r{r}.wzyx")
        s.kind = None
    last = max(i for i, l in enumerate(s.lines) if l == "exec")
    s.lines[last] = "exece"
    code = textasm.assemble_text("\n".join(s.lines), "vertex")
    alu = sum(1 for l in s.lines if not l.startswith(("exec", "alloc", "serialize", "vfetch")))
    fetches = sum(1 for l in s.lines if l.startswith("vfetch"))
    print(f"{mx},{my} align {align}: {alu} ALU, {fetches} fetches, {s.top + 1} registers", file=sys.stderr)
    return ce.build_container("vertex", code, constants=[],
        program_control=tri.program_control(vs_num_reg=s.top, vs_resource=1), context_misc=0,
        interpolators=[ce.Interpolator(tri.EXPORT_INTERPOLATOR_0, ce.USAGE_COLOR, 0)], vertex_elements=[],
        creator="xsdk")


print("// Generated by gen_shaders.py.\n#include <stdint.h>\n")
names = []
for my in range(4):
    for mx in range(4):
        for align in range(4):
            name = f"mc_{mx}{my}_{align}"
            blob = generate(mx, my, align)
            tri.print_array(name, blob)
            names.append((name, len(blob)))
tri.print_array("mc_pixel", tri.pixel_shader())
print("\nstatic const struct { const uint32_t *words; uint32_t bytes; } mc_shaders[16][4] = {")
for i in range(0, 64, 4):
    print("\t{ " + ", ".join(f"{{ {n}, {b} }}" for n, b in names[i:i + 4]) + " },")
print("};\n")
print("// The six-tap filter's weights for the 3 words, by the pixel it starts at.")
print(f"enum {{ MC_WEIGHTS = {WEIGHTS} }};\nstatic const float mc_weights[24][4] = {{")
for word in range(3):
    for start in range(8):
        print("\t{ " + ", ".join(str(TAPS[4 * word + i - start]) if 0 <= 4 * word + i - start < 6 else "0"
            for i in range(4)) + " },")
print("};")
