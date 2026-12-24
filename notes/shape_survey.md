# P2 shape survey (work item 4)

Base `7953316`; `s_float` also re-measured after the publish-tax fix (32a41b6).
Host: AMD Ryzen AI MAX+ 395 (Zen 5). Oracle: CPython 3.14.7 (specialized).
Timing: 1 warmup + 7 runs, median, scrubbed env. **ratio = oracle/pyc**
(>1 ⇒ pyc faster). All 7 probes byte-identical to oracle. Taxes are an
analytic classification by shape (the ratios are measured).

| shape | probe | ratio | pyc med | orc med | applicable taxes |
|---|---|---|---|---|---|
| float accumulator (**BAR**) | s_float | 0.89× (0.887 post-fix) | 0.568 s | 0.508 s | publish, loc, box(param x), I2 float |
| int accumulator (ovf deopt) | s_int | 2.16× | 0.142 s | 0.307 s | publish, loc |
| loop var unused | s_unused | 1.87× | 0.150 s | 0.280 s | loc |
| loop var read as object | s_obj | 0.75× | 0.098 s | 0.074 s | box, publish, loc |
| tuple unpack in loop | s_unpack | 0.41× | 1.080 s | 0.443 s | tuple, box, loc |
| nested call in loop (quiet) | s_call | 0.40× | 0.181 s | 0.072 s | call, loc |
| fused i64 sum (**CONTROL**) | s_i64 | 5.70× | 0.067 s | 0.383 s | — (fused; no publish/box) |

## Reading

- **pyc wins big** where it stays in native i64/f64 and skips boxing: fused
  i64 sum (5.70×), int accumulator (2.16×), unused loop var (1.87×). CPython's
  eval loop allocates an int/float per op; the native loop does not.
- **pyc loses** where a boxed local round-trips the frame each iteration
  (s_obj 0.75×), where tuple unpacking allocates (s_unpack 0.41×), and where a
  nested call crosses the Python/C boundary per iteration (s_call 0.40×).
- **The BAR (s_float, 0.89×)** is the marginal case. Float churn is I2 (CPython
  pays it too), but publish tax + loc machinery + the boxed param `x` hold it
  just under 1.0×. Zen 5 width (IPC ≈ 6) keeps the wall ratio close even though
  the native loop runs ~2× the instructions (1716 vs 847 — quantification.md).

## Tax legend

- **publish** — frame-slot mirror: `frame_local_set` + re-box + counter boxing.
  P2 work-item-2 target.
- **loc** — per-instruction location machinery (`instr_ptr`/`f_lineno`);
  "dozens of blocks per instruction," no tight loop survives. Work item 3.
- **box** — boxed-local frame round-trip (load/store_local, FromDouble/Long).
- **call** — quiet-call path overhead (nested call per iteration).
- **tuple** — tuple-unpack allocation.
- **I2** — float/int alloc-dealloc churn; CPython pays the same (excluded).

## Follow-up signal (for P3 / the unboxing ticket)

The `box` column is the unboxing follow-up list: s_obj, s_unpack, and the
float BAR's param `x` all lose to a per-iteration boxed frame round-trip.
Unboxing params (scope.cpp erases them from float candidates) and tuple
unpacking are the two highest-leverage unboxing targets.