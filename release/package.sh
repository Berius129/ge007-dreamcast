#!/usr/bin/env bash
# Makes the release zip: dist/GE007-Dreamcast-Builder-<version>.zip with the macOS app (needs
# macOS for osacompile), the Windows .bat, the Linux/macOS script and the instructions.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VERSION="$(sed -n 's/^VERSION="\(.*\)"/\1/p' "$ROOT/release/build-disc.sh")"
NAME="GE007-Dreamcast-Builder-$VERSION"
D="$ROOT/dist/$NAME"
rm -rf "$D" "$ROOT/dist/$NAME.zip"; mkdir -p "$D"
osacompile -o "$D/Build GE007 Disc.app" "$ROOT/release/macos/droplet.applescript"
cp "$ROOT/release/build-disc.sh" "$D/Build GE007 Disc.app/Contents/Resources/"
cp "$ROOT/release/build-disc.sh" "$ROOT/release/build-disc.bat" "$D/"
cp "$ROOT/release/README-builder.txt" "$D/README.txt"
perl -pi -e 's/\n/\r\n/' "$D/build-disc.bat"                 # Windows line endings
chmod +x "$D/build-disc.sh" "$D/Build GE007 Disc.app/Contents/Resources/build-disc.sh"
(cd "$ROOT/dist" && ditto -c -k --keepParent "$NAME" "$NAME.zip")
echo "$ROOT/dist/$NAME.zip"
