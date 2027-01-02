"""Differential measurement: run a program twice under CPython and once under pyc.

This module MEASURES. It does not judge.

For each case it records six facts -- did it compile, what the oracle printed,
what the subject printed, and whether those differ on stdout, stderr and exit
status -- then attaches flags that follow mechanically from those facts. There
is no severity ranking, no verdict taxonomy and no quarantine, because each of
those is an inference, and an inference is not a measurement.

That distinction is not academic. The previous design ranked verdicts by
severity and used the ranking to detect regressions; because COMPILE_ERROR
ranked "better" than CRASH, fixing a compile error so a file finally RAN was
reported as 48 regressions. It also discarded cases it could not classify --
82 of 389 in one run -- throwing away measurements it had already taken. Both
faults were in the interpretation layer. Neither can occur here, because this
layer forms no opinions.

The oracle is run TWICE, before and after the subject, spanning compilation.
Those two runs must be identical. A program whose own output changes between
two runs of the same interpreter is not a usable measurement, and that is a
fact about the program or the environment -- reported as ORACLE_UNSTABLE, not
silently excluded.
"""

from __future__ import annotations

import dataclasses
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

SCHEMA = 4

# The suite measures one CPython. A second interpreter on PATH is not a
# second opinion: test_xpickle spawns every `pythonX.Y` it can find, and a
# `python3` earlier on PATH is a different build even when the version
# string matches. 3.14.7 is the primary target (CHARTER §6).
ORACLE_VERSION = "3.14.7"
_PYTHON_NAME = re.compile(r"^python(\d+(?:\.\d+){0,2})?$")
_ORACLE_PATH: str | None = None
_ORACLE_REAL: Path | None = None


class OracleEnvError(Exception):
    """The process about to run is not the one CPython this suite checks."""


def _python_version(binary: Path) -> str:
    """X.Y.Z from `binary`, or '' when it cannot be run."""
    env = dict(os.environ)
    env.pop("LD_LIBRARY_PATH", None)
    try:
        r = subprocess.run(
            [str(binary), "-c", "import platform; print(platform.python_version())"],
            capture_output=True, text=True, timeout=30, env=env)
    except (OSError, subprocess.TimeoutExpired):
        return ""
    if r.returncode != 0:
        return ""
    return (r.stdout or "").strip().splitlines()[0].strip() if r.stdout else ""


def _pythons_in(directory: Path) -> list[tuple[str, Path]]:
    """Executable `python*` names in one PATH entry, as (name, real path)."""
    if not directory.is_dir():
        return []
    found: list[tuple[str, Path]] = []
    try:
        names = os.listdir(directory)
    except OSError:
        return []
    for name in names:
        if _PYTHON_NAME.match(name) is None:
            continue
        entry = directory / name
        if not (entry.is_symlink() or entry.is_file()):
            continue
        if not os.access(entry, os.X_OK):
            continue
        try:
            found.append((name, entry.resolve()))
        except OSError:
            continue
    return found


def _shadow_dir(src: Path, dest: Path, oracle: Path) -> None:
    """A copy of `src` with every interpreter other than `oracle` removed."""
    dest.mkdir()
    try:
        names = os.listdir(src)
    except OSError as e:
        raise OracleEnvError(
            f"cannot read PATH entry {src}: {e}") from e
    for name in names:
        entry = src / name
        if _PYTHON_NAME.match(name) is not None:
            try:
                if entry.resolve() != oracle:
                    continue
            except OSError:
                continue
        try:
            os.symlink(entry, dest / name)
        except OSError:
            continue


def prepare_oracle(oracle: Path, *, expected: str = ORACLE_VERSION) -> tuple[Path, list[str]]:
    """Pin the test PATH to one interpreter: `oracle`, which must be `expected`.

    Scans PATH. When another `python*` would be found, its directory is
    reordered behind a front directory of symlinks to `oracle`, and the
    foreign names are left out of the test PATH. The caller's own PATH is
    not modified. Raises OracleEnvError naming the binary and the version
    when the oracle is not the interpreter this suite checks.
    """
    global _ORACLE_PATH, _ORACLE_REAL
    if not oracle.is_file() or not os.access(oracle, os.X_OK):
        raise OracleEnvError(
            f"oracle is not an executable file: {oracle}. "
            f"Pass the sysroot interpreter (bin/python3.14), "
            f"not a python from PATH.")
    oracle = oracle.resolve()
    got = _python_version(oracle)
    if got != expected:
        reported = got or "nothing (the binary did not run)"
        raise OracleEnvError(
            f"oracle {oracle} reports Python {reported}, not Python {expected}. "
            f"This run checks {expected}. Refusing to measure against a "
            f"different interpreter.")

    notes = [f"oracle interpreter: {oracle} (Python {got})"]
    front = Path(tempfile.mkdtemp(prefix="pyc-oracle-path-"))
    bindir = front / "bin"
    bindir.mkdir()
    for name in ("python", "python3", "python3.14"):
        os.symlink(oracle, bindir / name)

    parts: list[str] = [str(bindir)]
    seen: set[Path] = set()
    foreign: list[str] = []
    raw = os.environ.get("PATH", "")
    for piece in raw.split(":"):
        if not piece:
            continue
        directory = Path(piece)
        try:
            key = directory.resolve()
        except OSError:
            key = directory
        if key in seen:
            continue
        seen.add(key)
        pys = _pythons_in(directory)
        others = [(name, path) for name, path in pys if path != oracle]
        if not others:
            parts.append(str(directory))
            continue
        shadow = front / f"d{len(foreign)}"
        _shadow_dir(directory, shadow, oracle)
        parts.append(str(shadow))
        for name, path in others:
            ver = _python_version(path)
            label = f"Python {ver}" if ver else "unreadable version"
            foreign.append(f"  {directory / name} -> {path} ({label}) hidden")

    if foreign:
        notes.append(
            "PATH scan: another Python is on PATH. "
            "The test PATH puts the oracle first and hides these:")
        notes.extend(foreign)
    else:
        notes.append(
            "PATH scan: no other Python interpreter is on PATH. "
            "The test PATH still starts at the oracle.")

    prepared = ":".join(parts)
    # Postcondition: every python* a child can exec is this one binary.
    leftovers: list[str] = []
    for piece in parts:
        for name, path in _pythons_in(Path(piece)):
            if path != oracle:
                leftovers.append(f"{Path(piece) / name} -> {path}")
    if leftovers:
        raise OracleEnvError(
            "after reordering PATH, another Python is still visible: "
            + "; ".join(leftovers)
            + f". Tests that spawn pythonX.Y would run that binary "
            f"instead of {oracle} (Python {expected}).")
    for name in ("python", "python3", "python3.14"):
        found = shutil.which(name, path=prepared)
        if found is None or Path(found).resolve() != oracle:
            raise OracleEnvError(
                f"after reordering PATH, `{name}` resolves to "
                f"{found or 'nothing'}, not the oracle {oracle}.")

    _ORACLE_PATH = prepared
    _ORACLE_REAL = oracle
    notes.append(f"test PATH starts at: {bindir}")
    return oracle, notes


