#!/usr/bin/env python3
"""Native-path canaries: oracle-compared probes + timing + engagement
(PERF_PLAN P3 deliverable 4).

These probes are the native-path canaries: each engages the pyc native
path (float/int shapes engage at >= 3 calls from the native module body;
the i64 sums engage via direct_native at call 1). If native codegen
regresses, a canary shows it even while the published workloads stay
ceval (NATIVE_PATH_FINDING §1).

Per probe:
  * compile once with pyc (default -O2);
  * CORRECTNESS (I5): run under pyc and under the sysroot CPython and
    compare exit status + stdout. The expected value is whatever the
    oracle prints, generated at runtime. Nothing is stored in this file.
    The probes are deterministic programs; a MISMATCH is reported as a
    measurement, never retried into agreement.
  * TIMING: 1 warmup + N timed runs per side, alternated, wall clock
    around the whole process (startup included, symmetric on both sides),
    median. Ratio = oracle / pyc (> 1 => pyc faster), the convention of
    notes/shape_survey.md and the P2 bar.
  * INSTRUCTIONS: one extra run of the pyc binary under
    `perf stat -e instructions` (best-effort; skipped when perf is
    unavailable). Instruction count is the layout-invariant PRIMARY
    regression metric for runtime/layout-changing builds — wall/cycles
    on these binaries are bimodal in code layout (the L1i set-conflict
    cliff, PERF_PLAN §Measurement protocol; notes/p2g-cuts.md).
  * ENGAGEMENT (P3 d2): perf-sample the pyc binary (native_engage) so a
    probe that silently stopped engaging native is visible next to its
    ratio. --no-engage skips it.

The P1 flip gate ("native path >= 1.0x oracle ceval on the float-loop
probe") is measured by --only s_float with this harness.

Usage:
  ./verify/perf_canary.py [--only NAME]... [--pyc-flag=-O2] [--runs 7]
      [--oracle P] [--sysroot D] [--no-engage] [--json OUT]
Exit: 0 = all probes clean (correctness matches, measured);
      1 = at least one probe MISMATCH or RUN_FAILED (reported, not fatal);
      2 = configuration error.
"""
from __future__ import annotations

import argparse
import json
import os
import statistics
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from verify.measure import child_env  # noqa: E402
from verify.native_engage import _dynamic, _static_symbols  # noqa: E402
from verify.spec_diff import _find_oracle, _find_pyc  # noqa: E402

SCHEMA = "pyc-perf-canary/1"
CANARY_DIR = Path(__file__).resolve().parent / "perf" / "canary"

# name -> (file, tag, engages-how). Tags mirror notes/shape_survey.md.
CANARIES = [
    ("s_float", "float accumulator loop (the BAR / native_probe shape)",
     "native from call 3"),
    ("s_int", "int accumulator loop (overflow deopt path)",
     "native from call 3"),
    ("s_unused", "loop var unused", "native from call 3"),
    ("s_obj", "loop var read as object", "native from call 3"),
    ("s_unpack", "tuple unpack in loop", "native from call 3"),
    ("s_call", "nested call in loop (quiet-call path)", "native from call 3"),
    ("s_callint", "nested call in loop, INT args (P2f control)",
     "native from call 3"),
    ("s_callmix", "nested call in loop, MIXED int/float args (P2f control)",
     "native from call 3"),
    ("s_i64", "fused i64 sum in function (CONTROL)", "direct_native, call 1"),
    ("i64_module", "module-level fused i64 sum", "direct_native, call 1"),
]


def _run(cmd, env, timeout):
    t0 = time.monotonic()
    try:
        p = subprocess.run([str(c) for c in cmd], capture_output=True,
                           text=True, timeout=timeout, env=env)
        return p.returncode, p.stdout, p.stderr, time.monotonic() - t0
    except subprocess.TimeoutExpired:
        return -1, "", "TIMEOUT", time.monotonic() - t0


def _median(xs):
    return statistics.median(xs) if xs else float("nan")


