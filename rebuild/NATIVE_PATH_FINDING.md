# NATIVE_PATH_FINDING — the perf workloads run as CPython bytecode

**Status: Open — drives [PERF_PLAN.md](PERF_PLAN.md) (P1–P3).**
**Date:** 2026-12-23. **Git:** `3b2f79b` on `devel`. **Host:** hal9k.
**Oracle:** `$HOME/opt/py-sysroots/cp314-3.14.7-tier1` (CPython 3.14.7).

Method: `perf record -F 3997` (flat, no call graph) on the pyc binary
and on the oracle binary for each workload, clean environment (see
§7), median of repeated wall-clock runs, plus two purpose-built probes
whose sources are in §8. `kernel.perf_event_paranoid` was lowered to 1
for the recordings and restored to 4 afterward. Every number below is
from this session's runs on this host; none is carried over from a doc.

## 1. Headline

**The generated code never executes on any of the three perf workloads.**
Zero samples land in `pyf*` / `__pyc_main` symbols for nbody,
spectralnorm, or nqueens. The entire run — every float add, every list
subscript, every recursive call — executes as CPython bytecode inside
`_PyEval_EvalFrameDefault`.

The published 1.33× / 1.35× / 1.17× bands are therefore **not a
measurement of native codegen**. They are CPython's eval loop running
against a statically-linked libpython: the win is the link model
(TLS relaxation, PLT elimination), not the compiler.

## 2. The mechanism (measured, with code references)

The warmup gate in `compiler/src/rt/support.cpp`:

- `kWarmupCalls = 2` (support.cpp:1375). The first two calls of every
  function run through CPython's own dispatcher so the code object
  specializes the way an interpreted run would — required for
  observable-state parity (`dis(adaptive=True)`, monitoring, opcode
  trace; support.cpp:1340–1355).
- The native trampoline is installed **lazily**, by
  `pyc_warmup_dispatch` (support.cpp:1396), on the **third** call, and
  **only when that call arrives through a pyc dispatch entry**
  (`pyc_rt_call` / `pyc_rt_call_kw` / `pyc_rt_call_bound`, which call
  `pyc_warmup_dispatch` before `PyObject_Vectorcall`).