# --------------------------------------------------------------------------
# Volatile text
#
# A value that CANNOT be the same twice is not evidence. Two runs of the same
# program at different times, under different load, at different heap layouts,
# must print a different elapsed time, a different clock reading and a
# different address -- so comparing those bytes measures the clock and the
# allocator, not the compiler.
#
# This is the one place where output is rewritten before comparison, and it is
# deliberately the narrowest thing that works:
#
#   * Both sides get the identical treatment. Nothing is applied to pyc that is
#     not applied to CPython.
#   * Each pattern matches one SHAPE. A value of that shape collapses to a
#     placeholder; anything else is untouched. pyc printing a malformed
#     timestamp, or an address where CPython prints a number, still differs.
#   * Raw output is what gets stored and shown. Normalisation decides only
#     whether a difference is reported.
#   * Every pattern that fires is named in the record, so a masked difference
#     can always be traced back to the rule that masked it.
#
# The cost is real and must be stated: a pyc bug that produces a WELL-FORMED
# wrong timestamp is invisible here. That is the price of not having the clock
# fail the build, and it is why nothing gets added to this list without a
# measured case that needs it.
#
# A pid, a temporary name, a thread-sleep duration and an itimer resolution
# are the same kind of value: the OS assigns them, and two runs must not be
# asked to print the same bytes. Each rule keeps the surrounding sentence
# and replaces the value with a placeholder. A line that says "error" on
# one side and "ok" on the other still differs. pid 0 is left alone: in
# this suite it is the hang sentinel ("got pid 0"), not an assigned id.
# "Child (N)" is the same shape as "child (N)".
#
# Thread-progress lines are a scheduling trace. The duration is a shape.
# The task id and the order are which thread the CPU ran, including when
# two prints land in one line. The phrases are rewritten to one shape and
# sorted, so the order is not a difference. A missing "done" or "finished"
# line changes the sorted list, and that still differs. A line that is only
# the torn count from "N tasks are running" is not a finish report.
#
# The multi-threaded fork DeprecationWarning is present only while the other
# thread is still inside its sleep, so one run has it and the next does not.
# The unittest success ticker (a line of only dots, directly above the
# 70-dash separator) moves with that warning and with stdio buffering across
# fork. "Ran N tests" stays, and a ticker that contains F or E stays.
#
# Sleep durations and itimer resolutions are shapes for now. A later
# measurement can compare their medians at 2 sigma; that is not implemented.
# See verify/README.md, "Planned duration statistics".
#
# test_sort.Complains.__lt__ draws random.random() and sometimes raises.
# That branch is not an oracle value: the complaint line names whichever
# pair lost the draw, and the follow-up "checking exception during sort"
# line exists only when the draw fired, which shifts every later line.
# Both lines are removed. "error in ..." from a failed check is not that
# branch and stays. Seeding is not used. Identical complaint pairs would
# require the same random sequence on every run, which this comparison
# does not assume.
# --------------------------------------------------------------------------

_MONTH = "Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec"
_DAY = "Mon|Tue|Wed|Thu|Fri|Sat|Sun"

# Rules split by whether a value of that shape could ever be a STABLE
# correctness property:
#
#   UNCONDITIONAL — an elapsed duration and a heap address are never something
#   a program deterministically computes and a test deterministically checks.
#   Collapsing them can hide nothing, so they are always applied.
#
#   ON_DEMAND — a date or a clock reading CAN be deterministic. datetime
#   arithmetic on fixed inputs prints a fixed date, and that is exactly the
#   kind of answer this harness exists to check. So these apply only to a case
#   whose oracle has DEMONSTRATED, by disagreeing with itself across the two
#   runs, that its output really does depend on when it ran.
#
# verify/corpus/language/case_509.py is why the split exists: it computes
# date(2024, 3, 15) + timedelta(days=10) and prints the result. Under a blanket
# date rule, pyc answering 2024-03-24 instead of 2024-03-25 would have compared
# equal. Its oracle is perfectly reproducible, so it now gets a strict
# byte-for-byte comparison and the date arithmetic stays checked.

