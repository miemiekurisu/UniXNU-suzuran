// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// The DWC3 device controller of the Sony Xperia Z5 Dual (E6683, sumire, MSM8994).
//
// The phone's own bootloader brought this controller up in device mode to serve fastboot,
// and it is still in that mode when XNU starts (the cable that carried the boot image is
// still attached). So v0 keeps what the firmware programmed and adds only what the device
// role needs: an event ring, a core soft reset that leaves the mode alone, EP0 and the
// control transfers a host uses to enumerate. Every register and sequence here is quoted
// from repos/android_kernel_sony_msm8994 (drivers/usb/dwc3/{core.c,gadget.c,ep0.c},
// drivers/usb/phy/phy-msm-hsusb.c); Dwc3Regs.h carries the per-constant citations.
#ifndef NATIVE_USB_CONTROLLER_H
#define NATIVE_USB_CONTROLLER_H

#include <stddef.h>
#include <stdint.h>

#include "Dwc3Regs.h"

class IOBufferMemoryDescriptor;
class IOMemoryMap;

namespace usb {

// One memory-mapped register window, the same recipe NativeCpuClock uses: a physical range
// described as an IOMemoryDescriptor, mapped cache-inhibited, written through with a dsb.
struct Window {
    IOMemoryMap *map;
    volatile uint8_t *base;

    Window() : map(nullptr), base(nullptr) {}
    bool open(uint64_t phys, uint64_t size);
    void close();
    bool valid() const { return base != nullptr; }
    uint32_t read(uint32_t offset) const;
    void write(uint32_t offset, uint32_t value);
};

// One event from the ring, decoded per core.h's dwc3_event_type / dwc3_event_devt /
// dwc3_event_depevt bitfields (all little-endian, one 32-bit word of flags then three
// payload words this driver does not use).
struct Event {
    bool device;            // is_devspec and type == DEV
    uint32_t deviceEvent;   // when device: Disconnect, USBRst, ConnectDone, ...
    uint8_t endpoint;       // when !device: physical endpoint number
    uint8_t endpointEvent;  // XferComplete, XferNotReady, ...
    uint8_t status;         // XferNotReady: CONTROL_DATA or CONTROL_STATUS
};

// Where a line goes besides IOLog. The console log only exists once the whole storage stack
// is up, so everything this driver learns before that would be lost; the driver hands these
// lines to NativeSdhci's boot-record ring, which survives a stop or a power cut.
typedef void (*LineSink)(void *context, uint32_t stage, const char *line);

class Controller {
public:
    // Boot-record stages this driver writes; tools/phone/parse-bootrec.py has the names.
    enum Stage : uint32_t {
        kStageWindow = 40,   // windows, PHY and core as the firmware left them
        kStageCore = 41,     // what the soft reset and the device-mode setup came to
        kStageEp0 = 42,      // EP0 armed, link state
        kStageEnum = 43,     // one line per enumeration step
    };

    Controller();
    ~Controller();

    void setSink(LineSink sink, void *context)
    {
        sink_ = sink;
        sinkContext_ = context;
    }

    // Maps the windows and logs the firmware's state, read-only: nothing is written here,
    // so a controller that is already enumerating is never disturbed by a survey.
    bool survey();
    // Allocates the rings, resets the core, selects device mode and arms EP0. From here the
    // host sees a device appear on the bus.
    bool bringUp();
    // Linux's clock driver keeps the USB30 GDSC and the DWC3 branch clocks on; nothing in XNU
    // does. bringUp() calls this first so a collapsed domain or a gated branch is repaired
    // before the state machine runs, and the line says what the registers read.
    bool usbPower(char *line, size_t capacity, bool *turnedOn = nullptr);
    // Drains the event ring, returning how many events landed in `out`.
    uint32_t poll(Event *out, uint32_t max);

    uint32_t read(uint32_t offset) const { return core_.read(offset); }
    void write(uint32_t offset, uint32_t value) { core_.write(offset, value); }

    // gadget.c: dwc3_send_gadget_ep_cmd, including its 1500 x udelay(1) wait and its
    // "0x2000 in the completed command is an error" rule. 0 ok, -1 timeout, -2 command error.
    int endpointCommand(uint8_t endpoint, uint32_t command, uint32_t param0, uint32_t param1 = 0,
                        uint32_t param2 = 0);

    // ep0.c: dwc3_ep0_start_trans. `slot` is the physical endpoint (0 = OUT, 1 = IN for
    // control), one TRB each so the two directions never share a descriptor.
    bool startTransfer(uint8_t slot, uint64_t buffer, uint32_t length, uint32_t trbType);
    uint32_t transferRemaining(uint8_t slot) const;   // TRB size[23:0] once completed
    uint32_t transferStatus(uint8_t slot) const;      // TRB size[31:28]; 2 = SETUP pending

    uint8_t *bounce() const { return bounce_; }
    uint64_t bouncePhys() const { return bufferPhys_ + kBounceOffset; }
    uint32_t bounceBytes() const { return dwc3::kEp0BounceBytes; }

