# full33 for sumire (Xperia Z5 Dual E6683), v55: NativeDisplay can now move two things the loader
# fixed at bring-up, both read out of the Sony kernel rather than guessed.
#   lumiafbmdpclk=171   MDP_CMD_RCGR from GPLL0/7 (85.71 MHz) to GPLL0/3.5 (171.43 MHz). ftbl_mdp_clk_src[]
#                       in clock-mmss-8994.c lists 85.71 MHz as the lowest OPP; a 1080x1920 pipe that PP
#                       autorefresh re-fetches every vsync wants 124 Mpx/s, more than 85.71 MHz can push.
#   lumiafbtelock=1     PP_SYNC_CONFIG_VSYNC |= BIT(20) and SYNC_CONFIG_HEIGHT = 0xfff0, which is what
#                       mdss_mdp_intf_cmd.c does for a panel with qcom,mdss-dsi-te-using-te-pin (sumire is
#                       one); without it the tear-check counter free-runs instead of following TE.
# This image enables only the clock: telock can be toggled live from the host with
# '@@ppw 0x04 0x180094' / '@@ppw 0x08 0xfff0', so one boot tests both and attributes the result.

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
cmd = open('cmdline-v55.txt').read().strip()
print('cmdline', cmd)
subprocess.run([sys.executable, 'mkpayload2.py', 'xnu-payload-full33.bin', '--kernel', 'k-ci.macho', '--adt', 'sumire-smp8-iphone8d.adt',
                '--cmdline', cmd, '--trustcache', 'root-addon.trustcache', '--addon', 'addon.bin', '--window-mb', '736'], check=True)
subprocess.run([sys.executable, 'mkboot.py', 'Image-loader-v34-sumire', '../loader-xnu-full33-sumire-v55.img', 'xnu-payload-full33.bin', '0x50000000'], check=True)
print('IMG sha256', hashlib.sha256(open('../loader-xnu-full33-sumire-v55.img', 'rb').read()).hexdigest())
