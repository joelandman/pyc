# The Computer Language Benchmarks Game -- nqueens (counting solutions).
#
# Perf-table workload (optimize sweep). Deterministic: N is pinned below;
# counts all solutions, prints the count. The shifted-mask form (cols / ld /
# rd bitsets) is pure Python backtracking -- the call/combinatorial class.
#
# SIZED for the ~60-180 s band. Solution count (and thus cost) grows
# roughly exponentially with N, so N=15 is the largest N that stays in band
# without overshooting into many minutes.
N = 15

def solve(n):
    limit = (1 << n) - 1

    def rec(row, cols, ld, rd):
        if row == n:
            return 1
        avail = ~(cols | ld | rd) & limit
        total = 0
        while avail:
            bit = avail & -avail
            avail -= bit
            total += rec(row + 1, cols | bit,
                         (ld | bit) << 1, (rd | bit) >> 1)
        return total

    return rec(0, 0, 0, 0)

print(solve(N))