    // ep0.c re-arms the SETUP stage after every control transfer completes; EP0's state
    // machine is the caller, so this is part of the controller's public surface.
    bool armSetup();

    bool ready() const { return up_; }
    // The link supervisor in NativeUsbDevice pushes the state machine back through bringUp()
    // when the host can no longer see the device; bringUp() returns early while up_ is set.
    void setDown() { up_ = false; }
    // True once the core window answers: the register reads below are only safe after that.
    bool available() const { return core_.valid(); }

    // false (the default) takes the controller over where the firmware left it: no core soft
    // reset and no PHY soft resets, because the PHY programming that made fastboot enumerate
    // cannot be reproduced from here. true replays the kernel's full reset path instead.
    void setResetMode(bool reset) { reset_ = reset; }

    // IOLog plus the sink, in that order: the console line is immediate, the ring entry is
    // retried by the caller until the storage stack answers.
    void note(uint32_t stage, const char *text);

    // Enables the CDC data endpoints the configuration descriptor declares. The host only names
    // them by picking configuration 1, so this runs on SET_CONFIGURATION and not before it.
    bool configureData(char *line, size_t capacity);
    // The console tunnel: one bulk IN transfer at a time out of a buffer the core can read. The
    // caller copies a chunk in, starts it, and waits for logComplete() from the event loop.
    bool logReady() const { return logReady_; }
    bool logIdle() const { return !logBusy_; }
    uint8_t *logBuffer() { return log_; }
    // One byte short of a whole number of 512-byte packets: a bulk IN transfer only ends on the
    // host's side when the device sends a short packet, and a chunk of exactly 1024 bytes would
    // leave the host waiting for the rest of the read it asked for.
    uint32_t logCapacity() const { return kLogBytes - 1; }
    bool startLogTransfer(uint32_t count);
    void logComplete() { logBusy_ = false; }
    // Host -> device commands ride the bulk OUT endpoint. One 512-byte TRB stays armed; the
    // caller parses the completed block and arms the next one.
    uint8_t *commandBuffer() { return cmd_; }
    uint32_t commandCapacity() const { return kCommandBytes; }
    bool commandIdle() const { return !outBusy_; }
    uint32_t commandArmed() const { return outArmed_; }
    bool startCommandTransfer(uint32_t count);
    void commandComplete() { outBusy_ = false; }
    // A host that never reads leaves a bulk IN TRB queued forever; gadget.c retires it with
    // ENDTRANSFER, and so does this driver when the tunnel has waited too long.
    void endLogTransfer();
    // A bus reset takes the endpoints back to their reset state (no DEPCFG, no resources), so
    // the next SET_CONFIGURATION has to run configureData() again.
    void forgetDataEndpoints()
    {
        logBusy_ = false;
        logReady_ = false;
        outBusy_ = false;
        outArmed_ = 0;
    }

private:
    enum : uint32_t {
        kEventOffset = 0,
        kTrbOffset = dwc3::kEventBufferBytes,   // 4096, 16-byte aligned
        // One 16-byte TRB per physical endpoint: the data endpoints are 3, 4 and 7, so the pool
        // has to reach slot 7 even though only slots 0 and 1 are used during enumeration.
        kTrbSlots = 8,
        kBounceOffset = kTrbOffset + kTrbSlots * 16,           // 4224, the EP0 bounce buffer
        kLogOffset = kBounceOffset + dwc3::kEp0BounceBytes,    // 6272, the console tunnel block
        kLogBytes = 1024,
        kCommandOffset = kLogOffset + kLogBytes,               // 7296, host -> device commands
        kCommandBytes = 512,
        kAllocationBytes = 8192,
    };

    bool allocate();
    void release();
    bool phyPrepare(char *line, size_t capacity);
    bool qscratchInit(char *line, size_t capacity);
    bool coreReset(char *line, size_t capacity);
    bool selectDeviceMode(char *line, size_t capacity);
    bool eventRing(char *line, size_t capacity);
    bool configureEp(uint8_t endpoint, uint32_t maxPacket, uint32_t type, bool startConfig,
                     char *line, size_t capacity);
    // Clearing RUN_STOP removes the D+ pull-up: the disconnect a host needs before it will
    // enumerate us again. gadget.c runs exactly this transition in dwc3_gadget_run_stop.
    bool haltDevice(char *line, size_t capacity);
    bool deviceSoftReset(char *line, size_t capacity);
    bool connectLink(char *line, size_t capacity);

    Window core_;
    Window phy_;
    Window tcsr_;
    Window gcc_;

    IOBufferMemoryDescriptor *memory_;
    uint8_t *buffer_;
    uint64_t bufferPhys_;
    uint8_t *events_;
    uint8_t *trbs_;
    uint8_t *bounce_;
    uint8_t *log_;
    uint64_t logPhys_;
    uint8_t *cmd_;
    uint64_t cmdPhys_;
    uint32_t eventPos_;
    bool up_;
    bool reset_;
    bool logBusy_;
    bool logReady_;
    bool outBusy_;
    uint32_t outArmed_;

    LineSink sink_;
    void *sinkContext_;
};

}   // namespace usb

#endif   // NATIVE_USB_CONTROLLER_H
