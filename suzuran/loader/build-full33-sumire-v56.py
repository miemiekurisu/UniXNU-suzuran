# full33 for sumire (Xperia Z5 Dual E6683), v56: the flip wait now watches a counter that is
# actually counting, and says which one on the kernel log.
#
# v55 left one suspect untouched: flipTo() ended its wait on PP_LINE_COUNT wrapping, but the
# register AOSP reads as the read pointer is PP_INT_COUNT_VAL (mdss_mdp_intf_cmd.c:
# mdss_mdp_cmd_line_count, [VSYNC_INIT_VAL, SYNC_CONFIG_HEIGHT] with the wrap at height). If
# LINE_COUNT is frozen in the state the bootloader leaves PP0 in, every flip burns its full
# 20 ms and the CPU writes the old buffer while the panel is still scanning it. v56 samples both
# counters plus the staged address, ends the wait when either counter has run one panel frame,
# logs which signal fired, and samples both counters once at boot so the log answers the
# question before the first flip. lumiafb_latchmode (and @@fb latch/mode at runtime) picks the
# signals; the default is all of them.
#
# The cmdline is v55's unchanged, so display behaviour differs only by the driver:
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
print('kernel', len(k), hashlib.sha256(k).hexdigest())
open('k-ci.macho', 'wb').write(k)
cmd = open('cmdline-v56.txt').read().strip()
print('cmdline', cmd)
subprocess.run([sys.executable, 'mkpayload2.py', 'xnu-payload-full33.bin', '--kernel', 'k-ci.macho', '--adt', 'sumire-smp8-iphone8d.adt',
                '--cmdline', cmd, '--trustcache', 'root-addon.trustcache', '--addon', 'addon.bin', '--window-mb', '736'], check=True)
subprocess.run([sys.executable, 'mkboot.py', 'Image-loader-v34-sumire', '../loader-xnu-full33-sumire-v56.img', 'xnu-payload-full33.bin', '0x50000000'], check=True)
print('IMG sha256', hashlib.sha256(open('../loader-xnu-full33-sumire-v56.img', 'rb').read()).hexdigest())
