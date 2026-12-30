#!/usr/bin/env bash
#
# make-deb.sh — build the pyc .deb: compiler prefix + cp314 sysroot in one
# fat package (rebuild/PACKAGING.md, decision 2).
#
# Layout (the tarball prefix verbatim; the driver resolves lib/pyc and the
# sysroot relative to /proc/self/exe, so the /usr/bin symlink is safe):
#   /opt/pyc/bin/pyc
#   /opt/pyc/lib/pyc/{pyc_parse,include,src/rt,install-sysroot.sh,pyc-prefix.json}
#   /opt/pyc/share/man/man1/pyc.1
#   /opt/pyc/sysroots/cp314-3.14.7-tier1/
#   /usr/bin/pyc -> /opt/pyc/bin/pyc
#   /usr/share/man/man1/pyc.1 -> /opt/pyc/share/man/man1/pyc.1
#
# Depends:    clang-22 — Ubuntu 24.04: from apt.llvm.org (llvm.sh 22);
#             Ubuntu 26.04: official archive. Plus zlib1g-dev (the link
#             line's -lz needs libz.so; measured in a clean 24.04
#             container 2026-12-29: "unable to find library -lz") and
#             libc6-dev (the -lm/-lpthread/-ldl/-lutil come from it —
#             declared explicitly, though clang-22's libstdc++ dep chain
#             pulls it in anyway). Plus measured shlibs deps.
# Recommends: lld-22 — without it the driver drops to a plain link
#             (slower binaries, not a failure); both series carry lld-22.
#
#   ./tools/make-deb.sh -o /tmp/pyc_0.20261228-1_amd64.deb
#   ./tools/make-deb.sh --prefix DIR -o out.deb   # reuse a staged prefix
#   ./tools/make-deb.sh --dry-run
#
set -euo pipefail

die()  { printf '\033[31merror:\033[0m %s\n' "$*" >&2; exit 1; }
info() { printf '\033[36m==>\033[0m %s\n'    "$*"; }

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT=""
PREFIX=""
VERSION="0.$(date -u +%Y%m%d)-1"
DRY_RUN=0

usage() { sed -n '2,/^set -euo/p' "$0" | sed 's/^# \{0,1\}//;$d'; exit 0; }

while [[ $# -gt 0 ]]; do
  case "$1" in
    -o|--output) OUT="${2:?}"; shift 2;;
    --prefix) PREFIX="${2:?}"; shift 2;;
    --version) VERSION="${2:?}"; shift 2;;
    --dry-run) DRY_RUN=1; shift;;
    -h|--help) usage;;
    *) die "unknown option: $1 (try --help)";;
  esac
done

# deb version: epoch-free, alphanumerics and . + - ~ only (Debian policy
# 5.6.12). Calendar versioning keeps nightlies sortable without git-describe
# fragility (the repo's tags are asset tags, not version tags).
[[ "$VERSION" =~ ^[0-9A-Za-z][0-9A-Za-z.~+-]*$ ]] || die "invalid version: $VERSION"
[[ -n "$OUT" ]] || OUT="pyc-${VERSION}_amd64.deb"
OUT="$(mkdir -p "$(dirname "$OUT")" && cd "$(dirname "$OUT")" && pwd)/$(basename "$OUT")"

for t in dpkg-deb dpkg-shlibdeps; do
  command -v "$t" >/dev/null 2>&1 || die "$t not found (install dpkg-dev)"
done

if (( DRY_RUN )); then
  if [[ -n "$PREFIX" ]]; then
    printf '  would: assemble %s -> /opt/pyc + /usr/bin/pyc symlink && dpkg-deb --build -> %q\n' "$PREFIX" "$OUT"
  else
    printf '  would: install-pyc.sh --copy-sysroot into a temp prefix, then dpkg-deb --build -> %q\n' "$OUT"
  fi
  exit 0
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/pyc-deb.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
STAGE="$WORK/stage"
ROOT="$WORK/root"

if [[ -z "$PREFIX" ]]; then
  info "stage prefix (compiler build + sysroot copy)"
  mkdir -p "$STAGE"
  "$REPO/tools/install-pyc.sh" --prefix "$STAGE" --copy-sysroot
