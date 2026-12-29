# Rocky Linux support — .rpm releases (9 and 10)

**Status: DONE — Rocky 10 and Rocky 9 .rpms are both published on
`pyc-linux-x86_64` and pass the clean room 10/10 on their targets (el10
bundles the noble sysroot; el9 bundles an el9-built sysroot). Companion to
[PACKAGING.md](PACKAGING.md) (the deb plan); decisions there carry over.**

One `.rpm` per Rocky major — compiler prefix plus a cp314 sysroot — published
as GitHub Release assets on the **same** `pyc-linux-x86_64` release as the
tarball and the deb (decision 2026-12-29). Targets: Rocky Linux 9 and 10,
amd64. The deb and tarball flows are unchanged; the rpm is additive.

## Decisions (locked 2026-12-29)

1. **Staged: Rocky 10 first, Rocky 9 second.** Rocky 10 is fully green with
   today's noble-built artifacts (measured below); Rocky 9 additionally
   needs a Rocky-9-built sysroot (measured: the noble sysroot cannot run
   there). Each stage lands and is measured separately.
2. **Release placement: same `pyc-linux-x86_64` release** as the tarball and
   deb — one place for all linux x86_64 artifacts. Upload-only workflow
   (same pattern as `deb.yml`; `pack-pyc.yml` owns the notes).
3. **Compiler built on-target** (on `rockylinux:9` / `rockylinux:10` in CI),
   not cross-packaged from noble: each rpm's glibc/libstdc++ baseline then
   matches its target exactly (the noble-built compiler is rejected by Rocky
   9 — measured).
4. **Sysroots differ per stage, by measurement, not by symmetry:**
   - Rocky 10 rpm bundles the **published noble sysroot** (runs on glibc
     2.39 — measured green end-to-end, including numpy).
   - Rocky 9 rpm bundles an **el9-built sysroot** (mandatory — the noble
     libpython references GLIBC_2.35/2.38; Rocky 9 has 2.34).
5. **Package layout mirrors the deb exactly:** `/opt/pyc/{bin,lib,sysroots}`
   + `/usr/bin/pyc` symlink. Name `pyc`, Version `0.YYYYMMDD` (same
   date-stamp as the deb), Release `1.el9` / `1.el10`, Arch `x86_64`.
