#!/bin/sh
# Read the eight boot-record blocks and print them (oldest first).
#   pull-bootrec.sh                 phone in TWRP, adbd already root
#   REC_DEV=/dev/block/mmcblk0p42 REC_OFFSET=0 pull-bootrec.sh
# The blocks sit 65 545 blocks before the end of the partition that holds the iOS root
# (header + 65 536-block ring + the 8 blocks: NativeSdhci::openBootRecord).
set -e
ADB=${ADB:-adb}
DEV=${REC_DEV:-/dev/block/mmcblk0p42}
SKIP=${REC_SKIP:-}
OUT=${REC_OUT:-/tmp/bootrec.bin}
if [ -z "$SKIP" ]; then
	N=$("$ADB" shell "blockdev --getsz $DEV" | tr -d '\r')
	SKIP=$((N - 65545))
fi
echo "reading 8 blocks at offset $SKIP of $DEV"
"$ADB" exec-out "dd if=$DEV bs=512 skip=$SKIP count=8 2>/dev/null" > "$OUT"
exec python3 "$(dirname "$0")/parse-bootrec.py" "$OUT"
