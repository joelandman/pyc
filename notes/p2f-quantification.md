# P2f Quantification — s_call residual, re-measured at this ticket's base (work item 1)

**Base:** `ef41a83` on `p2f-params`. Compiler code is byte-identical to the
ticket base `a9dd45b` (verified: `git diff a9dd45b ef41a83 -- compiler/`
touches only `baseline-language.json`, a data file). **Host:** AMD Ryzen AI
MAX+ 395 (Zen 5), load ~5.4 at measurement. **Oracle:**
`$PYC_SYSROOT/bin/python3` (CPython 3.14.7). Env scrubbed
(`env -u LD_LIBRARY_PATH -u PYTHONPATH`); `perf_event_paranoid = -1`.

**Method:** call-count scaling (`notes/quantification.md`, practiced in
`notes/p2e-quantification.md`). `hot()` called N times (N=1..6); calls 1–2 are
the ceval warmup window (`kWarmupCalls=2`), calls 3…N run natively; each native
call executes one `hot()` loop (200K iters for the s_call family, 2M for
s_float/s_inl). `perf stat -e instructions`, one run per binary (instruction
counts are deterministic for a fixed binary). Per-shape increment = mean of the
n2→n3 … n5→n6 deltas / trip count. Raw sweep: `/tmp/opencode/p2f/instr_sweep.txt`.

## 0. Probe family

| probe | source | arg to `helper` | notes |
|---|---|---|---|
| s_call     | canary | float `x` | the target |
| s_callint  | canary | int `i`   | P2f fail-closed control |
| s_callmix  | canary | int/float alternating | P2f I1 hard-case control |
| s_float    | P2e variant | (no call) | 2M-trip float loop, the BAR discriminator |
| s_inl      | P2e variant | (inlined) | 2M-trip inlined arithmetic |

All five share the same arithmetic; the s_call family differs only in the
argument handed to `helper(v): return v * 1.0000001`.

## 1. Instructions per iteration (native loop isolated by scaling)

| shape | side | n2→n3 | n3→n4 | n4→n5 | n5→n6 | mean |
|---|---|---|---|---|---|---|
| s_call    | pyc    | 3993.7 | 3933.3 | 3877.9 | 3936.0 | **3935.2** |
| s_call    | oracle | 1142.7 | 1143.9 | 1144.2 | 1142.4 | **1143.3** |
| s_callint | pyc    | 3753.1 | 3750.8 | 3752.4 | 3868.3* | 3781.1 (3752.1 w/o n5→n6) |
| s_callint | oracle | 1213.0 | 1211.8 | 1213.2 | 1211.5 | **1212.4** |
| s_callmix | pyc    | 4267.6 | 4295.6 | 4236.2 | 4323.9 | **4280.8** |
| s_callmix | oracle | 1401.7 | 1399.5 | 1402.8 | 1401.0 | **1401.2** |
| s_float   | pyc    | 811.6 (n2→n3, 2M trip) | | | | **811.6** |
| s_float   | oracle | 846.4 | | | | **846.4** |
| s_inl     | pyc    | 646.4 | | | | **646.4** |
| s_inl     | oracle | 763.7 | | | | **763.7** |

\* s_callint n5→n6 is an outlier (3868 vs a tight 3752.1 across n2→n5); see §5.

s_call pyc (3935.2) reproduces P2e's 3934.9 and oracle 1143.3 ≈ P2e 1143.6 to
within 0.1% — the base is the same for this shape, and the re-quantification
below is therefore comparable to P2e's, not a new baseline artifact.

## 2. The discriminating differential (the key measurement of this ticket)

The s_call family differs ONLY in the argument type to `helper`. So
`s_call − s_callint` isolates exactly the float-arg param-handling penalty,
and `s_call − s_float` is the whole call overhead.

| quantity | pyc | oracle |
|---|---|---|
| s_call (float arg) | 3935.2 | 1143.3 |
| s_callint (int arg) | 3752.1† | 1212.4 |
| s_callmix (mixed) | 4280.8 | 1401.2 |
| s_float (no call) | 811.6 | 846.4 |
| **call overhead (s_call − s_float)** | **3123.7** | **296.9** |
| **call overhead, int arg (s_callint − s_float)** | **2940.5** | **366.0** |
| **FLOAT-PARAM penalty (s_call − s_callint)** | **183.1†** | **−69.1** |

† using the tight s_callint 3752.1 (n2→n5); see §5 for the outlier caveat.

**Two facts fall out, and they reframe the ticket:**

1. **The call overhead is 3123.7/iter (pyc) vs 296.9 (oracle) — a 10.5× gap**
   (confirms P2e). But almost all of it is paid EVEN WITH INT ARGS:
   `s_callint − s_float = 2940.5/iter`. The call boundary itself (frame setup,
   trampoline dispatch, caller publish) is the bulk.

2. **The float-arg param penalty is only ~183/iter** (s_call − s_callint),
   i.e. **~6% of the 3123/iter call overhead**, not the "DOMINANT" term the
   ticket's decomposition claims. The oracle shows the OPPOSITE sign
   (−69.1: its int-arg call is *slower* than its float-arg call), so the
   asymmetry is pyc-specific but small in absolute terms.

## 3. Profile confirmation (`perf record -F 3997`, flat, n6 binaries)

`rec_s_call_n6.data` vs `rec_s_callint_n6.data`. The float-specific symbols
are a small slice; the shared call-boundary/publish symbols dominate both.

