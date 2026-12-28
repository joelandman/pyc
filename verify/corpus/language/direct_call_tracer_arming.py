# MID-LOOP tracer arming on the frameless .direct path (P2h route C
# PoC part 2, landed 2026-12-28; promoted from /tmp/opencode/p2h/
# probes/p2h_poc_tr.py at the 939 -> 941 corpus refresh).
#
# The raiser calls run frameless while quiet. Mid-loop (i==10) a
# sys.settrace tracer is installed; from that point the per-call
# quiet check (which consults float_trace_armed) must refuse the
# frameless path and run the framed body, so the tracer sees the
# raiser's call/line events exactly as the oracle's real calls do.
# An armed raise (raiser(0)) must also produce the oracle traceback.
# After disarm, frameless resumes. Output is deterministic (sorted
# sets): byte-identity of the OBSERVED event stream + traceback.
import sys
EVENTS = []
TB = []

def tracer(frame, event, arg):
    if frame.f_code.co_name == "raiser":
        EVENTS.append((event, frame.f_lineno))
    return tracer

def raiser(v):
    return 1.0 / v

def hot(x):
    s = 0.0
    for i in range(1, 21):
        s = s + raiser(i)
        x = x * 0.9999999
        if i == 10:
            sys.settrace(tracer)
            s = s + raiser(5)
            try:
                s = s + raiser(0)
            except ZeroDivisionError as e:
                tb = e.__traceback__
                while tb.tb_next is not None:
                    tb = tb.tb_next
                f = tb.tb_frame
                TB.append((f.f_code.co_name, f.f_lineno, f.f_locals.get("v")))
            sys.settrace(None)
    return s

r = 0.0
for _ in range(6):
    r += hot(2.0)
print("%.6f" % r)
print("n_events:", len(EVENTS))
print("event_set:", sorted(set(EVENTS)))
for row in TB:
    print("tb:", row)