else
  STAGE="$PREFIX"
fi

# A fat deb without the sysroot would be a silent footgun: fail loudly.
[[ -x "$STAGE/bin/pyc" ]] || die "staged prefix has no bin/pyc"
[[ -d "$STAGE/lib/pyc/include/pyc/rt" && -f "$STAGE/lib/pyc/src/rt/entry.cpp" ]] \
  || die "staged prefix has no runtime sources (lib/pyc)"
compgen -G "$STAGE/sysroots/cp314-*/pyc-sysroot.json" >/dev/null \
  || die "staged prefix has no cp314 sysroot (the fat deb requires one)"

info "assemble $ROOT"
mkdir -p "$ROOT/opt/pyc" "$ROOT/usr/bin" "$ROOT/usr/share/man/man1" "$ROOT/DEBIAN"
cp -a "$STAGE/bin" "$STAGE/lib" "$STAGE/sysroots" "$STAGE/share" "$ROOT/opt/pyc/"
find "$ROOT" -type d -name '__pycache__' -prune -exec rm -rf {} +
find "$ROOT" -name '*.pyc' -delete
ln -s /opt/pyc/bin/pyc "$ROOT/usr/bin/pyc"
# `man pyc` out of the box: the system man path points at the prefix copy
# (same pattern as the /usr/bin/pyc symlink).
ln -s /opt/pyc/share/man/man1/pyc.1 "$ROOT/usr/share/man/man1/pyc.1"

# Measured shlibs deps for the binary as installed (dpkg-shlibdeps wants a
# source-format control next to CWD even in -O mode; pipefail makes the
# substitution below fail loudly rather than yield empty Depends).
info "measure shlibs depends"
mkdir -p "$WORK/debian"
cat > "$WORK/debian/control" <<'CTRL'
Source: pyc
Section: devel
Priority: optional
Maintainer: Joe Landman <joe.landman@gmail.com>

Package: pyc
Architecture: amd64
Description: pyc shlibs probe
CTRL
SHLIBS="$(cd "$WORK" && dpkg-shlibdeps -O "$ROOT/opt/pyc/bin/pyc" 2>"$WORK/shlibdeps.err" |
         sed -n 's/^shlibs:Depends=//p')" \
  || die "dpkg-shlibdeps failed: $(head -3 "$WORK/shlibdeps.err")"
[[ -n "$SHLIBS" ]] || die "dpkg-shlibdeps produced no shlibs:Depends"

# Maintainer = the repo's git identity (public on every commit anyway).
INST="$(du -sk --exclude=DEBIAN "$ROOT" | cut -f1)"
cat > "$ROOT/DEBIAN/control" <<EOF
Package: pyc
Version: $VERSION
Architecture: amd64
Maintainer: Joe Landman <joe.landman@gmail.com>
Installed-Size: $INST
Depends: clang-22, zlib1g-dev, libc6-dev, $SHLIBS
Recommends: lld-22
Section: devel
Priority: optional
Homepage: https://joelandman.github.io/pyc/
Description: AOT Python compiler emitting native, self-contained Tier-1 binaries
 pyc parses with the target CPython, lowers a generated typed AST to LLVM IR,
 and links a native executable against CPython's static libpython: no
 libpython to ship, no runtime to bundle. Correctness is differential
 against the CPython oracle; completeness is measured, never hardcoded.
 .
 This package bundles the cp314-3.14.7-tier1 CPython sysroot under
 /opt/pyc/sysroots. Linking user programs needs clang 22 (clang++-22):
 on Ubuntu 24.04 install it from apt.llvm.org (llvm.sh 22), on 26.04
 from the official archive.
 .
 Dual-licensed like CPython 3.14+: PSF-2.0 or Zero-Clause BSD.
EOF

info "build $OUT"
dpkg-deb --build --root-owner-group "$ROOT" "$OUT"
info "wrote $OUT ($(wc -c < "$OUT") bytes)"
sha256sum "$OUT"
dpkg-deb --field "$OUT" Package Version Architecture Depends Recommends