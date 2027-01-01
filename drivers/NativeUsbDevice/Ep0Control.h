// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// EP0, the control pipe a host uses to enumerate this device.
//
// The state machine is the one in repos/android_kernel_sony_msm8994 drivers/usb/dwc3/ep0.c:
//   - a completed SETUP transfer is inspected: wLength == 0 makes it a two-stage transfer
//     (status only), anything else a three-stage one whose direction is bmRequestType bit 7
//     (dwc3_ep0_inspect_setup),
//   - a three-stage request starts its DATA TRB as soon as the request is answered; the
//     databook says to do that instead of waiting for XferNotReady(DATA), because back-to-back
//     SETUPs produce no such event (__dwc3_gadget_ep0_queue),
//   - the STATUS TRB starts on XferNotReady(STATUS), CONTROL_STATUS3 when the setup had a data
//     stage and CONTROL_STATUS2 when it had none (dwc3_ep0_start_control_status),
//   - STATUS completing re-arms the SETUP TRB (dwc3_ep0_complete_status),
//   - a DATA TRB that completes with SETUP_PENDING means the host abandoned the data stage for a
//     new SETUP; the status stage still has to run before SETUP can be armed again
//     (dwc3_ep0_complete_data).
// Requests outside chapter 9 and the CDC-ACM class are stalled, which is how the host learns
// that they are not supported.
#ifndef NATIVE_USB_EP0_H
#define NATIVE_USB_EP0_H

#include <stdint.h>

#include "UsbController.h"

namespace usb {

class Ep0Control {
public:
    Ep0Control() : controller_(nullptr) {}

    // The controller must already have armed the first SETUP transfer (bringUp does that).
    void attach(Controller *controller) { controller_ = controller; }
    // One event from Controller::poll; device events (bus reset, connect) are handled here too.
    void handle(const Event &event);

    bool configured() const { return configuration_ != 0; }

private:
    enum class Phase : uint8_t { Setup, Data, Status };
    enum class Await : uint8_t { Data, Status };

    void deviceEvent(uint32_t what);
    void setupComplete();
    void dataComplete(const Event &event);
    void statusComplete();
    void notReady(const Event &event);
    void dispatch();
    void standard();
    void classRequest();
    void requestIn(uint32_t bytes);                    // bytes are already in response()
    void reply(const uint8_t *bytes, uint32_t count);  // copies them into response() first
    void requestOut(uint32_t expected);
    void outData(uint32_t transferred);
    void statusStage(uint8_t endpoint);
    void restart(const char *why);

    uint8_t *setupBytes() const { return controller_->bounce(); }
    uint8_t *response() const { return controller_->bounce() + kResponseOffset; }
    uint64_t responsePhys() const { return controller_->bouncePhys() + kResponseOffset; }

    Controller *controller_;
    Phase phase_ = Phase::Setup;
    Await await_ = Await::Data;
    bool threeStage_ = false;   // the current setup has a data stage
    bool expectIn_ = false;     // that data stage goes device -> host
    uint8_t setup_[8] = {};
    uint8_t requestType_ = 0;
    uint8_t request_ = 0;
    uint16_t value_ = 0;
    uint16_t index_ = 0;
    uint16_t length_ = 0;
    uint8_t configuration_ = 0;
    uint32_t inBytes_ = 0;
    // 115200 baud, one stop bit, no parity, eight data bits: what GET_LINE_CODING reports until
    // the host sets its own.
    uint8_t lineCoding_[7] = {0x00, 0xc2, 0x01, 0x00, 0x00, 0x00, 0x08};

    enum : uint32_t {
        kResponseOffset = 8,     // the eight SETUP bytes live at bounce[0..7]
        kResponseBytes = 1984,   // 31 x 64: the rest of the 2048-byte bounce buffer
    };
};

}   // namespace usb

#endif   // NATIVE_USB_EP0_H