| symbol | s_call | s_callint | class |
|---|---|---|---|
| pyf2_hot (caller loop body) | 17.35% | 15.57% | loop + boxed `s +=` |
| pyf1_helper (callee body) | 14.74% | 10.19% | callee: param load + mul |
| _Py_Dealloc | 6.90% | 5.77% | value churn (I2) |
| trampoline | 6.53% | 6.34% | **call boundary** |
| _PyEval_EvalFrameDefault | 4.82% | 5.00% | ceval warmup |
| pyc_rt_frame_local_set | 4.75% | 5.00% | **publish** |
| PyFloat_FromDouble | 3.68% | 2.68% | publish re-box |
| pyc_rt_decref | 2.77% | 3.27% | bookkeeping |
| pyc_rt_store_local | 2.68% | 2.11% | publish |
| pyc_rt_interp_enter | 2.43% | 2.12% | frame setup |
| PyNumber_Multiply | **1.02%** | — (absent) | **boxed mul, float-only** |
| pyc_rt_slot_take | 1.42% | 1.92% | param seed (both) |

The callee body (`pyf1_helper`) is 4.55 points higher for the float arg, and
`PyNumber_Multiply` (the boxed float mul) appears only in s_call. That ~4.5%
slice + the failing unboxes is the ~183/iter. `trampoline`,
`frame_local_set`, `FromDouble`, `store_local`, `interp_enter` — the call
boundary and publish — are present and large in BOTH.

## 4. What the 3123/iter is, corrected

P2e's decomposition (ticket §"The problem") attributed `pyc_rt_slot_take`
(4.3%) + failing unbox + `PyNumber_Multiply` (1.2%) to "callee param boxing —
DOMINANT". That attribution is **not supported by the differential**:

- `pyc_rt_slot_take` is part of the param SEED, paid by EVERY call regardless
  of arg type (s_callint pays 1.92% — *more* than s_call's 1.42%). It is call
  boundary, not float-param tax.
- The float-SPECIFIC terms (failing IntUnbox, failing IntLoad, boxed
  `PyNumber_Multiply`) total ~183/iter — measured directly by
  `s_call − s_callint`, and confirmed by the profile (PyNumber_Multiply 1.02%,
  absent in s_callint).

**Corrected decomposition of the 3123.7/iter s_call call overhead:**

| component | instr/iter | share | float-specific? |
|---|---|---|---|
| call boundary + frame setup + dispatch (trampoline, interp_enter/leave, slot_take, frame enter/leave) | ~2940 | ~94% | no (paid by int args too) |
| caller publish (frame_local_set + store_local + FromDouble for `s`) | (inside the above; ~11% of samples) | — | no (I2 mirror, CPython mirrors too) |
| **float-arg param penalty (failing unbox ×2 + boxed mul − sitofp/fmul)** | **~183** | **~6%** | **yes** |

## 5. Caveats / data quality

- **s_callint n5→n6 outlier** (3868.3 vs 3752.1 tight across n2→n5): the
  increment is not monotone. Instruction counts are deterministic per binary,
  so this is a real per-binary effect (the n6 binary's 4th native call lands a
  slightly different code path / the ceval-native boundary shifts), not perf
  noise. The control baseline uses the tight n2→n5 value (3752.1); the penalty
  is reported as a range **68–183/iter** depending on which increment pair is
  compared (n6-vs-n6 cumulative: 121.9/iter). Either way it is ≤6% of the call
  overhead. Re-measurement pending (§7).
- s_float/s_inl have only n2/n3 (one native increment each), so their
  per-iter number is a single delta, not a mean.

## 6. Ceiling on H1 (param typing) — derived, not assumed

H1 makes a float-context param unbox as a float. The best it can do for s_call
is make the float-arg call as fast as the int-arg call — i.e. drive s_call down
to s_callint's 3752/iter. That is a **ceiling of ~183/iter (~4.6% of s_call
instructions, ~6% of the call overhead)**. It cannot touch the ~2940/iter call
boundary + publish, which is where the 10.5× oracle gap actually lives.

Wall-clock effect if the ceiling were fully recovered (instruction-proportional,
IPC unchanged): ratio 0.450× → ~0.471×. Parity with the oracle (1143/iter)
would require a 3.4× instruction reduction — unreachable by param typing.

## 7. Canary baseline at this base (`--no-engage`, 1 warmup + 7 runs, median,
##    ratio = oracle/pyc, scrubbed env; `/tmp/opencode/p2f/canary_base.json`)

| probe | ratio | note |
|---|---|---|
| s_float     | 1.613× | **BAR** (≥ 1.0×) holds |
| s_int       | 2.301× | |
| s_unused    | 2.199× | |
| s_obj       | 0.767× | |
| s_unpack    | 1.590× | P2e win |
| **s_call**  | **0.512×** | **the target** |
| **s_callint** | **0.550×** | **fail-closed control** |
| **s_callmix** | **0.440×** | **I1 hard-case control** |
| s_i64       | 4.949× | fused control |
| i64_module  | 6.380× | fused control |

All 10 correct vs oracle (exit + stdout identical). These are THIS-session
numbers; batch-to-batch spread is real (coordinator's `--no-engage` reference
was s_call 0.450×, s_float 1.652×, s_i64 6.514× at load ~5 — s_i64 differs by
~24% here, confirming the ticket's "P3's canary batch moved +11%" caveat).
**Before/after comparisons must be same-session, same-method.** s_callint
(0.550×) is already faster than s_call (0.512×) in wall ratio, consistent with
the instruction differential (§2): int args take the fast unboxed path.

## 8. Status

- [x] sweep + differential + profile (§1–§4)
- [x] canary baseline table (§7)
- [ ] re-measure s_callint n5/n6 for the outlier (§5) — pending