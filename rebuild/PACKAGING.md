# Packaging plan — installable .deb (Ubuntu 24.04 / 26.04)

**Status: steps 1–5 landed 2026-12-29 (driver patch + make-deb.sh + deb.yml + clean-room 10/10 both releases + docs). Done.**

One fat `.deb` per build — compiler prefix plus the cp314 sysroot — published
as GitHub Release assets next to the existing tarballs. Targets: Ubuntu
24.04 LTS (noble) and 26.04 LTS (resolute), amd64. The tarballs are unchanged;
the deb is additive.

**Rocky Linux 9/10 (.rpm) support is planned in
[ROCKY.md](ROCKY.md)** — same release, staged Rocky 10 → Rocky 9, decisions
there carry over from this plan.

## Decisions (locked 2026-12-28)

1. **Channel: GitHub Releases `.deb` assets.** No PPA. A source-build PPA is
   not viable anyway — Launchpad builders cannot reach apt.llvm.org for
   noble's `clang-22` — and binary-only `dput` adds key/CI burden for no
   user-visible gain over `sudo apt install ./pyc_*.deb`.
2. **Split: single fat package** (compiler + sysroot, ~85 MB). Users who
   already have a sysroot pay for it anyway on every update; accepted.
3. **Toolchain pinning: patch the driver's search order** (see below). No
   deb wrapper.

## Measured facts (2026-12-28)

Every claim below was measured on the dev box or against the live repos.

- `pyc` links only libstdc++/libm/libgcc_s/libc (`ldd compiler/tools/pyc`).
  One build on noble (glibc 2.39) therefore runs on 24.04 **and** 26.04 —
  no per-release binary builds.
- Artifact sizes: `pyc-linux-x86_64.tar.xz` 0.9 MB;
  `cp314-3.14.7-tier1-x86_64.tar.xz` 83 MB (372 MB unpacked).
- Ubuntu 26.04 (resolute) ships `clang-22` in its own archive
  (packages.ubuntu.com `/resolute/clang-22`); noble does not — the CI comment
  at `.github/actions/setup-pyc/action.yml:43` says it outright.
- apt.llvm.org carries LLVM 22 for both: suites `llvm-toolchain-noble-22`
  and `llvm-toolchain-resolute-22` (also -21, -23) exist.
- The `clang-22` package ships **only** `clang++-22` (`dpkg -L clang-22`:
  `/usr/bin/clang++-22`, `/usr/lib/llvm-22/bin/clang++`). Unversioned
  `clang++` on the dev box resolves to clang **21.1.8** — so the driver's
  current default (`compiler/src/driver.cpp:697`,
  `env_get("PYC_CXX", "clang++")`) can silently pick the wrong compiler on a
  packaged system. `tools/install-pyc.sh` already orders
  `PYC_CXX → clang++-22 → clang++`; the driver is the outlier.
- The driver identifies itself via `/proc/self/exe`
  (`compiler/src/driver.cpp:124-126`), so a `/usr/bin/pyc` symlink is safe:
  runtime sources resolve at `exe/../lib/pyc` (`driver.cpp:714-717`) and
  sysroots at `exe/../sysroots` (`driver.cpp:297`) — both correct under
  `/opt/pyc` with a symlink from `/usr/bin`.
- `ld.lld` is optional: auto-LTO falls back silently when absent
  (`driver.cpp:699-705`); CI asserts the fast path instead
  (`setup-pyc/action.yml:66-67`).

## Package design

- **Package** `pyc`, **Architecture** `amd64`.
- **Version** `0.YYYYMMDD-1` (UTC date; nightly-friendly, no git-describe
  fragility). Git sha and branch go in the Description and release notes.
  Same-day reruns clobber the asset — same rolling behaviour as the tarballs.
- **Layout** (matches the tarball prefix exactly, so nothing in the driver
  changes shape):

  ```
  /opt/pyc/bin/pyc
  /opt/pyc/lib/pyc/{pyc_parse,include,src/rt,install-sysroot.sh,pyc-prefix.json}
  /opt/pyc/sysroots/cp314-3.14.7-tier1/
  /usr/bin/pyc -> /opt/pyc/bin/pyc        (symlink)
  ```

