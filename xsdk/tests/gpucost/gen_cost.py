#!/usr/bin/env python3
"""Generates cost_shaders.h: vertex shaders that differ in one thing each, to find what a vertex costs on the GPU.

    python3 gen_cost.py <xsdk checkout> > cost_shaders.h
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "gpu"))
from gen_shaders import Assembler, LITERALS, assemble, tri  # noqa: E402
from compute import C, Literals, Shader, floor, fract  # noqa: E402

OUT = C(0)
WORDS = 1 << 18     # of the memory read


def place(s, group, spread):
    """The first dword of a group of eight: one after another, or all over the memory."""
    if not spread:
        return s.index * 8 + 8 * group
    return floor(fract(s.index * 0.6180339 + 0.3819 * group + 0.01) * (WORDS / 8 - 1)) * 8


def finish(s, values, writes):
    while len(values) > 4:
        values = [a + b for a, b in zip(values[::2], values[1::2] + ([0] if len(values) % 2 else []))]
    for w in range(writes):
        s.export4(s.index * 4 * writes + 4 * w, OUT, [fract(v * (1 / 256)) * 256 for v in values], groups=1)
    return s


def arithmetic(count, live, writes=1):
    s = Shader()
    v = [s.index.xxxx * (0.25, 0.5, 0.125, 1) + k for k in range(live)]
    for n in range(count):
        v[n % live] = v[n % live] * 0.5 + v[(n + 1) % live]
    return finish(s, v, writes)


def reads(count, together, spread, layout="8_8_8_8", size=1):
    s = Shader()
    s.TOGETHER = 8 if together else 1
    v, at = [], {}
    for n in range(count):
        group = n * size // 8
        if group not in at:
            at[group] = place(s, group, spread)
        v.append(s.fetch(1, at[group], layout, 1, n * size % 8))
    total = v[:4]
    for n in range(4, count):
        total[n % 4] = total[n % 4] + v[n]
    return finish(s, total, 1)


def words(block=6, together=8, layout="8_8_8_8", backwards=False):
    """Copies eight dwords."""
    s = Shader()
    s.FETCHES, s.TOGETHER = block, together
    at = s.index * 8
    order = range(7, -1, -1) if backwards else range(8)
    v = {n: s.fetch(1, at, layout, 1, n) for n in order}
    for half in (0, 4):
        s.export4(at + half, OUT, [v[half + k] for k in range(4)])
    return s


SOURCE, CONSTANT, COUNT, SWIZZLE, ONE = 0x7E0, 0x07F00000, 0x38000000, 0xC0000000, 1 << 19
ENCODINGS = [  # name, what the mini fetches keep, and of the shader
    ("each alone", {}, dict(together=1)),
    ("nothing kept", {}, {}),
    ("nothing kept, bit 19 off", dict(CLEAR=ONE), {}),
    ("all kept", dict(KEEP=SOURCE | CONSTANT | COUNT | SWIZZLE, KEEP_STRIDE=True), {}),
    ("all kept, bit 19 off", dict(KEEP=SOURCE | CONSTANT | COUNT | SWIZZLE, KEEP_STRIDE=True, CLEAR=ONE), {}),
    ("source and constant kept", dict(KEEP=SOURCE | SWIZZLE | CONSTANT), {}),
    ("constant kept", dict(KEEP=CONSTANT), {}),
    ("source kept", dict(KEEP=SOURCE | SWIZZLE), {}),
    ("stride kept", dict(KEEP_STRIDE=True), {}),
    ("prefetch 8", dict(PREFETCH=7), {}),
    ("prefetch 8, all kept", dict(PREFETCH=7, KEEP=SOURCE | CONSTANT | COUNT | SWIZZLE, KEEP_STRIDE=True), {}),
    ("prefetch 1", dict(PREFETCH=0), {}),
    ("fours", {}, dict(block=4)),
    ("fours, all kept", dict(KEEP=SOURCE | CONSTANT | COUNT | SWIZZLE, KEEP_STRIDE=True), dict(block=4)),
    ("pairs", {}, dict(together=2)),
]


def strided(s, lines):
    """One of 32768 lines of 32 bytes a vertex, each once, so many lines apart."""
    at = s.index * lines
    turn = floor(at * (1 / 32768))
    return at - turn * 32768 + turn


def read_line(lines):
    s = Shader()
    at = strided(s, lines) * 8
    v = [s.fetch(1, at, "8_8_8_8", 1, n) for n in range(8)]
    return finish(s, [v[n] + v[n + 4] for n in range(4)], 1)


def write_line(lines, vectors):
    s = Shader()
    at = strided(s, lines) * 8
    for n in range(vectors):
        s.export4(at + 4 * n, OUT, [s.index.xxxx * 0.25] * 4)
    return s


STRIDES = (1, 8, 64, 128, 512, 1024)


def shaders():
    for name, _, shape in ENCODINGS:
        yield name, words(**shape)
    for count, live in ((16, 4), (128, 4), (512, 4), (128, 16), (512, 16), (512, 28), (512, 44), (512, 56)):
        yield f"alu {count}, {live} registers", arithmetic(count, live)
    for writes in (2, 4, 8):
        yield f"alu 16, {writes} exports", arithmetic(16, 4, writes)
    for spread in (0, 1):
        for count in (8, 32, 64):
            for together in (0, 1):
                yield f"{count} words, {'far' if spread else 'near'}, {'together' if together else 'alone'}", reads(count, together, spread)
    for lines in STRIDES:
        yield f"a line read, {lines * 32} bytes apart", read_line(lines)
    for lines in STRIDES:
        yield f"half a line written, {lines * 32} bytes apart", write_line(lines, 1)
    for lines in STRIDES:
        yield f"a line written, {lines * 32} bytes apart", write_line(lines, 2)
    yield "8 of 2 words, far, alone", reads(8, 0, 1, "16_16_16_16", 2)
    yield "8 of 2 words, far, together", reads(8, 1, 1, "16_16_16_16", 2)


def main():
    literals, programs = Literals(LITERALS), []
    for name, shader in shaders():
        program = shader.compile(literals)
        programs.append((name, program))
    print("// Generated by gen_cost.py.\n#include <stdint.h>\n")
    for i, (name, program) in enumerate(programs):
        encoding = dict(KEEP=0, KEEP_STRIDE=False, CLEAR=0, PREFETCH=None)
        if i < len(ENCODINGS):
            encoding.update(ENCODINGS[i][1])
        for key, value in encoding.items():
            setattr(Assembler, key, value)
        tri.print_array(f"sh_{i}", assemble((name, program.text, program.top)))
    tri.print_array("sh_pixel", tri.pixel_shader())
    print(f"enum {{ ENCODINGS = {len(ENCODINGS)}, SH_COUNT = {len(programs)}, SH_LITERALS = {LITERALS}, SH_LITERAL_COUNT = {len(literals.rows)} }};")
    print("static const struct { const char *name; const uint32_t *words; uint32_t bytes; int alu, fetches, registers, writes; } sh_code[] = {")
    for i, (name, p) in enumerate(programs):
        print(f'\t{{ "{name}", sh_{i}, sizeof(sh_{i}), {p.alu}, {p.fetches}, {p.top + 1}, {p.text.count("alloc export")} }},')
    print("};\nstatic const float sh_literals[SH_LITERAL_COUNT][4] = {")
    print("".join("\t{ " + ", ".join(repr(float(n)) for n in row + [0.0] * (4 - len(row))) + " },\n" for row in literals.rows) + "};")


if __name__ == "__main__":
    main()
