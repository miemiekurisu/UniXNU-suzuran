# v65/v67: the USB link dies 24 s after the port appears, and what to do instead of giving up

## What v61 measured

The console port appeared at 221.8 s, heartbeats every 5 s read `configured 1` with a sane
`DSTS`, and at 244.744 s the log stopped in the middle of a line. After that:

* the file did not grow for 90 s, and a raw read of `/dev/cu.usbmodem2112401` returned 0 bytes
  even after the 20 s TRB retirement, so the host was not the one that stopped reading;
* the phone disappeared from `ioreg -p IOUSB` entirely;
* unplugging and replugging the cable did not bring it back.

A USB device only exists on the bus while it asserts the D+ pull-up, so the device side stopped
presenting itself. Nothing the host does brings that back, which is why every recovery in this
project so far needed a power cycle.

The death lands in the middle of launchd's early boot tasks, i.e. when the AP first goes idle.
The last healthy heartbeat (241.8 s) is ordinary: `dsts 0083fdb0 dcfg 00080830 dalepena 0000009b`.

## What the DTS says the PHY needs

From `msm8994.dtsi` and `msm8994-kitakami_common.dtsi` (Android 3.10 tree, branch `cm-14.1`):

* `hsphy0` (`f92f8800`, inside the dwc3 window) takes `vdd` = PM8994 S2 corner, `vddcx` = S1
  corner, `vdda18` = **L6 (1.8 V)**, `vdda33` = **L24 (3.075 V)**, and the sleep clock
  `gcc_usb2_hs_phy_sleep_clk`; sumire overrides `qcom,hsphy-init` to `0x00FBDFA7`;
* `ssphy0` (QMP, `f9b38000`) takes `vdd` = **L28 (1.0 V)**, `vdda18` = L6, plus the aux, pipe,
  cfg-ahb and reset clocks;
* `usb3` is `USB3_GDSC-supply = <&gdsc_usb30>`, and `maximum-speed = "high-speed"` on sumire, so
  the console never touches the SS PHY;
* in `msm8994-regulator.dtsi` only **L28** is `regulator-boot-on` (with a 10 mA proxy consumer).
  L6 and L24 are ordinary LDOs with an init voltage and no always-on flag, so their state is
  whatever the RPM's own image leaves them at.

The loader votes L28 already (it is the panel's 1.0 V rail), but votes nothing for L6 or L24.
That is a candidate for the collapse, and `usbPower()` now prints enough to tell.

## v65: look before rebuilding

`Controller::usbPower()` runs at the top of `bringUp()` and:

* reads `gdsc_usb30` at GCC+`0x1e84`, and if `PWR_ON` (bit 31) is clear, clears `SW_COLLAPSE`
  (bit 0) and polls `PWR_ON` for 100 x 100 us, the way `gdsc.c` does;
* reads and, if bit 0 is clear, sets the enable bit of seven branch clock CBCRs: USB30 master
  (`0x3c8`), sleep (`0x3cc`), mock UTMI (`0x3d0`), `SYS_NOC_USB3_AXI` (`0x3fc`), USB3 PHY aux
  (`0x1408`), USB3 PHY pipe (`0x140c`), USB PHY cfg AHB2PHY (`0x1a84`), all inside the GCC
  window at `0xfc400000`;
* logs every one of them on one line, so the console says which side was actually down.

## v67: retry instead of narrating

v65 logged an all-ones core window once and then only narrated it. v67 (same loader and cmdline
as v65) adds two retries:

* while `GCTL` reads `0xffffffff`, `usbPower()` is called every 15 s. The first eight attempts are
  logged (`usb: repower n: usb power gdscr ...`). If `PWR_ON` comes back and `GCTL` stops reading
  all ones, the supervisor forgets the endpoints, drops the state machine and calls `bringUp()`,
  then logs `usb: reconnected after a repower, dsts ...`;
* a failed bring-up is retried every 10 s instead of being permanent, so one bad attempt at a bad
  moment no longer leaves the console dead for the rest of the boot.

### Reading the outcome

* `usb: reconnected after a repower` and the console keeps running: the domain was only gated and
  this side can undo it. The link supervisor from v63 is then enough and the next job is to find
  what gates it.
* `usb: repower n: ... gdscr 00000000 ...` with `PWR_ON` never coming back: the rail is not
  reachable from the AP at all, i.e. the vote has to be placed in the loader (RPM LDOA for L6 and
  L24, both sets) or the RPM is collapsing it behind us.
* `gdscr` reading `80000000` (PWR_ON set) while `GCTL` still reads all ones: the GDSC is fine and
  the dark window is the AXI/NoC path or the core's own clock, which moves the search to
  `SYS_NOC_USB3_AXI` and the RPM's CX vote.

## Images

| image | loader | kernel |
|---|---|---|
| `loader-xnu-full33-sumire-v65.img` | v35 BIMC | `7428b208...`, `e5d06ba3...` |
| `loader-xnu-full33-sumire-v66.img` | v34 | `7428b208...`, `52a97829...` |
| `loader-xnu-full33-sumire-v67.img` | v35 BIMC | `0f76855b...`, `cb9d5bf1...` |
| `loader-xnu-full33-sumire-v68.img` | v34 | `0f76855b...`, `d487cfbf...` |

v67 is the one to boot first: it contains v65's dump and, if the rail answers, recovers the link.
`tools/phone/boot-collect.py` types `@@ver @@cpu @@mem @@pipe @@pp @@chg @@fb show` as soon as the
first heartbeat arrives, because 24 s is not enough to type them by hand.

## The console no longer has to survive: NATLOG has the same lines

`NativeSdhci` writes the kernel console ring to the end of the `ios` partition once a second
(`kConsoleLogBlocks` = 65 536 blocks, header block first, magic `NATLOG01`), and `sdhcirw=1` is
already in the cmdline. So the lines that matter here - the heartbeats after 244 s and every
`usb: repower n:` - are on the medium even when the USB link never comes back. Open the ring from
TWRP after a boot attempt:

    adb shell 'blockdev --getsz /dev/block/mmcblk0p42'      # N
    adb exec-out "dd if=/dev/block/mmcblk0p42 bs=512 skip=$((N-65537)) count=65537" > natlog.bin
    python3 scripts/read-natlog.py natlog.bin --all > boot.txt

`tools/phone/pull-natlog.sh` does the same through `adb_root`, which only works where adbd is
already root (TWRP). This is why a dead link is no longer a dead end: the next boot is read from
the card, not from the cable.
