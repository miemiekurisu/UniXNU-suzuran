#!/bin/sh
# Watch whether the phone is still on the USB bus without opening its console port.
#
# The cdc-acm node is created by the host when the device addresses itself and removed when the
# device stops answering, so `ls` is a presence probe with no side effects: it never arms a bulk
# IN transfer, which is the thing under suspicion when the console keeps killing the link.
#
# usage: usb-presence.sh [seconds] [log]
set -u
SECONDS_TO_WATCH=${1:-900}
LOG=${2:-/tmp/usb-presence.log}
last=
end=$(( $(date +%s) + SECONDS_TO_WATCH ))
while [ "$(date +%s)" -lt "$end" ]; do
    if ls /dev/cu.usbmodem* >/dev/null 2>&1; then now=present; else now=absent; fi
    if [ "$now" != "$last" ]; then
        echo "$(date +%H:%M:%S) $now" >> "$LOG"
        last=$now
    fi
    sleep 5
done
echo "$(date +%H:%M:%S) watch ended, $last" >> "$LOG"
