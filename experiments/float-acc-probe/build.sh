#!/usr/bin/env bash
# Build the float-accumulator concept probe against the pyc sysroot.
# The probe links the sysroot's shared libpython and embeds CPython the same
# way pyc's generated code does (PEP-587 PyConfig init). It is NOT part of the
# compiler or the verify suite — a standalone measurement instrument.
set -euo pipefail
SR="${PYC_SYSROOT:-$HOME/opt/py-sysroots/cp314-3.14.7-tier1}"
CXX="${PYC_CXX:-clang++-22}"
command -v "$CXX" >/dev/null 2>&1 || CXX=clang++
cd "$(dirname "$0")"
"$CXX" -std=c++20 -O2 probe.cpp \
  -I"$SR/include/python3.14" -L"$SR/lib" -lpython3.14 \
  -Wl,-rpath,"$SR/lib" -lm -ldl -lpthread -o probe
echo "built ./probe (sysroot: $SR, compiler: $CXX)"