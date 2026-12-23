#!/usr/bin/env python3
"""Benchmarks of the native backends (bench/README.md).

    bench.py <pegasus> <pegasus-native> <runtime> [--mlir PEGASUS_MLIR]
             [--clang CLANG] [--runs N] [--timeout S] [--only NAME,...]
             [--json FILE]

For every bench/programs/NAME.peg and its C twin NAME.c: the time of each
compilation stage, the size of the executable, and the median run time. The
outputs of all executables must agree (floats to 12 digits), so a benchmark
is also a correctness check. Exit status 1 if one fails, differs or exceeds
the timeout. C is the yardstick, not the goal: Pegasus also checks overflow,
bounds and call depth.
"""
import argparse, glob, json, os, platform, statistics, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


class Failed(Exception):
    pass


def timed(args, timeout):
    t = time.perf_counter()
    try:
        r = subprocess.run(args, capture_output=True, encoding="utf-8", timeout=timeout)
    except subprocess.TimeoutExpired:
        raise Failed(f"more than {timeout} s")
    t = time.perf_counter() - t
    if r.returncode != 0:
        raise Failed(f"exit {r.returncode}: {r.stderr.strip()[-300:]}")
    return t, r.stdout.strip()


def same(a, b):
    try:
        return a == b or abs(float(a) - float(b)) <= 1e-12 * abs(float(b))
    except ValueError:
        return False


def main():
    ap = argparse.ArgumentParser()
    for x in ("pegasus", "native", "runtime"):
        ap.add_argument(x)
    ap.add_argument("--mlir")
    ap.add_argument("--clang", default="clang")
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--timeout", type=float, default=60)
    ap.add_argument("--only")
    ap.add_argument("--json")
    a = ap.parse_args()
    work = tempfile.mkdtemp(prefix="pg-bench-")
    libs = [] if os.name == "nt" else ["-lm"]
    results, bad = {}, []
    for src in sorted(glob.glob(os.path.join(ROOT, "bench", "programs", "*.peg"))):
        name = os.path.basename(src)[:-4]
        if a.only and name not in a.only.split(","):
            continue
        res = results[name] = {}
        want = None
        for kind in ["c", "direct"] + (["mlir"] if a.mlir else []):
            base = os.path.join(work, f"{name}.{kind}")
            exe = base + ".exe"
            m = res[kind] = {}
            try:
                if kind == "c":
                    m["clang_s"], _ = timed([a.clang, "-O2", "-o", exe, src[:-4] + ".c"] + libs, a.timeout)
                else:
                    m["frontend_s"], _ = timed([a.pegasus, "pirb", src, base + ".pirb"], a.timeout)
                    emit = [a.native] if kind == "direct" else [a.mlir, "lower"]
                    m["emit_s"], _ = timed(emit + [base + ".pirb", base + ".ll"], a.timeout)
                    m["clang_s"], _ = timed(
                        [a.clang, "-O2", "-Wno-override-module", "-o", exe, base + ".ll", a.runtime] + libs, a.timeout)
                m["size"] = os.path.getsize(exe)
                times, out = [], None
                for _ in range(a.runs):
                    t, out = timed([exe], a.timeout)
                    times.append(t)
                m["run_s"], m["run_min_s"] = statistics.median(times), min(times)
                if want is None:
                    want = out
                elif not same(out, want):
                    raise Failed(f"output {out[:80]!r}, the C twin prints {want[:80]!r}")
            except Failed as e:
                m["error"] = str(e)
                bad.append(f"{name} [{kind}]: {e}")
        print(f"{name}: done", file=sys.stderr)
    kinds = ["direct"] + (["mlir"] if a.mlir else [])
    build = lambda m: sum(m.get(k, 0) for k in ("frontend_s", "emit_s", "clang_s"))
    show = lambda m, f: "**failed**" if "error" in m else f(m)
    print("| Program | C run | " + " | ".join(f"{k} run | {k} / C | {k} build" for k in kinds) + " |")
    print("|---|---" + "|---|---|---" * len(kinds) + "|")
    for name, res in results.items():
        c = res["c"]
        cells = [show(c, lambda m: f"{m['run_s']:.3f} s")]
        for k in kinds:
            m = res[k]
            ratio = "—" if "error" in m or "error" in c else f"{m['run_s'] / c['run_s']:.2f}×"
            cells += [show(m, lambda m: f"{m['run_s']:.3f} s"), ratio, show(m, lambda m: f"{build(m):.2f} s")]
        print(f"| {name} | " + " | ".join(cells) + " |")
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump({"machine": platform.processor() or platform.machine(), "system": platform.system(),
                       "runs": a.runs, "results": results}, f, indent=1, sort_keys=True)
    for b in bad:
        print("FAIL " + b)
    sys.exit(1 if bad else 0)


main()
