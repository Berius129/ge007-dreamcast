#!/usr/bin/env bash
# Runs the disc in Flycast (its DSP on: the reverb runs there) and takes screenshots of Flycast's window only (screencapture -l)
# at the given seconds. Usage: run_and_shoot.sh <total seconds> <out dir> <second>...
set -u
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
TOTAL=$1; OUT=$2; shift 2
mkdir -p "$OUT"
# Flycast: $FLYCAST, else a master build in toolchain/flycast-master (v2.7 launched with a disc on
# the command line fails at start on macOS 27: flycast issue 2611, fixed by its PR 2492), else v2.7
if [ -z "${FLYCAST:-}" ]; then
    FLYCAST="$ROOT/toolchain/flycast/Flycast.app/Contents/MacOS/Flycast"
    [ -x "$ROOT/toolchain/flycast-master/Flycast.app/Contents/MacOS/Flycast" ] &&
        FLYCAST="$ROOT/toolchain/flycast-master/Flycast.app/Contents/MacOS/Flycast"
fi
# Flycast now and then fails while starting itself ("Verify Failed"): retry until it boots
for TRY in 1 2 3 4; do
    # under a pseudo-terminal (pty_log.py): Flycast's console then goes out line by line, and
    # nothing is lost in its buffer when the emulated machine stops
    python3 "$ROOT/dc/tools/shots/pty_log.py" "$OUT/flycast.log" \
        "$FLYCAST" \
        -config config:Debug.SerialConsoleEnabled=yes -config config:aica.DSPEnabled=yes "$ROOT/build/dc/disc/disc.gdi" < /dev/null > /dev/null 2>&1 &
    PID=$!
    WAITED=0
    while [ $WAITED -lt 16 ] && ! grep -q "REIOS: Booting" "$OUT/flycast.log" 2>/dev/null \
          && kill -0 "$PID" 2>/dev/null; do
        sleep 0.5
        WAITED=$((WAITED + 1))
    done
    grep -q "REIOS: Booting" "$OUT/flycast.log" && break
    echo "Flycast did not boot (try $TRY)"
    kill "$PID" 2>/dev/null; pkill -f "Flycast.app/Contents/MacOS/Flycast" 2>/dev/null
    wait "$PID" 2>/dev/null
done
START=$(date +%s)
START_MS=$(perl -MTime::HiRes=time -e 'printf "%d", time * 1000')
for T in "$@"; do
    # seconds, decimals allowed (e.g. 16.5)
    TMS=$(perl -e "printf '%d', $T * 1000")
    while [ $(( $(perl -MTime::HiRes=time -e 'printf "%d", time * 1000') - START_MS )) -lt "$TMS" ]; do
        sleep 0.1
    done
    WIN=$("$ROOT/build/dc/flycast_window")
    if [ -n "$WIN" ]; then
        screencapture -x -o -l "$WIN" "$OUT/shot_${T}s.png" && echo "shot ${T}s"
    else
        echo "no Flycast window at ${T}s"
    fi
done
while [ $(( $(date +%s) - START )) -lt "$TOTAL" ]; do sleep 0.5; done
kill "$PID" 2>/dev/null; pkill -f "Flycast.app/Contents/MacOS/Flycast" 2>/dev/null
wait "$PID" 2>/dev/null
echo done