- **Depends**: `clang-22`, `zlib1g-dev`, `libc6-dev` + `libc6`/`libgcc-s1`/
  `libstdc++6` via `dpkg-shlibdeps` (the link line's `-lz`/`-lm`/… — see
  step 4 finding (a)). **Recommends**: `lld-22` — apt installs recommends
  by default, and the driver degrades gracefully (slower binaries, not a
  failure) without lld.
- On noble `clang-22` resolves from apt.llvm.org (user must add the repo —
  see bootstrap below); on resolute from the official archive. Same deb, no
  per-series variants needed.
- **No maintainer scripts**: pure file package; dpkg creates/removes the
  symlink. The bundled sysroot is found automatically (`exe/../sysroots`),
  so no `PYC_SYSROOT` is required after install.

## Driver patch (decision 3)

`compiler/src/driver.cpp:697` — replace the plain `clang++` default with
`tools/install-pyc.sh`'s `pick_cxx` order: `PYC_CXX` → `clang++-22` →
`clang++`, first found on PATH wins. `PYC_CXX` still overrides everything.
This fixes packaged systems and direct-binary users alike; the deb ships no
wrapper. Test bed: the dev box has unversioned `clang++` = 21 and
`clang++-22` = 22, so the behaviour change is observable locally before and
after. Gate: `make -C verify fast` green.

## Build pipeline

New `.github/workflows/deb.yml`:

- `schedule: cron "30 7 * * *"` (after sysroot 06:30 and pack-pyc 06:45) plus
  `workflow_dispatch`; `ref: devel`, same as `pack-pyc.yml`.
- Runner `ubuntu-24.04` — the oldest supported glibc, so the one build runs
  on both targets.
- Steps: checkout → `./.github/actions/setup-pyc` with `pgo: true`,
  `wheel-check: require` (the sysroot.yml nightly recipe; the sysroot cache
  makes this fast, cache miss rebuilds like tonight's sysroot job does) →
  `tools/make-deb.sh` (new) → upload artifact → `gh release upload
  pyc-linux-x86_64 --clobber` — upload-only: `pack-pyc.yml` owns the
  release notes nightly and rewriting them here would oscillate between
  the two workflows.
- `tools/make-deb.sh`: validate the staged prefix layout → assemble the deb
  root (`opt/pyc/...` + `usr/bin/pyc` symlink) → write control
  (`dpkg-shlibdeps` for the shlibs depends) → `dpkg-deb --build
  --root-owner-group` → print sha256 + size.
- The existing `pack-pyc.yml` / `sysroot.yml` workflows are untouched.

## noble toolchain bootstrap (documented, not automated)

apt cannot install `clang-22` on noble without apt.llvm.org, and the deb must
not add third-party repos behind the user's back. Release notes, README, and
USAGE.md carry:

```bash
wget -qO /tmp/llvm.sh https://apt.llvm.org/llvm.sh && sudo bash /tmp/llvm.sh 22
sudo apt install ./pyc_0.YYYYMMDD-1_amd64.deb
```

Until the repo is added, `apt` refuses with a clear unmet `clang-22`
dependency — by design: it prevents installing over a wrong toolchain.

## Verification (I9 — measured, not claimed)

Clean-room per release, in Docker:

- `ubuntu:24.04`: add apt.llvm.org (`llvm.sh 22`) → install the deb →
  `pyc hello.py -o hello && ./hello`; `ldd hello` shows no libpython; then
  remove unversioned `clang++` from PATH and compile again — success proves
  the `clang++-22` pin.
- `ubuntu:26.04`: install the deb (archive `clang-22`) → same checks.
- Sysroot auto-discovery: compile and run from a foreign cwd with no
  `PYC_SYSROOT` set.
- `dpkg -L`, symlink integrity, purge leaves nothing behind.
- `make -C verify fast` green after the driver patch.

## Implementation steps

1. **Done 2026-12-28** — driver patch (`driver.cpp`, link step) + measured:
   strace shows the default resolving `clang++-22` (never the v21
   `clang++`), `PYC_CXX` override honored, bogus `PYC_CXX` falls through,
   no-compiler path errors cleanly (exit 2), `ld.lld` LTO fast path live,
   `make -C verify fast` 919/919.
2. **Done 2026-12-28** — `tools/make-deb.sh` + control template. Measured:
   42 MB deb with `dpkg-shlibdeps`-measured Depends; fake-root install runs
   the installed binary with zero env (sysroot auto-discovery, `clang++-22`
   pin), including an importing program; no libpython in the output binary.
   `lld-22` confirmed on both series (apt.llvm.org `llvm-toolchain-noble-22`
   suite; resolute official archive). The `__pycache__`/`*.pyc` strip matches
   `pack-sysroot.sh` and `pack-pyc.sh` exactly, so the deb sysroot equals the
   `--fetch-sysroot` one (bytecode regenerates from the shipped `.py` sources).
3. **Done 2026-12-29** — `deb.yml` + release publishing. Dispatch run
   52453316604 green end-to-end: `pyc-0.20261229-1_amd64.deb` (85 MB)
   published on the `pyc-linux-x86_64` release, control measured in CI
   (`Depends: clang-22, libc6 (>= 2.38), libgcc-s1 (>= 3.0),
   libstdc++6 (>= 13.1)` — superseded the same day, step 4 finding (a) —
   `Recommends: lld-22`). Note: the CI sysroot
   carries numpy (the wheel-check recipe; 1,044 files in the deb) — the
   README's "ships without numpy" line is stale (pre-existing: the
   published sysroot tarball carries it too, `pack-sysroot.sh` strips
   only bytecode).
