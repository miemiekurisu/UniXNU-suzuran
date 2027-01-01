# full33 for sumire (Xperia Z5 Dual E6683), v54: the kernel keeps loader v34's PP0 tear-check
# window and adds the host -> device command channel on the CDC bulk OUT endpoint (NativeUsbDevice:
# @@pp / @@ppw / @@md, tools/phone/usb-cmd.py on the Mac side), plus the sumire panel constants:
# the digitizer reports 1079x1919 (kitakami_common preset_x_max/y_max), so NativeTouch/NativeHID
# no longer scale through the Lumia's 1440x2560.  Everything else is v53's: same loader, same
# cmdline, so a boot that regresses points at the USB/touch changes alone.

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
cmd = open('cmdline-v54.txt').read().strip()
print('cmdline', cmd)
subprocess.run([sys.executable, 'mkpayload2.py', 'xnu-payload-full33.bin', '--kernel', 'k-ci.macho', '--adt', 'sumire-smp8-iphone8d.adt',
                '--cmdline', cmd, '--trustcache', 'root-addon.trustcache', '--addon', 'addon.bin', '--window-mb', '736'], check=True)
subprocess.run([sys.executable, 'mkboot.py', 'Image-loader-v34-sumire', '../loader-xnu-full33-sumire-v54.img', 'xnu-payload-full33.bin', '0x50000000'], check=True)
print('IMG sha256', hashlib.sha256(open('../loader-xnu-full33-sumire-v54.img', 'rb').read()).hexdigest())
