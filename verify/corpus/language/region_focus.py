# @region is a compile-time marker. pyc strips it before lowering, so this
# function is what CPython runs and what pyc does not call. The qualname
# tag is checked by compiler/tools/check_region.py; printing it here would
# disagree with CPython, and that disagreement is the tag.
def region(tag):
    def deco(fn):
        return fn
    return deco


def plain():
    return sum(x for x in range(4))


@region("checksum")
def tagged():
    rows = [[1, 2], [3]]
    return sum(sum(r) for r in rows)


@region("outer")
def nested():
    @region("inner")
    def inner():
        return sum(i * i for i in range(3))
    return inner()


print(plain(), tagged(), nested())