4. **Done 2026-12-29** — clean-room verification of the published deb
   (`pyc-0.20261229-1_amd64.deb`) via `tools/cleanroom-test.sh`:
   **10/10 on ubuntu:24.04** (apt.llvm.org bootstrap) and **10/10 on
   ubuntu:26.04** (archive `clang-22`): install, zero-env compile+run
   (sysroot auto-discovery + `clang++-22` pin — neither container ships an
   unversioned `clang++`, so the successful compile is itself the proof),
   no libpython, foreign cwd, numpy import (I7 on the shipped sysroot),
   purge. Findings:
   - **(a) fixed in 582f714**: the link line's `-lz` needs `libz.so` from
     `zlib1g-dev`, which nothing in the clang-22 dep chain pulls in — a
     clean container failed `unable to find library -lz` before the fix
     (the dev box masked it with a system-wide zlib). `zlib1g-dev` +
     `libc6-dev` added to Depends. The same latent gap exists for
     tarball users on clean machines (follow-up: pack-pyc release notes).
   - **(b) documented, no action**: running pyc as root writes
     `__pycache__` into the sysroot during parse; purge then leaves it
     behind. Non-root users are unaffected (root-owned `/opt/pyc`,
     CPython skips the write).
5. **Done 2026-12-29** — docs: README install section (deb block + the
   stale "ships without numpy" line replaced with the measured fact: the
   published sysroot carries numpy, 990 files in tarball and deb alike);
   USAGE.md §1.2 (deb) with §1.3–1.5 renumbered and cross-refs fixed;
   pack-pyc.yml release notes now mention `zlib1g-dev`/`libc6-dev` (the
   tarball `-lz` follow-up) and point at the deb.

## Open items / risks

- **resolute `lld-22`** — verified: present in the resolute archive and
  installed by the resolute clean-room (step 4).
- **resolute's `clang-22` build vs apt.llvm.org's** — measured: the
  resolute clean-room (Ubuntu's own clang-22 build) compiled, ran, and
  imported numpy (step 4). The pin stays LLVM 22 major; if a divergence
  is ever measured, pin harder (measure first, per I9).
- **Tarball `-lz` gap** — finding (a) applies to tarball users on clean
  machines too; fixed in the docs 2026-12-29 (README requirements line +
  pack-pyc release notes now name `zlib1g-dev`/`libc6-dev`).
- **Fat deb ~85 MB** — fine as a release asset; README says so. A
  compiler-only split is the escape hatch if size ever hurts.
- **Future**: arm64 (GitHub runners exist), 26.10+, PPA if apt-native install
  UX is ever wanted.