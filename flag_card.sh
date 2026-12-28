#!/bin/bash
# Write ML boot flags to the exFAT card named EOS_DIGITAL (asks for the Mac password).
set -euo pipefail
cd "$(dirname "$0")"
V=/Volumes/EOS_DIGITAL
[ -f "$V/autoexec.bin" ] || { echo "No card, or the ML files are not on it: $V"; exit 1; }
info() { diskutil info "$V" | awk -F': *' -v k="$1" '$1 ~ k {print $2; exit}'; }
DEV=$(info "Device Identifier")
[ "$(info "File System Personality")" = ExFAT ] || { echo "The card is not exFAT"; exit 1; }
[ "$(info "Protocol")" = "Secure Digital" ] || { echo "Not an SD card: $DEV"; exit 1; }
echo "Card: $DEV"
sudo -v
diskutil unmount "$DEV"
trap 'diskutil mount "$DEV"' EXIT
mkdir -p out
sudo python3 -I make_bootable.py write "/dev/r$DEV" "out/bootsector-backup-$(date +%Y%m%d-%H%M%S).bin"
sudo /sbin/fsck_exfat -n "/dev/r$DEV" | tail -1
