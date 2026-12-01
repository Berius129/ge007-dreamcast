#!/usr/bin/env bash
# Builds build/dc/ge007.elf: the game's C (dc/trial_compile.sh: IDO's preprocessor, then GCC),
# the port's own C (dc/src), the ROM symbols, linked with KallistiOS.
# Needs: toolchain/build-dc.sh done, dc/build_ido.sh done, the assets extracted.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OBJ="$ROOT/build/trial"
OUT="$ROOT/build/dc"
mkdir -p "$OBJ" "$OUT"

# 1. The ROM offsets of the files and segments the game copies with romCopy
python3 "$ROOT/dc/tools/gen_romsyms.py" "$ROOT/ge007" "$OUT/romsyms.ld"

# 2. The game: src, src/game, src/inflate, the assets in C, libultra's printf core
(cd "$ROOT/ge007" && "$ROOT/dc/trial_compile.sh" src/*.c src/game/*.c src/inflate/*.c \
    assets/oddtextures.c assets/animationtable_data.c assets/animationtable_entries.c \
    assets/font_dl.c assets/font_chardataj.c assets/font_chardatae.c assets/rarewarelogo.c \
    assets/font/*.c src/libultrare/libc/xprintf.c src/libultra/libc/xlitob.c \
    src/libultra/libc/xldtob.c) > "$OUT/compile.log"
grep -E "^ok=" "$OUT/compile.log"
if ! grep -q " bad=0" "$OUT/compile.log"; then
    echo "Game files failed to compile: see $OUT/compile.log and $OBJ/*.err" >&2
    exit 1
fi

# 3. The port: libultra on KOS, the RNG, the entry point
for f in "$ROOT"/dc/src/*.c "$ROOT"/dc/src/ultra/*.c; do
    "$ROOT/dc/shim_cc.sh" "$f" "$OBJ/dc_$(basename "${f%.c}").o"
done

# 4. Link
set +u
# shellcheck disable=SC1091
source "$ROOT/toolchain/environ.sh"
set -u
cd "$OBJ"
kos-cc -o "$OUT/ge007.elf" ./*.o "$OUT/romsyms.ld" "$ROOT/dc/ld/dc_syms.ld" -lm
sh-elf-size "$OUT/ge007.elf"
echo "OK: $OUT/ge007.elf"
