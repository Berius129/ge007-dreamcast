#!/usr/bin/env bash
# Builds IDO 5.3's compiler driver and front end (cc, cfe) as native programs, from the IRIX
# binaries the decomp ships (ge007/tools/irix) and its static recompiler. The port uses only
# its preprocessor: the decomp's macros rely on IDO's leniency (see dc/PORTING.md).
# On macOS the recompiler's link drops -export-dynamic, which Apple's ld does not have.
set -euo pipefail
cd "$(dirname "$0")/../ge007/tools/ido5.3_recomp"
if [ ! -x recomp ]; then
    make rabbitizer/build/librabbitizerpp.a
    c++ recomp.cpp -o recomp -std=c++17 -O2 -Wno-switch -w -I rabbitizer/include \
        -I rabbitizer/cplusplus/include -L rabbitizer/build -lrabbitizerpp
fi
make -j"$(sysctl -n hw.ncpu 2>/dev/null || nproc)" cc cfe err.english.cc
echo "IDO: $(pwd)/cc"
