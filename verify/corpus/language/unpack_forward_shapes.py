# Tuple-unpack value-forwarding soundness probe (P2e H2, landed 2026-12-27).
#
# `a, b = i, i + 1` (tuple-literal RHS of matching arity, bare-name
# int-local targets, pure int elements, no element reads a target) lowers
# to per-element slot stores with no tuple built and unpacked
# (lower.cpp unpack_into fast path; scope.cpp types the elements). Every
# shape below is one the forwarding must NOT change observably; each
# either takes the forwarded path and must stay correct through the
# runtime slot guards, or must stay on the build+unpack tuple path.
#
# Promoted from the P2e agent scratch (/tmp/opencode/p2e/variants/
# h2_sound.py, 10/10 byte-identical vs the oracle at -O2) into the
# language corpus at the 938 -> 939 refresh.

def g():
    return 7

def h(x):
    return x * 2

def swap_case():
    a, b = 1, 2
    a, b = b, a          # aliasing: must keep tuple simultaneity
    return a, b

def star_case():
    a, *b = 1, 2, 3
    return a, b

def nested_target():
    a, (b, c) = 1, (2, 3)
    return a, b, c

def deopt_int():
    # targets are int candidates, but the runtime value is a float:
    # the forwarded stores must deopt to boxed and still be right.
    s = 0.0
    a = b = 0
    for x in (2.5, 3):
        a, b = x, x + 1
        s += a + b
    return s, a, b

def call_value():
    # value is a Call: not an int expr -> tuple path, still correct
    a, b = g(), h(3)
    return a, b

def mixed_bind():
    # a is later rebound to a float: analysis must drop it, tuple path ok
    a, b = 1, 2
    a = 1.5
    c, d = a, b
    return a, b, c, d

def loop_unpack():
    # for-target unpack is untouched by the change
    tot = 0
    for a, b in ((1, 2), (3, 4)):
        tot += a * 10 + b
    return tot

def dup_target():
    a, a = 1, 2
    return a

def three_way():
    a, b, c = 10, 20, 30
    return a + b * 100 + c * 10000

def arith_after():
    s = 0.0
    for i in range(1000):
        a, b = i, i + 1
        s += a * 1.5 + b * 0.5
    return s

print(swap_case())
print(star_case())
print(nested_target())
print(deopt_int())
print(call_value())
print(mixed_bind())
print(loop_unpack())
print(dup_target())
print(three_way())
print("%.6f" % arith_after())