VOLATILE: tuple[tuple[str, re.Pattern[str], str], ...] = (
    # unittest's trailer: "Ran 6 tests in 0.001s". The count is meaningful and
    # is left alone; only the duration goes.
    ("elapsed", re.compile(r"\bin \d+\.\d+s\b"), "in <ELAPSED>s"),
    # "<foo object at 0x7f3c605a4c20>", "<memory at 0x...>". Anchored on " at "
    # so a bare hex number in a program's output is not touched.
    ("heap_address", re.compile(r"(?<= at )0x[0-9a-fA-F]+"), "0xADDR"),
    # tempfile.TemporaryDirectory(prefix="pyc-measure-") / mkdtemp 8-char suffix.
    ("harness_tmpdir", re.compile(r"pyc-measure-[a-z0-9_]{8}"), "pyc-measure-<TMP>"),
    # Each run has its own working directory under that temp
    # (oracle, subject, oracle-again). A test that prints the directory
    # is printing the harness, so the name is a shape and the rest of the
    # path stays.
    ("harness_rundir",
     re.compile(r"(pyc-measure-<TMP>/)(?:oracle-again|oracle|subject)(?=/)"),
     r"\1<RUN>"),
    ("stdlib_tmpdir", re.compile(r"/tmp/tmp[a-z0-9_]{8}"), "/tmp/tmp<TMP>"),
    ("ephem_ipv4", re.compile(r"\('127\.0\.0\.1', \d+\)(?::\d+)?"),
     "('127.0.0.1', <PORT>)"),
    ("ephem_hostport", re.compile(r"localhost:\d+"), "localhost:<PORT>"),
    ("ephem_ipv4_colon", re.compile(r"127\.0\.0\.1:\d+"), "127.0.0.1:<PORT>"),
    # test_ssl's verbose server log is an OS/scheduler trace, not the test's
    # answer. Ports are collapsed above; these collapse the remaining shape
    # that the kernel and scheduling decide.
    ("ssl_optional_raddr",
     re.compile(r", raddr=\('127\.0\.0\.1', (?:\d+|<PORT>)\)"), ""),
    ("ssl_socket_fd", re.compile(r"fd=\d+"), "fd=<FD>"),
    ("ssl_channel_binding",
     re.compile(r"(got (?:another )?channel binding data: )b'(?:[^'\\]|\\.)*'"),
     r"\1b'<CHANNEL_BINDING>'"),
    ("ssl_handshake_count_complete",
     re.compile(r"Needed \d+ calls to complete (\w+)\(\)"),
     r"Needed <COUNT> calls to complete \1()"),
    ("ssl_handshake_count_do_handshake",
     re.compile(r"Needed \d+ calls to do_handshake\(\) to establish session\."),
     "Needed <COUNT> calls to do_handshake() to establish session."),
    ("ssl_connection_timeout",
     re.compile(r"^[ \t]*connection timeout TimeoutError\('timed out'\)\n?",
                re.M), ""),
    # The client and server threads write this chatter independently, so the
    # line order is a scheduling trace, not a property of the program.
    ("ssl_client_log", re.compile(r"^[ \t]*client:.*\n?", re.M), ""),
    ("ssl_server_log", re.compile(r"^[ \t]*server:.*\n?", re.M), ""),
    ("ssl_server_reset",
     re.compile(r"^[ \t]*Connection reset by peer: .*\n?", re.M), ""),
    # Assigned process ids. The sentence stays; the number does not. pid 0
    # is not assigned — it is the "got pid 0" hang sentinel — so it stays.
    # "child (N)" and "Child (N)". pid 0 stays (the hang sentinel).
    ("pid_child", re.compile(r"((?i:child) \()(?!0\))[0-9]+(\))"), r"\1<PID>\2"),
    ("pid_label", re.compile(r"(\b(?:pid|PID)=)(?!0\b)[0-9]+\b"), r"\1<PID>"),
    ("pid_word", re.compile(r"(\b(?:pid|PID|process|Process) )(?!0\b)[0-9]+\b"),
     r"\1<PID>"),
    # tempfile's 8-character name, wherever it sits in a path. The /tmp/tmp
    # form above is the same generator at the front of a path.
    ("tempfile_name",
     re.compile(r"(?<![A-Za-z0-9_])tmp[a-z0-9_]{8}(?![A-Za-z0-9_])"),
     "tmp<TMP>"),
    # test.support.socket_helper: tempfile.mktemp(prefix="test_python_", suffix=".sock")
    ("unix_sock_name",
     re.compile(r"test_python_[A-Za-z0-9_]+\.sock"),
     "test_python_<SOCK>.sock"),
    # imaplib.Int2AP(random.randint(4096, 65535)) plus the command counter:
    # four letters from A-P, then digits. "HLCA0" and "ENHD0" are one shape.
    ("imap_tag", re.compile(r"\b[A-P]{4}[0-9]+\b"), "<IMAP_TAG>"),
    # "task N will run for 85us" / "for 98.7 usec". The task id stays.
    # A 2-sigma comparison of this number is planned, not implemented.
    ("thread_sleep",
     re.compile(r"(will run for )[0-9]+(?:\.[0-9]+)?( ?us(?:ec)?)"),
     r"\1<DURATION>\2"),
    # "detected median itimer() resolution: 0.000013 s."
    # Same plan as thread_sleep: shape now, 2-sigma median later.
    ("itimer_resolution",
     re.compile(
         r"((?:itimer\(\) resolution: |itimer resolution \())"
         r"[0-9]+(?:\.[0-9]+)( s\.?)"),
     r"\1<DURATION>\2"),
    # http.server and the ssl tests: "[04/Nov/2026 19:20:31]". A measured
    # clock reading, not a date the program computed. case_509 prints
    # "2024-03-25" and "2024-03-15 09:30:45", which this pattern does not match.
    ("log_timestamp",
     re.compile(rf"\[\d{{2}}/(?:{_MONTH})/\d{{4}} \d{{2}}:\d{{2}}:\d{{2}}\]"),
     "[<TIME>]"),
    # Present only while another thread is still in its sleep at os.fork().
    # pid_label has already turned the pid into <PID>. The following source
    # line is the warning's own context, not the test's output.
    ("fork_multithread_warning",
     re.compile(
         r"(?m)^[^\n]*DeprecationWarning: This process \(pid=<PID>\) is "
         r"multi-threaded, use of fork\(\) may lead to deadlocks in the "
         r"child\.\n  pid = os\.fork\(\)\n"),
     ""),
    # Unittest's success ticker. Fork plus block-buffered stderr changes how
    # many dots land in the line. A ticker with F or E does not match.
    # "Ran N tests" on the next lines still carries the count.
    ("unittest_ticker",
     re.compile(r"(?m)^\.{1,}\n(?=-{70}\n)"),
     "<TICKER>\n"),
    # Complains.__lt__ takes the raise branch when random.random() < 0.001.
    # The pair it prints, and whether the follow-up check line exists, are
    # that draw. A failed check prints "error in ...", which does not match.
    ("sort_random_branch",
     re.compile(
         r"(?m)^[ \t]*(?:complaining at Complains\(\d+\) Complains\(\d+\)"
         r"|checking exception during sort left some permutation)\n"),
     ""),
    # time.asctime / ctime: "Wed Aug 26 13:14:57 2026"
    ("asctime", re.compile(
        rf"\b(?:{_DAY}) (?:{_MONTH}) [ \d]\d \d{{2}}:\d{{2}}:\d{{2}} \d{{4}}\b"),
     "<ASCTIME>"),
    # ISO 8601, with or without fractional seconds.
    ("iso_datetime", re.compile(
        r"\b\d{4}-\d{2}-\d{2}[T ]\d{2}:\d{2}:\d{2}(?:\.\d+)?\b"), "<ISOTIME>"),
    # Whatever clock text the first two did not claim.
    ("clock_time", re.compile(r"\b\d{2}:\d{2}:\d{2}\b"), "<TIME>"),
    ("iso_date", re.compile(r"\b\d{4}-\d{2}-\d{2}\b"), "<DATE>"),
)


