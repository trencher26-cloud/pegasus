#!/usr/bin/env python3
"""Differential test: native executables vs the reference interpreter.

For every program, `pegasus run` (interpreter) and `pegasus build` + running
the executable must agree on stdout, exit status and the trap message (the
first line of stderr). With --mlir, the test is three-way: every program is
built by both native paths, the direct LLVM IR emitter (`pegasus-native`)
and the MLIR lowering (`pegasus-mlir lower`, `pegasus build --backend=mlir`);
both executables must match the interpreter, and the two backends must agree
on which programs are outside the native subset. Sources of programs:

  corpus   tests/native/*.peg must all build; tests/run/*.peg must build or
           be refused as "not supported by the native backend yet"
  intops   every integer operator on random operands and types (the same
           space as tools/int_oracle.py), one program per operation
  random   generated programs with functions, `inout` parameters, borrowed
           returns, structs, arrays, loops, branches and mixed overflow modes
  calls, borrows
           calls whose operands move, write or borrow what earlier operands
           named. The generator decides by the rule of spec/purm.md (§3.1)
           whether the program is legal, and its output if so; if not, every
           path must refuse it for the places the generator expects
  mutated  (--mutated FILE) NUL-separated sources, e.g. a fuzzing corpus:
           whatever the frontend accepts and the backend supports must match

Usage: tools/native_diff.py <pegasus> <pegasus-native> <runtime> [--mlir PEGASUS_MLIR]
       [--intops N] [--floats N] [--strs N] [--places N] [--div128 N] [--depth N] [--calls N] [--borrows N] [--large N] [--random N] [--seed S] [--mutated FILE] [--clang CLANG] [--keep DIR]
"""
import argparse, glob, math, os, random, re, subprocess, sys, tempfile
from decimal import Decimal
from fractions import Fraction

# Every program here builds in a second or two; more means that some construct
# makes LLVM's work explode again (CHANGELOG-PIR0.6f).
BUILD_TIMEOUT = 90
NO_MAIN = "has no `fn main()`"

# The outcomes each kind of program may have; anything else fails the test,
# so a regression cannot quietly shrink coverage (review of PR #4).
#   native:  the native corpus must build and match.
#   run:     must match, except the programs of RUN_UNSUPPORTED, which may be
#            outside the native subset (both backends refusing them).
#   intops:  generated within the subset, must match.
#   floats, strs, places, large, div128, depth: generated within the subset, must match.
#   random:  generated within the subset; the interpreter's step limit may
#            stop one (not language semantics, spec/native.md §5).
#   calls, borrows: must match, or be `refused` where the generator predicts it:
#            for the predicted places and with the same errors on every path. An
#            unexpected rejection is `rejected`, which fails.
#   mutated: programs `pegasus check` accepted may also be outside the
#            subset or have no main; any other interpreter rejection, and
#            any timeout, fails.
# tests/run programs outside the native subset, by design (DEFERRED).
RUN_UNSUPPORTED = {"compose.peg"}  # NATIVE-9
ALLOWED = {
    "native": {"match"},
    "run": {"match", "unsupported"},
    "intops": {"match"},
    "random": {"match", "step-limit"},
    "floats": {"match"},
    "strs": {"match"},
    "places": {"match"},
    "div128": {"match"},
    "depth": {"match"},
    "branches": {"match"},
    "equality": {"match"},
    "ordering": {"match"},
    "prints": {"match"},
    "conversions": {"match"},
    "calls": {"match", "refused"},
    "borrows": {"match", "refused"},
    "large": {"match"},
    "mutated": {"match", "unsupported", "step-limit", "no-main"},
}

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INT_TYPES = {"i8": (True, 8), "i16": (True, 16), "i32": (True, 32), "i64": (True, 64), "i128": (True, 128),
             "u8": (False, 8), "u16": (False, 16), "u32": (False, 32), "u64": (False, 64), "u128": (False, 128)}


class Runner:
    def __init__(self, a):
        self.a = a
        self.env = dict(os.environ, PEGASUS_NATIVE=a.native, PEGASUS_RT=a.runtime, PEGASUS_CLANG=a.clang)
        if a.mlir:
            self.env["PEGASUS_MLIR"] = a.mlir
        self.backends = ["direct"] + (["mlir"] if a.mlir else [])
        self.dir = a.keep or tempfile.mkdtemp(prefix="pg-native-")
        os.makedirs(self.dir, exist_ok=True)
        self.n = 0

    def refuses(self, path, places):
        """The program must be refused with O014 for exactly `places`, by the
        interpreter and by both builds, with the same errors. Returns
        ('refused', '') or ('MISMATCH', detail)."""
        self.n += 1
        exe = os.path.join(self.dir, f"prog{self.n}.refused")
        cmds = [["run", path]] + [["build", f"--backend={be}", path, exe] for be in self.backends]
        seen = []
        for c in cmds:
            x = subprocess.run([self.a.pegasus, *c], capture_output=True, encoding="utf-8", timeout=120, env=self.env)
            errors = [l for l in x.stderr.splitlines() if "error[" in l]
            if x.returncode != 1 or os.path.exists(exe):
                return "MISMATCH", f"{' '.join(c[:2])}: expected O014 for {sorted(places)}, but exit {x.returncode} {x.stdout[:100]!r} {x.stderr[:300]}"
            seen.append(errors)
        named = {m.group(1) for l in seen[0] for m in [re.search(r"error\[O014\]: cannot .*? `(.*?)` here", l)] if m}
        if any("error[O014]" not in l for l in seen[0]) or named != set(places):
            return "MISMATCH", f"expected O014 for {sorted(places)}, got: " + "\n".join(seen[0])
        if any(e != seen[0] for e in seen):
            return "MISMATCH", f"the paths refuse it differently: {seen}"
        return "refused", ""

    def compare(self, path, want=None):
        """`want` is the output the interpreter must give, if known. Returns (status, detail): 'match', 'unsupported' (both backends refuse it), 'step-limit'
        (the interpreter's guard stopped it), 'no-main', 'rejected' or 'MISMATCH'."""
        self.n += 1
        i = subprocess.run([self.a.pegasus, "run", path], capture_output=True, encoding="utf-8", timeout=120)
        if i.returncode not in (0, 101):
            if NO_MAIN in i.stderr:
                return "no-main", ""
            return "rejected", i.stderr.strip()[:300]
        if i.stderr.startswith("trap: step limit reached"):
            # The step limit guards the interpreter only; it is not language
            # semantics, and native code has no such limit (spec/native.md §5).
            return "step-limit", ""
        if isinstance(want, str):
            want = (0, want)
        if want is not None and (i.returncode, i.stdout.strip()) != want:
            return "MISMATCH", f"interpreter: exit {i.returncode} stdout {i.stdout.strip()[:300]!r} {i.stderr.strip()[:200]}, expected {want}"
        first = lambda s: s.splitlines()[0] if s else ""
        results = {}
        for be in self.backends:
            exe = os.path.join(self.dir, f"prog{self.n}.{be}" + (".exe" if os.name == "nt" else ""))
            try:
                b = subprocess.run([self.a.pegasus, "build", f"--backend={be}", path, exe], capture_output=True,
                                   encoding="utf-8", timeout=BUILD_TIMEOUT, env=self.env)
            except subprocess.TimeoutExpired:
                results[be] = ("MISMATCH", f"{be}: the build takes more than {BUILD_TIMEOUT} s")
                continue
            if b.returncode != 0:
                if "not supported by the native backend yet" in b.stderr:
                    results[be] = ("unsupported", b.stderr.strip())
                    continue
                # The linker's own messages (MSVC link.exe) arrive on stdout.
                results[be] = ("MISMATCH", f"{be}: build failed ({b.returncode}): {b.stderr.strip()[:2000]}"
                               f"{chr(10) + b.stdout.strip()[:2000] if b.stdout.strip() else ''}")
                continue
            n = subprocess.run([exe], capture_output=True, encoding="utf-8", timeout=120)
            if not self.a.keep:
                os.remove(exe)
            if i.stdout == n.stdout and i.returncode == n.returncode and first(i.stderr) == first(n.stderr):
                results[be] = ("match", "")
            else:
                results[be] = ("MISMATCH", f"{be}: interpreter: exit {i.returncode} stdout {i.stdout.strip()[:300]!r} "
                               f"stderr {first(i.stderr)!r}\n  {be}: exit {n.returncode} stdout "
                               f"{n.stdout.strip()[:300]!r} stderr {first(n.stderr)!r}")
        sts = {st for st, _ in results.values()}
        if "MISMATCH" in sts:
            return "MISMATCH", "\n  ".join(d for st, d in results.values() if st == "MISMATCH")
        if sts == {"unsupported"}:
            return "unsupported", results["direct"][1]
        if len(sts) > 1:
            # One backend built the program, the other refused it.
            return "MISMATCH", "the backends disagree on the native subset: " + "; ".join(
                f"{be}: {st} {d[:300]}" for be, (st, d) in results.items())
        return "match", ""


def rng(t):
    s, b = INT_TYPES[t]
    return (-(1 << (b - 1)), (1 << (b - 1)) - 1) if s else (0, (1 << b) - 1)


def lit(v, t):
    lo = rng(t)[0]
    if v == lo and v < 0:
        return f"(-{-v - 1}{t} - 1{t})"
    return f"{v}{t}" if v >= 0 else f"(-{-v}{t})"


def pick(r, t):
    lo, hi = rng(t)
    c = r.random()
    if c < 0.3:
        return r.choice([lo, hi, 0, 1, -1 if lo < 0 else 2, lo + 1, hi - 1])
    if c < 0.6:
        return r.randint(max(lo, -300), min(hi, 300))
    return r.randint(lo, hi)


def intop_program(r):
    ops = ["+", "-", "*", "/", "%", "+%", "-%", "*%", "+|", "-|", "*|", "<<", ">>", "&", "|", "^", "**"]
    t = r.choice(list(INT_TYPES))
    op = r.choice(ops)
    bt = t
    a = pick(r, t)
    if op in ("<<", ">>", "**"):
        bt = r.choice(["u8", "u16", "u32", "u64", "u128"])  # unsigned shift amounts (T003)
        b = r.choice([0, 1, 2, 3, 7, 8, 15, 16, 31, 32, 63, 64, 127, 128, r.randint(0, 200)])
        if op == "**":
            bt = r.choice(["u8", "u32", "u64", "u128"])  # `**` needs an unsigned exponent (T003)
            b = r.choice([r.randint(0, 130), 0, 1, 2, rng(bt)[1]])
        b = max(rng(bt)[0], min(b, rng(bt)[1]))
    else:
        b = pick(r, t)
    # Operands come through parameters so nothing is constant-folded away.
    return (f"fn op(a: {t}, b: {bt}) -> {t} = a {op} b\n"
            f"fn main() -> {t} = op({lit(a, t)}, {lit(b, bt)})\n")


def float_program(r):
    """Random float and `char` expressions (f32 or f64) over parameters, with
    special values, `%`, `**`, casts and comparisons."""
    F = r.choice(["f64", "f32"])

    def flit():
        c = r.random()
        if c < 0.3:
            v = r.choice([0.0, 1.0, 0.1, 2.0, 0.5, 3.0, 1e-7, 1e16, 1e10, 0.0001, 1e-30, 1e30, 16777217.0])
        elif c < 0.6:
            v = round(r.uniform(-1000, 1000), r.randint(1, 6))
        elif c < 0.8:
            v = r.uniform(-1, 1)
        else:
            v = r.uniform(1, 10) * 10.0 ** r.randint(*((-30, 30) if F == "f32" else (-290, 290)))
        digits = f"{Decimal(repr(abs(v))):f}"
        text = digits if "." in digits else digits + ".0"
        return f"(-{text}{F})" if v < 0 or r.random() < 0.05 else f"{text}{F}"

    def expr(d=0):
        c = r.random()
        if d > 3 or c < 0.25:
            return r.choice(["a", "b", "c", flit()])
        if c < 0.7:
            return f"({expr(d + 1)} {r.choice(['+', '-', '*', '/', '%', '+', '*'])} {expr(d + 1)})"
        if c < 0.8:
            return f"({expr(d + 1)} ** {r.choice(['n', '2', '3', '(-2i32)', '7u8', '0', '11i64'])})"
        if c < 0.86:
            return f"({expr(d + 1)} ** {expr(d + 1)})"
        if c < 0.92:
            return f"(-{expr(d + 1)})"
        op = r.choice(["<", "<=", ">", ">=", "==", "!="])
        return f"(if ({expr(d + 1)} {op} {expr(d + 1)}) {{ {expr(d + 1)} }} else {{ {expr(d + 1)} }})"

    def ch():
        while True:
            c = r.choice([r.randint(0x20, 0x7e), r.randint(0, 0x10ffff), r.randint(0xa0, 0x3000)])
            if not 0xd800 <= c <= 0xdfff:
                return f"'\\u{{{c:X}}}'"

    n = r.choice([0, 1, -1, 2, 5, -7, 31, 100, -300, 2147483647, -2147483647])
    return (f"fn f(a: {F}, b: {F}, c: {F}, n: i32) -> {F} = {expr()}\n"
            f"fn g(a: {F}, b: {F}, c: {F}, n: i32) -> {F} = {expr()}\n"
            f"fn p(a: {F}, n: i64) -> {F} = a ** n\n"
            f"fn less(x: char, y: char) -> [bool; 3] = [x < y, x == y, x >= y]\n"
            f"fn code(x: char) -> (u32, i64) = (x as u32, x as i64)\n"
            f"fn main() -> ({F}, {F}, {F}, [bool; 2], char, [bool; 3], (u32, i64), f64) {{\n"
            f"    let x = f({flit()}, {flit()}, {flit()}, {lit(n, 'i32')})\n"
            f"    let y = g(x, {flit()}, {flit()}, {lit(n, 'i32')})\n"
            f"    let c = {ch()}\n"
            f"    (x, y, p(y, {lit(r.choice([3, -4, 2147483648, -2147483649, 65]) if r.random() < 0.2 else 5, 'i64')}), "
            f"[x < y, x != y], c, less(c, {ch()}), code(c), "
            f"{'x' if F == 'f64' else 'x as f64'})\n}}\n")


