# v85: v84's CP_BOOTSTRAP_UCODE packet was right but incomplete - kgsl's cold start writes the dispatcher+booter stub of both images through the CPU windows (pm4_bstrp_size 0x06, pfp_bstrp_size 0x28) before it clears ME_HALT, and without them the ME cannot parse the packet at all: boot 84 wedged the CP the moment it was unhalted (the console stopped right after 'bootstrap: ring 0..3471' while the rest of the system booted). v85 adds the stubs and one log line per post-submit CP access so a future wedge names its register.
# v84: the A430 microcode now arrives the way the phone's own kgsl loads it - the PFP parked in its mvc (ME),(ringbuffer) loop and both images in one CP_BOOTSTRAP_UCODE packet the ME copies out of the ring (adreno_ringbuffer.c:_ringbuffer_bootstrap_ucode). The CPU's direct CP_ME_RAM/PFP_UCODE writes are gone: boot 80's ring drained while CP_SCRATCH_REG2 stayed 0, which is a bootstrap ROM skipping packets it cannot parse, not a memory path failure.
# v83: v82 plus lumiafb_zero / @@zero - the panel's pipe reads the window server's own surface (QSEED scaling it), so a frame costs no copy at all; off by default, switchable live because that is the one question worth a command instead of a boot.
# v82: the frame's 29 ms was a write-combined read of the client's surface (NativeSurface::readAddress), the pipe never took the 171 MHz divider (applyMdpClock, re-applied on the first frames with the branch on and read back), and the touch poll was 12 ms with three SPMI reads a poll (now 4 ms, keys at 31 Hz, both measured in the log).
# full33 for sumire (Xperia Z5 Dual E6683), v80: v79b plus the order kgsl actually uses. adreno.c:_soft_reset() ends by calling a4xx_regulator_enable(), so RBBM_POWER_CNTL_IP = 0x778000 and the SP/TP power wait now happen right after the reset instead of at the tail, and a4xx_start() onwards runs with SP/TP up. nativegpu_ldo picks the arrangement: 0 never touches the register, 1 (default) is the _soft_reset() order, 2 is boot 79s tail probe.
#
# v71 keeps v70's kernel change (a high-speed link reads zero in the DSTS speed field, so the
# supervisor must not tear it down every nine seconds) and adds two things the v70 boot showed it
# needed: the heartbeat re-votes usbPower() so an RPM idle cannot take the core out from under a
# live link, and a tunnel that stalls twice in a row re-attaches the device state machine instead
# of waiting forever. See docs/2027-01-02-v71-usb-power-vote-and-tunnel-recovery.md.
#
#
# v70 keeps v65s loader (v35, the BIMC vote) and the same cmdline; the kernel gains two things the
# v61 console proved it needed.  The link dies about 24 s after the port appears and the DWC3 window
# then reads all ones, i.e. clock or power, and a replug cannot bring it back because the device side
# is the one that stopped pulling D+.  The supervisor now retries usbPower() every 15 s while the
# window is dark and rebuilds the state machine if the core answers again, and a failed bring-up is
# retried every 10 s instead of being permanent.  The log therefore ends with either "the core
# answers again after a repower" or the last "repower n:" line, and both say which register moved.#
# The only loader change from v34 to v35 is one RPM request, sent with the other MMSS votes:
#   rpm_send(0, 0x326b6c63 /* MEM */, 0 /* BIMC */, 0x007A484B /* KHZ */, 0xFFFFFFFF)
# Linux's bus driver votes this clock at LONG_MAX from the first msm_bus client; the loader
# previously left it at whatever the RPM default was.  The kernel is identical to v61, so
# @@mem is the A/B measurement: same kernel, loader v34 vs v35.
#
# 1. @@mem copies 8 MiB between two kernel buffers four times and reports MiB/s with the read and
#    the write both counted.  The number says whether DDR is at a low RPM default: the loader never
#    votes the BIMC memory clock (RPM_MEM_CLK_TYPE 0x326b6c63, BIMC_CLK_ID 0), while Linux's bus
#    driver votes it LONG_MAX, i.e. the RPM's top rate.  Read it with the A57s at 633.6 and again
#    after @@cpu a57 1: a copy that follows the CPU clock is compute-bound, one that does not is
#    memory-bound.
#
# The v60 notes below still describe the runtime CPU control.
#
# 1. @@cpu reports the two clusters' PLL/mux state, the three rails (S8/S11/S2) and all eight TSENS
#    sensors.  @@cpu a57 1 raises the A57s from 633.6 to 960 MHz exactly as nativea57=960 does at
#    60 s; @@cpu a57 0 puts them back on PLL1, and a later @@cpu a57 1 takes the fast path (PLL0 is
#    still locked, only the mux moves).  The driver keeps a copy of the TSENS window so the USB
#    thread can read the sensors.
#
# 2. NativeSdhci's 16 MiB read printed a KB/s label over a value that had already been divided by
#    1024 (39 meant ~41 MB/s); the DDR52 and boot-record lines now use the same KiB/s form.
#
# The older notes below still describe what v57/v59 changed.
#
# 1. The flip wait's arithmetic was wrong.  v56 ended the wait when a counter had run "one panel
#    frame" past where it started, but it scaled the difference by SYNC_CONFIG_HEIGHT minus
#    VSYNC_INIT_VAL (2163 or 63600 depending on what the loader left) while the counters are 16 bit
#    and wrap at 0, at vtotal, or at 0xfff0.  Any wrap the arithmetic did not expect turns into a
#    difference of some 63000 and ends the wait on the first sample past it, i.e. the flip never
#    waited at all.  v57 takes the difference modulo 65536, which is right for every wrap point, and
#    adds the reading that does not need to know the wrap point at all: the counter came back to its
#    own start value (that is where TE resets it, and a free-running counter passes it once a frame).
#    Mode bit 0x10; the default is now 0x1F, and @@fb mode/latch still A/B it live.
#
# 2. lumiafb_scale (default 0, @@scale switches it live): the CPU lays the 750x1334 canvas out
#    1:1 and the panel's own pipe upscales it with QSEED (mdss_mdp_scale: SCALE_CONFIG at pipe
#    +0x204, phase steps at +0x210/+0x214, 21.21 fixed point).  That is 4.0 MB of write-combined
#    stores a frame instead of 8.3 MB plus a per-column gather - the software scale inside
#    presentFitted is the largest per-frame cost the CPU side still pays.
#
# 3. v59: presentFitted's canvas copy reads fScaleStride bytes from every surface row, so it now
#    requires the surface itself (width, height, bytesPerRow) to hold the canvas - w/h are the
#    layer's rectangle in the presented frame and say nothing about the surface layout.  Without
#    that check a layer stretched to the canvas shear-copied its rows and read past the buffer.
#    No behaviour change for the frames the scale takes (one full-canvas layer); @@fb mode's help
#    now names 0x10.
#
# The cmdline is v55/v56's unchanged, so a boot of v61 with no @@ command behaves like v59:
#   lumiafbmdpclk=171   MDP_CMD_RCGR from GPLL0/7 (85.71 MHz) to GPLL0/3.5 (171.43 MHz).
#   lumiafb_ppfix=1     re-derive clks/line from the counter and the panel's vtotal.
# lumiafbtelock is still default-off; '@@ppw 0x04 0x180094' / '@@ppw 0x08 0xfff0' try it live.

