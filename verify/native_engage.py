#!/usr/bin/env python3
"""Native-engagement detector: did the pyc-generated code actually run?
(PERF_PLAN P3 deliverable 2; serves P1's "did the policy engage?" question
and is the regression guard for a workload silently falling back to ceval.)

For a compiled binary + workload it reports, per run:

  * STATIC: which pyf* / __pyc_main text symbols the binary carries (nm).
    Presence is capability, not execution.
  * DYNAMIC: perf-sample attribution -- how many samples landed in native
    pyc symbols (pyf*, __pyc_main), in ceval (_PyEval_EvalFrameDefault*),
    and elsewhere. Engagement = at least one sample in a native pyc symbol.
    Method matches NATIVE_PATH_FINDING.md: perf record -F 3997, flat.

The instrument measures; it does not infer. A zero-native result is
reported as a number, not a verdict -- but --fail-if-no-native turns a
measured zero into exit 1, which is what a regression guard needs. If perf
is unavailable the dynamic half is UNKNOWN (reported, never guessed) and
the exit code says so (2) when a guard was requested.

perf.data symbol resolution needs the binary's symbols; a stripped binary
degrades to [unknown] and is reported as such.

Usage:
  ./verify/native_engage.py BINARY [--argv A B ...] [--freq 3997]
      [--json OUT] [--no-perf] [--fail-if-no-native] [--run-timeout 600]

Exit: 0 = measured (engagement reported either way);
      1 = --fail-if-no-native and perf measured zero native samples;
      2 = configuration error, or guard requested but perf unavailable.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from collections import Counter
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from verify.measure import child_env  # noqa: E402

_NATIVE_RE = re.compile(r"^(pyf|__pyc_main)")
_CEVAL_RE = re.compile(r"^_PyEval_EvalFrame")
# perf script line:  comm pid time: count cpu/cycles/P: addr sym+0xoff (path)
_SAMPLE_RE = re.compile(r"cpu/[A-Za-z0-9_.-]+/[A-Z]:\s+[0-9a-fA-F]+\s+(\S+?)(?:\+0x[0-9a-fA-F]+)?\s")


def _static_symbols(binary: Path) -> list[str]:
    nm = shutil.which("nm")
    if not nm:
        return []
    p = subprocess.run([nm, "--defined-only", str(binary)],
                       capture_output=True, text=True)
    out = []
    for line in p.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[1] in ("T", "t"):
            out.append(parts[2])
    return sorted(out)


def _dynamic(binary: Path, argv: list[str], freq: int, timeout: float,
             notes: list[str]) -> dict | None:
    perf = shutil.which("perf")
    if not perf:
        notes.append("perf not on PATH: dynamic attribution UNKNOWN")
        return None
    env = child_env()
    with tempfile.TemporaryDirectory(prefix="pyc-engage-") as td:
        data = Path(td) / "perf.data"
        cmd = [perf, "record", "-q", "-F", str(freq), "-o", str(data),
               "--", str(binary), *argv]
        try:
            p = subprocess.run(cmd, capture_output=True, text=True,
                               timeout=timeout, env=env)
        except subprocess.TimeoutExpired:
            notes.append(f"perf record timed out after {timeout}s")
            return None
        if p.returncode != 0:
            notes.append(f"perf record failed rc={p.returncode}: "
                         f"{p.stderr.strip()[:200]}")
            return None
        try:
            s = subprocess.run([perf, "script", "-i", str(data)],
                               capture_output=True, text=True, timeout=timeout)
        except subprocess.TimeoutExpired:
            notes.append("perf script timed out")
            return None
    counts: Counter[str] = Counter()
    total = 0
    for line in s.stdout.splitlines():
        m = _SAMPLE_RE.search(line)
        if not m:
            continue
        sym = m.group(1)
        total += 1
        counts[sym] += 1
    if total == 0:
        notes.append("perf recorded zero parseable samples")
        return None
    native = sum(c for s, c in counts.items() if _NATIVE_RE.match(s))
    ceval = sum(c for s, c in counts.items() if _CEVAL_RE.match(s))
    unknown = counts.get("[unknown]", 0)
    if unknown and native == 0 and ceval == 0:
        notes.append("all samples [unknown]: binary may be stripped")
    return {"total": total, "native": native, "ceval": ceval,
            "other": total - native - ceval,
            "per_symbol": dict(counts.most_common())}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("binary", type=Path)
    ap.add_argument("--argv", nargs="*", default=[])
    ap.add_argument("--freq", type=int, default=3997)
    ap.add_argument("--json", type=Path)
    ap.add_argument("--no-perf", action="store_true",
                    help="static symbols only (dynamic UNKNOWN)")
    ap.add_argument("--fail-if-no-native", action="store_true")
    ap.add_argument("--run-timeout", type=float, default=600.0)
    args = ap.parse_args()

    binary = args.binary.resolve()
    if not binary.is_file():
        raise SystemExit(f"no such binary: {binary}")
    notes: list[str] = []
    syms = _static_symbols(binary)
    pyf = [s for s in syms if _NATIVE_RE.match(s)]
    dyn = None if args.no_perf else _dynamic(binary, args.argv, args.freq,
                                             args.run_timeout, notes)
    engaged = bool(dyn) and dyn["native"] > 0
    rec = {"binary": str(binary), "argv": args.argv, "freq": args.freq,
           "static_pyf_symbols": pyf, "static_text_symbols": len(syms),
           "dynamic": dyn, "engaged": engaged, "notes": notes}
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(rec, indent=1))

    print(f"{binary.name}: static pyf/__pyc_main symbols: {len(pyf)}")
    for s in pyf[:8]:
        print(f"  {s}")
    if dyn is None:
        print("  dynamic: UNKNOWN (see notes)")
    else:
        pct = 100.0 * dyn["native"] / dyn["total"] if dyn["total"] else 0.0
        print(f"  samples: {dyn['total']} total | native {dyn['native']}"
              f" ({pct:.1f}%) | ceval {dyn['ceval']} | other {dyn['other']}")
        top = [(s, c) for s, c in list(dyn["per_symbol"].items())
               if _NATIVE_RE.match(s)][:6]
        for s, c in top:
            print(f"  ENGAGED {s}: {c} samples")
        print(f"  engaged={engaged}")
    for n in notes:
        print(f"  NOTE: {n}")
    if args.fail_if_no_native:
        if dyn is None:
            print("guard requested but dynamic measurement unavailable")
            return 2
        if not engaged:
            print("GUARD: measured zero native samples -- workload ran as"
                  " ceval (or the binary has no native code)")
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())