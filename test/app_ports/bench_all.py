#!/usr/bin/env python3
"""Benchmark all FakeCC app_ports against GCC 16 across -O0, -O1, -O2, -O3.

Uses the exact same clock (perf task-clock with rusage fallback), warmup,
interleaved repetitions, and median/pair/CV statistics as bench/measure.py.
Both fakecc and gcc compile the exact same <lib>.c + bench_<name>.c sources.
"""
import argparse
import math
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "bench"))
import measure  # noqa: E402

PORTS = [
    ("tinyaes",    "aes.c",        "bench_tinyaes.c",    []),
    ("genann",     "genann.c",     "bench_genann.c",     ["-lc", "-lm"]),
    ("tinybn",     "tinybn.c",     "bench_tinybn.c",     []),
    ("tinyexpr",   "tinyexpr.c",   "bench_tinyexpr.c",   ["-lc", "-lm"]),
    ("tinyregex",  "tinyregex.c",  "bench_tinyregex.c",  []),
    ("monocypher", "monocypher.c", "bench_monocypher.c", []),
    ("lodepng",    "lodepng.c",    "bench_lodepng.c",    ["-lc"]),
    ("cjson",      "cjson.c",      "bench_cjson.c",      ["-lc", "-lm"]),
]

STD_TYPEDEF_RE = re.compile(
    r"^\s*typedef\s+[^;]+\b(size_t|ptrdiff_t|u?int(8|16|32|64)_t)\s*;\s*$"
)
EXTERN_LIBC_RE = re.compile(
    r"^\s*extern\s+[^;]+\b(malloc|realloc|free|memcpy|memmove|memset|memcmp|"
    r"strlen|strcmp|strncmp|strcpy|sprintf|sscanf|strtod|fabs|floor|ceil|exp|"
    r"tanh|acos|asin|atan|atan2|cos|cosh|log|log10|pow|sin|sinh|sqrt|tan|fmod|"
    r"tolower|rand|srand)\s*\("
)
ENUM_STD_RE = re.compile(r"\b(RAND_MAX|INT_MAX)\s*=")


