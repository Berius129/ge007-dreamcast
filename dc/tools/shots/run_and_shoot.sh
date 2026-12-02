#!/usr/bin/env bash
# Runs the disc in Flycast and takes screenshots of Flycast's window only (screencapture -l)
# at the given seconds. Usage: run_and_shoot.sh <total seconds> <out dir> <second>...
set -u
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
TOTAL=$1; OUT=$2; shift 2
mkdir -p "$OUT"
# Flycast now and then fails while starting itself ("Verify Failed"): retry until it boots
for TRY in 1 2 3 4; do
    "$ROOT/toolchain/flycast/Flycast.app/Contents/MacOS/Flycast" -config config:Debug.SerialConsoleEnabled=yes \
        "$ROOT/build/dc/disc/disc.gdi" > "$OUT/flycast.log" 2>&1 &
    PID=$!
    WAITED=0
    while [ $WAITED -lt 16 ] && ! grep -q "REIOS: Booting" "$OUT/flycast.log" 2>/dev/null \
          && kill -0 "$PID" 2>/dev/null; do
        sleep 0.5
        WAITED=$((WAITED + 1))
    done
    grep -q "REIOS: Booting" "$OUT/flycast.log" && break
    echo "Flycast did not boot (try $TRY)"
    kill "$PID" 2>/dev/null
    wait "$PID" 2>/dev/null
done
START=$(date +%s)
for T in "$@"; do
    while [ $(( $(date +%s) - START )) -lt "$T" ]; do sleep 0.5; done
    WIN=$("$ROOT/build/dc/flycast_window")
    if [ -n "$WIN" ]; then
        screencapture -x -o -l "$WIN" "$OUT/shot_${T}s.png" && echo "shot ${T}s"
    else
        echo "no Flycast window at ${T}s"
    fi
done
while [ $(( $(date +%s) - START )) -lt "$TOTAL" ]; do sleep 0.5; done
kill "$PID" 2>/dev/null
wait "$PID" 2>/dev/null
echo done
