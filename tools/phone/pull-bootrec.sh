#!/bin/sh
# Read the boot-record ring and print every boot it holds (oldest first).
#   pull-bootrec.sh                 phone in TWRP, adbd already root
#   REC_DEV=/dev/block/mmcblk0p42 pull-bootrec.sh
# The ring ends just before the console-log header, which sits 65 537 blocks before the end of
# the partition that holds the iOS root (header, 65 536-block ring, then the records). 512 blocks
# are read so the window covers both the 256-block ring and the 8 blocks it grew from.
set -e
ADB=${ADB:-adb}
DEV=${REC_DEV:-/dev/block/mmcblk0p42}
SKIP=${REC_SKIP:-}
OUT=${REC_OUT:-/tmp/bootrec.bin}
if [ -z "$SKIP" ]; then
	N=$("$ADB" shell "blockdev --getsz $DEV" | tr -d '\r')
	SKIP=$((N - 66049))
fi
echo "reading 512 blocks at offset $SKIP of $DEV"
"$ADB" exec-out "dd if=$DEV bs=512 skip=$SKIP count=512 2>/dev/null" > "$OUT"
exec python3 "$(dirname "$0")/parse-bootrec.py" "$OUT"
