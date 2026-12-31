"""A small compiler for shaders that compute: vertex shaders that read memory by address and write it (memory export),
with nothing drawn. A shader is written as Python that works on vectors of four floats; this turns it into the text
xsdk's assembler takes, with registers allocated, fetches grouped and unused lanes left out.

    s = Shader()
    entry = s.fetch(0, s.index, "32_32", stride=2)       # stream 0's dwords 2 * index and the one after
    s.export4(entry.y * 4, C(0), [a, b, c, d])           # four elements from entry.y * 4 on, through the stream in c0
    program = s.compile()

Whole numbers below 2^24 are exact. Literals are gathered in Literals, one table for all of a library's shaders, which
the program sets once from c(Literals.first) on.
"""
import math
import re

LANES = "xyzw"


class Value:
    """Four lanes of a node's result, or of a constant register, each from any lane of it."""

    def __init__(self, node, swizzle=(0, 1, 2, 3), negate=False):
        self.node, self.swizzle, self.negate = node, tuple(swizzle), negate

    def __getattr__(self, name):
        if name.startswith("_") or not name or any(c not in LANES for c in name):
            raise AttributeError(name)
        picked = [self.swizzle[LANES.index(c)] for c in name]
        return Value(self.node, (picked * 4)[:4] if len(picked) in (1, 2, 4) else picked + picked[-1:], self.negate)

    def __neg__(self):
        return Value(self.node, self.swizzle, not self.negate)

    def __add__(self, other):
        return op("add", self, other)

    __radd__ = __add__

    def __sub__(self, other):
        return op("add", self, -as_value(other))

    def __rsub__(self, other):
        return op("add", other, -self)

    def __mul__(self, other):
        return op("mul", self, other)

    __rmul__ = __mul__


class Node:
    def __init__(self, name, sources, **more):
        self.name, self.sources, self.more = name, list(sources), more


def as_value(v):
    if isinstance(v, Value):
        return v
    if isinstance(v, (int, float)):
        v = (v,) * 4
    return Value(Node("literal", (), numbers=tuple(float(n) for n in v)))


def op(name, *sources):
    return Value(Node(name, [as_value(v) for v in sources]))


def C(register):
    """A constant register the program sets."""
    return Value(Node("constant", (), register=register))


def floor(v):
    return op("floor", v)


def fract(v):
    return op("frc", v)


def low(a, b):
    return op("min", a, b)


def high(a, b):
    return op("max", a, b)


def clamp(v, a, b):
    return low(high(v, a), b)


def absolute(v):
    return high(v, -v)


def dot(a, b):
    return op("dp4", a, b).x


def at_least(a, b):
    """1 in the lanes where a >= b, else 0."""
    return op("sge", a, b)


def above(a, b):
    return op("sgt", a, b)


def equal(a, b):
    return op("seq", a, b)


def choose(test, a, b):
    """a in the lanes where test > 0, else b."""
    return op("cndgt", test, a, b)


def pack(*lanes):
    """The x lanes of up to four values as one vector."""
    lanes = [as_value(v) for v in lanes]
    lanes += [lanes[-1]] * (4 - len(lanes))
    return Value(Node("pack", lanes))


def dots(pairs):
    """Up to four dot products as one vector; a pair is a value and what to weigh its lanes with. None: 0."""
    pairs = [p or (0, 0) for p in pairs]
    pairs += [pairs[-1]] * (4 - len(pairs))
    return Value(Node("dots", [as_value(v) for pair in pairs for v in pair]))


def transpose(a, b, c, d):
    return [pack(*(getattr(v, lane) for v in (a, b, c, d))) for lane in LANES]


