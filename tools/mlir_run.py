#!/usr/bin/env python3
"""Run hand-written PIR on both native paths (spec/mlir.md §5).

    mlir_run.py <pegasus> <pegasus-mlir> <pegasus-native> <runtime> [--clang CLANG]

For PIR the source language cannot express yet. Each module of
backend/mlir/tests/run is exported (unverified), certified by
`pegasus pirb-verify`, compiled by the direct emitter and by the MLIR
lowering, and both executables must produce the outcome named in its first
lines: `// expect-stdout:`, `// expect-stderr:` (first line), `// expect-exit:`.
"""
import argparse, glob, os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def main():
    ap = argparse.ArgumentParser()
    for a in ("pegasus", "mlir", "native", "runtime"):
        ap.add_argument(a)
    ap.add_argument("--clang", default="clang")
    a = ap.parse_args()
    work = tempfile.mkdtemp(prefix="pg-mlir-run-")
    files = sorted(glob.glob(os.path.join(ROOT, "backend", "mlir", "tests", "run", "*.mlir")))
    bad = []

    def must(name, args):
        r = subprocess.run(args, capture_output=True, text=True)
        if r.returncode != 0:
            bad.append(f"{name}: {os.path.basename(args[0])} failed ({r.returncode}): {(r.stdout + r.stderr)[-800:]}")
        return r.returncode == 0

    for p in files:
        name = os.path.basename(p)
        want = {"stdout": "", "stderr": "", "exit": None}
        for line in open(p, encoding="utf-8"):
            if line.startswith("// expect-"):
                k, v = line[len("// expect-"):].split(":", 1)
                want[k] = v.strip()
        base = os.path.join(work, name)
        if want["exit"] is None:
            bad.append(f"{name}: no expect-exit line")
            continue
        if not (must(name, [a.mlir, "export", p, base + ".unverified"]) and
                must(name, [a.pegasus, "pirb-verify", base + ".unverified", base + ".pirb"])):
            continue
        for be, cmd in (("direct", [a.native]), ("mlir", [a.mlir, "lower"])):
            ll, exe = f"{base}.{be}.ll", f"{base}.{be}.exe"
            # The flags of `pegasus build` (compiler/driver/src/main.rs).
            if not (must(f"{name} [{be}]", cmd + [base + ".pirb", ll]) and
                    must(f"{name} [{be}]", [a.clang, "-O2", "-Wno-override-module", "-o", exe, ll, a.runtime] + ([] if os.name == "nt" else ["-lm"]))):
                continue
            r = subprocess.run([exe], capture_output=True, encoding="utf-8", timeout=60)
            got = {"stdout": r.stdout.strip(), "stderr": (r.stderr.splitlines() or [""])[0], "exit": str(r.returncode)}
            if got != want:
                bad.append(f"{name} [{be}]: expected {want}, got {got}")
    for b in bad:
        print("FAIL " + b)
    print(f"hand-written PIR modules: {len(files)}, on both backends; {len(bad)} failures")
    sys.exit(1 if bad or not files else 0)


main()