UNCONDITIONAL = frozenset({
    "elapsed", "heap_address", "harness_tmpdir", "harness_rundir", "stdlib_tmpdir",
    "ephem_ipv4", "ephem_hostport", "ephem_ipv4_colon",
    "ssl_optional_raddr", "ssl_socket_fd", "ssl_channel_binding",
    "ssl_handshake_count_complete", "ssl_handshake_count_do_handshake",
    "ssl_connection_timeout", "ssl_client_log", "ssl_server_log",
    "ssl_server_reset",
    "pid_child", "pid_label", "pid_word",
    "tempfile_name", "unix_sock_name", "imap_tag",
    "thread_sleep", "itimer_resolution", "log_timestamp",
    "fork_multithread_warning", "unittest_ticker", "thread_progress",
    "tls_trace", "imap_trace", "sort_random_branch",
})
ON_DEMAND = frozenset({"asctime", "iso_datetime", "clock_time", "iso_date"})

# Verbose thread traces. thread_sleep has already turned the duration into
# <DURATION>. Prints are not atomic across threads, so one line can hold
# pieces of several prints ("3  done", "done  done"). Each finish word is
# one shape and the shapes are sorted, so finish order is not a difference.
# A thread that never prints "done" or "is finished" leaves the list short.
# "N tasks are running" is the scheduler's progress counter: the count is
# not a finish report, and a torn copy of it is not one either.
# The group sentences below are the main thread's own report. They are
# sorted with the per-thread finishes, so their position is not a
# difference. A missing "all tasks done" still leaves the list short, and
# their "done" is not counted again as a per-thread finish.
_STABLE_PROGRESS: tuple[str, ...] = (
    "waiting for tasks to complete...",
    "waiting for all tasks to complete",
    "waiting for tasks to end",
    "all tasks done",
    "tasks done",
)
_PROGRESS_SHAPES: tuple[tuple[re.Pattern[str], str], ...] = (
    (re.compile(r"creating task [0-9]+"), "creating task <TASK>"),
    (re.compile(r"task <thread [0-9]+> will run for <DURATION> usec"),
     "task <THREAD> will run for <DURATION> usec"),
    (re.compile(r"task [0-9]+ will run for <DURATION>us"),
     "task <TASK> will run for <DURATION>us"),
    (re.compile(r"task [0-9]+ entering [0-9]+"), "task <TASK> entering <STEP>"),
    (re.compile(r"task [0-9]+ leaving barrier"), "task <TASK> leaving barrier"),
    (re.compile(r"will run for <DURATION> usec"),
     "task <THREAD> will run for <DURATION> usec"),
    (re.compile(r"will run for <DURATION>us"),
     "task <TASK> will run for <DURATION>us"),
    (re.compile(r"<DURATION> usec"),
     "task <THREAD> will run for <DURATION> usec"),
    (re.compile(r"<DURATION>us"),
     "task <TASK> will run for <DURATION>us"),
)
# "3 tasks are running", and the same phrase with another print glued
# into it ("3 tasktasks are running"). The count is not a finish report.
# The substring is removed; a leftover "3 task" is debris, below.
_RUNNING_COUNT = re.compile(r"tasks are running")
_IS_FINISHED = re.compile(r"\bis finished\b")
# A name or count left behind when the rest of the phrase was torn off.
_PROGRESS_DEBRIS = re.compile(
    r"task <thread [0-9]+>|<thread [0-9]+>|task [0-9]+|will run for|usec"
)


def _line_is_debris(line: str) -> bool:
    """True when a line is only torn progress tokens.

    This used to be one regular expression. Nested `[ \\t]*` alternatives
    made a failing line of a few dozen spaces or numbers take forever, and
    one such line stalled the whole Lib/test run. The scan is the same
    language: whitespace, `task`, `<thread N>`, a number, `will run for`,
    `usec`, `us`, and `.`.
    """
    i = 0
    n = len(line)
    while i < n:
        c = line[i]
        if c in " \t" or c == ".":
            i += 1
            continue
        if c.isdigit():
            i += 1
            while i < n and line[i].isdigit():
                i += 1
            continue
        if line.startswith("<thread", i):
            j = i + len("<thread")
            while j < n and line[j] in " \t":
                j += 1
            k = j
            while k < n and line[k].isdigit():
                k += 1
            if k == j or k >= n or line[k] != ">":
                return False
            i = k + 1
            continue
        if line.startswith("will run for", i):
            i += len("will run for")
            continue
        if line.startswith("usec", i):
            i += 4
            continue
        if line.startswith("task", i):
            i += 4
            continue
        if line.startswith("us", i):
            i += 2
            continue
        return False
    return True


