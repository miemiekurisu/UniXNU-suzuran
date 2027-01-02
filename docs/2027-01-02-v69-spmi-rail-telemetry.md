# v69: the heartbeat now reads the three rails the USB PHY sits on

v67 and v68 taught the port to re-power itself and to retry bring-up, but if the link dies anyway
the log says nothing about *why*. It cannot, because every line after the death has to travel over
the dead link.

Two rails in the PM8994 are what the High-Speed PHY actually needs:

| rail | base (SID 1) | DTS consumer | voltage |
|---|---|---|---|
| L6  | `0x4500` | `hsphy0.vdda18`, `ssphy0.vdda18` | 1.8 V |
| L24 | `0x5700` | `hsphy0.vdda33` | 3.075 V |
| L28 | `0x5b00` | `ssphy0.vdd` | 1.0 V |

Only L28 carries `regulator-boot-on` in `msm8994-regulator.dtsi`, so the loader turns just that one
on. Linux would have voted L6 and L24 when the dwc3/hsphy drivers probed; we never do. That is the
leading explanation for a link that survives the loader, enumerates, runs for four minutes and then
stops pulling D+.

## What the driver does now

- `appendRegulator()` reads status (`+0x08`), set point (`+0x41`) and enable (`+0x46`) over
  NativeTouch's `native_spmi_read()` and appends one token each: `l6 on v78`, `l24 off! v60`.
  `off!` means the enable bit is clear and the rail is not ready either.
- The boot-record heartbeat line and the `[usb] beat` tunnel line both carry the three tokens, so
  the last heartbeat before a death says which rail gave up. The record lines went from 160 to 224
  bytes to hold them; the record format itself already stores a length, so nothing else changed.
- `@@ldo [<base>...]` dumps type, subtype, status, range, set point, mode and enable for the three
  default rails, or for any PM8994 base passed in hex.

## Reading it

- `l6 off` / `l24 off` before the first death -> the loader never voted them and nothing else did:
  turn them on in `usbPower()`.
- all three `on` right up to the last heartbeat -> the rails are not the story and the collapse is
  in the controller's own power domain (GDSC) or its AXI path, which v67's `repower` snapshot covers.
- `l28 ... !` (not ready) while the others are on -> the QMP rail is the one to chase, and the
  console is on the HS PHY so this would be surprising.

Image: `suzuran/loader-xnu-full33-sumire-v69.img`
kernel `2971f6b4…`, img sha256 `9de2eb14b034831bbfab365501cbd606b7529ff6dd24f7c3244f68d1755efbd1`,
loader v35 (the BIMC vote), cmdline unchanged from v61.
