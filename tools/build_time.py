#!/usr/bin/env python3
"""Build cost of the two native backends (bench/README.md, "Build time").

    build_time.py <pegasus> <pegasus-native> <runtime> <pegasus-mlir>
                  [--clang CLANG] [--runs N]

For every benchmark, and for generated programs of growing size: the best time
of each stage (the frontend, which both share; the IR emitter; clang -O2 with
the link) and the size of the executable. The backends take turns, and the
outputs must agree. A tool to run by hand; it gates nothing.
"""
import argparse, glob, os, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def generated(n):
    """`n` functions with a loop, branches, checks, a struct and calls."""
    fs = [f"""fn f{k}(p: P, n: i64) -> i64 {{
    var acc: i64 = p.x
    var i: i64 = 0
    while i < n {{
        if (acc ^ i) & 1 == 0 {{ acc += p.y / {k % 7 + 1} }} else {{ acc -= i % {k % 5 + 2} }}
        acc = acc *% {2 * k + 3} +% xs(i, {k})
        acc = acc >> 1
        i += 1
    }}
    {f'acc +% f{k - 1}(P {{ x: acc & 255, y: i }}, n / 2)' if k % 8 else 'acc'}
}}
""" for k in range(n)]
    return ("struct P {\n    x: i64\n    y: i64\n}\nfn xs(i: i64, k: i64) -> i64 {\n    let t: [i64; 4] = [k, i, 3, 5]\n    var s: i64 = 0\n"
            "    for v in t { s += v }\n    s\n}\n" + "".join(fs) + "fn main() -> i64 {\n    var s: i64 = 0\n"
            + "".join(f"    s = s ^ f{k}(P {{ x: {k}, y: 9 }}, 20)\n" for k in range(n)) + "    s\n}\n")


def main():
    ap = argparse.ArgumentParser()
    for x in ("pegasus", "native", "runtime", "mlir"):
        ap.add_argument(x)
    ap.add_argument("--clang", default="clang")
    ap.add_argument("--runs", type=int, default=5)
    a = ap.parse_args()
    work = tempfile.mkdtemp(prefix="pg-build-")
    programs = [(os.path.basename(p)[:-4], p) for p in sorted(glob.glob(os.path.join(ROOT, "bench", "programs", "*.peg")))]
    for n in (10, 100, 400):
        p = os.path.join(work, f"gen{n}.peg")
        with open(p, "w", encoding="utf-8") as f:
            f.write(generated(n))
        programs.append((f"{n} functions", p))

    def timed(args):
        t = time.perf_counter()
        r = subprocess.run(args, capture_output=True, encoding="utf-8")
        t = time.perf_counter() - t
        if r.returncode != 0:
            sys.exit(f"{' '.join(args)}: exit {r.returncode}: {(r.stderr + r.stdout).strip()[-500:]}")
        return t

    libs = [] if os.name == "nt" else ["-lm"]
    print("Times in ms.\n\n| Program | frontend | emit: direct | MLIR | clang: direct | MLIR | total: direct | MLIR | change | size: direct | MLIR |")
    print("|---" * 11 + "|")
    bad = 0
    for name, src in programs:
        base = os.path.join(work, "p")
        best = {}
        size, out = {}, {}
        for _ in range(a.runs):
            def note(k, t):
                best[k] = min(best.get(k, t), t)
            note("front", timed([a.pegasus, "pirb", src, base + ".pirb"]))
            for be, emit in (("direct", [a.native]), ("mlir", [a.mlir, "lower"])):
                ll, exe = f"{base}.{be}.ll", f"{base}.{be}.exe"
                note(be + ".emit", timed(emit + [base + ".pirb", ll]))
                note(be + ".clang", timed([a.clang, "-O2", "-Wno-override-module", "-o", exe, ll, a.runtime] + libs))
                size[be] = os.path.getsize(exe)
        for be in ("direct", "mlir"):
            r = subprocess.run([f"{base}.{be}.exe"], capture_output=True)
            out[be] = (r.returncode, r.stdout, r.stderr)
        if out["direct"] != out["mlir"]:
            bad += 1
            print(f"FAIL {name}: the outputs differ")
        ms = lambda k: f"{best[k] * 1000:.0f}"
        total = {be: best["front"] + best[be + ".emit"] + best[be + ".clang"] for be in ("direct", "mlir")}
        print(f"| {name} | {ms('front')} | {ms('direct.emit')} | {ms('mlir.emit')} | {ms('direct.clang')} | {ms('mlir.clang')} | "
              f"{total['direct'] * 1000:.0f} | {total['mlir'] * 1000:.0f} | {(total['mlir'] / total['direct'] - 1) * 100:+.0f} % | "
              f"{size['direct'] / 1024:.0f} KiB | {size['mlir'] / 1024:.0f} KiB |", flush=True)
    sys.exit(1 if bad else 0)


main()