def _take_longest(line: str, specs: tuple[tuple[re.Pattern[str], str], ...]
                  ) -> tuple[str, list[str]]:
    """Remove leftmost, longest matches. Return the leftover and the shapes."""
    found: list[str] = []
    while True:
        best: tuple[int, int, str] | None = None
        for cre, shape in specs:
            m = cre.search(line)
            if m is None:
                continue
            if best is None or m.start() < best[0] or (
                    m.start() == best[0] and m.end() > best[1]):
                best = (m.start(), m.end(), shape)
        if best is None:
            break
        a, b, shape = best
        found.append(shape)
        line = line[:a] + line[b:]
    return line, found


def _take_stable(line: str) -> tuple[str, list[str]]:
    """Lift the main thread's own sentences out of a torn line."""
    found: list[str] = []
    specs = tuple(sorted(_STABLE_PROGRESS, key=len, reverse=True))
    while True:
        best: tuple[int, int, str] | None = None
        for phrase in specs:
            i = line.find(phrase)
            if i < 0:
                continue
            if best is None or i < best[0] or (
                    i == best[0] and len(phrase) > best[1] - best[0]):
                best = (i, i + len(phrase), phrase)
        if best is None:
            break
        a, b, phrase = best
        found.append(phrase)
        line = line[:a] + line[b:]
    return line, found


def _canonicalize_thread_progress(text: str) -> tuple[str, int]:
    """Sort thread-progress phrases. Keep one shape per finish report."""
    phrases: list[str] = []
    body: list[str] = []
    saw = False
    for raw in text.splitlines():
        line, stables = _take_stable(raw)
        if stables:
            saw = True
            # Same list as the per-thread finishes: order is the scheduler,
            # and a missing sentence still leaves the list short.
            phrases.extend(stables)
        line, shapes = _take_longest(line, _PROGRESS_SHAPES)
        if shapes:
            saw = True
            phrases.extend(shapes)
        line, n_running = _RUNNING_COUNT.subn("", line)
        if n_running:
            saw = True
        finished = _IS_FINISHED.findall(line)
        if finished:
            saw = True
            phrases.extend("<THREAD> is finished" for _ in finished)
            line = _IS_FINISHED.sub("", line)
        # A finish word glued to a count or a name ("3done", "done3",
        # "taskdone", "3  done", "done  done") is one shape per "done".
        # A sentence that still says something after those words is kept
        # ("not done yet"), so the word there is not a finish report.
        if "done" in line:
            leftover = line.replace("done", "")
            if _line_is_debris(leftover) or not leftover.strip():
                saw = True
                phrases.extend("task <THREAD> done"
                               for _ in range(line.count("done")))
                continue
        if _line_is_debris(line):
            if line.strip():
                saw = True
            continue
        stripped = _PROGRESS_DEBRIS.sub("", line)
        if stripped.strip():
            body.append(stripped.strip())
        elif line.strip():
            saw = True
    if not saw:
        return text, 0
    phrases.sort()
    out = "\n".join(body)
    if out:
        out += "\n"
    if phrases:
        out += "\n".join(phrases) + "\n"
    return out, len(phrases) or 1


# test_ssl msg_cb writes one "TLS: ..." line per alert, from whichever
# thread is inside the handshake. The client thread and the server thread
# share stdout. Nothing orders those writes, so the lines are sorted.
# A missing line still leaves the list short.
_TLS_LINE = re.compile(r"^[ \t]*TLS: ")


# The imap tests' server thread writes "SENT:" / "GOT:" while the main
# thread writes "waiting for server" and "done". Those writes share
# stdout, so the lines are not ordered, and one phrase can land in the
# middle of the other. Each phrase is kept. A missing one still differs.
_IMAP_STATUS: tuple[str, ...] = (
    "waiting for server",
    "creating server",
    "server created",
    "server running",
)


def _imap_marker_at(line: str, i: int) -> tuple[str, str] | None:
    """A protocol or status phrase starting at i. ('proto'|'status', text)."""
    if line.startswith("SENT:", i) or line.startswith("GOT:", i):
        return "proto", line[i:i + 4]
    best: str | None = None
    for phrase in _IMAP_STATUS:
        if line.startswith(phrase, i) and (best is None or len(phrase) > len(best)):
            best = phrase
    if best is None:
        return None
    return "status", best


def _next_imap_marker(line: str, start: int) -> int:
    n = len(line)
    best = n
    i = start
    while i < n:
        hit = _imap_marker_at(line, i)
        if hit is not None:
            return i
        i += 1
    return best


def _split_imap_line(line: str) -> list[tuple[str, str]] | None:
    """Pull protocol and status phrases out of one line.

    None when the line has neither, so unrelated text is not scanned
    character by character.
    """
    if ("SENT:" not in line and "GOT:" not in line
            and not any(phrase in line for phrase in _IMAP_STATUS)):
        return None
    pieces: list[tuple[str, str]] = []
    buf: list[str] = []

    def flush() -> None:
        text = "".join(buf).strip()
        buf.clear()
        if text:
            pieces.append(("keep", text))

    i = 0
    n = len(line)
    while i < n:
        hit = _imap_marker_at(line, i)
        if hit is None:
            buf.append(line[i])
            i += 1
            continue
        flush()
        kind, marker = hit
        if kind == "proto":
            j = _next_imap_marker(line, i + len(marker))
            piece = line[i:j].strip()
            # "done" printed by the reaper can land on the end of this write.
            if len(piece) > 4 and piece.endswith("done") and not (
                    piece[-5].isalnum() or piece[-5] == "_"):
                pieces.append(("proto", piece[:-4].strip()))
                pieces.append(("status", "done"))
            else:
                pieces.append(("proto", piece))
            i = j
            continue
        pieces.append(("status", marker))
        i += len(marker)
    flush()
    return pieces


