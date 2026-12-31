#!/usr/bin/env python3
"""Generates the probe's shaders: python3 gen_shaders_hevc.py <xsdk checkout> <xsdk/gpu> > shaders.h"""
import multiprocessing, sys
from pathlib import Path
sys.path.insert(0, sys.argv[2]); sys.path.insert(0, str(Path(sys.argv[1]) / "tools"))
import gen_shaders as gs
from gen_shaders import tri, assemble
from compute import C, Literals, Shader, clamp, dots, floor, pack

OUT, PLANES, ROWS = C(0), C(1), 2
UNITS, TAPS, REFERENCE = 0, 1, 2


class Ordered(Shader):

    """Exports ask for their sources in the order given to want() first."""
    def __init__(self):
        super().__init__(); self.wanted = []

    def want(self, v):
        self.wanted.append(v.node)

    def _order(self):
        order, seen = [], set()
        def visit(node):
            if id(node) in seen: return
            seen.add(id(node))
            for v in node.sources: visit(v.node)
            order.append(node)
        for node in self.wanted + self.exports: visit(node)
        return order


def shorts(s, stream, at, offset):
    return s.fetch(stream, at, "16_16_16_16", 1, offset, signed=True, swizzle="yxwz")


def lanes(v):
    return [v.x, v.y, v.z, v.w]


def one(s, first, align, t, fx, fy, ntaps, size, wide):
    """The 14-bit prediction, rows of wide / 4 vectors. t: the taps across and down, vectors of four each."""
    accumulated = {}
    count = size + (ntaps - 1 if fy else 0)
    quads = -(-(1 + wide + (ntaps - 1 if fx else 0)) // 4)
    across, down = t
    for r in range(count):
        at = first + getattr(C(ROWS + r // 4), "xyzw"[r % 4])
        raw = [shorts(s, REFERENCE, at, 2 * q) for q in range(quads)]
        flat = [l for q in raw for l in lanes(q)]
        w = [q + (pack(*(flat[4 * i + 1:4 * i + 5])) - q) * align if 4 * i + 5 <= len(flat)
             else q + (pack(*(flat[4 * i + 1:4 * i + 4])) - q) * align for i, q in enumerate(raw)]
        flat = [l for q in w for l in lanes(q)]
        row = []
        for x in range(0, wide, 4):
            if fx:
                v = None
                for j in range(ntaps):
                    at4 = w[(x + j) // 4] if (x + j) % 4 == 0 else pack(*flat[x + j:x + j + 4])
                    tap = lanes(across[j // 4])[j % 4]
                    v = at4 * tap if v is None else v + at4 * tap
                v = floor(v * 0.25)
            else:
                v = w[x // 4]
            row.append(v)
        for q, v in enumerate(row):
            if not fy:
                accumulated[r, q] = v if fx else v * 16
                s.want(accumulated[r, q])
                continue
            for y in range(max(0, r - ntaps + 1), min(size, r + 1)):
                part = v * lanes(down[(r - y) // 4])[(r - y) % 4]
                accumulated[y, q] = accumulated[y, q] + part if (y, q) in accumulated else part
                s.want(accumulated[y, q])
    if fy:
        for k in accumulated:
            accumulated[k] = floor(accumulated[k] * (1 / 64 if fx else 0.25)); s.want(accumulated[k])
    return accumulated


def motion(chroma, classes, wide):
    """An entry: the first dword read of each reference, the block, and what to filter with: a byte each for across, down
    (rows of TAPS), and the odd sample to start from in the top bit of the first."""
    s = Ordered()
    size, ntaps = (4, 4) if chroma else (8, 8)
    parts = 2 if chroma or wide == 4 else 1
    if parts == 2:
        entry_index = floor(s.index * 0.5); part = s.index - entry_index * 2
    else:
        entry_index, part = s.index, None
    entry = s.fetch(UNITS, entry_index, "32_32_32_32", 4)
    how = s.fetch(UNITS, entry_index, "8_8_8_8", 4, 3, swizzle="wzyx")
    total = None
    for k, c in enumerate(classes):
        fx, fy = c & 1, c >> 1
        first = entry.x if k == 0 else entry.y
        if parts == 2:
            first = first + part * (PLANES.x if chroma else 2)
        packed = how.x if k == 0 else how.z
        align = floor(packed * (1 / 128))
        across = down = None
        if fx: across = [shorts(s, TAPS, (packed - align * 128) * 4, 2 * i) for i in range(ntaps // 4)]
        if fy: down = [shorts(s, TAPS, (how.y if k == 0 else how.w) * 4, 2 * i) for i in range(ntaps // 4)]
        v = one(s, first, align, (across, down), fx, fy, ntaps, size, 4 if chroma else wide)
        if total is None: total = v
        else: total = {n: total[n] + v[n] for n in v}
        for n in total: s.want(total[n])
    shift = 1 / 16 if len(classes) == 1 else 1 / 32
    out = {n: clamp(floor(v * shift + 0.5), 0, 1023) for n, v in total.items()}
    at = entry.z * (8 if chroma else 16) + (PLANES.y if chroma else 0)
    if parts == 2: at = at + part * (4 if chroma else 8)
    for q in range(1 if chroma else wide // 4):
        for y in range(0, size, 4):
            s.export4(at + 8 * q + y, OUT, [out[y + r, q].yxwz for r in range(4)])
    return s


def all_shaders():
    for name, chroma, wide in (("wide", 0, 8), ("narrow", 0, 4), ("chroma", 1, 4)):
        for bi in (0, 1):
            for c in range(16 if bi else 4):
                yield f"{name}{bi}_{c}", motion(chroma, (c & 3, c >> 2) if bi else (c,), wide)


def main():
    literals, programs, missing = Literals(128), [], []
    for name, shader in all_shaders():
        try: p = shader.compile(literals)
        except ValueError as e:
            print(name, e, file=sys.stderr); missing.append(name); programs.append((name, None, 0)); continue
        print(f"{name}: {p.alu} ALU, {p.fetches} fetches, {p.top + 1} registers", file=sys.stderr)
        programs.append((name, p.text, p.top))
    print("#include <stdint.h>\n")
    with multiprocessing.Pool() as pool:
        for (name, _, _), container in zip([p for p in programs if p[1]], pool.imap(assemble, [p for p in programs if p[1]])):
            tri.print_array("sh_" + name, container)
    tri.print_array("sh_pixel", tri.pixel_shader())
    print("static const struct { const uint32_t *words; uint32_t bytes; } sh_code[] = {")
    print("".join(f"\t{{ sh_{n}, sizeof(sh_{n}) }},\n" if t else "\t{ 0, 0 },\n" for n, t, _ in programs) + "};")
    print(f"enum {{ SH_LITERALS = 128, SH_LITERAL_COUNT = {len(literals.rows)}, SH_COUNT = {len(programs)} }};")
    print("static const float sh_literals[SH_LITERAL_COUNT][4] = {")
    print("".join("\t{ " + ", ".join(repr(n) for n in row + [0.0] * (4 - len(row))) + " },\n" for row in literals.rows) + "};")

main()
