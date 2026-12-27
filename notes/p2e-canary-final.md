# P2e — final canary table (work item 4)

**Base:** `40ca852` + H2 `a0e3913` (+ falsification notes `1c487ef`).
**Protocol:** `verify/perf_canary.py`, -O2, 1 warmup + 7 runs median,
scrubbed env (`env -u LD_LIBRARY_PATH -u PYTHONPATH`), oracle
`$PYC_SYSROOT/bin/python3` (3.14.7), ratio = oracle/pyc (>1 ⇒ pyc faster),
`perf_event_paranoid = -1`. Engagement by perf-sample (native samples /
total). Before = `canary_before.json` (session start, load ~5.0); after =
`canary_final.json` (H2-only build, quieter host).

| probe | before | after | Δ | engaged (after) | note |
|---|---|---|---|---|---|
| **s_unpack** | 0.532× | **1.693×** | **+1.16** | 620/1039 | **H2 win** — instr/iter 4724.5 → 1451.2 |
| s_float (BAR) | 1.641× | 1.636× | −0.005 | 740/1218 | BAR holds (≥1.0×) |
| s_obj | 0.803× | 0.918× | +0.115 | 110/336 | codegen unchanged by H2; batch variance |
| s_call | 0.571× | 0.482× | −0.089 | 142/544 | codegen unchanged; falsified (H1) |
| s_i64 (control) | 6.088× | 5.884× | −0.204 | 186/214 | control holds |
| s_int | — | 2.351× | new probe | 160/473 | added since before-run |
| s_unused | — | 2.270× | new probe | 211/483 | added since before-run |
| i64_module | — | 6.541× | new probe | 192/216 | added since before-run |

All probes: exit 0, stdout byte-identical to the oracle (I5), engaged.

## Reading the table

- **s_unpack is the win.** 0.532× → 1.693×, confirmed by the deterministic
  instruction count (4724.5 → 1451.2 instr/iter; oracle 1585.2). The wall
  move tracks the instruction move. H2 value-forwarding (`a0e3913`).
- **BAR holds.** s_float 1.636× (≥ 1.0×). H2 does not touch the float
  accumulator shape.
- **Controls hold.** s_i64 5.884×, s_int 2.351×, s_unused 2.270×,
  i64_module 6.541×.
- **s_call and s_obj are codegen-unchanged by H2** (no tuple-unpack
  assign in either), so their wall movement is batch variance, not a
  regression. The instruction counts confirm it: s_call n6 = 3588M before
  and after (identical), s_i64 = 1818.6M base and after (identical). The
  ticket's P3 record of "+11% batch-to-batch on s_call" covers the 0.48–0.57
  s_call spread and the 0.77–0.92 s_obj spread seen across this session's
  three canary batches (s_call 0.571 / 0.517 / 0.482; s_obj 0.803 / 0.772 /
  0.918). An earlier batch's s_i64 = 4.707× recovered to 5.884× here,
  confirming those dips were host load, not code.
- **s_call (0.48–0.57×) and s_obj (0.77–0.92×) do not win.** Both carry
  written falsifications with the residual cost localized and the runtime /
  typing need reported — `notes/p2e-falsifications.md`.

## Gates (all on the H2-only build)

- I6 `make -C verify fast`: **916/916**, 100.00% pass rate, no new failures.
- I2 obs_* suite: **5/5 byte-identical**; mon_line byte-identical.
  mon_events shows a 2-event C_RETURN diff vs the oracle that is
  **pre-existing at base `40ca852`** (byte-identical to the base compiler)
  and unchanged by this work — reported, not introduced.
- TRACING corpus probes (c_trace_contract, float_call_trace,
  int_call_trace, int_trace_locals, comp_inline_trace): inside the 916-case
  verify run, all pass.
- h2_sound probe: 10/10 byte-identical (swap, star, nested, deopt,
  call-value, mixed rebind, for-target, dup, three-way, float-after).
- nbody 500k: 1.30 s median-of-8 vs 1.32 s base — no regression (the P1
  H2 4.0× regression was the `direct_native` policy, untouched).