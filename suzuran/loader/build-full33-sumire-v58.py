# full33 for sumire (Xperia Z5 Dual E6683), v58: v57 plus one fix, both switchable while the
# phone runs so one boot can measure them.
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
# 3. v58: presentFitted's canvas copy reads fScaleStride bytes from every surface row, so it now
#    requires the surface itself (width, height, bytesPerRow) to hold the canvas - w/h are the
#    layer's rectangle in the presented frame and say nothing about the surface layout.  Without
#    that check a layer stretched to the canvas shear-copied its rows and read past the buffer.
#    No behaviour change for the frames the scale takes (one full-canvas layer); @@fb mode's help
#    now names 0x10.
#
# The cmdline is v55/v56's unchanged, so a boot of v58 with no @@ command behaves like v56:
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
assert b'int back to start' in k, 'this kernel predates v58 (@@fb mode help)'
assert b'came back to its start' in k, 'this kernel predates v57 (no 16-bit counter wait)'
print('kernel', len(k), hashlib.sha256(k).hexdigest())
open('k-ci.macho', 'wb').write(k)
cmd = open('cmdline-v58.txt').read().strip()
print('cmdline', cmd)
subprocess.run([sys.executable, 'mkpayload2.py', 'xnu-payload-full33.bin', '--kernel', 'k-ci.macho', '--adt', 'sumire-smp8-iphone8d.adt',
                '--cmdline', cmd, '--trustcache', 'root-addon.trustcache', '--addon', 'addon.bin', '--window-mb', '736'], check=True)
subprocess.run([sys.executable, 'mkboot.py', 'Image-loader-v34-sumire', '../loader-xnu-full33-sumire-v58.img', 'xnu-payload-full33.bin', '0x50000000'], check=True)
print('IMG sha256', hashlib.sha256(open('../loader-xnu-full33-sumire-v58.img', 'rb').read()).hexdigest())
