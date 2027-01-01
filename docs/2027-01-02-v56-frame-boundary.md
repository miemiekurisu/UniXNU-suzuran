# v56: a flip now waits for a frame boundary it can actually see

2027-01-02. v55 is built and has not been run yet; this note is what v56 changes and why, all of
it read out of the Sony open-source kernel in `repos/android_kernel_sony_msm8994`
(`git show HEAD:<path>`) rather than guessed.

## What AOSP guarantees, and what it waits on

`mdss_mdp_ctl.c` flushes first and only then calls the interface's `display_fnc`
(`mdss_mdp_cmd_kickoff`). In kickoff, with autorefresh already running, AOSP does **not**
write `CTL_START` again; it either returns straight away (no pending frame) or, when
`autorefresh_init || autorefresh_off_pending`, blocks on `wait_for_completion(readptr_done)`.
That completion is posted by the pingpong read-pointer interrupt: the frame the panel is
scanning has reached its end, so the buffer the CPU was about to reuse is no longer being read.
Nothing in that path polls a "line counter" and hopes.

The register behind it is `PP_INT_COUNT_VAL (0x014)`, decoded by
`mdss_mdp_intf_cmd.c:mdss_mdp_cmd_line_count()`:

```c
init   = read(PP_VSYNC_INIT_VAL)     & 0xffff;   /* 1920 for this panel */
height = read(PP_SYNC_CONFIG_HEIGHT) & 0xffff;   /* 0xfff0 by default */

cnt = read(PP_INT_COUNT_VAL) & 0xffff;
if (cnt < init) cnt += (height - init);           /* wrapped at height */
else            cnt -= init;
```

so the counter runs over `[init, height]` and wraps at `height`, and the value AOSP compares
against is the offset from `init`, not the raw register. `PP_LINE_COUNT (0x2c)`, which this
driver watched until v55, is a different register with different semantics and may not move at
all in the state the bootloader leaves PP0 in.

## Why that mattered here

`flipTo()` writes `SRC0_ADDR`, flushes, and then needs to know that the pipe has left the buffer
it is about to be handed back to the renderer. Until v55 it waited for `PP_LINE_COUNT` to wrap,
or for `SSPP_CURRENT_SRC0_ADDR` to read back the new address after having been seen on the old
one. If `LINE_COUNT` is frozen in this configuration the first condition can never fire, the
wait runs its full 20 ms on every flip, and the CPU ends up writing the old buffer while the
panel is still scanning it - a few milliseconds of snow on the rows below the write pointer,
which is exactly the symptom.

## What v56 does

All of it is in `NativeDisplay`, none of it in the loader:

- `flipTo()` samples **both** counters plus the address pair, and treats "this counter has run
  one panel frame (2163 lines) past where it started" as a frame boundary. That works whether
  the counter wraps at `height` or at `0x10000`, and it does not assume which register is live.
- The log names the signal that ended the wait (`int`, `line`, `address`, or `waited a frame
  blindly`) and prints both counters' first and last values, so a frozen counter is visible
  instead of inferred.
- `probeFlip()` samples both counters over 8 ms once at boot and logs `line runs`/`line FROZEN`
  and `int runs`/`int FROZEN`. That single line answers the question before the first flip.
- `lumiafb_latchmode` picks the signals (bit 0 `INT_COUNT_VAL`, bit 1 `LINE_COUNT`, bit 2 the
  address pair, bit 3 the plain timed wait; 0 = all four). The same two knobs are reachable at
  runtime through the USB command channel, because a wrong guess should not cost a reboot.

## Reading the result on the handset

```
python3 tools/phone/usb-cmd.py '@@fb show'        # same dump as @@pp, plus latch mode/break
python3 tools/phone/usb-cmd.py '@@fb latch 0'     # turn the wait off entirely
python3 tools/phone/usb-cmd.py '@@fb latch 4e20'  # 20000 us
python3 tools/phone/usb-cmd.py '@@fb mode 1'      # trust INT_COUNT_VAL only
python3 tools/phone/usb-cmd.py '@@fb mode 2'      # trust LINE_COUNT only
python3 tools/phone/usb-cmd.py '@@fb mode 8'      # timed wait only (the v55 behaviour)
```

`@@fb latch`/`@@fb mode` take hex. Then read the flip lines in the kernel log:

- `int crossed a frame` and no `TIMEOUT` counters climbing: the read pointer is live and the
  wait is now frame-accurate. If the lower-half snow is gone, this is the fix; the next loader
  can drop the 20 ms wait and the flips should also get faster.
- `line FROZEN` in the boot line and `int runs`: the old code was waiting on a dead register.
- Both `FROZEN`: PP0 is not scanning in a way these counters reflect (autorefresh off, or the
  tear check disarmed). Check `@@pp`: `auto 0x...` must have bit 31 set, `tear` must be 1.
- `address followed the pipe` only: the staged register is not an alias, and the pipe does latch
  at the boundary; the address pair alone is then the cheapest signal.

## Rollback

v56 changes no boot image. `fastboot boot` v55 or v54 again, or stay on v56 and use
`@@fb mode 8` to get exactly the v55 wait back without rebooting.

## Two more knobs, because the MDP's AXI attributes are also board data

`msm8994-mdss.dtsi:qcom,mdp-settings` (the node sumire gets through `msm8994-mtp.dtsi`)
writes twelve MDP registers at init; `mdss_mdp.c:mdss_hw_init()` applies them right after
`mdss_hw_rev_init()`. Four bits per client choose the AXI memory type the pipe's reads and
writes use. The table this loader inherited from the suzuran bring-up disagrees with sumire's
own DTS in two of them:

```
offset    sumire (msm8994-mdss.dtsi)   loader (top_regs, from suzuran)
0x0117c   0x00005555                   0x0000ffff
0x01184   0xc000ff00                   0x0000ff00
0x011e4   0x00000000                   never written
```

If the pipe fetches with an attribute that does not match how the CPU mapped the same memory,
it can read stale lines no matter how well the flip is synchronised - so this is worth ruling
out before attributing the remaining snow to the tear check. Both are reachable live:

```
python3 tools/phone/usb-cmd.py '@@mdpset 1'      # sumire's own DTS values
python3 tools/phone/usb-cmd.py '@@mdpset 0'      # back to the loader's
python3 tools/phone/usb-cmd.py '@@mdw 0x117c 0x5555'
python3 tools/phone/usb-cmd.py '@@md 0xfd90117c 4'   # read it back
```

`@@mdw` writes any word inside the 512 KiB of MDSS that `flipTo()` has already mapped and
prints the readback; `@@md` already reads any address in the command windows.
