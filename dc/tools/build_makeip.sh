#!/usr/bin/env bash
# Builds KOS's makeip (IP.BIN, the disc's boot header) without libpng: its logo module is
# replaced by dc/tools/makeip_nopng/mr_nopng.c. Output: toolchain/dc/bin/makeip
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SRC="$ROOT/toolchain/kos/utils/makeip/src"
OUT="$ROOT/toolchain/dc/bin"
mkdir -p "$OUT"
cc -O2 -w -DMAKEIP_VERSION=\"2.0.1-nopng\" -I "$ROOT/dc/tools/makeip_nopng" -I "$SRC" -o "$OUT/makeip" \
    "$SRC/utils.c" "$SRC/vector.c" "$SRC/crc.c" "$SRC/field.c" "$SRC/ip.c" "$SRC/main.c" \
    "$ROOT/dc/tools/makeip_nopng/mr_nopng.c"
echo "makeip: $OUT/makeip"
