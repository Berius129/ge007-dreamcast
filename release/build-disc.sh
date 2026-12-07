#!/usr/bin/env bash
# GE007 Dreamcast: builds the disc image from your own GoldenEye 007 (USA) ROM.
#   Linux:  drag the ROM onto this script, or run  ./build-disc.sh /path/to/goldeneye.z64
#   macOS:  use "Build GE007 Disc.app" (drop the ROM on it), or run this script in Terminal
# Needs Docker (Docker Desktop on macOS/Windows). The disc goes to a folder next to the ROM.
set -euo pipefail
VERSION="0.1.0"
IMAGE="${IMAGE:-ghcr.io/berius129/ge007-dreamcast-builder:$VERSION}"
export PATH="$PATH:/usr/local/bin:/opt/homebrew/bin:$HOME/.docker/bin:/Applications/Docker.app/Contents/Resources/bin"

fail() { printf '\n%s\n' "$*" >&2; [ -t 0 ] && read -r -p "Press Enter to close." _; exit 1; }

rom="${1:-}"
if [ -z "$rom" ]; then
    read -r -p "Drag your GoldenEye 007 (USA) ROM here and press Enter: " rom
    rom="${rom%\'}"; rom="${rom#\'}"; rom="${rom%\"}"; rom="${rom#\"}"; rom="${rom%% }"
fi
[ -f "$rom" ] || fail "File not found: $rom"
command -v docker >/dev/null 2>&1 || fail "Docker isn't installed. Get Docker Desktop from https://www.docker.com/products/docker-desktop/ (or docker on Linux), then try again."
docker info >/dev/null 2>&1 || fail "Docker isn't running. Start Docker Desktop, wait until it says it's running, then try again."

dir="$(cd "$(dirname "$rom")" && pwd)"
name="$(basename "$rom")"
out="$dir/GE007-Dreamcast"
mkdir -p "$out"
echo "Building GE007 Dreamcast $VERSION from $name"
echo "(the first time, Docker downloads the builder: about 1 GB)"
docker image inspect "$IMAGE" >/dev/null 2>&1 || docker pull "$IMAGE" || fail "Couldn't download $IMAGE. Check your connection."
docker run --rm -v "$dir:/in:ro" -v "$out:/out" -e ROM="$name" "$IMAGE" || fail "The build failed (see the messages above)."
echo
echo "Disc image: $out/disc.gdi (open it in Flycast). It contains your ROM: don't share it."
case "$(uname)" in Darwin) open "$out" ;; Linux) command -v xdg-open >/dev/null && xdg-open "$out" >/dev/null 2>&1 || true ;; esac
[ -t 0 ] && read -r -p "Press Enter to close." _ || true
