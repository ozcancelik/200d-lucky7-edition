#!/bin/bash
# Copy the last build to the card (macOS), compare every file, leave the card mounted.
set -euo pipefail
cd "$(dirname "$0")/../.."
CARD="${1:-/Volumes/EOS_DIGITAL}"
[ -d "$CARD/ML/modules" ] || { echo "No Magic Lantern card at $CARD"; exit 1; }
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
unzip -q out/magiclantern.zip -d "$TMP"
cmp "$TMP/autoexec.bin" out/autoexec.bin
cp -X out/autoexec.bin "$CARD/autoexec.bin"
for f in "$TMP"/ML/modules/*; do cp -X "$f" "$CARD/ML/modules/"; done
sync
cmp out/autoexec.bin "$CARD/autoexec.bin"
for f in "$TMP"/ML/modules/*; do cmp "$f" "$CARD/ML/modules/$(basename "$f")"; done
echo "Copied and compared: autoexec.bin and $(ls "$TMP/ML/modules" | wc -l | tr -d ' ') module files"
