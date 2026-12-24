# P2c loc fast-path hoist: design and soundness

Commit: 34f3297 (branch p2c-loc). Only `compiler/src/codegen.cpp` edited.

## What changed

The per-site loc fast path rebuilt two **loop-invariant** values at every
location site (~14 machine instructions each, in scattered blocks):

1. **Frame selection** — a per-site phi choosing `%frame` (function bodies)
   vs `ts->current_frame` (module body, called with null `%frame`).
2. **Code base** — `frame->f_executable` load + mask + inttoptr + GEP by
   `offsetof(co_code_adaptive)`, re-derived at every site.

Fix: specialize `emit_loc_fast_store` on function kind (`cur_main_`):

- **Function bodies** (object entry, `.f64` entry): frame is `%frame`
  itself; code base comes from a bb0-hoisted `%loc.codebase`
  (`emit_loc_codebase_hoist`). Each site now does: unit-cache check,
  tstate check, c_tracefunc check, one GEP off `%loc.codebase`, two stores.
- **Module body** (`__main__`, null `%frame`): unchanged — keeps the phi and
  the per-site code-base derivation. It runs once, not in a hot loop.

## Soundness argument

- **Frame**: every entry that reaches `emit_loc_fast_store` carries `%frame`
  (`.direct`/`.int_direct` have no frame param and never reach this path;
  they use `emit_direct_frame_edge`). A function body's `%frame` is the
  pushed interpreter frame (contract at the old codegen.cpp:933 comment;
  `interp_enter` in frame.cpp pushes it and sets `f_executable`). The value
  is an SSA argument — selecting it once is exact.
- **Code base**: `f_executable` is set when the frame is pushed
  (`interp_enter`) and is not rewritten for a non-generator body during the
  call. Every `%frame`-carrying entry runs its own bb0 first (`.f64` is a
  real function call starting at its own entry; dbail paths live inside the
  frameless `.direct` entry), so a bb0-computed `%loc.codebase` is
  recomputed on every entry and dominates every loc site. Cold pads take the
  call path, not the fast store, so no site can observe a stale base.
- **Checks kept per-instruction** (not hoisted, not removed): the unit-slot
  cache check (lazy slot fill), the `tstate != NULL` check (P2d's
  call-the-runtime trigger while a LINE tool can fire), and the
  `c_tracefunc == NULL` check (mid-loop tracer registration). These are the
  observation contracts; the win was the redundant re-derivation around
  them, not the checks.

## Measurements (call-scaling, `perf stat -e instructions`, scrubbed env)

| metric | before | after |
|---|---|---|
| s_float instr/iter (2call vs 3call) | 911.7 | **818.7** (oracle: 847) |
| s_float wall ratio, same load ~4.8 | 1.4613× | **1.6775×** |
| output | — | byte-identical to oracle |

Secondary, baseline rebuilt from ed5c641 in a detached worktree, measured
back-to-back under identical load (~4.5–4.9):

| probe | baseline | after | published (shape_survey) |
|---|---|---|---|
| s_i64 (control) | 4.88× | **5.18×** | ~5.70× |
| s_call | 0.396× | **0.490×** | 0.40× |
| s_obj | 0.624× | **0.842×** | 0.75× |
| s_unpack | 0.431× | **0.546×** | 0.41× |

No regressions; control held. Paired same-load numbers are the comparison;
published numbers were measured under different load.

## Gates (all pass)

- obs_* suite: 5/5 byte-identical, same exits.
- P2d parity: mon_line 12018/12018, min_line 13/13, warm_line 78/78,
  both_probe 39/49; rule_table, same_line byte-identical.
- New mid-loop probes (tool installed from inside the running loop body):
  midloop_mon 299 events, midloop_trace 198 events — exact oracle parity.
- TRACING corpus: loop_line_events, region_focus, c_trace_contract,
  int_trace_locals all ok inside verify fast.
- `make -C verify fast`: 914/914, 100.00% (912 byte-identical throughout).
- nbody -O2 compile: 49.5 s (≤ 180 s).

## Coordination needs

None. No runtime (`compiler/src/rt/*`) change was required: the hoist reads
the same `PycLocAbi` fields (`exec`, `code`, `mask`, `cur`) the per-site path
already used.