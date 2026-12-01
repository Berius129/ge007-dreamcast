#!/usr/bin/env bash
# A GDI for emulators (Flycast): IP.BIN + the port's binary + the user's ROM as GE007.Z64.
# Run dc/build.sh first; makeip comes from dc/tools/build_makeip.sh. Output: build/dc/disc/
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/dc"
[ -x "$ROOT/toolchain/dc/bin/makeip" ] || "$ROOT/dc/tools/build_makeip.sh"
"$ROOT/toolchain/dc/bin/makeip" -g "GE007-DREAMCAST (HOMEBREW PORT)" -c "HOMEBREW" -f "$OUT/IP.BIN" >/dev/null
"$ROOT/toolchain/dc/sh-elf/bin/sh-elf-objcopy" -O binary "$OUT/ge007.elf" "$OUT/1ST_READ.BIN"
python3 "$ROOT/dc/tools/mkgdi.py" "$OUT/IP.BIN" "$OUT/1ST_READ.BIN" "$OUT/disc" \
    "GE007.Z64=$ROOT/ge007/baserom.u.z64"