import hashlib, subprocess, sys, zipfile
src = sys.argv[1]
if src.endswith('.zip'):
    z = zipfile.ZipFile(src); names = [n for n in z.namelist() if n.endswith('kernel.macho')]
    assert names, z.namelist(); k = z.read(names[0])
else:
    k = open(src, 'rb').read()
assert k[:4] == b'\xcf\xfa\xed\xfe', 'not a 64-bit Mach-O'
assert b'NativeAddon: archive of' in k, 'this kernel has no NativeAddon'
assert b'canvas copies' in k, 'this kernel predates v57 (no lumiafb_scale)'
assert b'int back to start' in k, 'this kernel predates v59 (@@fb mode help)'
assert b'came back to its start' in k, 'this kernel predates v57 (no 16-bit counter wait)'
assert b'@@cpu temp a53' in k, 'this kernel predates v60 (no @@cpu report)'
assert b'@@ cpu a57 %u -> %d' in k, 'this kernel predates v60 (no @@cpu a57)'
assert b'@@ mem: %llu MiB/s' in k, 'this kernel predates v61 (no @@mem)'
assert b'the core answers again after a repower' in k, 'this kernel predates v70 (no repower retry)'
assert b'the tunnel stalled twice' in k, 'this kernel predates v71 (no tunnel recovery)'
assert b'usb power fell out from under the link' in k, 'this kernel predates v71 (no power vote)'
assert b'mdpclk: cfg' in k, 'this kernel predates v72 (no @@clk command)'
assert b'usb: usb power gdscr %08x master' in k, 'this kernel predates v65 (no usbPower)'
assert b'bring-up retry' in k, 'this kernel predates v70 (no bring-up retry)'
assert b'soft reset released' in k, 'this kernel predates v79 (no soft reset)'
assert b'parking the PFP and starting' in k, 'this kernel predates v84 (no ME bootstrap load)'
assert b'loading the PM4 and PFP bootstrap stubs' in k, 'this kernel predates v85 (no bootstrap stubs)'
assert b'bootstrap submitted (wptr' in k, 'this kernel predates v85 (no per-access bootstrap log)'
assert b'soft reset skipped' in k, 'this kernel predates v79b (no nativegpu_reset)'
assert b'probe skipped' in k, 'this kernel predates v79b (no nativegpu_probe)'
assert b'nativegpu_ldo' in k, 'this kernel predates v80 (no nativegpu_ldo)'
assert b'taking SP/TP out of collapse' in k, 'this kernel predates v80 (no _soft_reset order)'
assert b'read bench' in k, 'this kernel predates v82 (no cached read of the surface)'
assert b'worst gap' in k, 'this kernel predates v82 (no touch poll telemetry)'
assert b'the pipe now runs at the boot argument' in k, 'this kernel predates v82 (no applyMdpClock read-back)'
assert b'zero %u: %s, pipe' in k, 'this kernel predates v83 (no zero-copy scanout)'
assert b'@@ zero %u' in k, 'this kernel predates v83 (no @@zero)'
print('kernel', len(k), hashlib.sha256(k).hexdigest())
open('k-ci.macho', 'wb').write(k)
cmd = open('cmdline-v85.txt').read().strip()
print('cmdline', cmd)
subprocess.run([sys.executable, 'mkpayload2.py', 'xnu-payload-full33.bin', '--kernel', 'k-ci.macho', '--adt', 'sumire-smp8-iphone8d.adt',
                '--cmdline', cmd, '--trustcache', 'root-addon.trustcache', '--addon', 'addon.bin', '--window-mb', '736'], check=True)
subprocess.run([sys.executable, 'mkboot.py', 'Image-loader-v35-sumire', '../loader-xnu-full33-sumire-v85.img', 'xnu-payload-full33.bin', '0x50000000'], check=True)
print('IMG sha256', hashlib.sha256(open('../loader-xnu-full33-sumire-v85.img', 'rb').read()).hexdigest())
