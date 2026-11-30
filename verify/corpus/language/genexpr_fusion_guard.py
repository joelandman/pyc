# corpus case — ground truth is CPython at run time (CHARTER I5).
#
# sum(<genexpr>) fuses only when the callee is the builtin. A local
# binding, a class-body binding, and a global rebound after the def must
# call that object. Fusion also has to be what a single call runs.

def f(n):
    return sum(i for i in range(n))

print("once", f(4))
print("twice", f(4))
print("thrice", f(4))

def empty():
    return sum(i for i in range(0))

print("empty", empty())
print("empty2", empty())
print("empty3", empty())

def down():
    return sum(i for i in range(10, 0, -3))

print("down", down())
print("down2", down())
print("down3", down())

def ends():
    return sum(i for i in range(4, 4))

print("ends", ends(), ends(), ends())

def big():
    return sum(i for i in range(2**62, 2**62 + 3))

print("big", big())
print("big2", big())
print("big3", big())

def powelt():
    return sum(2**62 for _ in range(4))

print("powelt", powelt())
print("powelt2", powelt())
print("powelt3", powelt())

def nofit():
    return sum(i for i in range(0, 2**63, 10**18))

print("nofit", nofit())
print("nofit2", nofit())
print("nofit3", nofit())

def step0():
    return sum(i for i in range(1, 2, 0))

for k in range(3):
    try:
        print("z", k, step0())
    except ValueError as e:
        print("z", k, type(e).__name__, str(e))

def filtered(n):
    return sum(i for i in range(n) if i % 2)

print("odd", filtered(6))

class F:
    z = sum(i for i in range(3))

print("classbuiltin", F.z)

# The builtin check must not evaluate the genexp on both arms.
seen = 0

def once():
    global seen
    seen += 1
    return range(4)

def check_once(n):
    global seen
    seen = 0
    return sum(i for i in once()), seen

print("iter1", check_once(4))
print("iter2", check_once(4))
print("iter3", check_once(4))

def boom():
    raise RuntimeError("nope")

try:
    print(sum(i for i in boom()))
except RuntimeError as e:
    print("err", type(e).__name__, str(e))

def local(n):
    def sum(xs):
        return 99
    return sum(i for i in range(n))

print("local", local(4))
print("local3", local(4))
print("local4", local(4))

class E:
    sum = lambda xs: 99
    y = sum(i for i in range(4))

print("class", E.y)

def rebound(n):
    return sum(i for i in range(n))

print("before", rebound(4))
sum = lambda xs: 99
print("after", rebound(4))
print("after3", rebound(4))
print("after4", rebound(4))
