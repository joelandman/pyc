# Textbook ijk matrix multiply of seeded random floats.
#
# Sizes are pinned below. On this host, CPython 3.14.7 took 0.169s at
# N=160. The same loop scaled with N**3, which puts these three sizes
# at about 11s, 41s, and 87s. The seed makes the checksum repeatable.

import random

SIZES = (640, 1000, 1280)


def build(n, rng):
    A = [[rng.random() for _ in range(n)] for _ in range(n)]
    B = [[rng.random() for _ in range(n)] for _ in range(n)]
    return A, B


def multiply(A, B, n):
    C = [[0.0] * n for _ in range(n)]
    for i in range(n):
        for j in range(n):
            s = 0.0
            for k in range(n):
                s += A[i][k] * B[k][j]
            C[i][j] = s
    return C


def checksum(C):
    total = 0.0
    for row in C:
        for value in row:
            total += value
    return total


def main():
    for n in SIZES:
        rng = random.Random(1)
        A, B = build(n, rng)
        C = multiply(A, B, n)
        print(f"{n}x{n} {checksum(C):.6f}")


if __name__ == "__main__":
    main()