def _canonicalize_imap_trace(text: str) -> tuple[str, int]:
    """Sort the imap client/server transcript. Keep one entry per write."""
    if "SENT:" not in text and "GOT:" not in text and "waiting for server" not in text:
        return text, 0
    transcript: list[str] = []
    body: list[str] = []
    for raw in text.splitlines():
        if raw.strip() == "done":
            transcript.append("done")
            continue
        parts = _split_imap_line(raw)
        if parts is None:
            body.append(raw)
            continue
        for kind, piece in parts:
            if kind == "keep":
                body.append(piece)
            else:
                transcript.append(piece)
    if not transcript:
        return text, 0
    transcript.sort()
    out = "\n".join(body)
    if out:
        out += "\n"
    out += "\n".join(transcript) + "\n"
    return out, len(transcript)


def _canonicalize_tls_trace(text: str) -> tuple[str, int]:
    """Sort TLS callback lines. Keep one entry per write."""
    traces: list[str] = []
    body: list[str] = []
    for line in text.splitlines():
        if _TLS_LINE.match(line):
            traces.append(line.strip())
        else:
            body.append(line)
    if not traces:
        return text, 0
    traces.sort()
    out = "\n".join(body)
    if out:
        out += "\n"
    out += "\n".join(traces) + "\n"
    return out, len(traces)


def normalize(text: str, rules: frozenset[str] = UNCONDITIONAL
              ) -> tuple[str, list[str]]:
    """Collapse values that cannot be equal twice.

    Returns the text and the names of the rules that actually fired, so the
    masking is auditable. `rules` selects which are eligible; the default is
    the set that can never hide a correctness property.
    """
    applied: list[str] = []
    for name, pattern, replacement in VOLATILE:
        if name not in rules:
            continue
        text, n = pattern.subn(replacement, text)
        if n:
            applied.append(name)
    # imap before thread progress: a bare "done" from the imap reaper is
    # one status line. Thread progress would otherwise count that same
    # word as a thread finish.
    if "imap_trace" in rules:
        text, n = _canonicalize_imap_trace(text)
        if n:
            applied.append("imap_trace")
    if "thread_progress" in rules:
        text, n = _canonicalize_thread_progress(text)
        if n:
            applied.append("thread_progress")
    if "tls_trace" in rules:
        text, n = _canonicalize_tls_trace(text)
        if n:
            applied.append("tls_trace")
    return text, applied


class Flag:
    """Mechanical consequences of the measurements. Not a severity scale.

    A case carries any number of these, or none. Nothing here ranks them; the
    only distinction drawn is IMPACTFUL, which says whether a difference
    changes what the program computed. A stderr difference is worth seeing --
    a traceback's wording, a warning -- but it does not change the answer, so
    it does not count against the pass rate.
    """

    DID_NOT_COMPILE = "DID_NOT_COMPILE"
    ORACLE_UNSTABLE = "ORACLE_UNSTABLE"
    TIMEOUT = "TIMEOUT"
    STDOUT_DIFFERS = "STDOUT_DIFFERS"
    EXIT_DIFFERS = "EXIT_DIFFERS"
    STDERR_DIFFERS = "STDERR_DIFFERS"

    IMPACTFUL = frozenset({DID_NOT_COMPILE, ORACLE_UNSTABLE, TIMEOUT,
                           STDOUT_DIFFERS, EXIT_DIFFERS})
    ALL = (DID_NOT_COMPILE, ORACLE_UNSTABLE, TIMEOUT,
           STDOUT_DIFFERS, EXIT_DIFFERS, STDERR_DIFFERS)


@dataclasses.dataclass
class Run:
    stdout: str = ""
    stderr: str = ""
    exit: int = 0
    timed_out: bool = False
    attempts: int = 1          # 2 when the first attempt timed out and it was retried
    timeout_used: float = 0.0  # the limit the FINAL attempt ran under

    def norm(self, rules: frozenset[str]) -> tuple[str, str]:
        return normalize(self.stdout, rules)[0], normalize(self.stderr, rules)[0]

    def rules_fired(self, rules: frozenset[str]) -> set[str]:
        return set(normalize(self.stdout, rules)[1]) | set(
            normalize(self.stderr, rules)[1])

    def same_as(self, other: "Run", rules: frozenset[str] = UNCONDITIONAL) -> bool:
        """Two runs that differ only in values of a volatile shape are the same
        run. Which shapes count is the caller's decision."""
        return (self.norm(rules) == other.norm(rules) and self.exit == other.exit)


@dataclasses.dataclass
class Case:
    path: Path
    argv: tuple[str, ...] = ()
    stdin: str = ""
    name: str = ""
    run_timeout: float | None = None
    # When set, the two CPython runs use this limit and the compiled run
    # keeps run_timeout.
    oracle_timeout: float | None = None
    run_retries: int | None = None

    def __post_init__(self) -> None:
        if not self.name:
            self.name = self.path.name + (
                " " + " ".join(self.argv) if self.argv else "")


