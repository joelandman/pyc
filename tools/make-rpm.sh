#!/usr/bin/env bash
#
# make-rpm.sh — build the pyc .rpm: compiler prefix + cp314 sysroot in one
# fat package (rebuild/ROCKY.md, decisions 3/5/6).
#
# Run INSIDE a Rocky Linux 9/10 container: the compiler must be built
# on-target (ROCKY.md decision 3 — the noble-built binary is rejected by
# Rocky 9), and rpmbuild lives there. The staged prefix comes from
# install-pyc.sh (which builds the compiler in-place):
#
#   dnf install -y rpm-build make tar xz python3 git-core clang lld
#   # sysroot: download the published tarball, then stage:
#   PYC_SYSROOT=/srctree ./tools/install-pyc.sh --prefix /stage --copy-sysroot
#   ./tools/make-rpm.sh --prefix /stage -o /out/pyc.rpm
#
# Layout (identical to the deb; the driver resolves lib/pyc and the
# sysroot relative to /proc/self/exe, so the /usr/bin symlink is safe):
#   /opt/pyc/bin/pyc
#   /opt/pyc/lib/pyc/{pyc_parse,include,src/rt,install-sysroot.sh,pyc-prefix.json}
#   /opt/pyc/share/man/man1/pyc.1
#   /opt/pyc/sysroots/cp314-3.14.7-tier1/
#   /usr/bin/pyc -> /opt/pyc/bin/pyc
#   /usr/share/man/man1/pyc.1 -> /opt/pyc/share/man/man1/pyc.1
#
# Requires: clang, zlib-devel, glibc-devel, libstdc++-devel (ROCKY.md
#           decision 6 — declared explicitly even where the clang chain
#           happens to pull them) + rpmbuild's auto find-requires for the
#           packaged ELFs (glibc/libstdc++ versioned deps, measured).
#           RHEL AppStream carries clang 22.1.8 on both 9 and 10
#           (measured 2026-12-29); no external repo needed.
# Recommends: lld — without it the driver drops to a plain link
#           (slower binaries, not a failure).
#
#   ./tools/make-rpm.sh --prefix /stage -o /tmp/pyc.rpm
#   ./tools/make-rpm.sh --dry-run
#
# --prefix is required (unlike make-deb.sh, which auto-stages): on Rocky
# the sysroot is not at a default local path, so the caller stages it
# explicitly with install-pyc.sh + PYC_SYSROOT (see above). rpmbuild also
# only exists on the Rocky side, so this script never runs elsewhere.
#
set -euo pipefail

die()  { printf '\033[31merror:\033[0m %s\n' "$*" >&2; exit 1; }
info() { printf '\033[36m==>\033[0m %s\n'    "$*"; }

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT=""
PREFIX=""
VERSION="0.$(date -u +%Y%m%d)"
RELEASE='1%{?dist}'   # el9 -> 1.el9, el10 -> 1.el10, via rpm's dist macro
DRY_RUN=0

usage() { sed -n '2,/^set -euo/p' "$0" | sed 's/^# \{0,1\}//;$d'; exit 0; }

while [[ $# -gt 0 ]]; do
  case "$1" in
    -o|--output) OUT="${2:?}"; shift 2;;
    --prefix) PREFIX="${2:?}"; shift 2;;
    --version) VERSION="${2:?}"; shift 2;;
    --release) RELEASE="${2:?}"; shift 2;;
    --dry-run) DRY_RUN=1; shift;;
    -h|--help) usage;;
    *) die "unknown option: $1 (try --help)";;
  esac
done

# rpm version: alphanumerics and . _ ^ ~ only. Calendar versioning keeps
# nightlies sortable without git-describe fragility (same scheme as the deb).
[[ "$VERSION" =~ ^[0-9A-Za-z][0-9A-Za-z._^~]*$ ]] || die "invalid version: $VERSION"

command -v rpmbuild >/dev/null 2>&1 \
  || die "rpmbuild not found — run inside a Rocky Linux container (dnf install rpm-build)"

if (( DRY_RUN )); then
  if [[ -n "$PREFIX" ]]; then
    printf '  would: rpmbuild %s -> /opt/pyc + /usr/bin/pyc symlink\n' "$PREFIX"
  else
    printf '  would: stage prefix (needs PYC_SYSROOT), then rpmbuild\n'
  fi
  exit 0
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/pyc-rpm.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
STAGE="$PREFIX"
TOPDIR="$WORK/rpm"
mkdir -p "$TOPDIR"/{BUILD,RPMS,SOURCES,SPECS,SRPMS}

if [[ -z "$STAGE" ]]; then
  die "--prefix DIR is required (stage it first:
  PYC_SYSROOT=/srctree tools/install-pyc.sh --prefix /stage --copy-sysroot)"
fi

# A fat rpm without the sysroot would be a silent footgun: fail loudly
# (same guard as make-deb.sh).
[[ -x "$STAGE/bin/pyc" ]] || die "staged prefix has no bin/pyc"
[[ -d "$STAGE/lib/pyc/include/pyc/rt" && -f "$STAGE/lib/pyc/src/rt/entry.cpp" ]] \
  || die "staged prefix has no runtime sources (lib/pyc)"
compgen -G "$STAGE/sysroots/cp314-*/pyc-sysroot.json" >/dev/null \
  || die "staged prefix has no cp314 sysroot (the fat rpm requires one)"

