#!/usr/bin/env bash
# Builds the builder image from a clean export of HEAD and its submodules (git archive), never
# from the working tree, so no ROM, extracted asset or local build can end up in the image.
# Commit first: uncommitted changes aren't included.
#   release/docker-build.sh [tag]     default: ge007-dreamcast-builder:dev
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TAG="${1:-ge007-dreamcast-builder:dev}"
CTX="$(mktemp -d)"
trap 'rm -rf "$CTX"' EXIT
git -C "$ROOT" archive HEAD | tar -x -C "$CTX"
git -C "$ROOT" submodule foreach --quiet --recursive \
    "git archive --prefix=\"\$displaypath/\" HEAD | tar -x -C '$CTX'"
echo "context: $(du -sh "$CTX" | cut -f1) from $(git -C "$ROOT" rev-parse --short HEAD)"
docker build -f "$CTX/release/Dockerfile" -t "$TAG" "$CTX"
