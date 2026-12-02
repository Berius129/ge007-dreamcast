#!/usr/bin/env bash
# Runs the disc in Flycast and takes screenshots of Flycast's window only (screencapture -l)
# at the given seconds. Usage: run_and_shoot.sh <total seconds> <out dir> <second>...
set -u
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
TOTAL=$1; OUT=$2; shift 2
mkdir -p "$OUT"
"$ROOT/toolchain/flycast/Flycast.app/Contents/MacOS/Flycast" -config config:Debug.SerialConsoleEnabled=yes \
    "$ROOT/build/dc/disc/disc.gdi" > "$OUT/flycast.log" 2>&1 &
PID=$!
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