def str_program(r):
    """Random texts (shared prefixes, NUL, escapes, any script) compared,
    ordered, matched, selected, stored and captured."""

    def text():
        n = r.choice([0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 33])
        pick = r.random()
        cs = []
        for _ in range(n):
            if pick < 0.6:
                cs.append(ord(r.choice("ab")))
            else:
                c = r.choice([0, 9, 10, 13, 34, 39, 92, 123, 125, r.randint(0x20, 0x7e), r.randint(0x80, 0x7ff),
                              r.randint(0x800, 0xffff), r.randint(0x10000, 0x10ffff)])
                cs.append(0xfffd if 0xd800 <= c <= 0xdfff else c)
        return cs

    base = [text() for _ in range(6)]
    for _ in range(4):  # near misses: a prefix, an extension, one changed character
        b = list(r.choice(base))
        k = r.random()
        base.append(b[:-1] if k < 0.35 else b + [r.choice([0, 97, 0xe9])] if k < 0.7 else
                    b[:-1] + [98] if b else [98])
    show = lambda cs: '"' + "".join(f"\\u{{{c:X}}}" if c < 32 or c > 126 or c in (34, 92, 123, 125) else chr(c)
                                    for c in cs) + '"'
    lits = [show(b) for b in base]
    arms, seen = [], set()
    for k, x in enumerate(r.sample(lits, 5)):
        if x not in seen:
            seen.add(x)
            arms.append(f"    {x} => {k},\n")
    n = len(lits)
    a = [r.choice(lits) for _ in range(6)]
    return (f"enum E {{\n    N,\n    S(str),\n    P {{ a: str, b: u8 }},\n}}\n"
            f"fn rel(a: str, b: str) -> [bool; 6] = [a < b, a <= b, a > b, a >= b, a == b, a != b]\n"
            f"fn code(s: str) -> i32 = match s {{\n{''.join(arms)}    x if x < {r.choice(lits)} => 50,\n    _ => 99,\n}}\n"
            f"fn mk(k: u8, s: str) -> E = match k {{\n    0 => E.N,\n    1 => E.S(s),\n    _ => E.P {{ a: s, b: k }},\n}}\n"
            f"fn keep(s: str) -> fn(bool) -> str = (c) => if c {{ s }} else {{ {r.choice(lits)} }}\n"
            f"fn main() -> ([[bool; 6]; 3], [i32; {n}], str, E, bool, bool, str, usize, usize) {{\n"
            f"    let xs = [{', '.join(lits)}]\n    var codes = [0; {n}]\n    var best = xs[0]\n    var i: usize = 0\n"
            f"    var bytes: usize = 0\n    while i < xs.len {{\n        codes[i] = code(xs[i])\n        bytes = bytes * 7 + xs[i].len\n        if xs[i] {r.choice(['<', '>', '<=', '>='])} best {{ best = xs[i] }}\n"
            f"        i += 1\n    }}\n    let k = keep({a[0]})\n"
            f"    ([rel({a[1]}, {a[2]}), rel(best, {a[3]}), rel({a[4]}, xs[{r.randint(0, n - 1)}])], codes, best, "
            f"mk({r.randint(0, 2)}, {a[5]}), ({a[1]}, 1) == ({a[2]}, 1), ({a[4]}, 1) != ({a[4]}, 1), k({r.choice(['true', 'false'])}), bytes, best.len)\n}}\n")


def depth_program(r, kind=None, over=None):
    """Recursion that ends within a few frames of the call-depth limit, on
    either side of it, through every kind of call: direct, mutual, by function
    value, below plain functions and with plain functions below it. Given
    `kind` and `over`, the deepest call is `over` frames past the limit
    (before rounding to whole levels)."""
    limit = 100000
    above = r.randint(0, 3)  # plain functions between `main` and the recursion
    below = r.randint(0, 3)  # plain functions called at its end
    kind = kind or r.choice(DEPTH_KINDS)
    over = r.randint(-3, 4) if over is None else over
    per = {"mutual": 2, "closure": 2, "value": 3}.get(kind, 1)  # frames per level
    # main + above + n levels + the last call + below: a few frames around the limit
    n = round((limit + over - 2 - above - below) / per)
    src = ["fn low0(x: u64) -> u64 = x +% 7\n"]
    src += [f"fn low{k}(x: u64) -> u64 = low{k - 1}(x) ^ {k}\n" for k in range(1, 4)]
    end = f"low{below - 1}(acc)" if below else "acc"
    plain = r.choice(["", "", " +% low0(n)", " +% low1(n)"])  # returns before the next level
    step = f"acc *% 31 +% n{plain}"
    if kind == "self":
        src.append(f"fn rec(n: u64, acc: u64) -> u64 = if n == 0 {{ {end} }} else {{ rec(n - 1, {step}) +% 1 }}\n")
    elif kind == "tail":
        src.append(f"fn rec(n: u64, acc: u64) -> u64 = if n == 0 {{ {end} }} else {{ rec(n - 1, {step}) }}\n")
    elif kind == "twice":
        src.append(f"fn rec(n: u64, acc: u64) -> u64 {{\n    if n == 0 {{ return {end} }}\n    let a = rec(0, n)\n    rec(n - 1, {step} +% a)\n}}\n")
    elif kind == "mutual":
        src.append(f"fn rec(n: u64, acc: u64) -> u64 = if n == 0 {{ {end} }} else {{ other(n, {step}) }}\n"
                   f"fn other(n: u64, acc: u64) -> u64 = rec(n - 1, acc ^ n) +% 3\n")
    elif kind == "value":
        src.append(f"fn via(f: fn(u64) -> u64, n: u64) -> u64 = f(n)\n"
                   f"fn rec(n: u64, acc: u64) -> u64 = if n == 0 {{ {end} }} else {{ via(down, n) ^ acc }}\n"
                   f"fn down(n: u64) -> u64 = rec1(n - 1)\nfn rec1(n: u64) -> u64 = rec(n, n)\n")
        src[-1] = src[-1].replace("rec1(n - 1)\nfn rec1(n: u64) -> u64 = rec(n, n)", "rec(n - 1, n)")
    elif kind == "closure":
        src.append(f"fn rec(n: u64, acc: u64) -> u64 {{\n    if n == 0 {{ return {end} }}\n    let k = {step}\n"
                   f"    let f = (m) => rec(m, k)\n    f(n - 1) ^ 5\n}}\n")
    else:
        src.append(f"fn rec(n: u64, acc: u64) -> u64 = walk(n, [acc; 20])[3]\n"
                   f"fn walk(n: u64, xs: [u64; 20]) -> [u64; 20] {{\n    let acc = xs[(n % 20) as usize]\n"
                   f"    if n == 0 {{ return [{end}; 20] }}\n    walk(n - 1, [{step}; 20])\n}}\n")
        n -= 1
    src.append("".join(f"fn top{k}(n: u64) -> u64 = {f'top{k - 1}(n)' if k else 'rec(n, 1)'}\n" for k in range(above)))
    call = f"top{above - 1}({n})" if above else f"rec({n}, 1)"
    src.append(f"fn main() -> (u64, u64) = (low2(5), {call})\n")
    return "\n".join(src)


DEPTH_KINDS = ["self", "tail", "mutual", "value", "closure", "large", "twice"]


def div_program(r):
    """128-bit `/` and `%`: operands of every size, constant divisors (powers
    of two among them), signs, MIN and -1, and division by zero."""
    U, M = 1 << 128, 1 << 127

    def any_of(bits):
        return r.choice([r.getrandbits(bits), (1 << (bits - 1)), (1 << bits) - 1, (1 << (bits - 1)) + 1])

    def u():
        return any_of(r.choice([1, 8, 32, 33, 63, 64, 65, 66, 96, 127, 128]))

    def s():
        v = r.choice([u() % M, -(u() % M), -M, M - 1, -1, 1, 0])
        return f"(0 - {-v}i128)" if -M < v < 0 else "(-170141183460469231731687303715884105728i128)" if v == -M else f"{v}i128"

    consts = [r.choice([1 << r.randrange(128), u() or 3]) for _ in range(6)]
    fs = "".join(f"fn c{k}(x: u128) -> (u128, u128) = (x / {c}, x % {c})\n" for k, c in enumerate(consts))
    n = 8
    us, ds = [u() for _ in range(n)], [u() or 1 for _ in range(n)]
    pairs = ", ".join(f"({s()}, {s()})" for _ in range(4))
    zero = r.random() < 0.1
    return (f"{fs}fn u(x: u128, y: u128) -> (u128, u128) = (x / y, x % y)\n"
            f"fn s(x: i128, y: i128) -> (i128, i128) = if y == 0 || (y == -1 && x < -170141183460469231731687303715884105727) "
            f"{{ (0, x {'/' if zero else '^'} y) }} else {{ (x / y, x % y) }}\n"
            f"fn main() -> ([(u128, u128); {n}], [(i128, i128); 4], [(u128, u128); 6], i128, u128) {{\n"
            f"    let xs: [u128; {n}] = [{', '.join(map(str, us))}]\n    let ys: [u128; {n}] = [{', '.join(map(str, ds))}]\n"
            f"    let ps: [(i128, i128); 4] = [{pairs}]\n"
            f"    var a = [(0u128, 0u128); {n}]\n    var i: usize = 0\n    var acc: u128 = {u()}\n"
            f"    while i < {n} {{\n        a[i] = u(xs[i], ys[i])\n"
            f"        acc = acc *% 6364136223846793005 +% (xs[i] ^ acc) / (ys[{n - 1} - i] | 1) +% acc % ys[i]\n        i += 1\n    }}\n"
            f"    var b = [(0i128, 0i128); 4]\n    i = 0\n    while i < 4 {{\n        b[i] = s(ps[i].0, ps[i].1)\n        i += 1\n    }}\n"
            f"    (a, b, [{', '.join(f'c{k}(xs[{k}])' for k in range(6))}], ps[0].0 % (ps[1].1 | 1), acc)\n}}\n")


