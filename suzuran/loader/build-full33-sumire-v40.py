#!/usr/bin/env python3
# full33 for sumire (Xperia Z5 Dual E6683), v40: v39 plus recoverable storage probes, a boot record that can open after setup, and persistent console-log retries.
# sdhciddr=0 keeps the card at 50 MHz SDR, which is what Sony's own kernel runs this eMMC at (msm8994.dtsi
# enables sdhc_1 without ever declaring qcom,bus-speed-mode, so MMC never selects DDR); cs4kcache=2 rebuilds
# the 4K code-signature hash cache instead of loading the file a boot with late-CRC reads may have poisoned.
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
cmd = open('cmdline-v40.txt').read().strip()
print('cmdline', cmd)
subprocess.run([sys.executable, 'mkpayload2.py', 'xnu-payload-full33.bin', '--kernel', 'k-ci.macho', '--adt', 'sumire-smp8-iphone8d.adt',
                '--cmdline', cmd, '--trustcache', 'root-addon.trustcache', '--addon', 'addon.bin', '--window-mb', '736'], check=True)
subprocess.run([sys.executable, 'mkboot.py', 'Image-loader-v33-sumire', '../loader-xnu-full33-sumire-v40.img', 'xnu-payload-full33.bin', '0x50000000'], check=True)
print('IMG sha256', hashlib.sha256(open('../loader-xnu-full33-sumire-v40.img', 'rb').read()).hexdigest())