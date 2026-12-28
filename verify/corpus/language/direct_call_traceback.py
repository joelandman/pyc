# Traceback reconstruction on the frameless .direct path (P2h route C
# PoC, landed 2026-12-28; promoted from /tmp/opencode/p2h/probes/
# p2h_poc_tb.py at the 939 -> 941 corpus refresh).
#
# raiser is a small non-recursive float-returning callee with an INT
# param, so it gets a .direct body; the assign-form call site
# `s = s + raiser(i)` runs frameless after warmup (kWarmupCalls=2).
# raiser(0) divides by zero INSIDE the .direct body -> FloatDiv
# zero-check -> dbail -> pyc_rt_float_reenter reconstructs the callee
# frame -> the framed .f64 body re-runs and raises. The raise-point
# frame (co_name, line, f_locals at the raise) must be byte-identical
# to the oracle: the three things a wrong reconstruction gets
# silently wrong (I1 at the observation layer).
def raiser(v):
    return 1.0 / v

def hot(x):
    s = 0.0
    for i in range(1, 21):
        s = s + raiser(i)
        x = x * 0.9999999
    try:
        s = s + raiser(0)
    except ZeroDivisionError as e:
        tb = e.__traceback__
        while tb.tb_next is not None:
            tb = tb.tb_next
        f = tb.tb_frame
        print(f.f_code.co_name, f.f_lineno, f.f_locals.get("v"))
    return s

r = 0.0
for _ in range(6):
    r += hot(2.0)
print("%.6f" % r)