- Calls that arrive from ceval bytecode (a `CALL` opcode in some other
  function's frame) go through `_PyFunction_Vectorcall` directly. They
  execute the code object and advance its adaptive state, but they are
  **not counted** toward the window (support.cpp:1368–1374).

Consequence: **a function that receives fewer than two native-dispatched
calls runs as bytecode forever.**

Every perf workload has exactly one function called once, from the
native module body:

| Workload | Called-once entry | What stays in ceval |
|---|---|---|
| nbody | `main(int(sys.argv[1]))` | `main`, and via its frame: `advance` (the 1.3 s loop), `report_energy` ×2, `offset_momentum` |
| spectralnorm | `main()` | `main`, and via its frame: `mul`/`at`/`t`/`inner` and the 12.5 M `mat` calls — all from ceval frames |
| nqueens | `solve(N)` | `solve`, and `rec`'s 4.7 M recursive calls — which arrive from `rec`'s **own ceval frame**, so they never count |

nqueens is the sharpest case: `rec` is called millions of times, but
every call is a bytecode `CALL` from a ceval frame, so the window never
closes and the trampoline is never installed. The profile shows
`_PyFrame_PushUnchecked` (a ceval internal) for the recursion.

The one shape that installs the trampoline **at creation** is the fused
i64 `sum` (`direct_native`, support.cpp:1414–1419) — the only reason
its native body runs at all (see §5).

## 3. The 1.33× is the link model, not codegen

- The eval loop is **byte-identical** between the pyc binary and the
  oracle binary: same 66 596-byte `_PyEval_EvalFrameDefault`, same
  call targets in the same order. What differs is call routing and TLS.
- The oracle (dynamic libpython) pays general-dynamic TLS: every
  `_Py_Dealloc` / `PyFloat_FromDouble` / `_PyFloat_ExactDealloc` does
  `call __tls_get_addr@plt` for `_Py_tss_tstate`. Measured on nbody:
  `__tls_get_addr` 7.02% + 2.82% @plt, plus ~3.5% in other `@plt`
  stubs. The pyc binary pays **zero**: linking the same objects
  statically into an executable relaxes `R_X86_64_TLSGD` to direct
  `%fs:` access and PLT calls to direct calls. Verified at the
  instruction level (`_Py_Dealloc`: `call __tls_get_addr@plt` vs
  `mov %fs:0x0,%rax; lea -0xd8(%rax),%rax`) and reproduced with a
  controlled clang-22 experiment — both GNU ld and lld do the
  relaxation for executables.
- Startup is identical: at n=0 iterations the ratio is 1.025×. The
  entire 1.33× is per-iteration link-model savings.

## 4. When native code does run, it is currently slower than CPython

Probe `native_probe` (§8): `hot()` called 6× from the native module
body, so calls 3–6 dispatch natively. Confirmed engaged: `pyf1_hot` =
49.5% of samples. Result: **0.89× — pyc is 12% slower than CPython**
(0.562 s vs 0.498 s) on a pure float loop.

Where the native loop loses (probe profile, clean env):

| Symbol | Share | What it is |
|---|---|---|
| `pyc_rt_frame_local_set` | 8.0% | frame-slot mirror writes |
| `_Py_Dealloc` + `float_dealloc` + `_PyFloat_ExactDealloc` | 10.8% | float alloc/dealloc churn |
| `pyc_rt_load_local` / `pyc_rt_store_local` | 6.3% | frame-local access via runtime calls |
| `PyFloat_FromDouble` + `_ConsumeInputs` | 6.7% | re-boxing for the frame mirror |
| `pyc_rt_decref` | 3.2% | refcount traffic |
| `_PyLong_FromMedium` + `long_dealloc` + `_Py_NewReference` | 5.2% | loop-counter boxing |

The mechanism, from the emitter (`compiler/src/codegen.cpp`):

- **The publish tax.** A store to an unboxed local ends in
  `emit_frame_store_boxed` → `pyc_rt_store_local` **unconditionally**
  (codegen.cpp:2138, 2436), mirroring the value into the frame's
  `localsplus` so frame introspection (`locals()`, `f_locals`,
  tracebacks, debuggers) stays correct. The mirror re-boxes
  (`PyFloat_FromDouble`) on the publish path. CPython's `STORE_FAST`
  is one inline slot write; pyc pays a runtime call plus a re-box per
  store even when nothing ever observes the frame. (The float
  alloc/dealloc itself is *not* pyc-only — CPython allocates the same
  float per store because the stored object is the value; that section
  is closed by I2, see PERF_HANDOFF.md "What we tried and excluded".)
- **The loc machinery.** Per-instruction position tracking ("the
  fast-path CFG is dozens of blocks per instruction", codegen.cpp:
  1069–1074) leaves the generated function at 111 KB with hundreds of
  loop latches. No tight loop survives optimization; samples spread
  across the whole function and `perf annotate` shows no hot
  instruction pair.
- **Dead counter boxing.** The native range iterator yields i64, but
  the loop variable is still boxed for the frame mirror
  (`PyLong_FromLongLong` per iteration) even when the variable is
  never read as an object.

## 5. The one shape that wins: fused i64 `sum`

`sum(i for i in range(20_000_000))` measures **5.44×** wrapped in a
function (0.071 s vs 0.387 s) and **5.07×** at module level (0.074 s
vs 0.373 s), output byte-identical to the oracle. `pyf3__sumcomp_` =
87.5% of samples — the native fused body runs from the first call
(`direct_native`).

Why it wins where the float loop loses: the fused body has no user
frame locals to publish, no loc machinery on the hot path (commit
`297b10b` dropped the untraced `set_lasti` call), and a true i64
accumulator phi. CPython's 0.37 s for the same work is ~24% int
boxing (`_PyLong_FromMedium` + deallocs), ~26% genexpr iterator
machinery (`gen_iternext` + `PyIter_Next` + eval loop), and ~9.6% TLS
— all of which the fused native loop eliminates.

**The documented baseline for this shape is stale.** STATUS.md and
PERF_HANDOFF.md record 0.63–0.66 s vs CPython 1.19 s (2026-11-30).
Current HEAD measures 0.071–0.074 s vs 0.373–0.387 s. Both sides
moved (commits `28dc9d7` "run i64 range sums on the first call" and
`297b10b` "inline comprehensions and drop the untraced set_lasti
call" are the likely pyc-side causes; the oracle-side delta is not
explained and needs re-measurement). Re-baseline is P3 in
[PERF_PLAN.md](PERF_PLAN.md).

## 6. Reconciliation with PERF_HANDOFF.md

- **"Same band" results for C6–C17 are explained.** Slices that change
  native codegen cannot move a workload whose hot loop runs in ceval.
  The C6–C17 series changed the code the hot loop *would* run and did
  not move the band — because the hot loop is bytecode.
- **The "what is still open, and the ceiling" section does not stand
  as a ceiling.** Its estimates ("the ceiling is about 0.1–0.2 s of
  that 1.13 s", "a plain `call i64` for `rec` ... 0.1 s would be the
  high end") assume native execution. They were describing the ceval
  path. Re-derive after P1/P2 land.
- **"A different warmup. `kWarmupCalls` stays 2."** That exclusion
  (PERF_HANDOFF.md, "What we tried and excluded") was measured under
  the assumption that native code runs. Under the corrected premise
  the warmup policy is the primary lever and deserves re-examination
  (P1). The GIL half of that exclusion is unaffected.
- **Unexplained:** C14–C16 moved nqueens ~0.02 s and C17 moved
  spectralnorm ~0.05 s, which should be impossible if those workloads
  are pure ceval. Candidate explanations: run variance, or an effect
  on the (native) module-body call sites. Recorded as unknown; P3
  should re-measure with per-run data before any claim is made.

## 7. Environment trap (nearly invalidated the first pass)

This shell's `LD_LIBRARY_PATH=/home/joe/local/lib:...` **shadows the
sysroot**: the oracle silently loaded CPython **3.14.5** from
`/home/joe/local` (eval loop 57.6 KB vs 3.14.7's 66.6 KB). The
`verify/` harness strips this correctly (`child_env`), and the timing
harness did too — but any manual `perf` / `python3` invocation must
scrub it: `env -u LD_LIBRARY_PATH -u PYTHONPATH`. All profiles in this
document were recorded clean. (Side note: that 3.14.5 build runs nbody
~12% faster than the sysroot 3.14.7 build — off the main track, but
worth knowing.)

## 8. Open items

1. **Wall vs task-clock anomaly (nbody) — RESOLVED (2026-12-25), a
   measurement defect, not a compiler/harness property.** The recorded
   split (harness wall 1.33× vs task-clock ~1.14×; `/usr/bin/time`
   oracle wall 1.50–1.57 s ≠ harness's 1.750 s) was a **CPython version
   mismatch**: the manual oracle measurements that produced the "fast"
   oracle column were taken under the §7 `LD_LIBRARY_PATH` shadow and so
   measured CPython **3.14.5** from `/home/joe/local`, while the harness
   runs (`child_env` strips the shadow) measured the real **3.14.7**.
   The discriminating experiment (P3 re-baseline, shadow probe):
   reproducing the manual runs under the shadow gives **33,486,194,636
   instructions vs the recorded "33.5 G" — 0.03 % agreement**, cycles
   7.15–7.28 G vs the recorded 7.30–7.45 G, task 1.46–1.51 s vs the
   recorded 1.52–1.56 s; all three recorded oracle-side figures land in
   the shadow's range. The pyc side needed no explanation (the tier-1
   binary is statically linked and cannot be shadowed; its recorded
   30.3 G instrs match a fresh measurement exactly). Corollaries: the
   "~0.2 s of non-CPU wall the harness adds to the oracle only" never
   existed — it was 3.14.7-vs-3.14.5 program cost; every oracle-column
   number in §8.1 must be re-read as a 3.14.5 measurement; and on a
   clean 3.14.7 base all three clocks agree per-run on both sides.
   **Caveat that stays live:** the host shell environment still carries
   `LD_LIBRARY_PATH=/home/joe/local/lib:...` by default, so any future
   manual oracle invocation that forgets to scrub it will silently
   measure 3.14.5 again. Evidence: `verify/notes/p3-rebaseline-result.md`
   §2 (commit `22a6f3d`).
2. The C14–C17 movements noted in §6.
3. The oracle-side half of the i64-sum baseline delta (§5).

## 9. Probe sources

Both probes live in §"Probe sources" of [PERF_PLAN.md](PERF_PLAN.md)
so they survive `/tmp` cleanup. Expected outputs are whatever the
oracle prints — never hardcode them (I5).

## 10. Artefacts

`/tmp/opencode/pyc-prof/`: the built binaries, `*.data` perf records
(clean: `*2.data`, `probe.data`, `i64*.data`), `hot.ll` /
`hot_disasm.txt` / `annotate_hot.txt` (the probe's generated IR and
machine code), and the timing scripts. Ephemeral — rebuild from the
sources above if gone.