def place_program(r):
    """Element reads and writes through nested arrays and structs, by local,
    `in` and `inout` parameter, with indexes that may be out of bounds,
    overflow, or come from other arrays: the order of traps matters."""

    def idx(d=0):
        c = r.random()
        if d > 2 or c < 0.35:
            return r.choice(["i", "j", "k", "0", "1", "2"])
        if c < 0.5:
            return f"{r.choice(['i', 'j', 'k'])} {r.choice(['+', '-', '+%'])} {r.choice(['1', 'i', 'k'])}"
        if c < 0.65:
            return f"at[{idx(d + 1)}]"
        if c < 0.75:
            return f"s.at[{idx(d + 1)}]"
        if c < 0.85:
            return f"({idx(d + 1)}) % 3"
        if c < 0.93:
            return "{ m[1][1] = 77\n        1usize }"
        return f"if i < j {{ {idx(d + 1)} }} else {{ {idx(d + 1)} }}"

    def read():
        return r.choice([lambda: f"m[{idx()}][{idx()}]", lambda: f"s.rows[{idx()}].v[{idx()}]", lambda: f"p.0[{idx()}][{idx()}]",
                         lambda: f"s.rows[{idx()}].tag", lambda: f"g[{idx()}][{idx()}]", lambda: f"q.rows[{idx()}].v[{idx()}]"])()

    def block(ind):
        out = []
        for _ in range(r.randint(2, 5)):
            c = r.random()
            if c < 0.5:
                out.append(f"{ind}acc = acc *% 31 +% {read()}")
            elif c < 0.7:
                out.append(f"{ind}m[{r.choice(['i', '1', 'j'])}][{r.choice(['j', '0', 'k'])}] = {read()}")
            elif c < 0.8:
                out.append(f"{ind}for x in m[{r.choice(['i', '0', '2'])}] {{\n{ind}    m[0][1] = acc\n{ind}    acc = acc *% 7 +% x\n{ind}}}")
            elif c < 0.9:
                out.append(f"{ind}g[{r.choice(['i', '2'])}][{r.choice(['j', '1'])}] = {read()}")
            else:
                out.append(f"{ind}s.rows[{r.choice(['1', 'k'])}].v = m[{r.choice(['i', '1'])}]")
        return "\n".join(out)

    v = lambda: str(r.randint(-99, 99)).replace("-", "0 - ") if r.random() < 0.3 else str(r.randint(0, 99))
    row = lambda: f"[{v()}, {v()}, {v()}]"
    grid = lambda: f"[{row()}, {row()}, {row()}]"
    sval = lambda: f"S {{ rows: [{', '.join(f'R {{ tag: {v()}, v: {row()} }}' for _ in range(3))}], at: [{r.randint(0, 2)}, {r.randint(0, 2)}, {r.randint(0, 3)}] }}"
    arg = lambda: r.choice(["0", "1", "1", "2", "2", "3"] if r.random() < 0.5 else ["1", "2"])
    return (f"struct R {{\n    tag: i32\n    v: [i32; 3]\n}}\nstruct S {{\n    rows: [R; 3]\n    at: [usize; 3]\n}}\n"
            f"fn f(g: inout [[i32; 3]; 3], q: S, at: [usize; 3], i: usize, j: usize, k: usize) -> i32 {{\n"
            f"    var acc: i32 = 1\n    var m = {grid()}\n    var s = {sval()}\n    let p = ({grid()}, true)\n{block('    ')}\n"
            f"    acc +% m[1][1]\n}}\n"
            f"fn main() -> (i32, [[i32; 3]; 3], i32) {{\n    var g = {grid()}\n    let q = {sval()}\n"
            f"    let a = f(&g, q, [1, 0, 2], {arg()}, {arg()}, {arg()})\n    let b = f(&g, q, [2, 2, 1], 1, 2, 0)\n    (a, g, b)\n}}\n")


def large_program(r):
    """Random nested types (arrays, tuples, structs, enums) of every size
    around the threshold for keeping values in memory: built, changed,
    selected, swapped, captured, passed, returned, compared and printed."""
    decls, structs, enums = [], [], []

    def ty(d):
        c = r.random()
        if d == 0 or c < 0.2:
            return r.choice(["i32", "i32", "u8", "i64", "bool", "f64", "str"])
        if c < 0.55:
            return f"[{ty(d - 1)}; {r.choice([1, 2, 3, 5, 9, 17, 30])}]"
        if c < 0.75:
            return "(" + ", ".join(ty(d - 1) for _ in range(r.randint(2, 4))) + ")"
        return r.choice(structs + enums) if structs + enums else ty(d)

    for k in range(r.randint(2, 4)):
        if r.random() < 0.5:
            fs = [ty(r.randint(0, 2)) for _ in range(r.randint(1, 5))]
            name = f"S{k}"
            decls.append((name, "struct", fs))
            structs.append(name)
        else:
            vs = [[ty(r.randint(0, 2)) for _ in range(r.randint(0, 3))] for _ in range(r.randint(1, 4))]
            name = f"E{k}"
            decls.append((name, "enum", vs))
            enums.append(name)
    defs = {n: (k, x) for n, k, x in decls}

    def split(s):
        out, depth, cur = [], 0, ""
        for ch in s:
            depth += ch in "[(" 
            depth -= ch in "])"
            if ch == "," and depth == 0:
                out.append(cur.strip())
                cur = ""
            else:
                cur += ch
        return out + [cur.strip()]

    def val(t):
        """An expression of type t, using the seed `z: i32`."""
        if t in ("i32", "i64", "u8"):
            n = str(r.randint(0, 200))
            return f"(z +% {n})" if t == "i32" else f"((z as i64) +% {n})" if t == "i64" else f"{n}u8"
        if t == "bool":
            return r.choice(["true", "false", "(z > 3)"])
        if t == "f64":
            return r.choice(["0.5", "(z as f64)", "1e20"])
        if t == "str":
            return r.choice(['"a"', '""', '"long text"'])
        if t[0] == "[":
            i = t.rindex(";")
            e, n = t[1:i], int(t[i + 1:-1])
            return f"[{val(e)}; {n}]" if n > 5 or r.random() < 0.5 else "[" + ", ".join(val(e) for _ in range(n)) + "]"
        if t[0] == "(":
            return "(" + ", ".join(val(x) for x in split(t[1:-1])) + ")"
        kind, x = defs[t]
        if kind == "struct":
            return f"{t} {{ " + ", ".join(f"f{i}: {val(f)}" for i, f in enumerate(x)) + " }"
        k = r.randrange(len(x))
        return f"{t}.V{k}" + ("(" + ", ".join(val(f) for f in x[k]) + ")" if x[k] else "")

    def plain(t):  # `==` is defined
        if t[0] == "[":
            return plain(t[1:t.rindex(";")])
        if t[0] == "(":
            return all(plain(x) for x in split(t[1:-1]))
        return t not in defs

    def place(t, p, d=3):
        """A random part of the place p of type t: (place, type)."""
        if d == 0 or r.random() < 0.25:
            return p, t
        if t[0] == "[":
            i = t.rindex(";")
            n = int(t[i + 1:-1])
            return place(t[1:i], f"{p}[{r.choice([str(r.randrange(n)), f'(k % {n})'])}]", d - 1)
        if t[0] == "(":
            xs = split(t[1:-1])
            i = r.randrange(len(xs))
            return (p, t) if ".0" in p[-3:] or ".1" in p[-3:] else place(xs[i], f"{p}.{i}", d - 1)
        if t in defs and defs[t][0] == "struct":
            i = r.randrange(len(defs[t][1]))
            return place(defs[t][1][i], f"{p}.f{i}", d - 1)
        return p, t

    src = []
    for n, k, x in decls:
        if k == "struct":
            src.append(f"struct {n} {{\n" + "".join(f"    f{i}: {f}\n" for i, f in enumerate(x)) + "}\n")
        else:
            src.append(f"enum {n} {{\n" + "".join(f"    V{i}" + (f"({', '.join(v)})" if v else "") + ",\n"
                                                 for i, v in enumerate(x)) + "}\n")
        src.append(f"impl Copy for {n} {{}}\n")
    ts = [ty(3) for _ in range(2)] + [r.choice(structs + enums)]
    body, result, rts = [], [], []
    for i, t in enumerate(ts):
        edits = []
        for _ in range(r.randint(1, 4)):
            q, qt = place(t, "out")
            edits.append(f"    {q} = {r.choice([val(qt), place_of(r, place, t, qt) or val(qt)])}\n")
        src.append(f"fn mk{i}(z: i32) -> {t} = {val(t)}\n"
                   f"fn edit{i}(x: {t}, z: i32, k: usize) -> {t} {{\n    var out = x\n{''.join(edits)}    out\n}}\n"
                   f"fn choose{i}(c: bool, x: {t}, y: own {t}) -> {t} = if c {{ x }} else {{ y }}\n"
                   f"fn turn{i}(x: inout {t}, y: inout {t}) {{\n    let t = x\n    x = y\n    y = t\n}}\n"
                   f"fn hold{i}(x: own {t}) -> fn(bool) -> {t} = (c) => if c {{ x }} else {{ mk{i}(9) }}\n"
                   f"fn via{i}(f: fn({t}, i32) -> {t}, x: {t}) -> {t} = f(f(x, 1), 2)\n")
        body.append(f"    var a{i} = mk{i}(1)\n    var b{i} = mk{i}(4)\n    var j{i} = 0\n    var k{i}: usize = 0\n"
                    f"    while j{i} < {r.randint(1, 5)} {{\n        let next = edit{i}(a{i}, j{i}, k{i})\n        a{i} = b{i}\n"
                    f"        b{i} = choose{i}(j{i} % 2 == 0, next, a{i})\n        j{i} += 1\n        k{i} += {r.randint(1, 7)}\n    }}\n"
                    f"    turn{i}(&a{i}, &b{i})\n    a{i} = a{i}\n    let h{i} = hold{i}(b{i})\n"
                    f"    let v{i} = via{i}((x, z) => edit{i}(x, z, 3), h{i}({r.choice(['true', 'false'])}))\n")
        result += [f"a{i}", f"v{i}"]
        rts += [t, t]
        if plain(t):
            result += [f"a{i} == b{i}", f"b{i} != h{i}(true)"]
            rts += ["bool", "bool"]
    src.append(f"fn main() -> ({', '.join(rts)}) {{\n{''.join(body)}    ({', '.join(result)})\n}}\n")
    return "\n".join(src)


def place_of(r, place, t, want):
    """Another place of type `want` inside `out: t`, for a copy within it."""
    for _ in range(12):
        q, qt = place(t, "out")
        if qt == want:
            return q
    return None


