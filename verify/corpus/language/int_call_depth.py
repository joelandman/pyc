import sys


def down(n):
    if n == 0:
        return 0
    return down(n - 1) + 1


def go():
    sys.setrecursionlimit(40)
    small = down(10)
    try:
        down(1000)
        hit = "no"
    except RecursionError:
        hit = "RecursionError"
    return small, hit


print(go())
print(go())
print(go())
