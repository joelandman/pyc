# Deterministic N x N matrix multiply (A @ B), pure Python floats.
#
# Perf-table workload (optimize sweep). Values are fixed expressions of the
# indices (no randomness, no clock); the printed sum is the checksum-of-work
# that proves the triple loop ran. The type-stable numeric class at a size
# where the work is Python-side.
#
# SIZED for the ~60-180 s band. Cost scales as N^3, so N=1000 is large
# enough to dominate process startup while staying a pure Python-side loop.
N = 1000

def build():
    A = [[float((i * 31 + j * 17) % 97) for j in range(N)] for i in range(N)]
    B = [[float((i * 7 + j * 23) % 89) for j in range(N)] for i in range(N)]
    return A, B

def main():
    A, B = build()
    C = [[sum(A[i][k] * B[k][j] for k in range(N)) for j in range(N)]
         for i in range(N)]
    print(f"{N}x{N} {sum(sum(r) for r in C):.6f}")

main()