class Gen:
    """Random well-typed programs in the native subset (one integer type T
    per program, `usize` loop counters)."""

    def __init__(self, r):
        self.r = r
        self.t = r.choice(["i32", "i64", "u8", "u32", "u64", "i8", "i16", "u16", "i128", "u128"])
        self.n = r.randint(2, 5)  # array length
        self.funcs = []  # (name, kind, sig) of generated functions

    def lit(self):
        return lit(pick(self.r, self.t), self.t)

    def expr(self, vars_, d=0):
        r = self.r
        if d > 2 or r.random() < 0.3:
            c = r.random()
            if vars_ and c < 0.6:
                return r.choice(vars_)
            return self.lit()
        c = r.random()
        if c < 0.55:
            op = r.choice(["+%", "-%", "*%", "+|", "-|", "*|", "&", "|", "^", "+%", "-%", "^",
                           "+", "-", "*", "/", "%"])
            return f"({self.expr(vars_, d + 1)} {op} {self.expr(vars_, d + 1)})"
        if c < 0.65:
            sh = r.choice(["<<", ">>"])
            bits = INT_TYPES[self.t][1]
            amt = r.choice([0, 1, 3, bits - 1, r.randint(0, bits - 1)] + ([bits] if r.random() < 0.1 else []))
            return f"({self.expr(vars_, d + 1)} {sh} {amt}u32)"
        if c < 0.75:
            return f"(if {self.cond(vars_, d + 1)} {{ {self.expr(vars_, d + 1)} }} else {{ {self.expr(vars_, d + 1)} }})"
        if c < 0.82:  # through an enum: build a variant, match it apart
            return (f"val(mk({r.randint(0, 6)}u32, {self.expr(vars_, d + 1)}, {self.expr(vars_, d + 1)}))")
        if c < 0.87:  # through a function value
            # Capturing `p.a` or `arr[i]` would move all of `p` or `arr`.
            z, plain = f"z{r.randint(0, 99)}", [v for v in vars_ if "." not in v and "[" not in v]
            f = r.choice([f"({z}) => {self.expr(plain + [z], d + 1)}", f"({z}) => {z} +% {self.lit()}", "flip",
                          f"adder({self.expr(vars_, d + 1)})", f"hook({self.expr(vars_, d + 1)}).run"])
            return f"{r.choice(['ap', 'ap2'])}({f}, {self.expr(vars_, d + 1)})"
        calls = [f for f in self.funcs if f[1] == "pure"]
        if calls and c < 0.94:
            name = r.choice(calls)[0]
            return f"{name}({self.expr(vars_, d + 1)}, {self.expr(vars_, d + 1)})"
        return f"({self.expr(vars_, d + 1)} +% {self.lit()})"

    def cond(self, vars_, d=0):
        op = self.r.choice(["<", "<=", ">", ">=", "==", "!="])
        # In parentheses, so that it can also be an operand. (`while n < 6 {`
        # without them is in `branch_program`.)
        return f"({self.expr(vars_, d + 1)} {op} {self.expr(vars_, d + 1)})"

    def block(self, vars_, arrs, depth, indent):
        r, ind = self.r, "    " * indent
        out = []
        local = list(vars_)
        for _ in range(r.randint(1, 4)):
            c = r.random()
            if c < 0.25:
                v = f"v{r.randint(0, 10**6)}"
                out.append(f"{ind}var {v}: {self.t} = {self.expr(local)}")
                local.append(v)
            elif c < 0.45 and local:
                v = r.choice(local)
                if v.startswith("p."):
                    out.append(f"{ind}{v} = {self.expr(local)}")
                elif not v.startswith("arg_"):
                    out.append(f"{ind}{v} = {self.expr(local)}")
            elif c < 0.55 and arrs:
                a = r.choice(arrs)
                k = f"k{r.randint(0, 10**6)}"
                out.append(f"{ind}var {k}: usize = {r.randint(0, self.n + (1 if r.random() < 0.15 else -1))}")
                out.append(f"{ind}{a}[{k}] = {self.expr(local)}")
                local.append(f"{a}[{k} % {self.n}]")
            elif c < 0.65 and depth < 2:
                out.append(f"{ind}if {self.cond(local)} {{")
                out += self.block(local, arrs, depth + 1, indent + 1)
                out.append(f"{ind}}} else {{")
                out += self.block(local, arrs, depth + 1, indent + 1)
                out.append(f"{ind}}}")
            elif c < 0.75 and depth < 2:
                i = f"i{r.randint(0, 10**6)}"
                out.append(f"{ind}var {i}: usize = 0")
                out.append(f"{ind}while ({i} < {r.randint(1, 6)}) {{")
                out += self.block(local, arrs, depth + 1, indent + 1)
                out.append(f"{ind}    {i} += 1")
                out.append(f"{ind}}}")
            else:
                muts = [f for f in self.funcs if f[1] == "inout"]
                cands = [v for v in local if not v.startswith("arg_") and "[" not in v]
                if muts and cands:
                    v = r.choice(cands)
                    root = v.split(".")[0]
                    # Exclusivity (O003): the other argument must not read
                    # the exclusively borrowed variable.
                    rest = [x for x in local if x.split(".")[0] != root]
                    out.append(f"{ind}{r.choice(muts)[0]}(&{v}, {self.expr(rest)})")
                elif cands:
                    out.append(f"{ind}{r.choice(cands)} = {self.expr(local)}")
        return out

    def enums(self):
        """An enum with unit, tuple, record, nested and array payloads; `mk`
        builds a variant, `val` matches it (guard, literal, wildcard)."""
        T = self.t
        return [
            "enum Dir {\n    Up,\n    Down,\n}\n",
            f"enum V {{\n    Nil,\n    One({T}),\n    Two {{ a: {T}, b: {T} }},\n    Opt({T}?),\n"
            f"    Pt(P, bool),\n    Arr([{T}; 2], Dir),\n}}\n",
            f"fn mk(k: u32, x: {T}, y: {T}) -> V = match k {{\n    0 => V.Nil,\n    1 => V.One(x),\n"
            f"    2 => V.Two {{ a: x, b: y }},\n    3 => V.Opt(if (x == y) {{ None }} else {{ Some(y) }}),\n"
            f"    4 => V.Pt(P {{ a: y, b: x }}, (x < y)),\n    5 => V.Arr([x, y], Dir.Up),\n"
            f"    _ => V.Arr([y, x], Dir.Down),\n}}\n",
            f"fn val(v: own V) -> {T} = match v {{\n    Nil => {self.lit()},\n"
            f"    One(x) if x > {self.lit()} => x,\n    One(x) => x +% {self.lit()},\n"
            f"    Two {{ a, b }} => a ^ b,\n    Opt(Some(x)) => x -% {self.lit()},\n    Opt(None) => {self.lit()},\n"
            f"    Pt(p, big) => if big {{ p.a }} else {{ p.b }},\n    Arr(xs, Up) => xs[0],\n"
            f"    Arr(xs, _) => xs[1],\n}}\n",
        ]

    def program(self):
        r, T, n = self.r, self.t, self.n
        src = [f"struct P {{\n    a: {T}\n    b: {T}\n}}\n",
               f"fn first(p: P) -> in {T} = p.a\n",
               f"fn pick(p: P, q: P, c: bool) -> in P = if c {{ p }} else {{ q }}\n",
               f"fn elem(xs: [{T}; {n}], i: usize) -> in {T} = xs[i % {n}]\n"]
        src += self.enums()
        src += [f"struct Hook {{\n    on: bool\n    run: fn({T}) -> {T}\n}}\n",
                f"fn flip(x: {T}) -> {T} = ~x\n",
                f"fn adder(n: {T}) -> fn({T}) -> {T} = (x) => x +% n\n",
                f"fn hook(n: {T}) -> Hook = Hook {{ on: true, run: (x) => x ^ n }}\n",
                f"fn ap(f: fn({T}) -> {T}, x: {T}) -> {T} = f(x)\n",
                f"fn ap2(f: fn({T}) -> {T}, x: {T}) -> {T} = f(f(x))\n"]
        for k in range(r.randint(2, 5)):
            name = f"f{k}"
            if r.random() < 0.35:
                body = self.block(["x", "arg_v"], [], 1, 1)
                body = [l.replace("arg_v", "v") for l in body]
                src.append(f"fn {name}(x: inout {T}, v: {T}) {{\n" + "\n".join(body) +
                           f"\n    x = x +% v\n}}\n")
                self.funcs.append((name, "inout", None))
            else:
                body = self.block(["acc", "arg_a", "arg_b"], [], 1, 1)
                body = [l.replace("arg_a", "a").replace("arg_b", "b") for l in body]
                src.append(f"fn {name}(a: {T}, b: {T}) -> {T} {{\n    var acc: {T} = {self.expr(['a', 'b'])}\n"
                           + "\n".join(body) + "\n    acc\n}\n")
                self.funcs.append((name, "pure", None))
        body = ["    var acc: " + T + " = " + self.lit(),
                f"    var p = P {{ a: {self.lit()}, b: {self.lit()} }}",
                f"    var arr = [{', '.join(self.lit() for _ in range(n))}]"]
        body += self.block(["acc", "p.a", "p.b"], ["arr"], 0, 1)
        body.append(f"    let q = P {{ a: p.b, b: acc }}")
        body.append(f"    let c = {self.cond(['acc', 'p.a'])}")
        result = ["acc", "p.a", "p.b", "arr", "first(p)", "first(pick(p, q, c))", f"elem(arr, {r.randint(0, 9)})",
                  f"mk({r.randint(0, 6)}, acc, p.a)", f"[mk({r.randint(0, 6)}, p.b, acc), mk({r.randint(0, 6)}, acc, acc)]"]
        rt = ", ".join([T, T, T, f"[{T}; {n}]", T, T, T, "V", "[V; 2]"])
        src.append(f"fn main() -> ({rt}) {{\n" + "\n".join(body) + f"\n    ({', '.join(result)})\n}}\n")
        return "\n".join(src)


def eq_program(r):
    """`==` and `!=` on random nested types: structs, enums, tuples, arrays,
    `Option`, a generic struct, and types with an `eq` of their own that prints
    when it runs. Returns the program and its output: this generator compares
    the values itself, part by part in declaration order, up to the first
    difference (spec/semantics.md §4.9)."""
    decls, out = [], []

    # A type is (source, random value, value near another, literal, equal).
    def base():
        c = r.randrange(5)
        if c == 0:
            return "i64", lambda: r.randint(-3, 3), str
        if c == 1:
            return "bool", lambda: r.random() < 0.5, lambda v: "true" if v else "false"
        if c == 2:
            return "str", lambda: r.choice(["", "a", "ab", "é"]), lambda v: f'"{v}"'
        if c == 3:
            return "char", lambda: r.choice("xyé"), lambda v: f"'{v}'"
        nan = float("nan")
        return "f64", lambda: r.choice([0.0, -0.0, 1.5, nan]), lambda v: "(0.0 / 0.0)" if v != v else f"({v!r})"

    def simple():
        n, new, lit = base()
        return n, new, lambda v: new(), lit, lambda a, b: a == b

    def fields(ts):
        """The parts `ts` side by side: values are lists."""
        def near(v):
            v = list(v)
            if v:
                k = r.randrange(len(v))
                v[k] = ts[k][2](v[k])
            return v
        return (lambda: [t[1]() for t in ts], near,
                lambda a, b: all(t[4](x, y) for t, x, y in zip(ts, a, b)))

    def custom():
        k = len(decls)
        m = r.randint(2, 3)
        decls.append(f"struct C{k} {{\n    id: i64\n    junk: i64\n}}\nimpl Eq for C{k} {{\n    fn eq(self, other: Self) -> bool {{\n"
                     f"        io.print({k})\n        io.print(self.id)\n        self.id % {m} == other.id % {m}\n    }}\n}}\n")

        def eq(a, b):
            out.extend([str(k), str(a[0])])
            return a[0] % m == b[0] % m
        new = lambda: (r.randint(0, 5), r.randint(0, 9))
        return f"C{k}", new, lambda v: new(), lambda v: f"C{k} {{ id: {v[0]}, junk: {v[1]} }}", eq

    def typ(d):
        c = r.randrange(9) if d < 3 else r.randrange(2) * 8
        if c == 0:
            return simple()
        if c == 8:
            return custom()
        if c == 1:
            t = typ(d + 1)
            n = r.randint(0, 3)
            new, near, eq = fields([t] * n)
            return f"[{t[0]}; {n}]", new, near, lambda v: f"[{', '.join(map(t[3], v))}]", eq
        if c == 2:
            ts = [typ(d + 1) for _ in range(r.randint(2, 3))]
            new, near, eq = fields(ts)
            return f"({', '.join(t[0] for t in ts)})", new, near, lambda v: f"({', '.join(t[3](x) for t, x in zip(ts, v))})", eq
        if c == 3:
            t = typ(d + 1)
            new = lambda: None if r.random() < 0.3 else [t[1]()]
            return (f"Option<{t[0]}>", new, lambda v: new() if v is None or r.random() < 0.3 else [t[2](v[0])],
                    lambda v: f"none<{t[0]}>()" if v is None else f"Some({t[3](v[0])})",
                    lambda a, b: a is None and b is None if a is None or b is None else t[4](a[0], b[0]))
        if c == 4:
            t = typ(d + 1)
            new, near, eq = fields([t, simple_int])
            return f"G<{t[0]}>", new, near, lambda v: f"G {{ v: {t[3](v[0])}, n: {v[1]} }}", eq
        if c in (5, 6):
            ts = [typ(d + 1) for _ in range(r.randint(0, 4))]
            k = len(decls)
            decls.append(f"struct S{k} {{\n" + "".join(f"    f{i}: {t[0]}\n" for i, t in enumerate(ts)) + f"}}\nimpl Eq for S{k} {{}}\n")
            new, near, eq = fields(ts)
            return (f"S{k}", new, near,
                    lambda v: f"S{k} {{ {', '.join(f'f{i}: {t[3](x)}' for i, (t, x) in enumerate(zip(ts, v)))} }}", eq)
        vs = [[typ(d + 1) for _ in range(r.randint(0, 2))] for _ in range(r.randint(1, 4))]
        named = [r.random() < 0.4 for _ in vs]
        k = len(decls)
        decls.append(f"enum E{k} {{\n" + "".join(
            f"    V{i}" + ("" if not ts else f" {{ {', '.join(f'f{j}: {t[0]}' for j, t in enumerate(ts))} }}" if named[i] else
                          f"({', '.join(t[0] for t in ts)})") + ",\n" for i, ts in enumerate(vs)) + f"}}\nimpl Eq for E{k} {{}}\n")
        parts = [fields(ts) for ts in vs]

        def new():
            i = r.randrange(len(vs))
            return i, parts[i][0]()

        def lit(v):
            i, xs = v
            ls = [t[3](x) for t, x in zip(vs[i], xs)]
            return f"E{k}.V{i}" + ("" if not ls else f" {{ {', '.join(f'f{j}: {x}' for j, x in enumerate(ls))} }}" if named[i] else f"({', '.join(ls)})")
        return (f"E{k}", new, lambda v: new() if r.random() < 0.3 else (v[0], parts[v[0]][1](v[1])), lit,
                lambda a, b: a[0] == b[0] and parts[a[0]][2](a[1], b[1]))

    simple_int = ("i64", lambda: r.randint(0, 2), lambda v: r.randint(0, 2), str, lambda a, b: a == b)
    body = ""
    for k in range(3):
        t = typ(0)
        a = t[1]()
        b = a if r.random() < 0.35 else t[2](a) if r.random() < 0.8 else t[1]()
        body += f"    let a{k}: {t[0]} = {t[3](a)}\n    let b{k}: {t[0]} = {t[3](b)}\n"
        for src, x, y, flip in ((f"a{k} == b{k}", a, b, False), (f"a{k} != b{k}", a, b, True), (f"b{k} == a{k}", b, a, False),
                                (f"a{k} == a{k}", a, a, False), (f"same(a{k}, b{k})", a, b, False), (f"has([b{k}], a{k})", b, a, False)):  # moves b
            body += f"    io.print({src})\n"
            v = t[4](x, y) != flip
            out.append("true" if v else "false")
    src = ("use std.io\nstruct G<T> {\n    v: T\n    n: i64\n}\nimpl<T: Eq> Eq for G<T> {}\n" + "".join(decls) +
           "fn none<T>() -> Option<T> = None\nfn same<T: Eq>(a: T, b: T) -> bool = a.eq(b)\n"
           "fn has<T: Eq, const N: usize>(xs: [T; N], x: T) -> bool {\n    for i in 0..xs.len { if xs[i] == x { return true } }\n    false\n}\n"
           f"fn main() {{\n{body}}}\n")
    return src, "\n".join(out)


