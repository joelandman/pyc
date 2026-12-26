# C20 regression probe: a boxed object stored into an int-candidate local
# of a NATIVE function must not be pinned by the slot's object mirror
# (%islotN.b, state 2) after the function returns.
#
# f is called 5 times. Under the shipped warmup policy the first calls are
# interpreted; from the warmup threshold on, f runs native. Pre-fix, the
# native mirror leaked one reference per native call (no function-exit
# release: Op::Return emitted a bare ret and the allocas are not frame
# slots), so the weakref target stayed ALIVE after the last strong
# reference dropped -- a liveness divergence from CPython (I1). Post-fix
# the function-exit mirror sweep (codegen emit_mirror_sweep, uniform
# ownership per lower.cpp param seed) releases it, the object is
# collected, and the output is byte-identical with the oracle.
#
# Deterministic: post-fix the refcount hits 0 at `obj = None`
# (refcounting, no gc needed); pre-fix the mirror holds it forever.
import gc
import weakref


class Obj:
    pass


def f(o):
    x = o
    return 1


obj = Obj()
wr = weakref.ref(obj)
for i in range(5):
    f(obj)
obj = None
gc.collect()
print("calls=5", "collected" if wr() is None else "ALIVE")