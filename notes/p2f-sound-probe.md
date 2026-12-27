# P2f param-typing soundness probe (source + result)

Ticket work item 2 asks for soundness probes for param-typing shapes
(the h2_sound pattern). Built and verified byte-identical to the oracle
at this base. verify/** is not editable here, so the source is preserved
in this note for the coordinator to promote into the corpus/perf set if
a param-typing change is revisited. Location built at:
`/tmp/opencode/p2f/variants/p2f_sound.py` (binary `/tmp/opencode/p2f/bin/p2f_sound`).

Covers: float-returning callee called with int/float/mixed args at every
position; deopt in BOTH directions; observation points (locals(),
sys._getframe()) on the callee; multi-param positions; exception-in-callee
traceback; the alternating-arg loop (s_callmix shape). Result:
**byte-identical to the oracle (212 B, exit 0)** at base `ef41a83`.

```python
# P2f soundness probes: callee param-typing shapes. A float-returning
# function called with int, float, and mixed args at EVERY position, deopt
# in both directions, and observation points (locals()/getframe) on the
# callee. Every result must be byte-identical to the oracle. This is the
# regression tool for any future param-typing (H1) change: the fail-closed
# contract says a param typed for one caller type must stay sound for the
# other, and the slot state bytes are the runtime guard.
import sys

# --- the target shape: float-returning, param used only in float context ---
def helper(v):
    return v * 1.0000001

# --- multi-param: every position gets int, float, and mixed ---
def multi(a, b, c):
    return a * 1.5 + b * 2.5 + c * 3.5

# --- observation on the callee: locals()/getframe must see the arg object ---
def observe_locals(v):
    loc = locals()
    return loc["v"], v * 2.0

def observe_frame(v):
    f = sys._getframe()
    return f.f_locals["v"], f.f_lineno > 0, v * 3.0

# --- deopt BOTH directions on the same callee ---
def deopt_int_to_float(v):
    # v is an int-candidate param; pass a float so IntUnbox fails (deopt to
    # boxed), then an int so it succeeds again. Both must be right.
    return v * 1.0000001

def deopt_float_to_int(v):
    # v rebound to an int mid-body: the float-context use must deopt to
    # boxed int and still be right.
    r = v * 1.0000001
    v = 7
    return r + v * 2.0

# --- mixed callers: the SAME callee called with int, then float, then int ---
def mixed_callers():
    out = []
    for arg in (3, 3.5, 4, 4.5):
        out.append(helper(arg))
        out.append(multi(arg, arg, arg))
    return out

# --- loop with alternating arg types (s_callmix shape) + accumulator ---
def alt_loop(x):
    s = 0.0
    for i in range(50):
        if i & 1:
            s += helper(i)
        else:
            s += helper(x)
        x = x * 0.9999999
    return s

# --- exception inside the callee: traceback must show the callee frame ---
def raise_in_callee(v):
    if v > 0:
        raise ValueError("pos:" + str(v))
    return v

def catch_callee():
    caught = []
    for arg in (1, -1, 2.5, -2.5):
        try:
            raise_in_callee(arg)
        except ValueError as e:
            caught.append(str(e))
    return caught

def main():
    print("%.6f" % helper(3))
    print("%.6f" % helper(3.5))
    print("%.6f" % multi(1, 2.5, 3))
    print("%.6f" % multi(1.5, 2, 3.5))
    ol, ov = observe_locals(4)
    print(ol, "%.6f" % ov)
    fl, fn, fv = observe_frame(5)
    print(fl, fn, "%.6f" % fv)
    print("%.6f" % deopt_int_to_float(2.5))
    print("%.6f" % deopt_int_to_float(3))
    print("%.6f" % deopt_float_to_int(1.5))
    print("%.6f" % deopt_float_to_int(2))
    for r in mixed_callers():
        print("%.6f" % r)
    print("%.6f" % alt_loop(2.0))
    print(catch_callee())

main()```