def ord_program(r):
    """`<`, `>`, `<=`, `>=` and `cmp` on random nested types, some with a `cmp`
    of their own that prints when it runs. Returns the program and its output:
    this generator orders the values itself, by the first part that differs in
    declaration order (spec/semantics.md §4.10)."""
    decls, out = [], []

    # A type is (source, random value, value near another, literal, order),
    # where the order of two values is -1, 0 or 1.
    def three(a, b):
        return (a > b) - (a < b)

    def simple():
        n, new, lit = r.choice([
            ("i64", lambda: r.randint(-2, 2), str),
            ("u8", lambda: r.choice([0, 1, 127, 128, 255]), str),
            ("i128", lambda: r.choice([-1, 0, 1 << 64, (1 << 64) + 1, -(1 << 90)]), str),
            ("str", lambda: r.choice(["", "a", "ab", "b", "é", "z"]), lambda v: f'"{v}"'),
            ("char", lambda: r.choice("axé€"), lambda v: f"'{v}'")])
        key = (lambda v: v.encode()) if n in ("str", "char") else lambda v: v
        return n, new, lambda v: new(), lit, lambda a, b: three(key(a), key(b))

    def fields(ts):
        """The parts `ts` side by side: values are lists."""
        def near(v):
            v = list(v)
            if v:
                k = r.randrange(len(v))
                v[k] = ts[k][2](v[k])
            return v

        def order(a, b):
            for t, x, y in zip(ts, a, b):
                o = t[4](x, y)
                if o:
                    return o
            return 0
        return lambda: [t[1]() for t in ts], near, order

    def custom():
        k = len(decls)
        m, down = r.randint(2, 4), r.random() < 0.5
        a, b = ("other", "self") if down else ("self", "other")
        decls.append(f"struct C{k} {{\n    id: i64\n    junk: f64\n}}\nimpl Eq for C{k} {{\n    fn eq(self, other: Self) -> bool = self.id % {m} == other.id % {m}\n}}\n"
                     f"impl Ord for C{k} {{\n    fn cmp(self, other: Self) -> Ordering {{\n        io.print({k})\n        io.print(self.id)\n"
                     f"        ({a}.id % {m}).cmp({b}.id % {m})\n    }}\n}}\n")

        def order(x, y):
            out.extend([str(k), str(x[0])])
            o = three(x[0] % m, y[0] % m)
            return -o if down else o
        new = lambda: (r.randint(0, 5), r.choice([0.5, 1.5]))
        return f"C{k}", new, lambda v: new(), lambda v: f"C{k} {{ id: {v[0]}, junk: {v[1]} }}", order

    def variants(rank, t0, t1):
        """The order of `Option` and `Result`: variant first, then its value."""
        def order(a, b):
            if a[0] != b[0]:
                return three(rank[a[0]], rank[b[0]])
            t = (t0, t1)[a[0]]
            return t[4](a[1], b[1]) if t else 0
        return order

    def typ(d):
        c = r.randrange(10) if d < 3 else r.randrange(2) * 9
        if c == 0:
            return simple()
        if c == 9:
            return custom()
        if c == 1:
            t = typ(d + 1)
            n = r.randint(0, 3)
            new, near, order = fields([t] * n)
            return f"[{t[0]}; {n}]", new, near, lambda v: f"[{', '.join(map(t[3], v))}]", order
        if c == 2:
            ts = [typ(d + 1) for _ in range(r.randint(2, 3))]
            new, near, order = fields(ts)
            return f"({', '.join(t[0] for t in ts)})", new, near, lambda v: f"({', '.join(t[3](x) for t, x in zip(ts, v))})", order
        if c in (3, 4):
            t0 = typ(d + 1)
            t1 = typ(d + 1) if c == 4 else None
            ts = (t0, t1)

            def new():
                i = int(r.random() < 0.4)
                return i, ts[i][1]() if ts[i] else None

            def near(v):
                return new() if ts[v[0]] is None or r.random() < 0.3 else (v[0], ts[v[0]][2](v[1]))
            if c == 3:
                return (f"Option<{t0[0]}>", new, near,
                        lambda v: f"none<{t0[0]}>()" if v[0] else f"Some({t0[3](v[1])})", variants((0, 1), t0, None))
            of = f"<{t0[0]}, {t1[0]}>"
            return (f"Result{of}", new, near,
                    lambda v: f"{('ok', 'err')[v[0]]}{of}({ts[v[0]][3](v[1])})", variants((0, 1), t0, t1))
        if c == 5:
            t = typ(d + 1)
            new, near, order = fields([t, simple_int])
            return f"G<{t[0]}>", new, near, lambda v: f"G {{ v: {t[3](v[0])}, n: {v[1]} }}", order
        if c in (6, 7):
            ts = [typ(d + 1) for _ in range(r.randint(0, 4))]
            k = len(decls)
            decls.append(f"struct S{k} {{\n" + "".join(f"    f{i}: {t[0]}\n" for i, t in enumerate(ts)) + f"}}\nimpl Eq for S{k} {{}}\nimpl Ord for S{k} {{}}\n")
            new, near, order = fields(ts)
            return (f"S{k}", new, near,
                    lambda v: f"S{k} {{ {', '.join(f'f{i}: {t[3](x)}' for i, (t, x) in enumerate(zip(ts, v)))} }}", order)
        vs = [[typ(d + 1) for _ in range(r.randint(0, 2))] for _ in range(r.randint(1, 4))]
        k = len(decls)
        decls.append(f"enum E{k} {{\n" + "".join(
            f"    V{i}" + (f"({', '.join(t[0] for t in ts)})" if ts else "") + ",\n" for i, ts in enumerate(vs)) +
            f"}}\nimpl Eq for E{k} {{}}\nimpl Ord for E{k} {{}}\n")
        parts = [fields(ts) for ts in vs]

        def new():
            i = r.randrange(len(vs))
            return i, parts[i][0]()

        def lit(v):
            ls = [t[3](x) for t, x in zip(vs[v[0]], v[1])]
            return f"E{k}.V{v[0]}" + (f"({', '.join(ls)})" if ls else "")
        return (f"E{k}", new, lambda v: new() if r.random() < 0.3 else (v[0], parts[v[0]][1](v[1])), lit,
                lambda a, b: three(a[0], b[0]) or parts[a[0]][2](a[1], b[1]))

    simple_int = ("i64", lambda: r.randint(0, 2), lambda v: r.randint(0, 2), str, three)
    yes = lambda v: "true" if v else "false"
    names = {-1: "Less", 0: "Equal", 1: "Greater"}
    body = ""
    for k in range(3):
        t = typ(0)
        a = t[1]()
        b = a if r.random() < 0.25 else t[2](a) if r.random() < 0.8 else t[1]()
        body += f"    let a{k}: {t[0]} = {t[3](a)}\n    let b{k}: {t[0]} = {t[3](b)}\n"
        for src, x, y, show in (
                (f"a{k} < b{k}", a, b, lambda o: yes(o < 0)), (f"a{k} > b{k}", a, b, lambda o: yes(o > 0)),
                (f"a{k} <= b{k}", a, b, lambda o: yes(o <= 0)), (f"a{k} >= b{k}", a, b, lambda o: yes(o >= 0)),
                (f"b{k} < a{k}", b, a, lambda o: yes(o < 0)), (f"a{k} <= a{k}", a, a, lambda o: yes(o <= 0)),
                (f"name(a{k}.cmp(b{k}))", a, b, names.get), (f"name(order(b{k}, a{k}))", b, a, names.get),
                (f"above([b{k}], a{k})", b, a, lambda o: yes(o > 0))):  # moves b
            body += f"    io.print({src})\n"
            out.append(show(t[4](x, y)))
    src = ("use std.io\nstruct G<T> {\n    v: T\n    n: i64\n}\nimpl<T: Eq> Eq for G<T> {}\nimpl<T: Ord> Ord for G<T> {}\n" + "".join(decls) +
           "fn none<T>() -> Option<T> = None\nfn ok<T, E>(x: own T) -> Result<T, E> = Ok(x)\nfn err<T, E>(x: own E) -> Result<T, E> = Err(x)\n"
           "fn name(o: Ordering) -> str = match o { Less => \"Less\", Equal => \"Equal\", Greater => \"Greater\" }\n"
           "fn order<T: Ord>(a: T, b: T) -> Ordering = a.cmp(b)\n"
           "fn above<T: Ord, const N: usize>(xs: [T; N], x: T) -> bool {\n    for i in 0..xs.len { if xs[i] > x { return true } }\n    false\n}\n"
           f"fn main() {{\n{body}}}\n")
    return src, "\n".join(out)


def print_program(r):
    """Prints on the way through calls, operands, short circuits, branches,
    loops, `match` and closures, sometimes ended by a trap. Returns the program
    and (exit status, output): this generator follows the order of evaluation
    itself. Nothing may be moved, dropped, repeated, or printed by a path that
    is not taken."""
    out = []
    st = {"x": 0}

    class Trap(Exception):
        pass

    def num(d):
        """(source, evaluate) of an i64"""
        c = r.randrange(9) if d < 4 else 0
        k = r.randint(0, 99)
        if c <= 1:
            def leaf():
                out.append(str(k))
                return k
            return f"p({k})", leaf
        if c == 2:
            (a, f), (b, g) = num(d + 1), num(d + 1)
            op = r.choice(["+%", "-%", "^"])

            def two():
                x, y = f(), g()
                v = x + y if op == "+%" else x - y if op == "-%" else x ^ y
                return (v + (1 << 63)) % (1 << 64) - (1 << 63)
            return f"({a} {op} {b})", two
        if c == 3:
            (q, h), (a, f), (b, g) = cond(d + 1), num(d + 1), num(d + 1)
            return f"(if {q} {{ {a} }} else {{ {b} }})", lambda: f() if h() else g()
        if c == 4:
            args, j = [num(d + 1) for _ in range(3)], r.randrange(3)

            def call():
                a = [f() for _, f in args]
                out.append("call")
                return a[j]
            return f"take{j}({', '.join(a for a, _ in args)})", call
        if c == 5:
            (a, f), (b, g), (e, h) = num(d + 1), num(d + 1), num(d + 1)
            return f"(match ({a}) & 1023 {{ v if v % 3 == 0 => {b}, _ => {e} }})", lambda: (g if f() % 1024 % 3 == 0 else h)()
        if c == 6:
            def bump():
                st["x"] += 1
                out.append(str(st["x"]))
                return st["x"]
            return "bump(&x)", bump
        if c == 7:
            (a, f), n = num(d + 1), r.randint(0, 3)

            def loop():
                v = 0
                for i in range(n):
                    out.append("i" if i % 2 else "true")
                    v ^= f()
                return v
            return (f"{{ var v: i64 = 0\n    for i in 0..{n} {{\n        if i % 2 == 0 {{ io.print(true) }} else {{ io.print('i') }}\n"
                    f"        v = v ^ {a}\n    }}\n    v }}"), loop
        a, f = num(d + 1)

        def div():
            v = f() % 32
            if v == 0:
                raise Trap
            return 1000 // v
        return f"(1000 / ({a} & 31))", div

    def cond(d):
        c = r.randrange(4) if d < 4 else 0
        k = r.randint(0, 1)
        if c == 0:
            def leaf():
                out.append("yes" if k else "no")
                return bool(k)
            return f"q({'true' if k else 'false'})", leaf
        (a, f), (b, g) = cond(d + 1), cond(d + 1)
        if c == 1:
            return f"({a} && {b})", lambda: f() and g()
        if c == 2:
            return f"({a} || {b})", lambda: f() or g()
        return f"!{a}", lambda: not f()

    body, status, trapped = "", 0, False
    for k in range(r.randint(2, 5)):
        src, ev = num(0)
        body += f"    let r{k} = {src}\n    io.print(r{k})\n"
        if not trapped:
            try:
                out.append(str(ev()))
            except Trap:
                trapped = True
    src = ("use std.io\nfn p(k: i64) -> i64 {\n    io.print(k)\n    k\n}\n"
           "fn q(b: bool) -> bool {\n    io.print(if b { \"yes\" } else { \"no\" })\n    b\n}\n"
           + "".join(f"fn take{j}(a: i64, b: i64, c: i64) -> i64 {{\n    io.print(\"call\")\n    {'abc'[j]}\n}}\n" for j in range(3)) +
           "fn bump(x: inout i64) -> i64 {\n    x += 1\n    io.print(x)\n    x\n}\n"
           f"fn main() {{\n    var x: i64 = 0\n{body}}}\n")
    return src, (101 if trapped else 0, "\n".join(out))