6. **Dependencies** (RHEL names; the deb's posture, remeasured on RHEL):
   `Requires: clang, zlib-devel, glibc-devel, libstdc++-devel` + auto
   find-requires for the compiler binary's own shlibs; `Recommends: lld`.
   Declared explicitly even where the clang chain happens to pull them
   (measured on Rocky 10: a bare `clang lld zlib-devel` install compiled —
   chains drift; declarations don't).

## Measured facts (2026-12-29)

Every claim below was measured in `rockylinux:9` / `rockylinux:10`
containers or against the published artifacts.

| Fact | Value |
|---|---|
| Rocky 9.9 (Blue Onyx) glibc | 2.34 |
| Rocky 10.3 (Red Quartz) glibc | 2.39 |
| AppStream clang, both releases | **22.1.8** (`clang-22.1.8-1.el9` / `-1.el10`) — same version as apt.llvm.org |
| Versioned `clang++-22` on RHEL | **present** — the step-1 driver pin works unmodified on both |
| Noble-built compiler on Rocky 9 | **fails**: needs GLIBC_2.38 + GLIBCXX_3.4.31/3.4.32; Rocky 9 has 2.34 + 3.4.29 |
| Compiler built on Rocky 9 | max GLIBC_2.34, **runs** (built in-container from a clean tree) |
| Published noble sysroot on Rocky 10 | **green end-to-end**: compile+run, Tier-1 (no libpython), numpy 2.5.5 (I7), foreign cwd, zero env |
| Published noble sysroot on Rocky 9 | **fails**: `libpython3.14.so.1.0` requires GLIBC_2.35 (libm) + GLIBC_2.38 (libc) |
| `-lz` link gap on RHEL | reproduces (PACKAGING finding (a)): needs `zlib-devel`; a bare container failed `unable to find library -lz` until it was installed |
| `build-python-sysroot.sh` portability | distro-neutral — apt/dnf lines are failure hints only (the RHEL dnf command list is already in-script); CPython `configure` honors `CC`/`CXX`; `--no-pgo` ≈ 4 min vs 20–40 min with PGO |
| `compiler/tools/pyc` prebuilt trap | the dev tree carries an untracked prebuilt binary; `make` says "pyc up to date" and skips the build. Not in git → fresh CI checkouts build for real. Local/container measurement must `make clean` first |
| RHEL clang symlink chain | `clang++-22 -> clang++ -> clang -> clang-22` (one real binary). Hiding the unversioned name breaks the versioned symlink too — the deb's pin test doesn't transfer; the rpm clean room uses a fake-compiler search-order test instead |
| rpm brp post-install chain | `redhat-rpm-config` (pulled by `rpm-build`) appends brp scripts to `%install`: `check-rpaths` rejects the sysroot RUNPATHs, `brp-python-bytecompile` would bytecompile 3.14 stdlib with the system python, `brp-mangle-shebangs` rewrites sysroot shebangs. All disabled via `%define __os_install_post %{nil}` → the rpm ships the staged prefix byte-identical (what `dpkg-deb` does) |
| rpm auto-requires vs the sysroot | the bundled sysroot's ELFs generate requires dnf cannot resolve on el10: `libbz2.so.1.0` (el10 ships `libbz2.so.1` — different soname), `NCURSESW6_*`/`NCURSES6_TINFO_*` nodes (el10's ncurses-libs provides no versioned symbols), shebang interpreters under the build machine's path. The sysroot subtree is excluded from auto-requires (`__global_requires_exclude_from` / `__elf_exclude_path`); the compiler binary's own shlibs (libc/libstdc++/libgcc versioned deps) are kept — parity with the deb, where `dpkg-shlibdeps` measured exactly the compiler binary |
| rpm build-id links | rpm's packaging adds `/usr/lib/.build-id/<xx>/<hash>` symlinks into the package (98 in the el10 build) pointing at the bundled ELFs — standard rpm mechanism, auto-removed on uninstall, not from the brp chain |

## Stage 1 — Rocky 10 (steps)

1. `tools/make-rpm.sh` — mirrors `make-deb.sh`: takes a staged prefix
   (compiler built on-target + sysroot), generates the spec, runs
   `rpmbuild`. Layout and dependency posture per decisions 5–6.
2. `.github/workflows/rpm.yml` — nightly + dispatch, upload-only to
   `pyc-linux-x86_64`. Shape: `ubuntu-24.04` runner driving
   `rockylinux:10` via `docker run` (the image lacks git for
   `actions/checkout`; the workspace is mounted in). Steps: dnf build deps →
   `make -C compiler` on-target → fetch the published sysroot tarball →
   `make-rpm.sh` → upload artifact + release asset. Handle the
   container-root/writer uid mapping (measure).
3. `tools/cleanroom-test-rpm.sh` — dnf variant of `cleanroom-test.sh`:
   install via dnf (Requires resolution), zero-env compile+run, Tier-1,
   foreign cwd, numpy, purge. Must pass on `rockylinux:10` against the
   published rpm.
4. Docs: README + USAGE.md Rocky install section (`dnf install clang lld
   zlib-devel` is inside the rpm's Requires — only the llvm repo question
   does not exist on RHEL; AppStream carries clang 22); release notes gain
   an rpm line; the RHEL tarball `-lz` mention (`zlib-devel`) goes in the
   same places as the deb's.

**Stage 1 done when:** the published el10 rpm passes the clean room on
`rockylinux:10`, 10/10-equivalent, and the docs land.

## Stage 2 — Rocky 9 (steps)

1. **Done 2026-12-29 — step 0 measured green.** `build-python-sysroot.sh`
   end-to-end on `rockylinux:9` (`CC`/`CXX` = clang 22.1.8, `--no-pgo`,
   `--no-wheel-check`): exit 0, `python3.14` runs and imports
   ssl/bz2/lzma/sqlite3, and `libpython3.14.so.1.0`'s max GLIBC reference
   is **2.34** — the el9 ceiling (the noble build's is 2.35/2.38, which is
   exactly why el9 needs its own sysroot). Exact dep set: required
   `gcc gcc-c++ make pkgconf-pkg-config zlib-devel openssl-devel
   libffi-devel clang lld python3 git patch xz`; optional (best-effort)
   `bzip2-devel sqlite-devel readline-devel ncurses-devel libuuid-devel
   tk-devel`. Two el9 quirks: the base image's `curl-minimal` already
   provides `curl` (installing full `curl` conflicts), and there is no
   `gdbm-devel` (optional — the `_gdbm` module is simply absent). This
   first measurement used clang; its PGO variant failed (clang thin-LTO
   leaves bitcode the gcc verify probes reject), so the shipped el9
   sysroot is gcc-built — step 3. A gcc PGO+LTO build then passes
   end-to-end: numpy 2.6.0 imports in a Tier-1 binary with no libpython
   dep (I7), GLIBC ceiling still 2.34.
2. **Design decision (2026-12-29): a self-contained el9 rpm job, not a
   separate sysroot job.** The el9 sysroot has no consumer besides the el9
   rpm until Rocky-9 tarball users get `--fetch-sysroot` el9-awareness
   (stage 3). So instead of a sibling sysroot workflow + new release tag +
   asset-naming decision, the el9 job in `rpm.yml` builds the compiler
   *and* the el9 sysroot on-target in the same `rockylinux:9` container and
   bundles it. The sysroot lands at `/opt/pyc/sysroots/cp314-3.14.7-tier1`
   — the same path the el10 rpm uses; discovery is name-agnostic
   (`collect_sysroot_dirs` in `driver.cpp` matches any dir starting `cp`
   containing `-tier` and reads the version from the manifest), so no
   driver change. No new tag, no asset name. A standalone el9 sysroot asset
   + the Rocky-9 tarball path are deferred to stage 3.
3. `rpm.yml` gains an `rpm-el9` job: `rockylinux:9` container, on-target
   compiler + el9 sysroot build, `install-pyc.sh --copy-sysroot` +
   `make-rpm.sh`. Asset `pyc-0.YYYYMMDD-1.el9.x86_64.rpm` on the same
   `pyc-linux-x86_64` release.
   **The sysroot must be built with the default `gcc`, NOT `CC=clang`**
   (measured 2026-12-29): `build-python-sysroot.sh`'s Tier-1/wheel verify
   probes re-link `libpython3.14.a` with `gcc`, and a clang thin-LTO `.a`
   holds LLVM bitcode that el9's `gcc`+`ld` reject ("file format not
   recognized"). The noble CI builds the sysroot with no `CC` set
   (`setup-pyc` runs `build-python-sysroot.sh` bare), so the published
   noble `libpython.a` is ELF relocatable objects, not bitcode (verified by
   `ar x` + `file`). The el9 job matches that: no `CC`/`CXX` override for
   the sysroot. (`which` is still needed — CPython's configure calls it —
   and the el9 base image lacks it; `llvm-ar` is *not* needed, that was a
   clang-`--with-lto`-only requirement.)
4. Clean room on `rockylinux:9` (and re-run el10): the el9 sysroot's numpy
   wheel must import (expected fine — manylinux ≥ 2.28 vs glibc 2.34 —
   but measured, not assumed).
5. Docs: Rocky 9 section (README + USAGE §1.3 + pack-pyc.yml release
   notes) — drop the "Rocky 9 landing next" caveat. No el9 sysroot tag to
   document: approach A bundles the sysroot inside the rpm.

**Stage 2 done when:** the published el9 rpm passes the clean room on
`rockylinux:9`.

## Risks / open questions

- **el9 nightly job cost** — the self-contained el9 rpm job builds the
  PGO sysroot (20–40 min) + compiler + rpm in one container, so the job is
  ~45 min/night (vs ~5 min for el10, which downloads the published noble
  sysroot). Accepted: nightly cadence, `timeout-minutes` sized to fit. If
  it ever hurts, fallback: `--no-pgo` el9 sysroot (measure the speed delta
  on compiled binaries before choosing — I9), or split the sysroot out.
- **RHEL AppStream clang major drift** — today both releases carry 22.1.8;
  a future point release could move the major. The driver falls back to
  `clang++` (any version) — an unmeasured configuration. Same posture as
  the tarball flow; `PYC_CXX` is the escape hatch. If it ever bites, pin
  harder (measure first, per I9).
- **numpy on el9** — expected to work (manylinux_2_28 wheel vs glibc
  2.34); verified in stage 2 step 4, not assumed.
- **`gen_ast.py` on el9's python 3.9** — the compiler build did not need
  python3 (generated.hpp is checked in; measured), so this is expected to
  be a non-issue; stage 2 step 0 confirms.
- **Container uid mapping in CI** — `docker run` as root writing into the
  mounted runner workspace; needs a chown/`--user` decision, measured at
  implementation.