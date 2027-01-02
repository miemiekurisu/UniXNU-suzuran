# v71 - the console tunnel gets a power vote and a way back

v70 removed the nine-second teardown, and the log that followed showed what that teardown had
been hiding. The console ran to 115.9 s - heartbeats on time, tx at 56617 bytes, one bring-up -
then stopped in the middle of an IOK backboardd line. The phone kept booting and reached
SpringBoard, so the kernel was alive; the USB core was not executing TRBs any more.

The host side shows the same failure from the other end: set line coding returned 0xe00002ed
(kIOReturnNotResponding), control transfers on endpoint 0x00 timed out with 0 bytes, and the
driver aborted the queues on 0x02 and 0x83. The device never disconnected - the usbmodem node
survived - so this was not a cable or a pull-up problem: the core had stopped answering.

v69 re-entered bringUp() every nine seconds, and bringUp() starts with usbPower(), which
re-enables the USB30 GDSC and the seven branch clocks. v69 ran fifteen minutes. v70 removed the
teardown, nothing re-voted the power after the first bring-up, and the core died about two
minutes later - the delay an RPM idle timer would have. Nothing in XNU holds a runtime-PM vote
the way Linux's dwc3-msm does.

## Changes

1. Every heartbeat re-votes the power. usbPower() is read-mostly: it writes the GDSC only when
   PWR_ON reads back clear and a branch CBCR only when its enable bit reads back clear, so a
   five-second call is cheap. A beat that finds something off logs
   "usb power had been turned off: ..." and the register line says which of the eight came back.
   If the domain cannot be brought back at all, the driver re-attaches instead of pretending.

2. A stalled tunnel re-attaches. The twenty-second TRB retirement existed but only dropped the
   TRB. Two retirements in a row now mean the tunnel is not coming back on its own, so the driver
   runs the sequence v69 used to run every nine seconds - forgetDataEndpoints(), setDown(),
   bringUp() - and the host enumerates a fresh serial port. The log says
   "usb: the tunnel stalled twice (gsts .. dsts ..), re-attaching" followed by
   "usb: the stalled tunnel re-attached" or "... re-attach failed".

3. The beat carries the stall count: "[usb] beat N ev N tx N stall N loop N ms".

## What to look for

- grep -a beat read71.log: tx must keep growing past 120 s and stall must stay 0 in a healthy run.
- grep -a "usb power had been turned off": the GDSC or a branch clock really did idle out, and the
  vote is what keeps the console alive.
- grep -a "tunnel stalled twice": a re-attach happened; the following lines say whether the core
  came back, and the host node name changes because the device re-enumerated.