def conv_program(r):
    """Checked conversions between random pairs of number types, at the edges
    of both. Returns the program and its answer: each conversion is worked out
    here with exact arithmetic (spec/semantics.md §4.8) and compared inside
    the program."""
    kinds = list(INT_TYPES) + ["f32", "f64"]
    digits = {"f32": 24, "f64": 53}

    def nearest(q, t):
        """The value of type t nearest to the rational q, ties to even; None
        if it is not finite."""
        if q == 0:
            return Fraction(0)
        a, e = abs(q), 0
        while a >= Fraction(2) ** (e + 1):
            e += 1
        while a < Fraction(2) ** e:
            e -= 1
        e = max(e, {"f32": -126, "f64": -1022}[t])
        ulp = Fraction(2) ** (e - digits[t] + 1)
        a = round(a / ulp) * ulp  # Fraction rounds ties to even
        if a >= Fraction(2) ** {"f32": 128, "f64": 1024}[t]:
            return None
        return a if q > 0 else -a

    def flt(q, t):
        """A literal of a finite value (its double's shortest digits)."""
        s = repr(float(q))
        if "e" not in s and "." not in s:
            s += ".0"
        return (f"(-{s[1:]}{t})" if s[0] == "-" else s + t)

    def near(q, t):
        """q as a value of type t, or one of its neighbours."""
        k = r.choice([-1, 0, 0, 1])
        if t in INT_TYPES:
            lo, hi = rng(t)
            n = int(q) if abs(q) < 1 << 130 else (hi if q > 0 else lo)
            return Fraction(min(hi, max(lo, n + k)))
        x = nearest(q, t)
        if x is None:
            x = (1 if q > 0 else -1) * (2 - Fraction(2) ** (1 - digits[t])) * Fraction(2) ** {"f32": 127, "f64": 1023}[t]
        if k and x:
            e = math.frexp(float(x))[1] - digits[t]
            if e > {"f32": -149, "f64": -1074}[t]:
                y = nearest(x + k * Fraction(2) ** e, t)
                x = x if y is None else y
        return x

    def value(f, t):
        lo, hi = rng(r.choice([k for k in kinds if k in INT_TYPES])) if t in digits or r.random() < 0.2 else rng(t)
        base = r.choice([lo, hi, lo - 1, hi + 1, 0, 1, -1, Fraction(-1, 2), Fraction(-999, 1000), hi + Fraction(1, 2), lo - Fraction(1, 2),
                         1 << 24, (1 << 24) + 1, 1 << 53, (1 << 53) + 1, (1 << 128) - (1 << 103), (1 << 128) - (1 << 104),
                         r.randint(lo, hi), r.randint(-300, 300), Fraction(r.randint(-10**6, 10**6), 1000),
                         (r.getrandbits(r.choice([24, 25, 53, 54])) * 2 + 1) << r.randint(0, 70),
                         Fraction(r.choice([1, -1, 3])) * Fraction(2) ** r.randint(-160, 140)])
        return near(Fraction(base), f)

    fs, main, n = "", "", 0
    for k in range(8):
        f, t = r.choice(kinds), r.choice(kinds)
        xs, want = [], []
        for _ in range(6):
            if f in digits and r.random() < 0.12:
                c = r.choice(["nan", "inf", "-inf"])
                xs.append({"nan": f"(0.0{f} / 0.0{f})", "inf": f"(1.0{f} / 0.0{f})", "-inf": f"(-1.0{f} / 0.0{f})"}[c])
                want.append("None => true, Some(_) => false" if t in INT_TYPES else
                            "None => false, Some(v) => v != v" if c == "nan" else
                            f"None => false, Some(v) => v == {xs[-1].replace(f, t)}")
                continue
            q = value(f, t)
            xs.append(flt(q, f) if f in digits else lit(int(q), f))
            if t in INT_TYPES:
                y = math.trunc(q)
                lo, hi = rng(t)
                want.append(f"None => false, Some(v) => v == {lit(y, t)}" if lo <= y <= hi else "None => true, Some(_) => false")
            else:
                y = nearest(q, t)
                want.append("None => true, Some(_) => false" if y is None else f"None => false, Some(v) => v == {flt(y, t)}")
        checks = "".join(f"    if !(match xs[zero + {j}].to_{t}() {{ {w} }}) {{ bad += {1 << j} }}\n" for j, w in enumerate(want))
        fs += f"// {f} to {t}\nfn c{k}(xs: [{f}; 6], zero: usize) -> u32 {{\n    var bad: u32 = 0\n{checks}    bad\n}}\n"
        main += f"c{k}([{', '.join(xs)}], zero), "
        n += 1
    # `zero` is 0, but LLVM does not know: the conversions happen at run time.
    src = (f"{fs}fn hidden(start: u64) -> usize {{\n    var n = start\n    var steps: usize = 0\n    while n != 1 {{\n"
           f"        n = if n % 2 == 0 {{ n / 2 }} else {{ 3 * n + 1 }}\n        steps += 1\n    }}\n    steps - 111\n}}\n"
           f"fn main() -> [u32; {n}] {{\n    let zero = hidden(27)\n    [{main[:-2]}]\n}}\n")
    return src, "[" + ", ".join(["0"] * n) + "]"


