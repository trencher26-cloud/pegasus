#!/usr/bin/env python3
"""How `print` treats standard output (spec/native.md §4), for the interpreter
and both native backends.

    output_test.py <pegasus> <pegasus-native> <runtime> <clang> [<pegasus-mlir>]

Checked: a lot of output arrives complete; line breaks are "\\n" on every
platform; output and a trap's message arrive in order when both go to one
file; and output that cannot be written is a trap, not silence.
"""
import os, subprocess, sys, tempfile

pegasus, native, runtime, clang = sys.argv[1:5]
mlir = sys.argv[5] if len(sys.argv) > 5 else None  # not in every build
work = tempfile.mkdtemp(prefix="pg-output-")
failures = 0


def check(ok, what, detail=""):
    global failures
    if not ok:
        failures += 1
        print(f"FAIL {what} {detail}")


def variants(name, src):
    """The commands that run the program in each way."""
    peg = os.path.join(work, name + ".peg")
    with open(peg, "w", encoding="utf-8", newline="\n") as f:
        f.write(src)
    pirb = os.path.join(work, name + ".pirb")
    subprocess.run([pegasus, "pirb", peg, pirb], check=True)
    out = [("interpreter", [pegasus, "run", peg])]
    for be, emit in [("direct", [native])] + ([("mlir", [mlir, "lower"])] if mlir else []):
        ll, exe = os.path.join(work, f"{name}.{be}.ll"), os.path.join(work, f"{name}.{be}.exe")
        subprocess.run(emit + [pirb, ll], check=True)
        libs = [] if os.name == "nt" else ["-lm", "-lpthread"]
        subprocess.run([clang, "-O2", "-Wno-override-module", "-o", exe, ll, runtime] + libs, check=True)
        out.append((be, [exe]))
    return out


N = 50000
many = variants("many", f"use std.io\nfn main() -> str {{\n    for i in 0..{N} {{ io.print(i) }}\n    \"end\"\n}}\n")
want = b"".join(b"%d\n" % i for i in range(N)) + b'"end"\n'
for who, cmd in many:
    r = subprocess.run(cmd, capture_output=True)
    check(r.returncode == 0 and r.stdout == want and not r.stderr, f"{who}: {N} lines",
          f"exit {r.returncode}, {len(r.stdout)} of {len(want)} bytes")

trap = variants("trap", "use std.io\nfn main() -> i32 {\n    var d = 1\n    io.print(\"é\")\n    io.print('b')\n    d -= 1\n    1 / d\n}\n")
for who, cmd in trap:
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    check(r.returncode == 101 and r.stdout.startswith("é\nb\ntrap: attempt to divide by zero\n".encode()),
          f"{who}: output before the trap message", repr(r.stdout[:200]))

FAILED = b"trap: cannot write to standard output"
if os.path.exists("/dev/full"):
    few = variants("few", "use std.io\nfn main() {\n    io.print(\"one\")\n}\n")
    for prog, name in ((many, "many lines"), (few, "one line")):
        for who, cmd in prog:
            with open("/dev/full", "wb") as full:
                r = subprocess.run(cmd, stdout=full, stderr=subprocess.PIPE)
            check(r.returncode == 101 and r.stderr.startswith(FAILED), f"{who}: a full device, {name}",
                  f"exit {r.returncode}, {r.stderr[:200]!r}")
if os.name != "nt":
    for who, cmd in many:
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        first = p.stdout.readline()
        p.stdout.close()
        err = p.stderr.read()
        check(first == b"0\n" and p.wait() == 101 and err.startswith(FAILED), f"{who}: a closed pipe",
              f"exit {p.returncode}, {err[:200]!r}")

print(f"output tests: {failures} failures")
sys.exit(1 if failures else 0)