def _instructions(binary, env, timeout):
    """Instruction count for one run of the pyc binary, via
    `perf stat -e instructions` (CSV). Returns None when perf is
    unavailable (paranoid too high, no perf binary, timeout) — callers
    treat None as "not measured", never as zero."""
    try:
        p = subprocess.run(
            ["perf", "stat", "-e", "instructions", "-x", ",", str(binary)],
            capture_output=True, text=True, timeout=timeout, env=env)
    except (OSError, subprocess.TimeoutExpired):
        return None
    # CSV rows: "<count>,<unit>,<event>,<run>,..." on stderr. The
    # event name is the third field; count is the first.
    for line in p.stderr.splitlines():
        parts = [c.strip() for c in line.split(",")]
        if len(parts) >= 3 and parts[2] == "instructions":
            try:
                return int(float(parts[0]))
            except ValueError:
                return None
    return None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--only", action="append", default=[])
    ap.add_argument("--pyc-flag", action="append", default=["-O2"])
    ap.add_argument("--runs", type=int, default=7)
    ap.add_argument("--oracle", type=Path)
    ap.add_argument("--sysroot", type=Path)
    ap.add_argument("--no-engage", action="store_true")
    ap.add_argument("--run-timeout", type=float, default=300.0)
    ap.add_argument("--compile-timeout", type=float, default=600.0)
    ap.add_argument("--json", type=Path,
                    default=Path("/tmp/opencode/p3/canary.json"))
    args = ap.parse_args()

    oracle = _find_oracle(args)
    pyc = _find_pyc()
    env = child_env()
    wanted = set(args.only) or None
    results, any_bad = [], False

    for name, tag, engages in CANARIES:
        if wanted and name not in wanted:
            continue
        src = CANARY_DIR / f"{name}.py"
        rec = {"name": name, "tag": tag, "engages": engages,
               "flags": args.pyc_flag}
        print(f"== {name}: {tag}")
        if not src.is_file():
            rec["status"] = "NO_SOURCE"
            results.append(rec)
            any_bad = True
            print("   NO_SOURCE")
            continue
        # compile
        out = Path("/tmp/opencode/p3/work") / f"canary_{name}"
        out.parent.mkdir(parents=True, exist_ok=True)
        rc, co, ce, _ = _run([pyc, src, "-o", out, *args.pyc_flag], env,
                             args.compile_timeout)
        if rc != 0:
            rec["status"] = "DID_NOT_COMPILE"
            rec["compile_stderr"] = ce.strip()[:500]
            results.append(rec)
            any_bad = True
            print(f"   DID_NOT_COMPILE: {ce.strip()[:200]}")
            continue
        # correctness: oracle first (I5: its output IS the expectation),
        # then pyc; compare exit + stdout exactly.
        orc_rc, orc_out, orc_err, _ = _run([oracle, src], env,
                                           args.run_timeout)
        pyc_rc, pyc_out, pyc_err, _ = _run([out], env, args.run_timeout)
        rec["correct"] = (orc_rc == pyc_rc and orc_out == pyc_out)
        rec["oracle_exit"], rec["pyc_exit"] = orc_rc, pyc_rc
        if not rec["correct"]:
            any_bad = True
            rec["status"] = "MISMATCH"
            print(f"   MISMATCH: exit {orc_rc} vs {pyc_rc}; "
                  f"stdout {orc_out[:80]!r} vs {pyc_out[:80]!r}")
        else:
            rec["status"] = "OK"
            print(f"   correct: exit {orc_rc}, stdout identical "
                  f"({len(orc_out)} B)")
        # timing: 1 warmup + N runs, alternated, median
        for _ in range(1):
            _run([out], env, args.run_timeout)
            _run([oracle, src], env, args.run_timeout)
        tp, to = [], []
        for _ in range(args.runs):
            _, _, _, t = _run([out], env, args.run_timeout)
            tp.append(t)
            _, _, _, t = _run([oracle, src], env, args.run_timeout)
            to.append(t)
        rec["pyc_median_s"], rec["oracle_median_s"] = _median(tp), _median(to)
        rec["ratio"] = (rec["oracle_median_s"] / rec["pyc_median_s"]
                        if rec["pyc_median_s"] > 0 else float("nan"))
        print(f"   pyc {rec['pyc_median_s']:.4f}s  oracle "
              f"{rec['oracle_median_s']:.4f}s  ratio {rec['ratio']:.3f}x"
              f"  (oracle/pyc, median of {args.runs})")
        # instructions: the layout-invariant PRIMARY regression metric
        # for runtime/layout-changing builds (PERF_PLAN §Measurement
        # protocol — the L1i cliff makes wall/cycles bimodal in binary
        # layout; instructions are deterministic per binary). One extra
        # run; best-effort (None when perf is unavailable).
        instr = _instructions(out, env, args.run_timeout)
        rec["pyc_instructions"] = instr
        if instr is not None:
            print(f"   instructions: {instr:,}  (layout-invariant)")
        else:
            print("   instructions: not measured (perf unavailable)")
        # engagement
        if not args.no_engage:
            notes = []
            dyn = _dynamic(out, [], 3997, args.run_timeout, notes)
            rec["engage_notes"] = notes
            rec["static_pyf"] = _static_symbols(out)
            if dyn:
                rec["engage"] = {k: dyn[k] for k in
                                 ("total", "native", "ceval", "other")}
                rec["engaged"] = dyn["native"] > 0
                print(f"   engaged={rec['engaged']}: native "
                      f"{dyn['native']}/{dyn['total']} samples")
            else:
                rec["engaged"] = None
                print("   engaged=UNKNOWN (perf unavailable)")
        results.append(rec)

    args.json.parent.mkdir(parents=True, exist_ok=True)
    args.json.write_text(json.dumps({"schema": SCHEMA, "runs": args.runs,
                                     "flags": args.pyc_flag,
                                     "results": results}, indent=1))
    print(f"record: {args.json}")
    return 1 if any_bad else 0


if __name__ == "__main__":
    sys.exit(main())