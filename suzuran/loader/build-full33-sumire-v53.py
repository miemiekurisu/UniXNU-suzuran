# full33 for sumire (Xperia Z5 Dual E6683), v53: loader v34 retargets PP0's tear-check row window
# from suzuran's 720x1280 rows (start_pos 1280, rd_ptr_irq 1281, wrcount 1285) to the 1080x1920
# panel's own rows (1920/1921/1925), the values msm-3.10's mdss_mdp_cmd_tearcheck_cfg() derives
# from yres.  With the old window the pipe began fetching the next frame at row 1280 of 2163 and
# rewrote rows the panel had not scanned yet: the lower-half snow.  The kernel side only gains
# diagnostics: probeFlip logs the whole PP0 tear-check block and lumiafb_pppos can repeat the
# rewrite (1 start, 2 window, 3 height) without a new boot image.  ppfix now rounds instead of
# truncating, so 148 clocks/line stays 148.  cmdline is v52's: this image is a single-variable
# test of the loader.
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
cmd = open('cmdline-v53.txt').read().strip()
print('cmdline', cmd)
subprocess.run([sys.executable, 'mkpayload2.py', 'xnu-payload-full33.bin', '--kernel', 'k-ci.macho', '--adt', 'sumire-smp8-iphone8d.adt',
                '--cmdline', cmd, '--trustcache', 'root-addon.trustcache', '--addon', 'addon.bin', '--window-mb', '736'], check=True)
subprocess.run([sys.executable, 'mkboot.py', 'Image-loader-v34-sumire', '../loader-xnu-full33-sumire-v53.img', 'xnu-payload-full33.bin', '0x50000000'], check=True)
print('IMG sha256', hashlib.sha256(open('../loader-xnu-full33-sumire-v53.img', 'rb').read()).hexdigest())
