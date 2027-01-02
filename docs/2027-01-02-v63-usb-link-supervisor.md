# v63/v64: the USB link supervisor

2027-01-02. The v61 boot lost its USB console 244.7 s in, and the loss is on the device side, not
the host: the log stopped in the middle of a line, ninety seconds later the file had not grown, a
thirty-five second raw read of `/dev/cu.usbmodem2112401` returned zero bytes, and `ioreg -p IOUSB`
no longer listed the phone at all. Replugging the cable did not bring it back, so the DWC3 stopped
asserting the pull-up; only a power cycle restores it.

## What the driver does now

`NativeUsbDevice::run()` checks the link every two seconds (tick-safe, through
`absolutetime_to_nanoseconds`):

- Three consecutive readings of `DSTS.ConnectSpeed == 0` are treated as a dead link. The driver
  logs `usb: the link is gone (...), reconnecting` to both the console and NativeSdhci's boot
  record, drops the data endpoints, clears `up_` and runs `Controller::bringUp()` again, which is
  the same halt / device soft reset / pull-up sequence the first attach used.
- A core window that reads all ones is reported once as
  `usb: the core window reads all ones (...), clock or power is off` and not retried, because no
  register write can bring back a block whose clock is gone.

The three-reading rule keeps a host-initiated re-enumeration (which also drops the connect speed
for a moment) from being mistaken for a dead link.

## Images

- `loader-xnu-full33-sumire-v63.img` — loader v35 (RPM/BIMC vote at `0xFFFFFFFF`), kernel
  `63a53ee6...`, sha256 `45276892...336965`.
- `loader-xnu-full33-sumire-v64.img` — loader v34 (no BIMC vote), same kernel, sha256
  `c90a95ec...dd8263`.

The two share one kernel, so a DDR comparison between them isolates the loader's BIMC vote.

## What the next boot decides

If the supervisor prints `the link is gone` and then `reconnected`, the core was alive and only
needed the state machine restarted. If it prints `the core window reads all ones`, the USB block
lost its clock or power and the fix has to be a clock/GDSC vote, not driver code.
