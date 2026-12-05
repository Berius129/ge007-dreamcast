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

# 2. The game: src, src/game, src/inflate, the assets in C, libultra's printf core, its
#    double precision sinf/cosf (fsin/fcos: the game's own sinf/cosf are in dc/src/dc_math.c),
#    its matrix helpers (gu: the same float operations as on the N64; the AI and demo
#    playback depend on their last bits) and its audio library with Rare's parts (all but
#    bnkf.c: dc/src/ultra/audio.c's alBnkfNew also makes the banks native)
(cd "$ROOT/ge007" && "$ROOT/dc/trial_compile.sh" src/*.c src/game/*.c src/inflate/*.c \
    assets/oddtextures.c assets/animationtable_data.c assets/animationtable_entries.c \
    assets/font_dl.c assets/font_chardataj.c assets/font_chardatae.c assets/rarewarelogo.c \
    assets/font/*.c src/libultrare/libc/xprintf.c src/libultra/libc/xlitob.c \
    src/libultra/libc/xldtob.c src/libultra/gu/sinf.c src/libultra/gu/cosf.c \
    src/libultra/gu/align.c src/libultra/gu/rotate.c src/libultra/gu/scale.c \
    src/libultra/gu/translate.c src/libultra/gu/perspective.c src/libultra/gu/ortho.c \
    src/libultra/gu/lookat.c src/libultra/gu/lookatref.c src/libultra/gu/normalize.c \
    src/libultra/gu/mtxutil.c $(ls src/libultra/audio/*.c | grep -v /bnkf.c) \
    src/libultrare/audio/*.c) > "$OUT/compile.log"
grep -E "^ok=" "$OUT/compile.log"
if ! grep -q " bad=0" "$OUT/compile.log"; then
    echo "Game files failed to compile: see $OUT/compile.log and $OBJ/*.err" >&2
    exit 1
fi

# 2b. The animation table: its symbols as segment offsets, its data from ROM. The compiled
#     object must hold the ROM block's bytes (word-swapped), or the offsets would be wrong
"$ROOT/toolchain/dc/sh-elf/bin/sh-elf-nm" "$OBJ/assets_animationtable_data.o" > "$OUT/anim_nm.txt"
"$ROOT/toolchain/dc/sh-elf/bin/sh-elf-objcopy" -O binary -j .data "$OBJ/assets_animationtable_data.o" "$OUT/anim_data.bin"
python3 - "$OUT/anim_data.bin" "$ROOT/ge007/baserom.u.z64" <<'PY'
import struct, sys
c = open(sys.argv[1], "rb").read()
rom = open(sys.argv[2], "rb").read()[2681216:2681216 + 59360]
if len(c) != len(rom) or any(struct.unpack("<I", c[i:i + 4]) != struct.unpack(">I", rom[i:i + 4])
                             for i in range(0, len(c), 4)):
    sys.exit("animation table: compiled data differs from the ROM block")
PY
python3 "$ROOT/dc/tools/gen_animsyms.py" "$OUT/anim_nm.txt" "$OUT/animsyms.ld" "$OUT/anim_offsets.c"
mv "$OBJ/assets_animationtable_data.o" "$OUT/animationtable_data.o.ref"

# 2c. The layouts a stage setup file is converted with, from GCC's layout of the game's structures
python3 "$ROOT/dc/tools/gen_setup_layouts.py" "$OUT/setup_layouts.c"

# 3. The port: libultra on KOS, the RNG, the entry point
for f in "$ROOT"/dc/src/*.c "$ROOT"/dc/src/ultra/*.c "$ROOT"/dc/src/gfx/*.c "$OUT/anim_offsets.c" \
         "$OUT/setup_layouts.c"; do
    "$ROOT/dc/shim_cc.sh" "$f" "$OBJ/dc_$(basename "${f%.c}").o"
done

# 4. Link
set +u
# shellcheck disable=SC1091
source "$ROOT/toolchain/environ.sh"
set -u
cd "$OBJ"
kos-cc -o "$OUT/ge007.elf" ./*.o "$OUT/romsyms.ld" "$OUT/animsyms.ld" "$ROOT/dc/ld/dc_syms.ld" -lm
sh-elf-size "$OUT/ge007.elf"
echo "OK: $OUT/ge007.elf"
