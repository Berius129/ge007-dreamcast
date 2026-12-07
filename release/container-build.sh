#!/usr/bin/env bash
# Runs inside the builder image: the user's ROM in /in/$ROM -> the disc image in /out.
# Everything made from the ROM stays in the container, which is removed afterwards (--rm).
set -euo pipefail
cd /opt/ge007-dreamcast
step() { printf '\n== %s\n' "$*"; }

step "Checking the ROM"
python3 release/rom_tool.py "/in/${ROM:?}" ge007/baserom.u.z64 \
    abe01e4aeb033b6c0836819f549c791b26cfde83 "GoldenEye 007 (USA)"

step "Extracting the game's assets from your ROM"
(cd ge007 && TERM=dumb bash scripts/extract_baserom.u.sh) > /tmp/extract.log 2>&1 \
    || { tail -30 /tmp/extract.log; exit 1; }

step "Compiling (a few minutes)"
set +u; source toolchain/environ.sh; set -u
dc/build.sh

step "Making the disc image"
dc/make_disc.sh
cp -R build/dc/disc/. /out/
cat > /out/README.txt <<'TXT'
GE007 Dreamcast, built from your own ROM.

Open disc.gdi in Flycast (https://github.com/flyinghead/flycast).
Work in progress: the intro and the attract demos run; the game isn't playable yet.

This disc image contains your ROM: don't share it.
TXT
step "Done: $(ls /out | tr '\n' ' ')"
