# v34: a boot timeline written to the medium (2027-01-01)

## Why

v33 could show colours and hand off to XNU, but a boot that spends tens of minutes before SpringBoard
printed nothing once the framebuffer was owned by XNU. `NATLOG` is only opened after the storage stack
is running, and the eight-block boot record was far too small to describe a long boot.

## What changed

- The boot-record ring grows from 8 to 256 blocks (128 KiB), still ending where the console-log header
  begins. The old eight blocks now fall inside the ring.
- New stages:
  - `13 adma2`: one 16 MiB read timed through ADMA2 and once through PIO at probe time.
  - `14 ddr52`: why DDR52 was or was not tried, and the measured SDR/DDR rates when it came on.
  - `32 timeline`: one line every five seconds for 220 samples (18 minutes):
    `t=<ms> io=<MB> (+<delta>) r=<reads> w=<writes> | bus <width>-bit <Hz> ddr <0/1> dma <0/1> |
    cs4k <MB> blobs <n> hit <n> read <ms> hash <ms>`.
- The timeline thread starts only when the record ring was opened, so a read-only card or a window
  that failed the HFS+ test costs nothing.
- `tools/phone/pull-bootrec.sh` reads 512 blocks covering both the old eight-block record and the new
  ring; `parse-bootrec.py` splits boots by the nanosecond stamp and prints each timeline sample with
  its measured MB/s.

## Images

Built from `kernel.macho` sha256 `91f9e20d41713a048cfbbf5c555506bdd419a467d94dafd17eb7d0be12c71e52`
(56,655,872 bytes) and the unchanged v33 loader:

| image | cmdline difference | sha256 |
| --- | --- | --- |
| `suzuran/loader-xnu-full33-sumire-v34.img` | v33 + timeline | `34f69aa1aa37dc9d412802667a96a87555a710a84101333fbacb5fe170a14634` |
| `suzuran/loader-xnu-full33-sumire-v34safe.img` | `nativeearlyclk=0` | `4ecc5bf8c9280f1105d54f24e708da0af0bab046c9af9e99120774a2f1cf9339` |

Both are `fastboot boot` images only. Nothing here writes the boot partition, TA, persist or modemst.

## Reading the evidence

With the phone in TWRP (its adbd is already root):

```
sh tools/phone/pull-bootrec.sh
python3 tools/phone/parse-bootrec.py bootrec.bin
```

The first boot after this image measures the cold path. A second boot of the same image should show
`cs4k hit 1` in the timeline if the signature cache was reused; comparing the two timelines separates
the signature pass from the rest of the boot.

## Decision rules

- `adma2` and `pio` within a few percent, or stage 10 says `dma 0`: inspect the ADMA2 self-test error
  recorded in stage 13 before changing anything else.
- `ddr 0` with a stage-14 reason: fix DDR52 first. At roughly 10 MB/s, hashing a 2.7 GB shared cache
  alone costs about 280 s.
- Timeline `read ms` far above `hash ms`: storage bandwidth is the limit. The reverse points at CPU or
  hashing.
- A red bar at the top of the panel during the loader phase means `nativeearlyclk` failed; its return
  code identifies the clock step. Use `v34safe` (`nativeearlyclk=0`) to take that variable out.
