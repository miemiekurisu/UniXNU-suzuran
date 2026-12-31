#!/usr/bin/env python3
# Print the eight blocks NativeSdhci keeps just below the console-log ring (native_sdhci_boot_record).
#   parse-bootrec.py bootrec.bin
# Blocks: "BOOTREC1", u32 seq, u32 stage, u64 ns, u32 text bytes, text. Sequences count across boots.
import struct
import sys

MAGIC = b'BOOTREC1'
STAGES = {1: 'clocks-early', 2: 'clocks-raised', 3: 'cpu-early', 4: 'cpu-late',
          10: 'sdhci', 11: 'natlog-error', 12: 'natlog-ok'}

data = open(sys.argv[1], 'rb').read()
rows = []
for slot in range(len(data) // 512):
    b = data[slot * 512:(slot + 1) * 512]
    if b[:8] != MAGIC:
        continue
    seq, stage = struct.unpack_from('<II', b, 8)
    ns, = struct.unpack_from('<Q', b, 16)
    length, = struct.unpack_from('<I', b, 24)
    text = b[32:32 + min(length, 480)].decode('utf-8', 'replace').split('\0')[0]
    rows.append((seq, stage, ns, slot, text))

if not rows:
    print('no boot record on the medium (all eight blocks empty)')
    sys.exit(0)

rows.sort()
newest = rows[-1][0]
# The sequence counts across boots, so it cannot separate them; the nanosecond stamp can: inside one
# boot it only grows, and the next boot starts again near zero.
start = len(rows) - 1
while start > 0 and rows[start - 1][2] < rows[start][2]:
    start -= 1
print('%d record(s); the last boot wrote seq %d..%d' % (len(rows), rows[start][0], newest))
for seq, stage, ns, slot, text in rows:
    when = 'last boot' if seq >= rows[start][0] else 'older'
    print('%5d slot%d %-12s %9.3fs %-9s %s' % (seq, slot, STAGES.get(stage, 'stage%d' % stage), ns / 1e9, when, text))