def branch_program(r):
    """Branches on a bit of data whose arms compute and check, and arithmetic
    with a constant: the MLIR path computes both arms ahead (spec/mlir.md §6)
    and tests a constant operand's overflow by a comparison. Operands sit at
    the edges, so that an arm not taken would often trap: it must not, and the
    arm taken must trap as in the interpreter."""
    t = r.choice([k for k in INT_TYPES for _ in range(4 if k in ("i32", "u32", "i64", "u64") else 1)])
    signed, w = INT_TYPES[t]
    lo, hi = rng(t)
    small = lambda: r.choice([1, 2, 3, 5, 7, 10, 31, 100] + ([-1, -2, -3, -10] if signed else []))

    def edges(op, c):
        """The largest and smallest x for which `x op c` fits."""
        if op == "+":
            return min(hi, hi - c), max(lo, lo - c)
        if op == "-":
            return min(hi, hi + c), max(lo, lo + c)
        a, b = (hi, lo) if c > 0 else (lo, hi)  # toward zero
        q = lambda n: abs(n) // abs(c) * (1 if (n < 0) == (c < 0) else -1)
        return min(hi, q(a)), max(lo, q(b))

    fs, probes = [], []
    for k in range(4):
        op, c = r.choice("***+-"), small()
        if r.random() < 0.3:
            c = r.randint(max(lo, -hi), hi) or 1
        swap = op != "-" and r.random() < 0.3
        fs.append(f"fn k{k}(x: {t}) -> {t} = " + (f"{lit(c, t)} {op} x\n" if swap else f"x {op} {lit(c, t)}\n"))
        top, bottom = edges(op, c)
        probes += [(k, x) for x in {top, bottom, max(top - 1, bottom)}]
        probes += [(k, x) for x in (top + 1, bottom - 1) if lo <= x <= hi and r.random() < 0.02]
    r.shuffle(probes)

    factors = [1]

    def arm(v):
        if r.random() < 0.4:  # the second check fails where the first just passes
            c = r.choice([2, 3, 5, 10])
            factors.append(c)
            return f"{v} * {c} {r.choice('+-') if signed else '+'} {r.randint(1, 9)}"
        e = r.choice([v, "x", "acc", v])
        for _ in range(r.randint(1, 3)):
            c = abs(small())
            e = r.choice([f"({e} * {c})", f"({e} + {c})", f"({e} - {c})", f"({e} / {r.choice([2, 4, 8, 3])})",
                          f"({e} +% {c})", f"({c} * {e})", f"({e} + y)", f"({e} >> {r.randrange(w)})", f"({e} ^ y)"])
        return e

    def cond():
        k = r.randrange(w - 1)
        return r.choice([lambda: "x % 2 == 0", lambda: "x % 2 != 0", lambda: "x & 1 == 1", lambda: "x & 1 == 0",
                         lambda: f"(x >> {k}) & 1 == 0", lambda: f"x & {1 << k} != 0", lambda: "n & 1 == 0", lambda: "acc & 1 == 0",
                         lambda: "x > y"])()

    def stmt(d=0):
        c = r.random()
        if c < 0.45:
            return f"acc = if {cond()} {{ {arm('x')} }} else {{ {arm('acc')} }}"
        if c < 0.6:
            return f"if {cond()} {{ acc = {arm('acc')} }}"
        if c < 0.75:
            return f"if {cond()} {{ acc = {arm('x')} }} else {{ hits += 1 }}"
        if c < 0.85:
            return f"if {cond()} {{ x = {arm('x')} }} else {{ x = {arm('x')} }}"
        if c < 0.95 and d < 2:
            return f"if {cond()} {{ {stmt(d + 1)} }} else {{ {stmt(d + 1)} }}"
        return "let t = acc\n        acc = x\n        x = t"

    calls = "".join(f"    out = out *% 31 +% k{k}({lit(x, t)})\n" for k, x in probes)
    body = "\n        ".join(stmt() for _ in range(r.randint(1, 3)))
    n = 6
    data = [r.randint(0, 100 if w > 8 else 12) for _ in range(n)]
    if r.random() < 0.6:  # one value at an edge, on either side of it
        c = r.choice(factors)
        data[r.randrange(n)] = min(hi, max(lo, r.choice([lo, hi] + [hi // c] * 4 + [-(-lo // c)] * 2) + r.choice([-2, -1, 0, 0, 0, 1])))
    if r.random() < 0.4:
        # Aimed: the second check of one arm fails for one value; that arm is
        # taken (a trap) or not (no trap), and is the first or the second.
        c = r.choice([2, 3, 5, 7])
        edge = hi // c
        first, second = f"x * {c} + {r.randint(hi - edge * c + 1, hi - edge * c + 9)}", r.choice(["x / 2", "x ^ 1", "acc ^ y", "(x / 4) + 1"])
        if r.random() < 0.5:
            first, second = second, first
        body = f"acc = if x & 1 == {r.randrange(2)} {{ {first} }} else {{ {second} }}" + ("" if r.random() < 0.7 else f"\n        {body}")
        data = [r.randint(0, 9) for _ in range(n)]
        data[r.randrange(n)] = edge
    return ("".join(fs) + f"fn run(xs: [{t}; {n}], y: {t}) -> ({t}, u32) {{\n    var acc: {t} = {r.randint(0, 40)}\n"
            f"    var hits: u32 = 0\n    var n: usize = 0\n    while n < {n} {{\n        var x = xs[n]\n        {body}\n"
            f"        n += 1\n    }}\n    (acc, hits)\n}}\n"
            f"fn main() -> ({t}, ({t}, u32), ({t}, u32)) {{\n    var out: {t} = 1\n{calls}"
            f"    let a = run([1, 2, 3, 4, 5, 6], 1)\n    let b = run([{', '.join(lit(x, t) for x in data)}], {r.randint(0, 9)})\n    (out, a, b)\n}}\n")


def call_program(r):
    """Calls with Copy arguments, whose later arguments write variables, often
    those that earlier ones name. Returns the program, its answer, and the
    places for which it must be refused, all worked out here from the rule of
    spec/purm.md (§3.1), so that a mistake of the frontend, which the
    interpreter and both backends would share, shows as well: arguments are
    evaluated left to right, and an argument that is a place, or a borrowed
    result, reserves it until the call returns."""
    lent = []      # the places reserved by the operands evaluated so far
    refused = set()

    def lend(l):
        lent.append(l.replace("[i]", "[..]"))

    def write(l):
        l = l.replace("[i]", "[..]")
        if any(l == x or l.startswith((x + ".", x + "[")) or x.startswith((l + ".", l + "[")) for x in lent):
            refused.add(l)
    M = 1 << 64
    st = {"x": 0, "y": 0, "i": 0, "p": [0, 0], "a": [0, 0, 0], "s": [0, 0, 0], "e": 0, "t": ""}
    text = ["ab", "cde", "", "fghi"]
    n = lambda: r.randint(0, 9)

    def lval():
        """(source, reader made when the place is evaluated)"""
        c = r.randrange(6)
        if c < 2:
            k = "xy"[c]
            return k, lambda: (lambda: st[k])
        if c == 2:
            j = r.randrange(2)
            return f"p.{j}", lambda: (lambda: st["p"][j])
        if c == 3:
            j = r.randrange(3)
            return f"s.{'uvw'[j]}", lambda: (lambda: st["s"][j])

        def elem():
            j = st["i"]
            return lambda: st["a"][j]
        return "a[i]", elem

    def writes():
        out, acts = [], []
        for _ in range(r.randint(1, 3)):
            c, v = r.randrange(8), n()
            if c < 2:
                k = "xy"[c]
                write(k)
                out.append(f"{k} = {v}"), acts.append(lambda k=k, v=v: st.__setitem__(k, v))
            elif c == 2:
                j = r.randrange(2)
                write(f"p.{j}")
                out.append(f"p.{j} = {v}"), acts.append(lambda j=j, v=v: st["p"].__setitem__(j, v))
            elif c == 3:
                j = r.randrange(3)
                write(f"s.{'uvw'[j]}")
                out.append(f"s.{'uvw'[j]} = {v}"), acts.append(lambda j=j, v=v: st["s"].__setitem__(j, v))
            elif c == 4:
                write("a[i]")
                out.append(f"a[i] = {v}"), acts.append(lambda v=v: st["a"].__setitem__(st["i"], v))
            elif c == 5:
                write("i")
                out.append(f"i = {v % 3}"), acts.append(lambda v=v: st.__setitem__("i", v % 3))
            elif c == 6:
                write("e")
                out.append(f"e = Option.Some({v})"), acts.append(lambda v=v: st.__setitem__("e", v))
            else:
                w = r.choice(text)
                write("t")
                out.append(f't = "{w}"'), acts.append(lambda w=w: st.__setitem__("t", w))
        return out, acts

    def arg(ty, d):
        """(source, evaluate): evaluate() returns the reader to call when the call starts."""
        if ty == "u64":
            c = r.random()
            if c < 0.4:
                l, f = lval()
                lend(l)
                return l, f
            if c < 0.5:
                (l, f), v = lval(), n()
                return f"{l} +% {v}", lambda: (lambda x: lambda: x)((f()() + v) % M)
            if c < 0.6:
                j = r.randrange(3)
                lend("a")
                return f"at(a, {j})", lambda: (lambda: st["a"][j])
            if c < 0.7:
                v = n()

                def bump():
                    st["x"] = (st["x"] + v) % M
                    x = st["x"]
                    return lambda: x
                write("x")
                return f"bump(&x, {v})", bump
            if c < 0.8 and d < 2:
                return call(d + 1)
            out, acts = writes()
            l, f = lval()
            lend(l)

            def block():
                for a in acts:
                    a()
                x = f()()
                return lambda: x
            return "{ " + "\n        ".join(out) + f"\n        {l} }}", block
        lend({"pair": "p", "opt": "e", "str": "t", "S": "s", "arr": "a"}[ty])
        if ty == "pair":
            return "p", lambda: (lambda: list(st["p"]))
        if ty == "opt":
            return "e", lambda: (lambda: st["e"])
        if ty == "str":
            return "t", lambda: (lambda: st["t"])
        if ty == "S":
            return "s", lambda: (lambda: list(st["s"]))
        return "a", lambda: (lambda: list(st["a"]))

    FS = {"f3": (["u64", "u64", "u64"], lambda a, b, c: a * 101 + b * 10007 + c),
          "fp": (["pair", "u64", "S"], lambda p, b, s: p[0] * 3 + p[1] * 1009 + b * 100003 + s[0] + s[2] * 11),
          "fe": (["opt", "u64", "u64"], lambda e, b, c: e * 7 + b * 509 + c * 65537),
          "ft": (["str", "arr", "u64"], lambda t, a, c: (1 if t == "ab" else 2 if t < "d" else 3) * 13 + a[0] + a[1] * 17 + a[2] * 257 + c * 4099),
          "s.m": (["u64", "u64"], lambda s, a, b: s[0] + s[1] * 19 + s[2] * 523 + a * 8191 + b),
          "h": (["u64", "u64", "u64"], lambda a, b, c: a * 101 + b * 10007 + c),
          "g": (["u64", "u64"], lambda a, b: a * 31 + b)}

    def call(d):
        name = r.choice(list(FS))
        tys, body = FS[name]
        depth = len(lent)
        if name == "s.m":
            lend("s")
        args = [arg(t, d) for t in tys]
        del lent[depth:]

        def ev():
            got = [lambda: list(st["s"])] if name == "s.m" else []
            for _, f in args:
                v = f()
                if name == "h":
                    x = v()
                    v = lambda x=x: x
                got.append(v)
            x = body(*[g() for g in got]) % M
            return lambda: x
        return f"{name}({', '.join(a for a, _ in args)})", ev

    st.update(x=n(), y=n(), i=r.randrange(3), p=[n(), n()], a=[n(), n(), n()], s=[n(), n(), n()], e=n(), t=r.choice(text))
    init = (f"    var x: u64 = {st['x']}\n    var y: u64 = {st['y']}\n    var i: usize = {st['i']}\n"
            f"    var p: (u64, u64) = ({st['p'][0]}, {st['p'][1]})\n    var a: [u64; 3] = {st['a']}\n"
            f"    var s = S {{ u: {st['s'][0]}, v: {st['s'][1]}, w: {st['s'][2]} }}\n"
            f"    var e: Option<u64> = Option.Some({st['e']})\n    var t = \"{st['t']}\"\n    let h = f3\n    var acc: u64 = 0\n")
    body = ""
    acc = 0
    legal = r.random() < 0.7
    for _ in range(r.randint(4, 8) if legal else r.randint(1, 3)):
        while True:
            src, ev = call(0)
            if legal != bool(refused) or (body and not legal):
                break
            refused.clear()
        if refused:
            body += f"    let r{len(body)} = {src}\n"
            continue
        acc = (acc * 1000003 + ev()()) % M
        body += f"    let r{len(body)} = {src}\n    acc = acc *% 1000003 +% r{len(body)}\n"
    src = ("struct S {\n    u: u64\n    v: u64\n    w: u64\n}\nimpl Copy for S {}\nimpl S {\n"
           "    fn m(self, a: u64, b: u64) -> u64 = self.u +% self.v *% 19 +% self.w *% 523 +% a *% 8191 +% b\n}\n"
           "fn f3(a: u64, b: u64, c: u64) -> u64 = a *% 101 +% b *% 10007 +% c\n"
           "fn fp(p: (u64, u64), b: u64, s: S) -> u64 = p.0 *% 3 +% p.1 *% 1009 +% b *% 100003 +% s.u +% s.w *% 11\n"
           "fn fe(e: Option<u64>, b: u64, c: u64) -> u64 = (match e { Some(v) => v, None => 0 }) *% 7 +% b *% 509 +% c *% 65537\n"
           "fn ft(t: str, a: [u64; 3], c: u64) -> u64 = (if t == \"ab\" { 1u64 } else if t < \"d\" { 2u64 } else { 3u64 }) *% 13 +% a[0] +% a[1] *% 17 +% a[2] *% 257 +% c *% 4099\n"
           "fn g<T: Copy>(a: T, b: u64) -> u64 where T: Num1 = a.n() *% 31 +% b\n"
           "trait Num1 {\n    fn n(self) -> u64\n}\nimpl Num1 for u64 {\n    fn n(self) -> u64 = self\n}\n"
           "fn at(a: [u64; 3], j: usize) -> in u64 = a[j]\n"
           "fn bump(x: inout u64, by: u64) -> u64 {\n    x = x +% by\n    x\n}\n"
           f"fn main() -> u64 {{\n{init}{body}    acc\n}}\n")
    return src, str(acc), refused


def borrow_program(r):
    """Operands of every kind over values that are not Copy: places at any
    depth, borrowed results, blocks, `if`, `match` guards, comparisons, method
    receivers and closures, with moves, assignments and `&` inside. Returns the
    program, its answer, and the places for which it must be refused; the model
    of spec/purm.md (§3.1) is here, next to each form."""
    M = 1 << 64
    lent, refused = [], set()   # lent: paths, as tuples of steps; "[]" is any index
    st = {}

    def name(p):
        return p[0] + "".join("[..]" if x == "[]" else f".{x}" for x in p[1:])

    def lend(p):
        lent.append(p)

    def change(p):
        if any(p[:len(q)] == q[:len(p)] for q in lent):
            refused.add(name(p))

    # A place is (source, path, key), where key finds the value in `st`.
    def get(k):
        v = st
        for x in k:
            v = v[x]
        return v

    def put(k, v):
        d = st
        for x in k[:-1]:
            d = d[x]
        d[k[-1]] = v

    def place_r():
        v = r.choice("vw")
        c = r.randrange(4)
        if c < 2:
            f = "ab"[c]
            return f"{v}.p.{f}", (v, "p", f), (v, "p", f)
        if c == 2:
            i = r.randrange(2)
            return f"{v}.q[{i}]", (v, "q", "[]"), (v, "q", i)
        return f"{v}.r", (v, "r"), (v, "r")

    def place_int():
        c = r.randrange(4)
        if c < 2:
            return "xy"[c], ("xy"[c],), ("xy"[c],)
        s, p, k = place_r()
        return s + ".n", p + ("n",), k + ("n",)

    n = lambda: r.randint(0, 9)
    fresh_r = lambda: (lambda k: (f"R {{ n: {k} }}", lambda: {"n": k}))(n())

    def fresh_p():
        (a, f), (b, g) = fresh_r(), fresh_r()
        return f"P {{ a: {a}, b: {b} }}", lambda: {"a": f(), "b": g()}

    def fresh_v():
        k = n()
        return f"mk({k})", lambda: {"p": {"a": {"n": k}, "b": {"n": k + 1}}, "q": [{"n": k + 2}, {"n": k + 3}], "r": {"n": k + 4}}

    def stmt(d):
        """One statement that changes something: (source, action)."""
        c = r.randrange(7)
        if c == 0:
            s, p, k = place_int()
            e, f = num(d + 1)
            change(p)
            return f"{s} = {e}", lambda: put(k, f())
        if c == 1:
            s, p, k = place_r()
            e, f = fresh_r()
            change(p)
            return f"{s} = {e}", lambda: put(k, f())
        if c == 2:
            v = r.choice("vw")
            whole = r.random() < 0.5
            e, f = fresh_v() if whole else fresh_p()
            p = (v,) if whole else (v, "p")
            change(p)
            return f"{'.'.join(p)} = {e}", lambda: put(p, f())
        if c == 3:
            v, k = r.choice("vw"), n()
            change((v,))
            return f"set(&{v}, {k})", lambda: put((v,), fresh(k))
        if c == 4:
            s, p, k = place_r()
            m = n()
            change(p)
            return f"{s}.bump({m})", lambda: put(k + ("n",), (get(k)["n"] + m) % M)
        if c == 5:   # a move, and a new value in its place
            while True:
                s, p, k = place_r()
                if "[]" not in p:
                    break
            e, f = fresh_r()
            change(p)
            return f"eat({s})\n        {s} = {e}", lambda: put(k, f())
        change(("k",))
        return "k = (a, b) => a *% 5 +% b", lambda: put(("k",), 5)

    def fresh(k):
        return {"p": {"a": {"n": k}, "b": {"n": k + 1}}, "q": [{"n": k + 2}, {"n": k + 3}], "r": {"n": k + 4}}

    def block(d, tail):
        """`{ statements; tail }`; the tail decides what the block lends."""
        ss = [stmt(d) for _ in range(r.randint(1, 2))]
        t, f = tail()

        def ev():
            for _, a in ss:
                a()
            return f()
        return "{ " + "\n        ".join(s for s, _ in ss) + f"\n        {t} }}", ev

    def operand_r(d):
        """An `in` operand of type R. What it lends stays until the caller drops it."""
        c = r.randrange(8)
        if c < 3:
            s, p, k = place_r()
            lend(p)
            return s, lambda: get(k)
        if c == 3:
            v, i = r.choice("vw"), r.randrange(2)
            lend((v,))
            return f"at({v}, {i})", lambda: get((v, "q", i))
        if c == 4:   # tied to both, whichever it returns
            m = n()
            lend(("v",)), lend(("w",))
            return f"pick(v, w, {m})", lambda: get(("v" if m % 2 == 0 else "w", "r"))
        if c == 5:
            (s, p, k), (t, q, j) = place_r(), place_r()
            m = n()
            lend(p), lend(q)
            return f"if y > {m} {{ {s} }} else {{ {t} }}", (lambda y: lambda: get(k if y() > m else j))(lambda: get(("y",)))
        if c == 6 and d < 3:
            return block(d + 1, lambda: operand_r(3))
        return fresh_r()

    def operand_n(d):
        """An `in` operand of type u64: a place is reserved, though it is Copy."""
        c = r.randrange(6)
        if c < 2:
            s, p, k = place_int()
            lend(p)
            return s, lambda: get(k)
        if c == 2 and d < 3:
            return block(d + 1, lambda: operand_n(3))
        return num(d)

    def scoped(f):
        """The operands of one call: what they lend ends with it."""
        depth = len(lent)
        x = f()
        del lent[depth:]
        return x

    def num(d):
        """An owned u64: it lends nothing."""
        c = r.randrange(9) if d < 3 else 0
        if c < 2:
            if r.random() < 0.5:
                k = n()
                return str(k), lambda: k
            s, _, k = place_int()
            return f"({s} +% 1)", lambda: (get(k) + 1) % M

        def two():
            (a, f), (b, g) = operand_r(d + 1), operand_n(d + 1)
            return f"two({a}, {b})", lambda: (lambda x, y: (x["n"] * 101 + y) % M)(f(), g())

        def three():
            (a, f), (b, g), (e, h) = operand_n(d + 1), operand_r(d + 1), operand_n(d + 1)
            return f"three({a}, {b}, {e})", lambda: (lambda x, y, z: (x * 7 + y["n"] * 31 + z) % M)(f(), g(), h())

        def method():
            s, p, k = place_r()
            lend(p)
            b, g = operand_n(d + 1)
            return f"{s}.plus({b})", lambda: (lambda x, y: (x["n"] * 13 + y) % M)(get(k), g())

        def closure():
            lend(("k",))
            (a, f), (b, g) = operand_n(d + 1), operand_n(d + 1)
            return f"k({a}, {b})", lambda: (lambda m, x, y: (x * m + y) % M)(get(("k",)), f(), g())

        def compare():
            s, p, k = place_r()
            lend(p)
            b, g = operand_r(d + 1)
            op = r.choice(["==", "<"])
            return (f"(if ({s} {op} {b}) {{ 1u64 }} else {{ 2u64 }})",
                    lambda: (lambda x, y: 1 if (x["n"] == y["n"] if op == "==" else x["n"] < y["n"]) else 2)(get(k), g()))

        def guard():
            s, p, k = place_r()
            lend(p)
            a, act = stmt(d + 1)

            def ev():
                x = get(k)["n"]
                act()
                return (x + 3) % M
            return f"(match {s} {{\n        R {{ n }} if {{ {a}\n        false }} => n,\n        R {{ n }} => n +% 3,\n    }})", ev

        def own():
            s, _, k = place_int()
            x, f = block(d + 1, lambda: num(3))
            return f"owned({s}, {x})", lambda: (lambda a, b: (a * 17 + b) % M)(get(k), f())
        return scoped([two, three, method, closure, compare, guard, own][c - 2])

    st.update(v=fresh(n()), w=fresh(n()), x=n(), y=n(), k=3)
    init = (f"    var v = mk({st['v']['p']['a']['n']})\n    var w = mk({st['w']['p']['a']['n']})\n"
            f"    var x: u64 = {st['x']}\n    var y: u64 = {st['y']}\n    var k: fn(u64, u64) -> u64 = (a, b) => a *% 3 +% b\n    var acc: u64 = 0\n")
    legal = r.random() < 0.6
    body, acc = "", 0
    for i in range(r.randint(4, 8) if legal else r.randint(1, 2)):
        while True:
            src, ev = num(0)
            if legal != bool(refused) or (body and not legal):
                break
            refused.clear()
        body += f"    let r{i}: u64 = {src}\n    acc = acc *% 1000003 +% r{i}\n"
        if not refused:
            acc = (acc * 1000003 + ev()) % M
    end = "v.p.a.n +% v.p.b.n *% 3 +% v.q[0].n *% 5 +% v.q[1].n *% 7 +% v.r.n *% 11 +% w.r.n *% 13 +% x *% 17 +% y *% 19"
    v = st["v"]
    acc = (acc + v["p"]["a"]["n"] + v["p"]["b"]["n"] * 3 + v["q"][0]["n"] * 5 + v["q"][1]["n"] * 7 + v["r"]["n"] * 11 +
           st["w"]["r"]["n"] * 13 + st["x"] * 17 + st["y"] * 19) % M
    src = ("struct R {\n    n: u64\n}\nimpl Eq for R {}\nimpl Ord for R {}\nimpl R {\n    fn plus(self, k: u64) -> u64 = self.n *% 13 +% k\n"
           "    fn bump(inout self, k: u64) { self.n = self.n +% k }\n}\n"
           "struct P {\n    a: R\n    b: R\n}\nstruct V {\n    p: P\n    q: [R; 2]\n    r: R\n}\n"
           "fn mk(k: u64) -> V = V { p: P { a: R { n: k }, b: R { n: k +% 1 } }, q: [R { n: k +% 2 }, R { n: k +% 3 }], r: R { n: k +% 4 } }\n"
           "fn at(v: V, i: usize) -> in R = v.q[i]\nfn pick(v: V, w: V, k: u64) -> in R = if k % 2 == 0 { v.r } else { w.r }\n"
           "fn set(v: inout V, k: u64) { v = mk(k) }\nfn eat(r: own R) {}\nfn owned(a: own u64, b: u64) -> u64 = a *% 17 +% b\n"
           "fn two(r: R, k: u64) -> u64 = r.n *% 101 +% k\nfn three(a: u64, r: R, b: u64) -> u64 = a *% 7 +% r.n *% 31 +% b\n"
           f"fn main() -> u64 {{\n{init}{body}    acc +% {end}\n}}\n")
    return src, str(acc), refused


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("pegasus")
    ap.add_argument("native")
    ap.add_argument("runtime")
    ap.add_argument("--intops", type=int, default=0)
    ap.add_argument("--random", type=int, default=0)
    ap.add_argument("--floats", type=int, default=0)
    ap.add_argument("--strs", type=int, default=0)
    ap.add_argument("--places", type=int, default=0)
    ap.add_argument("--div128", type=int, default=0)
    ap.add_argument("--depth", type=int, default=0)
    ap.add_argument("--branches", type=int, default=0)
    ap.add_argument("--equality", type=int, default=0)
    ap.add_argument("--ordering", type=int, default=0)
    ap.add_argument("--prints", type=int, default=0)
    ap.add_argument("--conversions", type=int, default=0)
    ap.add_argument("--calls", type=int, default=0)
    ap.add_argument("--borrows", type=int, default=0)
    ap.add_argument("--large", type=int, default=0)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--clang", default="clang")
    ap.add_argument("--keep")
    ap.add_argument("--mutated")
    ap.add_argument("--mlir", help="pegasus-mlir: also build with the MLIR lowering (three-way test)")
    a = ap.parse_args()
    run = Runner(a)
    bad, counts = [], {}

    def tally(kind, st, detail, path, src=None):
        counts.setdefault(kind, {}).setdefault(st, 0)
        counts[kind][st] += 1
        listed = kind != "run" or os.path.basename(path) in RUN_UNSUPPORTED
        if st not in ALLOWED[kind] or (st == "unsupported" and not listed):
            bad.append(f"[{kind}] {path}: {st}: {detail}" + (f"\n----\n{src}----" if src else ""))

    for p in sorted(glob.glob(os.path.join(ROOT, "tests", "native", "*.peg"))):
        st, d = run.compare(p)
        tally("native", st, d, os.path.relpath(p, ROOT))
    for p in sorted(glob.glob(os.path.join(ROOT, "tests", "run", "*.peg"))):
        st, d = run.compare(p)
        tally("run", st, d, os.path.relpath(p, ROOT))
    r = random.Random(a.seed)
    work = tempfile.mkdtemp(prefix="pg-diff-src-")
    for k in range(a.intops):
        src = intop_program(r)
        p = os.path.join(work, f"op{k}.peg")
        open(p, "w", encoding="utf-8").write(src)
        st, d = run.compare(p)
        tally("intops", st, d, f"op{k}", src)
    for k in range(a.floats):
        src = float_program(r)
        p = os.path.join(work, f"flt{k}.peg")
        open(p, "w", encoding="utf-8").write(src)
        st, d = run.compare(p)
        tally("floats", st, d, f"flt{k}", src)
    for k in range(a.strs):
        src = str_program(r)
        p = os.path.join(work, f"str{k}.peg")
        open(p, "w", encoding="utf-8").write(src)
        st, d = run.compare(p)
        tally("strs", st, d, f"str{k}", src)
    for k in range(a.places):
        src = place_program(r)
        p = os.path.join(work, f"plc{k}.peg")
        open(p, "w", encoding="utf-8").write(src)
        st, d = run.compare(p)
        tally("places", st, d, f"plc{k}", src)
    for k in range(a.div128):
        src = div_program(r)
        p = os.path.join(work, f"div{k}.peg")
        open(p, "w", encoding="utf-8").write(src)
        st, d = run.compare(p)
        tally("div128", st, d, f"div{k}", src)
    # The first programs cover every kind of recursion at most `per` frames
    # below and above the limit; the rest are random.
    grid = [(kind, over) for over in (0, 1, -2, 3) for kind in DEPTH_KINDS]
    for k in range(a.depth):
        src = depth_program(r, *(grid[k] if k < len(grid) else (None, None)))
        p = os.path.join(work, f"dep{k}.peg")
        open(p, "w", encoding="utf-8").write(src)
        st, d = run.compare(p)
        tally("depth", st, d, f"dep{k}", src)
    for k in range(a.branches):
        src = branch_program(r)
        p = os.path.join(work, f"br{k}.peg")
        open(p, "w", encoding="utf-8").write(src)
        st, d = run.compare(p)
        tally("branches", st, d, f"br{k}", src)
    for k in range(a.equality):
        src, want = eq_program(r)
        p = os.path.join(work, f"eq{k}.peg")
        open(p, "w", encoding="utf-8").write(src)
        st, d = run.compare(p, want)
        tally("equality", st, d, f"eq{k}", src)
    for k in range(a.ordering):
        src, want = ord_program(r)
        p = os.path.join(work, f"ord{k}.peg")
        open(p, "w", encoding="utf-8").write(src)
        st, d = run.compare(p, want)
        tally("ordering", st, d, f"ord{k}", src)
    for k in range(a.prints):
        src, want = print_program(r)
        p = os.path.join(work, f"print{k}.peg")
        open(p, "w", encoding="utf-8").write(src)
        st, d = run.compare(p, want)
        tally("prints", st, d, f"print{k}", src)
    for k in range(a.conversions):
        src, want = conv_program(r)
        p = os.path.join(work, f"conv{k}.peg")
        open(p, "w", encoding="utf-8").write(src)
        st, d = run.compare(p, want)
        tally("conversions", st, d, f"conv{k}", src)
    for k in range(a.calls):
        src, want, refused = call_program(r)
        p = os.path.join(work, f"call{k}.peg")
        open(p, "w", encoding="utf-8").write(src)
        st, d = run.refuses(p, refused) if refused else run.compare(p, want)
        tally("calls", st, d, f"call{k}", src)
    for k in range(a.borrows):
        src, want, refused = borrow_program(r)
        p = os.path.join(work, f"bor{k}.peg")
        open(p, "w", encoding="utf-8").write(src)
        st, d = run.refuses(p, refused) if refused else run.compare(p, want)
        tally("borrows", st, d, f"bor{k}", src)
    for k in range(a.large):
        src = large_program(r)
        p = os.path.join(work, f"lrg{k}.peg")
        open(p, "w", encoding="utf-8").write(src)
        st, d = run.compare(p)
        tally("large", st, d, f"lrg{k}", src)
    for k in range(a.random):
        src = Gen(r).program()
        p = os.path.join(work, f"rand{k}.peg")
        open(p, "w", encoding="utf-8").write(src)
        st, d = run.compare(p)
        tally("random", st, d, f"rand{k}", src)
    if a.mutated:
        progs = open(a.mutated, "rb").read().split(b"\0")
        for k, prog in enumerate(progs):
            p = os.path.join(work, f"mut{k}.peg")
            open(p, "wb").write(prog)
            chk = subprocess.run([a.pegasus, "check", p], capture_output=True)
            if chk.returncode != 0:
                continue
            try:
                st, d = run.compare(p)
            except subprocess.TimeoutExpired:
                st, d = "timeout", ""
            tally("mutated", st, d, f"mut{k}", prog.decode("utf-8", "replace"))
    for line in bad[:10]:
        print(line)
    for kind, c in counts.items():
        print(f"{kind}: " + ", ".join(f"{v} {k}" for k, v in sorted(c.items())))
    print("backends: " + " and ".join(run.backends) + f"; {len(bad)} failures")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
