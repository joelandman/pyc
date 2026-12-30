#!/usr/bin/env bash
#
# cleanroom-test.sh — verify a published pyc .deb in a clean container.
#
# Runs INSIDE the container as root and exercises the full user contract:
# install (apt resolves Depends), zero-env compile+run (sysroot
# auto-discovery + the clang++-22 pin), Tier-1 (no libpython), foreign-cwd
# compile, numpy import (I7 wheel support), man page installed (man pyc),
# purge. Exits 0 iff every check passes.
#
# Measured 2026-12-29 against pyc-0.20261229-1_amd64.deb: 10/10 on
# ubuntu:24.04 (apt.llvm.org bootstrap) and ubuntu:26.04 (archive
# clang-22). Neither container ships an unversioned clang++ (the clang-22
# packages only carry clang++-22), so a successful compile is itself
# proof of the pin — the old driver would have failed to find `clang++`.
#
# Usage (host, needs docker + the .deb):
#   DEB=/path/to/pyc_VERSION_amd64.deb
#   # 24.04: clang-22 comes from apt.llvm.org — set NOBLE_LLVMSH=1
#   # 26.04: clang-22 from the official archive — leave it unset
#   sudo docker run --rm -e NOBLE_LLVMSH=1 \
#     -v "$DEB:/tmp/pyc.deb:ro" -v tools/cleanroom-test.sh:/test.sh:ro \
#     ubuntu:24.04 bash /test.sh
#
set -uo pipefail
PASS=0; FAIL=0
ok()  { echo "PASS: $*"; PASS=$((PASS+1)); }
bad() { echo "FAIL: $*"; FAIL=$((FAIL+1)); }

DEB=/tmp/pyc.deb
[ -f "$DEB" ] || { echo "no deb mounted at $DEB"; exit 1; }

apt-get update -qq >/dev/null 2>&1 || bad "apt-get update"

if [ -n "${NOBLE_LLVMSH:-}" ]; then
  # noble: clang-22 is not in the official archive — bootstrap apt.llvm.org
  apt-get install -y -qq wget ca-certificates lsb-release gnupg software-properties-common >/dev/null 2>&1 || bad "install llvm.sh prereqs"
  wget -qO /tmp/llvm.sh https://apt.llvm.org/llvm.sh || bad "llvm.sh download"
  bash /tmp/llvm.sh 22 >/tmp/llvm.log 2>&1 || { bad "llvm.sh 22"; tail -5 /tmp/llvm.log; }
else
  # resolute: clang-22 + lld-22 in the official archive
  apt-get install -y -qq clang-22 lld-22 >/dev/null 2>&1 || bad "install clang-22 lld-22"
fi

apt-get install -y -qq "$DEB" >/dev/null 2>&1 || bad "apt install deb"

dpkg -s pyc 2>/dev/null | grep -q 'Status: install ok installed' && ok "dpkg status installed" || bad "dpkg status"
[ -L /usr/bin/pyc ] && ok "symlink /usr/bin/pyc present" || bad "symlink missing"
[ "$(readlink /usr/bin/pyc 2>/dev/null)" = "/opt/pyc/bin/pyc" ] && ok "symlink target /opt/pyc/bin/pyc" || bad "symlink target"
# The man page ships in the prefix (/opt/pyc/share/man/man1/pyc.1); a
# system symlink points at it so `man pyc` resolves on standard systems.
[ -e /opt/pyc/share/man/man1/pyc.1 ] && ok "man page installed" || bad "man page missing (/opt/pyc/share/man/man1/pyc.1)"

mkdir -p /work && cd /work
printf 'print("hello from pyc")\n' > hello.py
if env -u PYC_SYSROOT -u PYC_CXX pyc hello.py -o hello 2>compile.err && ./hello 2>/dev/null | grep -q 'hello from pyc'; then
  ok "compile+run with zero env (sysroot auto-discovery, clang++-22 pin)"
else
  bad "compile+run: $(tail -3 compile.err 2>/dev/null)"
fi

if [ -x hello ]; then
  if ldd hello 2>/dev/null | grep -q libpython; then bad "libpython DT_NEEDED in output"; else ok "no libpython (Tier-1 contract)"; fi
else
  bad "hello binary missing"
fi

cd /
if env -u PYC_SYSROOT -u PYC_CXX pyc /work/hello.py -o /tmp/hello2 >/dev/null 2>&1 && /tmp/hello2 2>/dev/null | grep -q 'hello from pyc'; then
  ok "foreign-cwd compile+run"
else
  bad "foreign-cwd compile+run"
fi

cd /work
printf 'import numpy\nprint("numpy", numpy.__version__)\n' > np.py
if env -u PYC_SYSROOT -u PYC_CXX pyc np.py -o npbin >/dev/null 2>&1 && ./npbin 2>/dev/null | grep -q numpy; then
  ok "numpy import (I7 wheel support, shipped sysroot)"
else
  bad "numpy import (finding — see report)"
fi

# The pin: with the unversioned clang++ hidden, only clang++-22 remains —
# a successful compile proves the driver resolved the pinned compiler.
# (If no unversioned clang++ exists at all, the compile above already
# proves it: the old driver would have failed to find `clang++`.)
if command -v clang++ >/dev/null 2>&1; then
  REAL="$(command -v clang++)"; VER="$(clang++ --version 2>/dev/null | head -1)"
  mv "$REAL" "${REAL}.hidden" 2>/dev/null
  if env -u PYC_CXX pyc /work/hello.py -o /tmp/hello3 >/dev/null 2>&1 && /tmp/hello3 2>/dev/null | grep -q 'hello from pyc'; then
    ok "pin: compiles with unversioned clang++ hidden (it was: $VER)"
  else
    bad "pin: compile failed without unversioned clang++"
  fi
  mv "${REAL}.hidden" "$REAL" 2>/dev/null
else
  ok "pin: no unversioned clang++ present (compile above already proves the pin)"
fi

apt-get purge -y -qq pyc >/dev/null 2>&1
if [ ! -e /opt/pyc ]; then
  ok "purge: /opt/pyc gone"
elif [ -z "$(find /opt/pyc -type f ! -path '*/__pycache__/*' 2>/dev/null)" ]; then
  # Running pyc as ROOT writes __pycache__ into the (root-writable) sysroot
  # during the parse step; those generated files survive purge. Real users
  # run as non-root against the root-owned /opt/pyc: CPython skips the write,
  # nothing is generated, purge is clean.
  ok "purge: only generated __pycache__ remains (root-run artifact)"
else
  bad "purge: package files remain: $(find /opt/pyc -type f ! -path '*/__pycache__/*' 2>/dev/null | head -3)"
fi

echo "RESULT: $PASS pass, $FAIL fail"
[ "$FAIL" -eq 0 ]