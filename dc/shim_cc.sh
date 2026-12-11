#!/usr/bin/env bash
# Compiles a file of the port's own C (dc/src) with KOS: newlib/KOS headers first, the
# decomp's after them (ultra64.h and the game's headers). Usage: dc/shim_cc.sh <src.c> <out.o>
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
set +u
# shellcheck disable=SC1091
source "$ROOT/toolchain/environ.sh"
set -u
kos-cc ${DC_CFLAGS:-} -std=gnu11 -O2 -Wall -Wno-unused-function -funsigned-char -D_LANGUAGE_C -DTARGET_DC \
    -DVERSION_US -DLANG_US -DREFRESH_NTSC -D_MIPS_SZLONG=32 -D_MIPS_SZINT=32 \
    -idirafter "$ROOT/dc/include" -idirafter "$ROOT/ge007/include" \
    -idirafter "$ROOT/ge007/include/PR" -idirafter "$ROOT/ge007/src" -idirafter "$ROOT/ge007" -c "$1" -o "$2"
