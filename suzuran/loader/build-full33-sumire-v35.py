#!/usr/bin/env python3
# full33 for sumire (Xperia Z5 Dual E6683), v35: the previous loader and cmdline with a storage driver
# that (1) refuses a DMA read whose data CRC lands after the completion bit instead of returning corrupt
# bytes, (2) retries the DDR52 switch up to three times before falling back to 50 MHz SDR, and (3) keeps
# the boot timeline to 40 minutes (5 s, then 30 s) with the 4K page-check count and the number of periods
# the storage lock was held by another thread.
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
cmd = open('cmdline-v35.txt').read().strip()
subprocess.run([sys.executable, 'mkpayload2.py', 'xnu-payload-full33.bin', '--kernel', 'k-ci.macho', '--adt', 'sumire-smp8-iphone8d.adt',
                '--cmdline', cmd, '--trustcache', 'root-addon.trustcache', '--addon', 'addon.bin', '--window-mb', '736'], check=True)
subprocess.run([sys.executable, 'mkboot.py', 'Image-loader-v33-sumire', '../loader-xnu-full33-sumire-v35.img', 'xnu-payload-full33.bin', '0x50000000'], check=True)
print('IMG sha256', hashlib.sha256(open('../loader-xnu-full33-sumire-v35.img', 'rb').read()).hexdigest())
