#!/usr/bin/env python3
"""Benchmarks of the native backends (bench/README.md).

    bench.py <pegasus> <pegasus-native> <runtime> [--mlir PEGASUS_MLIR]
             [--clang CLANG] [--runs N] [--timeout S] [--only NAME,...]
             [--json FILE] [--baseline FILE]

For every bench/programs/NAME.peg and its C twin NAME.c: the time of each
compilation stage, the size of the executable, and the median run time. The
outputs of all executables must agree (floats to 12 digits), so a benchmark
is also a correctness check. Exit status 1 if one fails, differs or exceeds
the timeout. The executables of a program run in turns, so that a slow spell
of the machine hits all of them alike.

--baseline compares with a file written by --json (bench/baseline.json is the
committed one). It compares best run times divided by the C twin's best time,
which carries over between similar machines where seconds do not. It reports and
never fails: moving a loop in memory alone can change a time (NATIVE-13).
C is the yardstick, not the goal: Pegasus also checks overflow,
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


def compare(results, base, kinds):
    """Best time over the C twin's best time: the baseline's, and now."""
    print("\n| Program | " + " | ".join(f"{k} / C, baseline | now | change" for k in kinds) + " |")
    print("|---" + "|---|---|---" * len(kinds) + "|")
    for name, res in results.items():
        cells = []
        for k in kinds:
            try:
                was, now = (x[k]["run_min_s"] / x["c"]["run_min_s"] for x in (base.get(name, {}), res))
                cells += [f"{was:.2f}×", f"{now:.2f}×", f"{(now / was - 1) * 100:+.0f} %"]
            except KeyError:  # new, failed or not in the baseline
                cells += ["—", "—", "—"]
        print(f"| {name} | " + " | ".join(cells) + " |")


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
    ap.add_argument("--baseline")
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
            except Failed as e:
                m["error"] = str(e)
                bad.append(f"{name} [{kind}]: {e}")
        times = {kind: [] for kind in res}
        for _ in range(a.runs):
            for kind, m in res.items():
                if "error" in m:
                    continue
                try:
                    t, out = timed([os.path.join(work, f"{name}.{kind}.exe")], a.timeout)
                    times[kind].append(t)
                    if kind == "c":
                        want = out
                    elif want is not None and not same(out, want):
                        raise Failed(f"output {out[:80]!r}, the C twin prints {want[:80]!r}")
                except Failed as e:
                    m["error"] = str(e)
                    bad.append(f"{name} [{kind}]: {e}")
        for kind, m in res.items():
            if "error" not in m:
                m["run_s"], m["run_min_s"] = statistics.median(times[kind]), min(times[kind])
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
    if a.baseline:
        compare(results, json.load(open(a.baseline, encoding="utf-8"))["results"], kinds)
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump({"machine": platform.processor() or platform.machine(), "system": platform.system(),
                       "runs": a.runs, "results": results}, f, indent=1, sort_keys=True)
    for b in bad:
        print("FAIL " + b)
    sys.exit(1 if bad else 0)


main()
