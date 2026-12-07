#!/usr/bin/env bash
# Phase 1 measure: compiles every decomp C file for the SH-4 and counts errors per file.
# Two stages: IDO's own preprocessor (the decomp's macros rely on its leniency: omitted
# arguments, pastes GCC rejects), then GCC on the preprocessed result.
# Usage: dc/trial_compile.sh [files...]   (default: src/*.c src/game/*.c src/inflate/*.c)
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC="$ROOT/toolchain/dc/sh-elf/bin/sh-elf-gcc"
IDO="$ROOT/ge007/tools/ido5.3_recomp/cc"
OUT="$ROOT/build/trial"
mkdir -p "$OUT"
# IDO preprocesses a mirror of the sources without // comments (see dc/tools/strip_line_comments.py)
MIRROR="$ROOT/build/src-nolc"
python3 "$ROOT/dc/tools/strip_line_comments.py" "$ROOT/ge007" "$MIRROR" src include assets
python3 "$ROOT/dc/tools/fixups.py" "$MIRROR" || exit 1
cd "$MIRROR"
# The US version, as the decomp builds it; TARGET_DC instead of TARGET_N64
DEFS="-DVERSION_US -DLANG_US -DREFRESH_NTSC -DLEFTOVERDEBUG -DLEFTOVERSPECTRUM -DBUGFIX_R0 -DTARGET_DC"
# platform_info.h's endianness test, answered for the SH-4 (little-endian)
DEFS="$DEFS -D__BYTE_ORDER__=1234 -D__ORDER_LITTLE_ENDIAN__=1234 -D__ORDER_BIG_ENDIAN__=4321"
# The game's own sprintf (src/sprintf.c, over libultra's _Printf) is renamed for the game: as
# "sprintf" it replaced newlib's for KallistiOS too
DEFS="$DEFS -Dsprintf=dc_game_sprintf"
INC="-I $ROOT/dc/include -I . -I include -I include/PR -I src -I src/game -I src/inflate -I src/libultra"
PPFLAGS="-E -Xcpluscomm -woff 609,649,709,712,807,838,763"
# IDO-era code indexes past fixed arrays, dereferences what GCC can prove null, overflows
# signed ints: GCC's optimizations that assume none of that (and turn it into traps) are off
FLAGS="-ml -m4-single ${DC_GAME_OPT:--O1} -std=gnu89 -funsigned-char -fpermissive -fms-extensions -fno-strict-aliasing -w"
FLAGS="$FLAGS -fwrapv -fno-aggressive-loop-optimizations -fno-isolate-erroneous-paths-dereference"
FLAGS="$FLAGS -fno-delete-null-pointer-checks"
# Floating point as IDO compiled it for the R4300: each multiply and add rounded on its own
# (GCC would fuse a*b+c into the SH-4's fmac, a last bit apart: visibility and collisions
# then differ from a recorded demo's)
FLAGS="$FLAGS -ffp-contract=off"
# The decomp declares some tables as a first piece plus placeholder variables that only add
# up when laid out in declaration order, as IDO did (g_ModelHitEntries was one): keep it
FLAGS="$FLAGS -fno-toplevel-reorder -fno-common"
# DC_TRACE=1: every game function reports its first call (dc/src/dc_trace.c)
[ "${DC_TRACE:-0}" = 1 ] && FLAGS="$FLAGS -finstrument-functions"
# DC_SSP=1: every game function checks a guard word after its locals on return; a write past
# them stops the game naming the function (__stack_chk_fail in dc/src/dc_trace.c)
[ "${DC_SSP:-0}" = 1 ] && FLAGS="$FLAGS -fstack-protector-all"
if [ $# -eq 0 ]; then
    set -- src/*.c src/game/*.c src/inflate/*.c assets/oddtextures.c assets/animationtable_data.c \
        assets/animationtable_entries.c assets/font_dl.c assets/font_chardataj.c assets/font_chardatae.c \
        assets/rarewarelogo.c assets/font/*.c
fi
ok=0; bad=0
: > "$OUT/summary.txt"
for f in "$@"; do
    n="$(echo "$f" | tr / _)"
    if ! "$IDO" $PPFLAGS $DEFS $INC "$f" > "$OUT/${n%.c}.i" 2> "$OUT/$n.pp"; then
        bad=$((bad+1))
        echo "PP $f" >> "$OUT/summary.txt"
        continue
    fi
    # "#pragma region" (editor folding; indented ones IDO passes through as text): blank lines
    # Line markers after an indented directive keep its indentation: GCC wants them at column 1.
    # "#pragma pack(0)" is IDO's reset to the default packing: GCC's is "#pragma pack()"
    # (written to a temporary file: "sed -i" takes different arguments on macOS and Linux)
    sed -E -e 's/^[[:space:]]*#[[:space:]]*pragma[[:space:]]+(end)?region.*$//' \
        -e 's/^[[:space:]]+(# [0-9]+ ")/\1/' -e 's/^#pragma pack\(0\)/#pragma pack()/' \
        "$OUT/${n%.c}.i" > "$OUT/${n%.c}.i.tmp" && mv "$OUT/${n%.c}.i.tmp" "$OUT/${n%.c}.i"
    if "$CC" $FLAGS -c "$OUT/${n%.c}.i" -o "$OUT/${n%.c}.o" 2> "$OUT/$n.err"; then
        ok=$((ok+1))
    else
        bad=$((bad+1))
        echo "$(grep -c 'error:' "$OUT/$n.err") $f" >> "$OUT/summary.txt"
    fi
done
echo "ok=$ok bad=$bad"
sort -rn "$OUT/summary.txt" | head -40
