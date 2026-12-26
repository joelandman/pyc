# C20 regression probe (float machine): a non-exact float stored into a
# float-candidate local of a NATIVE function must not be pinned by the
# slot's object mirror (%fslotN.b, state 2) after the function returns.
#
# Reaching the asfb edge (emit_float_store_boxed: pyc_rt_unbox_float
# requires PyFloat_CheckExact) needs a float-candidate name receiving a
# non-exact value. A plain `def f(o): x = o` cannot: the param survives
# IntCandidates, and float candidates exclude int locals. The dead-code
# binding `if False: o = o + 0.0` makes o a float candidate (the
# candidate analysis counts bindings under `if False`) WITHOUT re-binding
# o at runtime, so o still holds the caller's MyFloat; then `p = o`
# (p is a float candidate too, is_float(o)) stores the non-exact MyFloat
# into p's fslot -> unbox_float fails -> the asfb mirror edge runs
# (+1 reference, state 2). Measured: classification `floatlocals f: o p`.
#
# f is called 5 times; from the warmup threshold on it runs native.
# Pre-fix, the native mirror leaked one reference per native call (no
# function-exit release), so the weakref target stayed ALIVE -- the float
# machine had the identical C20 bug (measured: pre-fix compiler prints
# ALIVE under shipped AND H2). Post-fix the function-exit mirror sweep
# (codegen emit_mirror_sweep, which walks float_locals too) releases it
# and the output is byte-identical with the oracle.
import gc
import weakref


class MyFloat(float):
    pass


def f(o, p):
    if False:
        o = o + 0.0
    p = o
    return p


obj = MyFloat(2.5)
wr = weakref.ref(obj)
for i in range(5):
    f(obj, 0.0)
obj = None
gc.collect()
print("calls=5", "collected" if wr() is None else "ALIVE")