class Literals:
    """The literals of every shader compiled with it, from constant register first on."""

    def __init__(self, first, limit=256):
        self.first, self.limit, self.rows = first, limit, []

    def find(self, numbers):
        """A register and swizzle that hold the numbers; None stands for a lane nobody reads."""
        wanted = {n for n in numbers if n is not None}
        for i, row in enumerate(self.rows):
            if len(set(row) | wanted) <= 4:
                row += [n for n in sorted(wanted) if n not in row]
                break
        else:
            i, row = len(self.rows), sorted(wanted)
            self.rows.append(row)
            if self.first + i >= self.limit:
                raise ValueError("too many literals")
        return self.first + i, [0 if n is None else row.index(n) for n in numbers]


class Shader:
    REGISTERS = 64
    # Fetches from one address within so many dwords go together: a full fetch reads them all, at most the 8 of a prefetch,
    # and mini fetches take their parts. 1: every fetch by itself. A miss costs the same 24 ns either way (tests/gpucost).
    TOGETHER = 8
    # Instructions of an exec, and fetches. The console forgets a full fetch's address after four fetches of a block:
    # a fifth, a mini one, brings something else. Xenia doesn't show it.
    BLOCK, FETCHES = 6, 4

    def __init__(self):
        self.index = Value(Node("index", ())).x
        self.asked = []          # exports and what want() has, in order

    def fetch(self, stream, index, layout, stride, offset=0, signed=False, swizzle=None):
        """The element of a stream at dword index * stride + offset; whole numbers unless the layout is a FLOAT one."""
        node = Node("fetch", (as_value(index),), stream=stream, layout=layout, stride=stride, offset=offset, signed=signed)
        value = Value(node)
        return getattr(value, swizzle) if swizzle else value

    def export4(self, index, stream, values, groups=1):
        """Writes elements index to index + 3. groups: how many groups of four elements from an even one they touch."""
        assert 1 <= len(values) <= 4
        self.asked.append(Node("export", [as_value(index), stream] + [as_value(v) for v in values], groups=groups))

    def want(self, v):
        """Has v made here, in the order of these calls and of the exports: sums as their terms come in, say, so that
        those don't all wait in registers."""
        self.asked.append(v.node)

    # Compiling, step by step.

    def _order(self):
        """All nodes, sources before what reads them, in the order the exports ask for them."""
        order, seen = [], set()

        def visit(node):
            if id(node) in seen:
                return
            seen.add(id(node))
            for v in node.sources:
                visit(v.node)
            order.append(node)
        for node in self.asked:
            visit(node)
        return order

    @staticmethod
    def _read(node, lanes):
        """Which lanes of each source the node reads to give these lanes."""
        if node.name == "export":
            return [{0}] + [set(range(4))] * (len(node.sources) - 1)
        if node.name == "fetch":
            return [{0}]
        if node.name == "dp4":
            return [set(range(4))] * 2
        if node.name == "dots":
            return [set(range(4)) if i // 2 in lanes else set() for i in range(8)]
        if node.name == "pack":
            return [{0} if i in lanes else set() for i in range(4)]
        return [lanes] * len(node.sources)

    def _fuse(self, order):
        """Products with one reader, an addition, become part of it, but for those want() has: their sources would wait instead."""
        readers, wanted = {}, {id(n) for n in self.asked}
        for node in order:
            for v in node.sources:
                readers[id(v.node)] = readers.get(id(v.node), 0) + 1
        for node in order:
            if node.name != "add":
                continue
            for i in (0, 1):
                v = node.sources[i]
                if v.node.name == "mul" and readers[id(v.node)] == 1 and id(v.node) not in wanted:
                    a, b = (Value(f.node, [f.swizzle[k] for k in v.swizzle], f.negate) for f in v.node.sources)
                    node.name, node.sources = "mad", [-a if v.negate else a, b, node.sources[1 - i]]
                    break

    def as_c(self, name):
        """The shader as a C function for tests/hevcgpu/pc's stand-in of the graphics chip. After compile()."""
        lines, names = [], {}

        def text(v):
            node, s = v.node, v.swizzle
            if node.name == "literal":
                n = [node.more["numbers"][k] * (-1 if v.negate else 1) for k in s]
                return "_mm_setr_ps(" + ", ".join(f"{float(x)!r}f" for x in n) + ")"
            t = f"_mm_loadu_ps(e->constants[{node.more['register']}])" if node.name == "constant" else names[id(node)]
            if tuple(s) != (0, 1, 2, 3):
                t = f"_mm_shuffle_ps({t}, {t}, _MM_SHUFFLE({s[3]}, {s[2]}, {s[1]}, {s[0]}))"
            return f"pc_negate({t})" if v.negate else t
        for node in self._order():
            if node.name in ("literal", "constant"):
                continue
            t = [text(v) for v in node.sources]
            if node.name == "export":
                lines.append(f"\tpc_export(e, {t[0]}, {t[1]}, {len(t) - 2}, (__m128[]){{ {', '.join(t[2:])} }});")
                continue
            names[id(node)] = f"v{len(names)}"
            more = node.more
            if node.name == "index":
                value = "_mm_set1_ps(index)"
            elif node.name == "fetch":
                value = f"pc_fetch_{more['layout']}(e, {more['stream']}, {t[0]}, {more['stride']}, {more['offset']}, {int(more['signed'])})"
            else:
                value = f"pc_{node.name}({', '.join(t)})"
            lines.append(f"\tconst __m128 {names[id(node)]} = {value};")
        return f"static void {name}(PcGpu *e, float index)\n{{\n" + "\n".join(lines) + "\n}\n"

    def compile(self, literals):
        order = self._order()
        self._fuse(order)
        order = self._order()
        demand = {id(n): set() for n in order}
        for node in reversed(order):
            lanes = demand[id(node)]
            for v, read in zip(node.sources, self._read(node, lanes)):
                demand[id(v.node)] |= {v.swizzle[k] for k in read}

        real = [n for n in order if n.name not in ("literal", "constant", "index")]
        left = {}
        for node in real:
            for source in {id(v.node) for v in node.sources}:
                left[source] = left.get(source, 0) + 1
        place, free, top = {}, list(range(1, self.REGISTERS)), 0
        lines, state = [], {"kind": None, "count": 0, "wait": False}
        fetched = set()     # registers a fetch has written since the last wait
        # Registers with the addresses of fetches since the last wait, and those of them read for the last time, by the fetch or
        # by what came after. The console may read an address after the instructions that follow have run, so nothing may write
        # there before: HEVC's blocks came out wrong, and the GPU hung (HEVC.md). Xenia doesn't show it.
        addresses, held = set(), []
        for node in order:
            if node.name == "index":
                place[id(node)] = 0

        def settle(reads):
            """Has the next instruction wait if it reads what a fetch brings: what was held is free from there on."""
            if fetched & reads:
                state["wait"] = True
                fetched.clear()
                addresses.clear()
                free.extend(held)
                free.sort()
                held.clear()

        def put(text, kind, reads):
            if state["kind"] != kind or state["count"] == (self.FETCHES if kind == "fetch" else self.BLOCK):
                lines.append("exec")
                state.update(kind=kind, count=0)
            settle(reads)
            if state["wait"]:
                lines.append("serialize")
                state["wait"] = False
            lines.append(text)
            state["count"] += 1

        def source(v, read, reads, one=False):
            """The operand's text."""
            if v.node.name == "literal":
                numbers = [v.node.more["numbers"][v.swizzle[k]] if k in read else None for k in range(4)]
                if all(n is None or n <= 0 for n in numbers) and any(numbers) and not v.negate:
                    register, swizzle = literals.find([None if n is None else -n + 0.0 for n in numbers])
                    negate = True
                else:
                    register, swizzle = literals.find(numbers)
                    negate = v.negate
                text = f"c{register}"
            else:
                swizzle, negate = v.swizzle, v.negate
                if v.node.name == "constant":
                    text = f"c{v.node.more['register']}"
                else:
                    register = place[id(v.node)]
                    reads.add(register)
                    text = f"r{register}"
            if one:
                return f"{text}.{LANES[swizzle[0]]}"
            some = swizzle[min(read)] if read else 0
            return ("-" if negate else "") + text + "." + "".join(LANES[swizzle[k] if k in read else some] for k in range(4))

        def release(node):
            for key in {id(v.node) for v in node.sources}:
                if key in left:
                    left[key] -= 1
                    if not left[key] and key in place:
                        to = held if place[key] in addresses else free
                        to.append(place[key])
                        to.sort()

        def take():
            nonlocal top
            if not free:
                raise ValueError("out of registers")
            top = max(top, free[0])
            return free.pop(0)

        def words(node):
            return sum(int(n) for n in node.more["layout"].split("_") if n.isdigit()) // 32

        def groups_of(nodes):
            """Fetches by what one prefetch reaches."""
            left, groups = list(nodes), []
            while left:
                def address(n):
                    v = n.sources[0]
                    return n.more["stream"], n.more["stride"], id(v.node), v.swizzle[0], v.negate
                same = [n for n in left if address(n) == address(left[0])]
                group = [left[0]]
                for n in same[1:]:
                    offsets = [(m.more["offset"], m.more["offset"] + words(m)) for m in group + [n]]
                    if max(o[1] for o in offsets) - min(o[0] for o in offsets) <= self.TOGETHER and len(group) < self.FETCHES:
                        group.append(n)
                left = [n for n in left if n not in group]
                groups.append(sorted(group, key=lambda n: n.more["offset"]))
            return groups

        def emit_fetches(group):
            """A full fetch and the mini fetches with it, in one block, as they share an address."""
            if state["kind"] == "fetch" and state["count"] + len(group) > self.FETCHES:
                state["kind"] = None
            first = group[0].more["offset"]
            count = max(n.more["offset"] + words(n) for n in group) - first
            reads = set()
            index = source(group[0].sources[0], {0}, reads, one=True)
            if group[0].sources[0].node.name in ("literal", "constant") or group[0].sources[0].negate:
                raise ValueError("a fetch's index has to be a register")
            settle(reads)
            addresses.update(reads)
            for i, node in enumerate(group):
                more = node.more
                release(node)
                register = place[id(node)] = take()
                mask = "".join(LANES[k] if k in demand[id(node)] else "_" for k in range(4))
                attributes = f"DataFormat=FMT_{more['layout']}, Stride={more['stride']}, Offset={more['offset']}"
                if not more["layout"].endswith("FLOAT"):
                    attributes += ", NumFormat=integer"
                if more["signed"]:
                    attributes += ", Signed=true"
                if i:
                    put(f"vfetch_mini r{register}.{mask}, {attributes}", "fetch", set())
                else:
                    if count > 1 and len(group) > 1:
                        attributes += f", PrefetchCount={count}"
                    put(f"vfetch_full r{register}.{mask}, {index}, vf{more['stream']}, {attributes}", "fetch", reads)
                fetched.add(register)

        def emit(node):
            lanes = demand[id(node)]
            mask = "".join(LANES[k] if k in lanes else "_" for k in range(4))
            needs = self._read(node, lanes)
            reads = set()
            if node.name == "export":
                lines.append(f"alloc export = {node.more['groups']}")
                state["kind"] = None
                texts = [source(v, r, reads) for v, r in zip(node.sources, needs)]
                unit = source(as_value((0, 1, 0, 0)), {0, 1, 2, 3}, reads)
                put(f"mad eA, {texts[0].rsplit('.', 1)[0]}.{texts[0][-4] * 4}, {unit}, {texts[1]}", "alu", reads)
                for i, text in enumerate(texts[2:]):
                    put(f"max eM{i}, {text}, {text}", "alu", reads)
                state["kind"] = None
                release(node)
                return
            if node.name == "dots":
                register = place[id(node)] = take()
                for k in sorted(lanes):
                    reads = set()
                    a, b = (source(v, {0, 1, 2, 3}, reads) for v in node.sources[2 * k:2 * k + 2])
                    put(f"dp4 r{register}." + "".join(LANES[i] if i == k else "_" for i in range(4)) + f", {a}, {b}", "alu", reads)
                release(node)
                return
            if node.name == "pack":
                # Written a source at a time, so it can't share a register with one read later.
                register = place[id(node)] = take()
                groups = {}
                for k in sorted(lanes):
                    v = node.sources[k]
                    groups.setdefault((id(v.node) if v.node.name != "literal" else "literal", v.negate), []).append(k)
                for keys in groups.values():
                    reads = set()
                    if node.sources[keys[0]].node.name == "literal":
                        numbers = [0.0] * 4
                        for k in keys:
                            numbers[k] = node.sources[k].node.more["numbers"][0]
                        v = Value(Node("literal", (), numbers=tuple(numbers)), negate=node.sources[keys[0]].negate)
                    else:
                        first = node.sources[keys[0]]
                        v = Value(first.node, [node.sources[k].swizzle[0] if k in keys else 0 for k in range(4)], first.negate)
                    text = source(v, set(keys), reads)
                    put(f"max r{register}." + "".join(LANES[k] if k in keys else "_" for k in range(4)) + f", {text}, {text}",
                        "alu", reads)
                release(node)
                return
            texts = [source(v, r, reads) for v, r in zip(node.sources, needs)]
            settle(reads)
            release(node)
            register = place[id(node)] = take()
            if len(texts) == 1:
                texts *= 1
            put(f"{node.name} r{register}.{mask}, " + ", ".join(texts), "alu", reads)

        lines += ["alloc position"]
        put("max oPos, {0}, {0}".format(source(as_value((-8, -8, 0, 1)), {0, 1, 2, 3}, set())), "alu", set())
        lines += ["alloc interpolators"]
        state["kind"] = None
        put("max o0, {0}, {0}".format(source(as_value(0), {0, 1, 2, 3}, set())), "alu", set())
        state["kind"] = None

        done, waiting = {id(n) for n in order if n.name in ("literal", "constant", "index")}, list(real)
        while waiting:
            def ready(n):
                return all(id(v.node) in done for v in n.sources)
            if waiting[0].name == "fetch":
                # The other fetches that can go with it, up to a block's.
                batch = []
                for group in groups_of([n for n in waiting if n.name == "fetch" and ready(n)]):
                    if not batch or len(batch) + len(group) <= 4:
                        emit_fetches(group)
                        batch += group
            else:
                batch = waiting[:1]
                emit(batch[0])
            for node in batch:
                waiting.remove(node)
                done.add(id(node))
        last = max(i for i, line in enumerate(lines) if line == "exec")
        lines[last] = "exece"
        text = "\n".join(lines)
        check_waits(text)
        return Program(text, max(top, 1))


def check_waits(text):
    """That nothing touches a register a fetch may still need: its address is not written, nor its result read or written, before
    the next wait. Reads the finished text, so it doesn't share compile()'s mistakes."""
    addresses, results = set(), set()
    for line in text.splitlines():
        if line == "serialize":
            addresses.clear()
            results.clear()
            continue
        found = re.match(r"(\w+) (\w+)(?:\.(\w+))?, ?(.*)", line)
        if not found:
            continue
        name, to, mask, rest = found.groups()
        reads = set(re.findall(r"\b(r\d+)\.", rest))
        written = {to} if to[0] == "r" and (mask or "xyzw").strip("_") else set()
        if reads & results or written & (addresses | results):
            raise ValueError(f"no wait for a fetch before: {line}")
        if name.startswith("vfetch"):
            addresses |= reads
            results |= written


class Program:
    def __init__(self, text, top):
        self.text, self.top = text, top
        rows = text.splitlines()
        self.fetches = sum(row.startswith("vfetch") for row in rows)
        self.alu = sum(not row.startswith(("exec", "alloc", "serialize", "vfetch")) for row in rows)