@dataclasses.dataclass
class Measurement:
    """Everything observed about one case, plus the flags that follow from it."""

    case: Case
    compiled: bool = False
    diagnostic: str = ""            # compiler's first line when it refused
    oracle: Run | None = None
    oracle_again: Run | None = None
    subject: Run | None = None
    flags: list[str] = dataclasses.field(default_factory=list)
    rules: frozenset[str] = UNCONDITIONAL

    @property
    def normalizers(self) -> list[str]:
        """Which volatile-text rules fired on this case, either side. Recorded
        so a masked difference can be traced to the rule that masked it."""
        out: set[str] = set()
        for r in (self.oracle, self.subject):
            if r is not None:
                out.update(r.rules_fired(self.rules))
        return sorted(out)

    @property
    def oracle_varied(self) -> bool:
        """Whether the on-demand rules were enabled -- i.e. whether this case's
        oracle demonstrated that its output depends on when it ran."""
        return bool(self.rules & ON_DEMAND)

    @property
    def impactful(self) -> bool:
        return any(f in Flag.IMPACTFUL for f in self.flags)

    @property
    def clean(self) -> bool:
        return not self.flags

    def first_stdout_diff(self) -> str:
        """The first differing stdout line, as evidence rather than a summary."""
        if not (self.oracle and self.subject):
            return ""
        a = self.oracle.norm(self.rules)[0].splitlines()
        b = self.subject.norm(self.rules)[0].splitlines()
        for i in range(max(len(a), len(b))):
            x = a[i] if i < len(a) else "<no line>"
            y = b[i] if i < len(b) else "<no line>"
            if x != y:
                return f"line {i + 1}: cpython {x[:90]!r} pyc {y[:90]!r}"
        return ""


def _exec(cmd: list[str], *, cwd: Path, stdin: str, timeout: float,
          env: dict[str, str] | None = None, retries: int = 1) -> Run:
    """Run once; on a timeout, run again with DOUBLE the limit.

    A timeout is a statement about the machine as much as the program -- a
    loaded runner, a cold cache, a slow first import. Retrying at 2x separates
    "too slow for this limit right now" from "does not terminate", and only the
    second is worth reporting. The retry is the whole mechanism: if the doubled
    limit also expires, the run is a TIMEOUT and is reported as one, on
    whichever side it happened. It is never an oracle failure.
    """
    limit = timeout
    for attempt in range(1, retries + 2):
        try:
            p = subprocess.run(cmd, cwd=cwd, input=stdin, capture_output=True,
                               text=True, timeout=limit, env=env, errors="replace")
        except subprocess.TimeoutExpired:
            if attempt <= retries:
                limit *= 2
                continue
            return Run(timed_out=True, exit=-1, attempts=attempt, timeout_used=limit)
        except OSError as e:
            return Run(stderr=f"exec failed: {e}", exit=127, attempts=attempt,
                       timeout_used=limit)
        return Run(p.stdout, p.stderr, p.returncode, attempts=attempt,
                   timeout_used=limit)
    raise AssertionError("unreachable")


def child_env() -> dict[str, str]:
    """The environment BOTH sides run under.

    Pinning this is not normalising output: nothing the programs produce is
    rewritten. It fixes what they are run UNDER, so a difference is a
    difference in the programs rather than in the terminal. PYTHONHASHSEED
    affects set and dict iteration order on both sides, since the compiled
    binary embeds CPython too; the colour variables decide whether tracebacks
    carry ANSI escapes, which otherwise depends on the invoking shell.

    LD_LIBRARY_PATH is STRIPPED, on both sides: the oracle is a thin launcher
    over the sysroot's libpython3.14.so.1.0, and a caller's LD_LIBRARY_PATH
    (conda, /home/.../local, a distro python) outranks its RUNPATH and
    silently swaps in a different libpython. The run would then measure a
    CPython the subject does not embed -- I5's core rule -- while the
    comparator sees only a version-string mismatch, or nothing at all when
    the shadowed build is the same version. Stripping is symmetric: the
    compiled binary links libpython statically and finds extensions via
    sys.path, so it needs the variable no more than the oracle does.
    """
    env = dict(os.environ)
    env.pop("LD_LIBRARY_PATH", None)
    if _ORACLE_PATH is not None:
        env["PATH"] = _ORACLE_PATH
    env["PYTHONHASHSEED"] = "0"
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    env["PYTHON_COLORS"] = "0"
    env["NO_COLOR"] = "1"
    env.pop("FORCE_COLOR", None)
    return env


def sandbox_env(cwd: Path) -> dict[str, str]:
    env = child_env()
    env["TMPDIR"] = env["TEMP"] = env["TMP"] = str(cwd)
    return env


class Compiler:
    """Isolates how pyc is invoked, so this survives changes to its CLI."""

    def __init__(self, binary: Path, flags: tuple[str, ...] = ()):
        self.binary = Path(binary)
        self.flags = flags

    def compile(self, src: Path, out: Path, *, cwd: Path, timeout: float) -> Run:
        # child_env: pycc spawns the TARGET interpreter to parse, and a
        # shadowed libpython on the caller's LD_LIBRARY_PATH would make that
        # parse run under a CPython the program is about to link against.
        return _exec([str(self.binary), str(src), "-o", str(out), *self.flags],
                     cwd=cwd, stdin="", timeout=timeout, env=child_env())