def to_gcc_file(src_path, dst_path, pkg_name, is_main):
    with open(src_path, "rb") as fh:
        text = fh.read().decode("latin-1")
    out = []
    if is_main:
        out.append('#include <stdio.h>')
        out.append('#include <stdlib.h>')
        out.append('#include <string.h>')
        out.append('#include <stdint.h>')
        out.append('#include <stddef.h>')
        out.append('#include <stdarg.h>')
        out.append('#include <math.h>')
        out.append('#include <ctype.h>')
        out.append('#include <limits.h>')
        out.append('#include <float.h>')
    else:
        out.append('#include <stdio.h>')
        out.append('#include <stdlib.h>')
        out.append('#include <string.h>')
        out.append('#include <stdint.h>')
        out.append('#include <stddef.h>')
        out.append('#include <math.h>')
        out.append('#include <ctype.h>')
        out.append('#include <limits.h>')
        out.append('#include <float.h>')
        out.append('#include <errno.h>')
        if pkg_name == 'genann':
            out.append('struct genann;')

    pkg_prefix = pkg_name + "."
    for line in text.splitlines():
        stripped = line.lstrip(" ")
        if stripped.startswith("package ") and stripped.endswith(";"):
            continue
        if stripped.startswith("import ") and stripped.endswith(";"):
            continue
        if STD_TYPEDEF_RE.match(line):
            continue
        if EXTERN_LIBC_RE.match(line):
            continue
        line = line.replace("runtime.", "")
        if is_main:
            line = line.replace(pkg_prefix, "")
        # Avoid redeclaring standard macros RAND_MAX/INT_MAX in enum (genann.c)
        if ENUM_STD_RE.search(line):
            line = re.sub(r",\s*RAND_MAX\s*=\s*\d+", "", line)
            line = re.sub(r",\s*INT_MAX\s*=\s*\d+", "", line)
        out.append(line)
    with open(dst_path, "w", encoding="latin-1") as fh:
        fh.write("\n".join(out) + "\n")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--fakecc", default=os.path.join(ROOT, "build", "fakecc"))
    p.add_argument("--gcc", default="/usr/local/bin/gcc")
    p.add_argument("--only", default="")
    p.add_argument("--min-time", type=float, default=0.3)
    p.add_argument("--min-reps", type=int, default=3)
    p.add_argument("--max-reps", type=int, default=10)
    p.add_argument("--repetitions", type=int, default=0)
    p.add_argument("--cv-warn", type=float, default=0.10)
    p.add_argument("--max-case", type=float, default=1.35)
    p.add_argument("--gate", action="store_true")
    args = p.parse_args()

    want = [s.strip() for s in args.only.split(",") if s.strip()] if args.only else None
    ports = [pt for pt in PORTS if not want or pt[0] in want]

    env = dict(os.environ)
    if not env.get("FAKECC_RT"):
        env["FAKECC_RT"] = os.path.join(ROOT, "runtime")

    gcc_ver = subprocess.run([args.gcc, "--version"], stdout=subprocess.PIPE, text=True)
    gcc_line = gcc_ver.stdout.splitlines()[0] if gcc_ver.stdout else args.gcc
    measure.USE_PERF = measure.perf_available()
    print("=== app_ports benchmark: fakecc vs gcc ===")
    print("fakecc:", args.fakecc)
    print("gcc:   ", gcc_line)
    print("cpu:   ", measure.cpu_model_name())
    print("clock: ", "perf task-clock" if measure.USE_PERF else "rusage child CPU time")
    print(flush=True)

    levels = ("O0", "O1", "O2", "O3")
    rows = []
    fail = 0
    work = tempfile.mkdtemp(prefix="fakecc-appbench-")
    try:
        for name, lib_file, bench_file, link_flags in ports:
            port_dir = os.path.join(ROOT, "test", "app_ports", name)
            lib_src = os.path.join(port_dir, lib_file)
            bench_src = os.path.join(port_dir, "bench", bench_file)

            # Build single combined translation unit for GCC (so static helpers stay internal
            # and public APIs match without needing separate headers).
            gcc_lib = os.path.join(work, name + "_lib.gcc.c")
            gcc_main = os.path.join(work, name + "_main.gcc.c")
            gcc_combined = os.path.join(work, name + "_all.gcc.c")
            to_gcc_file(lib_src, gcc_lib, name, False)
            to_gcc_file(bench_src, gcc_main, name, True)
            with open(gcc_combined, "w", encoding="latin-1") as out_fh:
                out_fh.write(open(gcc_lib, encoding="latin-1").read())
                out_fh.write("\n/* --- benchmark driver --- */\n")
                out_fh.write(open(gcc_main, encoding="latin-1").read())

            gcc_link = ["-lm"] if "-lm" in link_flags else []
            bins = {}
            ok = True
            for lvl in levels:
                fcc_bin = os.path.join(work, f"{name}.fcc.{lvl}")
                gcc_bin = os.path.join(work, f"{name}.gcc.{lvl}")
                fcc_cmd = [args.fakecc, f"-{lvl}", lib_src, bench_src, "-o", fcc_bin] + link_flags
                gcc_cmd = [args.gcc, "-std=gnu99", "-ffp-contract=off", f"-{lvl}", gcc_combined, "-o", gcc_bin] + gcc_link
                for key, cmd, dest in ((f"fcc{lvl}", fcc_cmd, fcc_bin), (f"gcc{lvl}", gcc_cmd, gcc_bin)):
                    if not measure.compile_one(cmd, dest + ".err", env=env):
                        print(f"FAIL {name}: {key} compile", flush=True)
                        sys.stderr.write(open(dest + ".err", "rb").read().decode("latin-1", "replace")[:800] + "\n")
                        ok = False
                        break
                    bins[key] = dest
                if not ok:
                    break
            if not ok:
                fail = 1
                continue

            outputs = {}
            for key, path in bins.items():
                rc, out, err = measure.run_plain([path], env=env)
                if rc != 0:
                    print(f"FAIL {name}: {key} run rc={rc}", flush=True)
                    ok = False
                    break
                outputs[key] = out
            if not ok:
                fail = 1
                continue

            base = outputs["gccO0"]
            if any(outputs[k] != base for k in outputs):
                print(f"MISMATCH {name}:", flush=True)
                for k in sorted(outputs):
                    print(f"  {k}: {outputs[k].decode('latin-1', 'replace').strip()}")
                fail = 1
                continue

            pilot_fcc = measure.warmup(bins["fccO0"])
            pilot_gcc = measure.warmup(bins["gccO0"])
            reps = measure.choose_reps(max(pilot_fcc, pilot_gcc), args)
            print(f"--- {name}  (reps {reps}, out={base.decode('latin-1','replace').strip()}) ---", flush=True)
            row = {"name": name, "reps": reps}
            first = True
            for lvl in levels:
                if not first:
                    measure.warmup(bins["fcc" + lvl])
                    measure.warmup(bins["gcc" + lvl])
                first = False
                fc, fw, gc, gw = measure.measure_pair(bins["fcc" + lvl], bins["gcc" + lvl], reps)
                s = measure.summarize_pair(fc, fw, gc, gw, args)
                row[lvl] = s
                flag = "  <-- OVER 1.35x" if s["ratio"] > args.max_case else ""
                print(f"  {lvl}  fcc {measure.fmt_ms(s['fcc_med']):>6s} ms (cv {measure.fmt_cv(fc):>5s})"
                      f"   gcc {measure.fmt_ms(s['gcc_med']):>6s} ms (cv {measure.fmt_cv(gc):>5s})"
                      f"   ratio {s['ratio']:.2f}x   pair {s['pair']:.2f}x{flag}", flush=True)
            rows.append(row)

        print("\n=== SUMMARY TABLE (ratio = median fakecc / median gcc) ===")
        print(f"{'port':<12s} {'O0':>18s} {'O1':>18s} {'O2':>18s} {'O3':>18s}")
        over = []
        for r in rows:
            cols = []
            for lvl in levels:
                s = r[lvl]
                mark = "*" if s["ratio"] > args.max_case else " "
                cols.append(f"{s['fcc_med']*1000:5.1f}/{s['gcc_med']*1000:5.1f} {s['ratio']:4.2f}x{mark}")
                if s["ratio"] > args.max_case:
                    over.append((r["name"], lvl, s["ratio"], s["fcc_med"]*1000, s["gcc_med"]*1000))
            print(f"{r['name']:<12s} " + " ".join(f"{c:>18s}" for c in cols))

        if rows:
            gms = [measure.geomean([r[lvl]["ratio"] for r in rows]) for lvl in levels]
            print(f"{'GEOMEAN':<12s} " + " ".join(f"{g:>17.2f}x " for g in gms))

        if over:
            print(f"\nOVER {args.max_case:.2f}x RED LINE ({len(over)}/{len(rows)*4} pairs):")
            for name, lvl, rat, fm, gm in sorted(over, key=lambda x: -x[2]):
                print(f"  {name:<12s} -{lvl}  {rat:.2f}x  (fcc {fm:.1f} ms vs gcc {gm:.1f} ms)")
            if args.gate:
                fail = 1
        else:
            print(f"\nALL {len(rows)*4} PAIRS <= {args.max_case:.2f}x!")
    finally:
        shutil.rmtree(work, ignore_errors=True)
    return fail


if __name__ == "__main__":
    sys.exit(main())