info "write spec"
cat > "$TOPDIR/SPECS/pyc.spec" <<EOF
Name:           pyc
Version:        $VERSION
Release:        $RELEASE
Summary:        AOT Python compiler emitting native, self-contained Tier-1 binaries
License:        PSF-2.0 or BSD-0-Clause
URL:            https://joelandman.github.io/pyc/
ExclusiveArch:  x86_64
# Ship the staged prefix byte-identical (what dpkg-deb does for the deb):
# the brp post-install chain enforces distro packaging policy on SYSTEM
# libraries, and every piece of it is wrong or risky for a package that
# redistributes a private prebuilt tree:
#   - check-rpaths rejects the sysroot's RUNPATHs (the absolute
#     <build-machine>/... entry is intentional — build-python-sysroot.sh's
#     I5 guard against resolving a SYSTEM libpython; \$ORIGIN/../lib is the
#     relocatability mechanism). Harmless at runtime: the loader skips the
#     dangling absolute entry and resolves via \$ORIGIN; the clean room
#     (zero-env compile+run, which exercises the sysroot python's own
#     RUNPATH resolution) proves it.
#   - brp-strip-lto / brp-strip-static-archive rewrite the LTO-built
#     sysroot's ELFs and archives.
#   - brp-python-bytecompile bytecompiles the 3.14 stdlib with the build
#     machine's system python (wrong interpreter); the tarball/deb ship
#     source-only.
#   - brp-mangle-shebangs rewrites sysroot script shebangs.
# Follow-up (ROCKY.md): emit clean RUNPATHs in the sysroot build.
%define __os_install_post %{nil}
# Decision 6: explicit because the link line needs them at user-compile
# time and dependency chains drift. Auto find-requires covers the
# packaged ELFs' own shlibs (glibc/libstdc++ versioned deps).
Requires:       clang, zlib-devel, glibc-devel, libstdc++-devel
Recommends:     lld

# Parity with the deb (dpkg-shlibdeps measured exactly the compiler
# binary): auto-requires come from /opt/pyc/bin/pyc; the bundled sysroot
# contributes none. Its ELFs' requires are private-tree artifacts, not
# package dependencies — measured 2026-12-29, dnf refused to install
# with them: libbz2.so.1.0 (el10 ships libbz2.so.1 — different soname),
# NCURSESW6_*/NCURSES6_TINFO_* nodes (el10's ncurses-libs provides no
# versioned symbols), and shebang interpreters under the build machine's
# path. Runtime needs (zlib via zlib-devel, openssl-libs/zlib in base)
# are covered by the explicit Requires + base system.
%define __global_requires_exclude_from ^/opt/pyc/sysroots/
%define __elf_exclude_path ^/opt/pyc/sysroots/

%description
pyc parses with the target CPython, lowers a generated typed AST to LLVM IR,
and links a native executable against CPython's static libpython: no
libpython to ship, no runtime to bundle. Correctness is differential
against the CPython oracle; completeness is measured, never hardcoded.

This package bundles the cp314-3.14.7-tier1 CPython sysroot under
/opt/pyc/sysroots. Linking user programs needs clang 22: RHEL-family
AppStream carries clang 22.1.8 on Rocky 9 and 10 (measured 2026-12-29),
so no external repository is needed.

Dual-licensed like CPython 3.14+: PSF-2.0 or Zero-Clause BSD.

%install
rm -rf %{buildroot}
mkdir -p %{buildroot}/opt/pyc %{buildroot}/usr/bin %{buildroot}/usr/share/man/man1
cp -a "$STAGE"/bin "$STAGE"/lib "$STAGE"/sysroots "$STAGE"/share %{buildroot}/opt/pyc/
ln -s /opt/pyc/bin/pyc %{buildroot}/usr/bin/pyc
# `man pyc` out of the box: the system man path points at the prefix copy
# (same pattern as the /usr/bin/pyc symlink). Uncompressed: the brp chain
# that would gzip it is disabled above (ship the prefix byte-identical).
ln -s /opt/pyc/share/man/man1/pyc.1 %{buildroot}/usr/share/man/man1/pyc.1
find %{buildroot} -type d -name '__pycache__' -prune -exec rm -rf {} +
find %{buildroot} -name '*.pyc' -delete

%files
/opt/pyc
/usr/bin/pyc
/usr/share/man/man1/pyc.1

%changelog
* $(date -u '+%a %b %d %Y') Joe Landman <joe.landman@gmail.com> - $VERSION-1
- Nightly build; layout and dependencies per rebuild/ROCKY.md.
EOF

info "build (rpmbuild)"
if ! rpmbuild --define "_topdir $TOPDIR" -bb "$TOPDIR/SPECS/pyc.spec" \
     >"$WORK/rpmbuild.log" 2>&1; then
  tail -30 "$WORK/rpmbuild.log" >&2
  die "rpmbuild failed"
fi
grep -E '^Wrote: ' "$WORK/rpmbuild.log" || true

BUILT="$(find "$TOPDIR/RPMS" -name 'pyc-*.rpm' | head -1)"
[[ -n "$BUILT" ]] || die "rpmbuild produced no rpm"

if [[ -z "$OUT" ]]; then
  OUT="$(basename "$BUILT")"
fi
mkdir -p "$(dirname "$OUT")"
cp -f "$BUILT" "$OUT"
info "wrote $OUT ($(wc -c < "$OUT") bytes)"
sha256sum "$OUT"
rpm -qp --qf '%{NAME} %{VERSION}-%{RELEASE} %{ARCH}\n' "$OUT"
rpm -qp --requires --provides "$OUT" | sed 's/^/  /' | head -25