class Measurer:
    def __init__(self, *, oracle: Path, compiler: Compiler,
                 run_timeout: float = 30.0, compile_timeout: float = 180.0):
        self.oracle = Path(oracle)
        self.compiler = compiler
        self.run_timeout = run_timeout
        self.compile_timeout = compile_timeout

    def _case_timeout(self, case: Case) -> float:
        return self.run_timeout if case.run_timeout is None else case.run_timeout

    def _case_retries(self, case: Case) -> int:
        return 1 if case.run_retries is None else case.run_retries

    def _oracle_timeout(self, case: Case) -> float:
        if case.oracle_timeout is not None:
            return case.oracle_timeout
        return self._case_timeout(case)

    def _oracle_cmd(self, case: Case) -> list[str]:
        """How to launch this file under CPython.

        `python Lib/test/test_*.py` puts `Lib/test` on `sys.path`. That
        directory contains `__main__.py`, which is the regression suite.
        `runpy.run_path` on a directory with no `__main__.py` keeps
        searching `sys.path` and executes that suite, which runs this file
        again. `-P` does not prepend the script directory, so the file
        behaves the same way it does as `python -m test.<name>` and the
        same way a compiled binary does (its own directory is not
        `Lib/test`).
        """
        cmd = [str(self.oracle)]
        if (case.path.parent / "__main__.py").is_file():
            cmd.append("-P")
        cmd.append(str(case.path))
        cmd.extend(case.argv)
        return cmd

    def _run_oracle(self, case: Case, cwd: Path) -> Run:
        return _exec(self._oracle_cmd(case),
                     cwd=cwd, stdin=case.stdin, timeout=self._oracle_timeout(case),
                     env=sandbox_env(cwd), retries=self._case_retries(case))

    def _run_dir(self, root: Path, case: Case) -> tuple[Path, Case]:
        """A private directory for one run.

        stdout and stderr are already captured per process. Files the test
        creates, such as test_logging.py's `test.log`, follow the working
        directory. Each of the two oracle runs and the compiled run gets its
        own directory, so one run cannot create, delete, or read a file
        another run is using. TMPDIR points at that same directory.
        """
        root.mkdir(parents=True)
        # Lib/test is a package. Copying test___all__.py into /tmp/pyc-measure-XXXX
        # makes dirname(dirname(__file__)) == /tmp, so the test walks every
        # concurrent job's temp dir as a module named that random suffix.
        # Run packaged tests from the original path (repeatable names). The
        # working directory is still this run's own directory.
        if (case.path.parent / "__init__.py").is_file():
            return root, case
        src = root / case.path.name
        shutil.copy2(case.path, src)
        for sib in case.path.parent.glob("*.py"):
            if sib != case.path and not (root / sib.name).exists():
                shutil.copy2(sib, root / sib.name)
        return root, dataclasses.replace(case, path=src)

    def measure(self, case: Case) -> Measurement:
        m = Measurement(case=case)
        with tempfile.TemporaryDirectory(prefix="pyc-measure-") as td:
            root = Path(td)
            o_cwd, o_case = self._run_dir(root / "oracle", case)
            s_cwd, s_case = self._run_dir(root / "subject", case)
            a_cwd, a_case = self._run_dir(root / "oracle-again", case)

            m.oracle = self._run_oracle(o_case, o_cwd)

            binary = s_cwd / (case.path.stem + ".pycbin")
            comp = self.compiler.compile(s_case.path, binary, cwd=s_cwd,
                                         timeout=self.compile_timeout)
            m.compiled = comp.exit == 0 and binary.exists() and not comp.timed_out
            if not m.compiled:
                m.diagnostic = _first_line(comp) or (
                    "compiler timed out" if comp.timed_out else
                    f"compiler exited {comp.exit}")
                m.flags.append(Flag.DID_NOT_COMPILE)
            else:
                m.subject = _exec([str(binary), *s_case.argv], cwd=s_cwd,
                                  stdin=s_case.stdin,
                                  timeout=self._case_timeout(case),
                                  env=sandbox_env(s_cwd),
                                  retries=self._case_retries(case))

            # Second oracle run, AFTER the subject. The gap spans compilation,
            # which is where a program that reads the clock diverges from
            # itself; two adjacent runs would agree and hide it. Its files
            # are not the first oracle's files.
            m.oracle_again = self._run_oracle(a_case, a_cwd)

        # Which rules apply is itself a measurement. If the two oracle runs
        # disagree once durations and addresses are out of the way, this
        # program's output genuinely depends on when it ran, and the clock
        # rules are turned on FOR THIS CASE. A program whose oracle reproduces
        # exactly keeps a strict comparison, so a deterministic date it
        # computes is still checked.
        if (not m.oracle.timed_out and not m.oracle_again.timed_out
                and not m.oracle.same_as(m.oracle_again, UNCONDITIONAL)):
            m.rules = UNCONDITIONAL | ON_DEMAND

        if (not m.oracle.timed_out and not m.oracle_again.timed_out
                and not m.oracle.same_as(m.oracle_again, m.rules)):
            # CPython disagreeing with CPython, AFTER normalisation -- so this
            # is no longer the clock or the allocator. What is left is the
            # program printing a pid, a port, a temp path or a coin flip. The
            # case cannot serve as a measurement until that is understood, and
            # saying so is more useful than dropping it.
            m.flags.append(Flag.ORACLE_UNSTABLE)

        # A timeout on EITHER side is a timeout, reported as one. Both sides
        # already got a second attempt at double the limit, so reaching here
        # means the program did not finish in 3x its budget.
        if m.oracle.timed_out or (m.subject is not None and m.subject.timed_out):
            m.flags.append(Flag.TIMEOUT)
            m.diagnostic = m.diagnostic or (
                "CPython did not finish within "
                f"{m.oracle.timeout_used:g}s" if m.oracle.timed_out else
                f"the binary did not finish within {m.subject.timeout_used:g}s")
        elif m.subject is not None:
            # Normalised on both sides: a value that cannot be equal twice is
            # not evidence of anything the compiler did.
            s_out, s_err = m.subject.norm(m.rules)
            o_out, o_err = m.oracle.norm(m.rules)
            if s_out != o_out:
                m.flags.append(Flag.STDOUT_DIFFERS)
            if m.subject.exit != m.oracle.exit:
                m.flags.append(Flag.EXIT_DIFFERS)
            if s_err != o_err:
                m.flags.append(Flag.STDERR_DIFFERS)
        return m


def _first_line(r: Run, limit: int = 300) -> str:
    for line in (r.stderr or r.stdout).splitlines():
        if line.strip():
            return line.strip()[:limit]
    return ""
