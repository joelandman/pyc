# pi via the Chudnovsky series at high precision (decimal module).
#
# Perf-table workload (optimize sweep). Deterministic: precision and term
# count are pinned below. The `decimal` module is the reference C-bound
# numeric workload (its core is C, _decimal) -- the class where pyc is
# expected to trail CPython, which is exactly the honest floor the table
# needs. Chudnovsky converges ~14.16 digits per term, so TERMS covers PREC
# with margin.
#
# SIZED for the ~60-180 s band. Cost grows faster than PREC^2 (big-decimal op
# cost and the term count both rise with PREC), so PREC is set so a single
# oracle run lands in that band.
from decimal import Decimal, getcontext

PREC = 120000
TERMS = 14400

def pi_digits():
    getcontext().prec = PREC + 20
    C = Decimal(426880) * Decimal(10005).sqrt()
    K = Decimal(1)
    M = Decimal(1)
    L = Decimal(13)
    X = Decimal(1)
    S = Decimal(42450)
    for _ in range(TERMS):
        M = (M * (3 * K - 2) * (3 * K - 1)) / (K * K)
        L += 2
        X *= -162560
        S += (M * L * X) / K
        K += 1
    return C / S

print(str(pi_digits())[:PREC + 5])
