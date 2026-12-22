# The fast path is exact floats only. Lists, subclasses, and ints stay boxed.


class F(float):
    def __isub__(self, other):
        return "isub"


class R(float):
    def __rsub__(self, other):
        return "rsub"


def lists():
    inner = [1]
    v = [inner]
    v[0] += [2]
    return v, inner is v[0]


def ints():
    v = [1]
    v[0] -= 0.5
    return v[0], type(v[0]).__name__


def left_sub():
    v = [F(4.0)]
    v[0] -= 1.0
    return v[0], type(v[0]).__name__


def right_sub():
    v = [4.0]
    v[0] -= R(1.0)
    return v[0], type(v[0]).__name__


def signs():
    v = [-0.0]
    old = v[0]
    v[0] -= 0.0
    return v[0].hex(), old.hex(), v[0] is old


print(lists())
print(ints())
print(left_sub())
print(right_sub())
print(signs())
print(lists())
print(ints())
print(left_sub())
print(right_sub())
print(signs())
print(lists())
print(ints())
print(left_sub())
print(right_sub())
print(signs())
