# pyc

[pyc docs](https://joelandman.github.io/pyc) — the full pyc documentation site.

An AOT compiler for Python. Parses with the target CPython, lowers a generated
typed AST to LLVM IR, and links a native executable against that CPython —
same object model, real stdlib, precompiled C-extension wheels.

Binding invariants: [rebuild/CHARTER.md](rebuild/CHARTER.md).
Why the previous tree was discarded: [rebuild/ARCHITECTURE_REVIEW.md](rebuild/ARCHITECTURE_REVIEW.md).

## Status

Measured by `./verify/measure_run.py` against CPython 3.14.7. Every case is
compared at run time; no expected output is stored ([CHARTER I5](rebuild/CHARTER.md)).

| Corpus | Pass rate | |
|---|---|---|
| CPython `Lib/test/` | **96.66%** | 376/389 files, measured 2026-11-07 |
| language + gaps + concurrency | **100%** | 894/894 in `compiler/baseline-language.json` |

`Lib/test` is the north-star metric (CHARTER I6). It may not regress.
The fraction above is the last `make -C verify metric` record (2026-11-07,
see `rebuild/STATUS.md`). The residual is 14 non-clean files: 13 fail the
pass rate (2 decided design deltas, an oracle-side timeout, one
measurement-line `STDOUT_DIFFERS` that is the one possible real divergence,
and 9 oracle-unstable coin-flips) plus 1 file (`test_frame`) that passes the
rate but is non-clean on a `STDERR_DIFFERS`-only diff. None is a compiler
defect.

Python frames (C1b): compiled functions, the module body, and class bodies
push `_PyInterpreterFrame` on the thread datastack, so `locals()` /
`globals()` / `eval` / `exec` / `sys._getframe` match CPython on the
known-gaps probes. Plan: [rebuild/CORRECTNESS.md](rebuild/CORRECTNESS.md).

Current state, MVP checklist, and sysroot-independence plan:
[rebuild/STATUS.md](rebuild/STATUS.md).

## Build

Needs clang++/LLVM 22 and a CPython **sysroot** (Tier 1: static libpython,
dynamic libc, `-rdynamic`). Prefer a prebuilt tarball (S2). Compiling
CPython is how the tarball is *produced*, not how you onboard.

Two published tarballs (linux x86_64):

| Asset | Tag | What |
|---|---|---|
| `pyc-linux-x86_64.tar.xz` | `pyc-linux-x86_64` | `pyc`, `lib/pyc` |
| `cp314-3.14.7-tier1-x86_64.tar.xz` | `sysroot-cp314-linux-x86_64` | CPython sysroot |

The machine that *runs* `pyc` still needs clang++/LLVM 22 (it links the user program — on a clean machine also `zlib1g-dev` and `libc6-dev`, for the link line's `-lz`/`-lm`). The sysroot is not inside the compiler tarball.

Ubuntu 24.04 / 26.04 (amd64): a single fat `.deb` on the same release (compiler + sysroot in one package), clean-room verified on both releases — 10/10 each (`tools/cleanroom-test.sh`):

```bash
# Ubuntu 24.04: clang-22 is not in the archive — bootstrap apt.llvm.org.
# Ubuntu 26.04: clang-22 is in the official archive; skip this line.
wget -qO /tmp/llvm.sh https://apt.llvm.org/llvm.sh && sudo bash /tmp/llvm.sh 22
sudo apt install ./pyc_*_amd64.deb
pyc hello.py -o hello && ./hello
```

Rocky Linux 9 / 10 (amd64): a fat `.rpm` on the same release (compiler + sysroot in one package). RHEL-family AppStream carries clang 22.1.8 on both releases, so no external repository is needed (unlike Ubuntu 24.04). Both rpms are clean-room verified 10/10 (`tools/cleanroom-test-rpm.sh`). Each bundles a sysroot built for its target — the sysroots are not interchangeable (the noble build's libpython references GLIBC_2.35/2.38; Rocky 9 has 2.34, so Rocky 9 gets an el9-built sysroot; see `rebuild/ROCKY.md`):

```bash
sudo dnf install ./pyc-*_1.el10.x86_64.rpm   # Rocky 10
sudo dnf install ./pyc-*_1.el9.x86_64.rpm    # Rocky 9
pyc hello.py -o hello && ./hello
```

**Wheel milestone, locally (CHARTER I7).** The published sysroot carries
numpy — the CI wheel-check recipe leaves it in the tree (measured
2026-12-29: 990 files in the sysroot tarball and the `.deb` alike) — so
the milestone verifies directly against the fetched sysroot:

```bash
PYC_SYSROOT="$HOME/opt/py-sysroots/cp314-3.14.7-tier1" pyc wheel.py -o wheel && ./wheel
```

The compiled binary finds numpy through the sysroot it was linked
against. `env -u LD_LIBRARY_PATH` matters on boxes whose shell puts another
libpython on the path: it outranks the sysroot's RUNPATH (see
`rebuild/STATUS.md`, 2026-11-07). To prove a numpy *install* without
touching the primary: copy the tree (`cp -a`), repoint the absolute paths
in its `pyc-sysroot.json`, then `pip install numpy` into the copy — the
copied interpreter resolves its own prefix (verified).

```bash
mkdir -p "$HOME/opt/pyc"
tar -C "$HOME/opt/pyc" -xJf pyc-linux-x86_64.tar.xz
export PATH="$HOME/opt/pyc/bin:$PATH"
pyc --fetch-sysroot
pyc hello.py -o hello
```

From a clone:

```bash
./tools/install-pyc.sh --prefix "$HOME/opt/pyc"
export PATH="$HOME/opt/pyc/bin:$PATH"
pyc --fetch-sysroot          # into prefix/sysroots/cp314-3.14.7-tier1
pyc hello.py -o hello
pyc --python=3.14 hello.py -o hello   # selects that sysroot artifact
pyc --list-python-targets
./tools/pack-pyc.sh -o /tmp/pyc-linux-x86_64.tar.xz
```

Layout: `bin/pyc`, `lib/pyc/`, `sysroots/<abi>-<version>-tier1/`.
`--python=X.Y` picks a tree under `sysroots/`; a missing version is an error,
not a silent fallback. A second CPython is another directory there, not a
second compiler.

From a clone (how `pyc` is **built** without a prefix):

```bash
./compiler/tools/pyc --fetch-sysroot
./compiler/tools/pyc hello.py -o hello
# or: ./tools/setup-machine.sh --beside
```

`--fetch-sysroot` installs the S2 tarball next to `pyc`. After that, no
`PYC_SYSROOT` is required (`--python-sysroot` and the env var still override).
Missing sysroot is a compile error, not PATH `python3`. `PYC_FETCH=1` fetches
on first compile.

If the GitHub Release asset is missing, or you are changing A2 headers,
`build-python-sysroot.sh` is how the tarball is *produced*:

```bash
./tools/build-python-sysroot.sh --version 3.14.7 --jobs "$(nproc)"
```

## Usage

```bash
pyc hello.py -o hello          # default -O1 (LLVM backend)
pyc hello.py -o hello -O0
pyc hello.py --emit-llvm -o hello.ll
./hello
```

`pyc` produces a Tier-1 binary: no libpython `DT_NEEDED` entry, `dlopen` still
works, so NumPy/PyTorch wheels load. Fully static (Tier 2) is deferred.

### Deploying a binary

The binary embeds the absolute path of the sysroot it was compiled against.
It finds its standard library in this order:

1. `PYTHONHOME`, if set;
2. `lib/python3.14` next to the executable (or its parent directory);
3. the compile-time sysroot.

A portable deployment is the binary plus that folder:

```
app/
  myprog                # compiled binary
  lib/python3.14/       # from the sysroot
```

On a machine where none of the three exists the binary exits with a
diagnostic naming what it searched and the fix, rather than CPython's bare
`Failed to import encodings module`.

## Test

```bash
make -C verify fast      # language corpus, fail on a new silent wrong answer
make -C verify verify    # PR-equivalent gate + monotonicity vs baseline
make -C verify metric    # Lib/test — the published number
```

Oracle and subject must share the sysroot (`PYC_SYSROOT` or the default above).

## Layout

```
compiler/     frontend, lowering, codegen, C-API binding, pyc
verify/       differential harness and corpora
rebuild/      CHARTER, interfaces, agent directives, correctness plan
tools/        sysroot builder, nightly checker
```

Flow: target `ast.parse` → JSON → generated `pyc::ast` → SSA IR → LLVM IR →
`clang++` + static libpython → native executable.

## Documentation

- [USAGE.md](USAGE.md) — installing and using pyc: step-by-step installs,
  the sysroot, environment variables, deploying, wheels, tracing
- [rebuild/CHARTER.md](rebuild/CHARTER.md) — product definition and invariants
- [rebuild/INTERFACES.md](rebuild/INTERFACES.md) — layer contracts
- [rebuild/AGENT_DIRECTIVES.md](rebuild/AGENT_DIRECTIVES.md) — how to work on it
- [rebuild/STATUS.md](rebuild/STATUS.md) — current baselines, MVP, work log
- [rebuild/CORRECTNESS.md](rebuild/CORRECTNESS.md) — frames, GIL, remaining diffs
- [rebuild/UNBOXING.md](rebuild/UNBOXING.md) — landed integer unboxing
- [rebuild/FUSION_RUNTIME_FINDING.md](rebuild/FUSION_RUNTIME_FINDING.md) — which `sum` shapes run, and which are closed
- [rebuild/TRACING.md](rebuild/TRACING.md) — `--trace`, `--flamegraph`, `@region`
- [compiler/README.md](compiler/README.md) — frontend / C-API notes
- [verify/README.md](verify/README.md) — harness semantics
- [performance.md](performance.md) — CPython vs pyc optimize sweep (`-O0`..`-O3`)
- [AGENTS.md](AGENTS.md) — build/test for coding agents

## License

Dual-licensed, like CPython 3.14+: either the Python Software Foundation
License Version 2 *or* the Zero-Clause BSD License — see [LICENSE](LICENSE).
