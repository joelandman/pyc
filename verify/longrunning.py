"""Lib/test files that did not finish under the default 30s + 2× retry.

They stay in the I6 denominator. This list only changes the run budget.
"""

TIMEOUT = 600.0

# CPython's budget when it is longer than the compiled run's. The compiled
# run keeps TIMEOUT. No 2× retry, same as the rest of this list.
ORACLE_TIMEOUT: dict[str, float] = {}

FILES = frozenset({
    "test_cmd_line.py",
    "test_compileall.py",
    "test_datetime.py",
    "test_exceptions.py",
    "test_ftplib.py",
    "test_httpservers.py",
    "test_math.py",
    "test_runpy.py",
    "test_signal.py",
    "test_sys_settrace.py",
    "test_zipfile64.py",
    "test_zipimport.py",
})
