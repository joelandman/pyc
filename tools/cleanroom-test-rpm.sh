#!/usr/bin/env bash
#
# cleanroom-test-rpm.sh — verify a published pyc .rpm in a clean container.
#
# Runs INSIDE the container as root and exercises the full user contract:
# install (dnf resolves Requires + auto shlib deps), zero-env compile+run
# (sysroot auto-discovery + the clang++-22 pin), Tier-1 (no libpython),
# foreign-cwd compile, numpy import (I7 wheel support), man page installed
# (man pyc), remove. Exits 0 iff every check passes.
#
# Measured 2026-12-29 against the el10 build: see rebuild/ROCKY.md.
# RHEL-family notes: AppStream carries clang 22.1.8 on both 9 and 10
# (no external repo, no llvm.sh bootstrap — unlike the Ubuntu deb), and
# the clang package provides BOTH clang++ and the versioned clang++-22,
# so the pin check below hides the unversioned one and recompiles.
#
# Usage (host, needs docker + the .rpm):
#   RPM=/path/to/pyc_VERSION_1.elX.x86_64.rpm
#   sudo docker run --rm -v "$RPM:/tmp/pyc.rpm:ro" \
#     -v tools/cleanroom-test-rpm.sh:/test.sh:ro \
#     rockylinux:10 bash /test.sh        # or rockylinux:9
#
set -uo pipefail
PASS=0; FAIL=0
ok()  { echo "PASS: $*"; PASS=$((PASS+1)); }
bad() { echo "FAIL: $*"; FAIL=$((FAIL+1)); }

RPM=/tmp/pyc.rpm
[ -f "$RPM" ] || { echo "no rpm mounted at $RPM"; exit 1; }

# dnf installs the rpm AND resolves its Requires (clang, lld via
# Recommends, zlib-devel, glibc-devel, libstdc++-devel) + the auto
# find-requires deps of the packaged ELFs (libc/libstdc++/libbz2/...).
dnf -q install -y "$RPM" >/dev/null 2>&1 || bad "dnf install rpm"

rpm -q pyc >/dev/null 2>&1 && ok "rpm -q pyc" || bad "rpm -q pyc"
[ -L /usr/bin/pyc ] && ok "symlink /usr/bin/pyc present" || bad "symlink missing"
[ "$(readlink /usr/bin/pyc 2>/dev/null)" = "/opt/pyc/bin/pyc" ] && ok "symlink target /opt/pyc/bin/pyc" || bad "symlink target"
# The man page ships in the prefix (guaranteed). A system symlink
# (/usr/share/man/man1/pyc.1 -> the prefix copy) is also packaged, but the
# rockylinux base images set dnf tsflags=nodocs, which skips files rpm
# classifies as documentation (/usr/share/man/*). The /opt prefix copy is
# not a doc path and always lands, so check it. (Standard Rocky installs
# do not set nodocs, so the symlink lands there as well.)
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

# The pin. On RHEL the versioned and unversioned names are ONE binary
# (measured 2026-12-29: clang++-22 -> clang++ -> clang -> clang-22), so
# hiding the unversioned one also kills the versioned symlink — the
# hide-test used for the deb doesn't transfer. Instead prove the search
# ORDER: a fake clang++-22 first on PATH must be the compiler the driver
# resolves. The driver picks the first existing candidate (no try-and-
# fall-back), so a fake that logs and exits 1 proves both that
# clang++-22 was chosen first and that there is no fallthrough.
mkdir -p /tmp/fakebin
printf '#!/bin/bash\necho PIN-HIT >> /tmp/pin.log\nexit 1\n' > /tmp/fakebin/clang++-22
chmod +x /tmp/fakebin/clang++-22
rm -f /tmp/pin.log
if PATH="/tmp/fakebin:$PATH" env -u PYC_CXX pyc /work/hello.py -o /tmp/hello3 >/dev/null 2>&1; then
  bad "pin: fake clang++-22 was ignored (compile succeeded without it)"
elif [ -f /tmp/pin.log ]; then
  ok "pin: driver resolved clang++-22 first (fake hit, no fallthrough)"
else
  bad "pin: compile failed but fake clang++-22 was never invoked"
fi
rm -rf /tmp/fakebin /tmp/pin.log

dnf -q remove -y pyc >/dev/null 2>&1
if [ ! -e /opt/pyc ]; then
  ok "remove: /opt/pyc gone"
elif [ -z "$(find /opt/pyc -type f ! -path '*/__pycache__/*' 2>/dev/null)" ]; then
  # Running pyc as ROOT writes __pycache__ into the (root-writable) sysroot
  # during the parse step; those generated files survive removal. Real users
  # run as non-root against the root-owned /opt/pyc: CPython skips the write,
  # nothing is generated, removal is clean.
  ok "remove: only generated __pycache__ remains (root-run artifact)"
else
  bad "remove: package files remain: $(find /opt/pyc -type f ! -path '*/__pycache__/*' 2>/dev/null | head -3)"
fi
[ ! -L /usr/bin/pyc ] && ok "remove: symlink gone" || bad "remove: symlink remains"

echo "RESULT: $PASS pass, $FAIL fail"
[ "$FAIL" -eq 0 ]