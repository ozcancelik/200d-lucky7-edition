#!/bin/bash
# Build Magic Lantern for the EOS 200D (fw 1.0.1) on macOS.
#   ./build.sh          incremental build, copies results to out/
#   ./build.sh clean    clean first
# Overrides Linux-only settings from the command line, so upstream makefiles stay untouched.
set -euo pipefail
cd "$(dirname "$0")"
BIN="${ARM_BINPATH:-/opt/homebrew/bin}"
MODS="${MODS:-bench crop200d dual_iso file_man raw_video/mlv_lite raw_video/mlv_play sd_clock}"
VARS=(ARM_BINPATH="$BIN" READELF="$BIN/arm-none-eabi-readelf" STAT_CMD='stat -f "%N: %z bytes"' ML_MODULES="$MODS")

if [ "${1:-}" = clean ]; then
    make -C platform/200D.101 clean "${VARS[@]}" >/dev/null
    find modules tcc -type d -name build -prune -exec rm -rf {} +
fi
mkdir -p out
# The platform makefile never notices changed module sources, so build modules first.
if ! { make -C modules "${VARS[@]}" && make -C platform/200D.101 "${VARS[@]}"; } > out/build.log 2>&1; then
    grep -nE 'error|Error|not found|No such' out/build.log | tail -20
    echo "BUILD FAILED, see out/build.log"; exit 1
fi
B=platform/200D.101/build
cp "$B/autoexec.bin" "$B/magiclantern.zip" out/
ls -l out/autoexec.bin out/magiclantern.zip
