#!/usr/bin/env python3
# Print the boot-record ring NativeSdhci keeps just below the console-log ring
# (native_sdhci_boot_record): the lifecycle lines and one timeline sample every five seconds.
#   pull-bootrec.sh                      phone in TWRP, adbd already root
#   parse-bootrec.py bootrec.bin         a file of whole 512-byte blocks
# Blocks: "BOOTREC1", u32 seq, u32 stage, u64 ns since boot, u32 text bytes, text.
# The sequence counts across boots; the nanosecond stamp separates them, because inside one boot
# it only grows and the next boot starts again near zero.
import re
import struct
import sys

MAGIC = b'BOOTREC1'
STAGES = {1: 'clocks-early', 2: 'clocks-raised', 3: 'cpu-early', 4: 'cpu-late',
          10: 'sdhci', 11: 'natlog-error', 12: 'natlog-ok',
          13: 'adma2', 14: 'ddr52', 32: 'timeline',
          40: 'usb-window', 41: 'usb-core', 42: 'usb-ep0', 43: 'usb-enum'}
TIMELINE = re.compile(r't=(\d+) ms io=(\d+) MB \(\+(\d+)\)')


def read_blocks(path):
    data = open(path, 'rb').read()
    rows = []
    for slot in range(len(data) // 512):
        block = data[slot * 512:(slot + 1) * 512]
        if block[:8] != MAGIC:
            continue
        seq, stage = struct.unpack_from('<II', block, 8)
        ns, = struct.unpack_from('<Q', block, 16)
        length, = struct.unpack_from('<I', block, 24)
        text = block[32:32 + min(length, 480)].decode('utf-8', 'replace').split('\0')[0]
        rows.append((seq, stage, ns, slot, text))
    return rows


def split_boots(rows):
    boots = []
    for row in sorted(rows):
        if not boots or row[2] < boots[-1][-1][2]:
            boots.append([])
        boots[-1].append(row)
    return boots


def print_boot(boot, index, count):
    print('boot %d of %d in the ring: seq %d..%d, %d record(s)'
          % (index, count, boot[0][0], boot[-1][0], len(boot)))
    previous = None
    for seq, stage, ns, slot, text in boot:
        name = STAGES.get(stage, 'stage%d' % stage)
        rate = ''
        if stage == 32:
            match = TIMELINE.search(text)
            if match:
                ms, _, delta = (int(value) for value in match.groups())
                if previous is not None and ms > previous:
                    rate = ' [%5.1f MB/s]' % (delta / ((ms - previous) / 1000.0))
                previous = ms
        print('  %5d slot%3d %-12s %8.3fs %s%s' % (seq, slot, name, ns / 1e9, text, rate))


def main():
    if len(sys.argv) != 2:
        print('usage: parse-bootrec.py bootrec.bin')
        return 1
    rows = read_blocks(sys.argv[1])
    if not rows:
        print('no boot record in %s (no block carries the magic)' % sys.argv[1])
        return 0
    boots = split_boots(rows)
    for index, boot in enumerate(boots, 1):
        print_boot(boot, index, len(boots))
    return 0


if __name__ == '__main__':
    sys.exit(main())
