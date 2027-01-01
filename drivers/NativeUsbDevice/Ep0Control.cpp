// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>

#include "Ep0Control.h"
#include "UsbDescriptors.h"

namespace usb {
namespace {

constexpr uint8_t kTypeClass = 0x20;
constexpr uint8_t kTypeMask = 0x60;
constexpr uint8_t kRecipientMask = 0x1f;
constexpr uint8_t kRecipientDevice = 0;
constexpr uint8_t kRecipientEndpoint = 2;
constexpr uint8_t kDirectionIn = 0x80;

constexpr uint16_t kFeatureEndpointHalt = 0;
constexpr uint16_t kFeatureRemoteWakeup = 1;

constexpr uint8_t kDescriptorDeviceQualifier = 6;

uint32_t roundUp(uint32_t value, uint32_t multiple)
{
    return (value + multiple - 1) / multiple * multiple;
}

const char *speedName(uint32_t speed)
{
    switch (speed) {
    case 0: return "high";
    case 1: return "full2";
    case 2: return "low";
    case 3: return "full1";
    case 4: return "super";
    default: return "?";
    }
}

}   // namespace

void Ep0Control::handle(const Event &event)
{
    if (event.device) {
        deviceEvent(event.deviceEvent);
        return;
    }
    if (event.endpoint > 1) return;   // the data endpoints are not enabled yet

    switch (event.endpointEvent) {
    case dwc3::kDepEvtXferComplete:
        if (phase_ == Phase::Setup) {
            setupComplete();
        } else if (phase_ == Phase::Data) {
            dataComplete(event);
        } else {
            statusComplete();
        }
        break;
    case dwc3::kDepEvtXferNotReady:
        notReady(event);
        break;
    default:
        break;
    }
}

void Ep0Control::deviceEvent(uint32_t what)
{
    char line[96];
    switch (what) {
    case dwc3::kDeviceEventUsbReset: {
        // gadget.c:dwc3_gadget_reset_interrupt: address back to 0, endpoints re-armed, and the
        // setup phase starts over.
        const uint32_t dcfg = controller_->read(dwc3::kDcfg) & ~dwc3::kDcfgDevAddrMask;
        controller_->write(dwc3::kDcfg, dcfg);
        configuration_ = 0;
        phase_ = Phase::Setup;
        await_ = Await::Data;
        threeStage_ = false;
        controller_->forgetDataEndpoints();
        controller_->note(Controller::kStageEnum, "bus reset, address 0");
        controller_->armSetup();
        break;
    }
    case dwc3::kDeviceEventConnectDone: {
        const uint32_t dsts = controller_->read(dwc3::kDsts);
        const uint32_t speed = dsts & dwc3::kDstsConnectSpdMask;
        snprintf(line, sizeof line, "connect done, %s speed (%u), dsts %08x", speedName(speed),
                 static_cast<unsigned>(speed), dsts);
        controller_->note(Controller::kStageEnum, line);
        break;
    }
    case dwc3::kDeviceEventDisconnect:
        controller_->forgetDataEndpoints();
        controller_->note(Controller::kStageEnum, "disconnect");
        break;
    default:
        break;
    }
}

void Ep0Control::setupComplete()
{
    memcpy(setup_, setupBytes(), sizeof setup_);
    requestType_ = setup_[0];
    request_ = setup_[1];
    value_ = static_cast<uint16_t>(setup_[2] | (setup_[3] << 8));
    index_ = static_cast<uint16_t>(setup_[4] | (setup_[5] << 8));
    length_ = static_cast<uint16_t>(setup_[6] | (setup_[7] << 8));

    // ep0.c:dwc3_ep0_inspect_setup, in this order: the flags first, then the request.
    threeStage_ = length_ != 0;
    expectIn_ = (requestType_ & kDirectionIn) != 0;
    // ep0.c:781-788: no data stage means the next thing the core reports is a
    // XferNotReady(STATUS); otherwise a DATA TRB has to be running by the time the request
    // handler returns, so the phase becomes Data before dispatch.
    await_ = threeStage_ ? Await::Data : Await::Status;
    phase_ = threeStage_ ? Phase::Data : Phase::Status;
    inBytes_ = 0;

    char line[112];
    snprintf(line, sizeof line, "setup %02x %02x v%04x i%04x l%04x",
             static_cast<unsigned>(requestType_), static_cast<unsigned>(request_),
             static_cast<unsigned>(value_), static_cast<unsigned>(index_),
             static_cast<unsigned>(length_));
    controller_->note(Controller::kStageEnum, line);

    dispatch();
}

void Ep0Control::dispatch()
{
    switch (requestType_ & kTypeMask) {
    case 0x00:
        standard();
        break;
    case kTypeClass:
        classRequest();
        break;
    default:
        restart("vendor request");
        break;
    }
}

void Ep0Control::standard()
{
    switch (request_) {
    case kRequestGetStatus: {
        // 9.4.5: bus powered, no remote wakeup, no halted endpoint this device implements.
        const uint16_t status = 0;
        reply(reinterpret_cast<const uint8_t *>(&status), sizeof status);
        break;
    }
    case kRequestClearFeature:
    case kRequestSetFeature: {
        const uint8_t recipient = requestType_ & kRecipientMask;
        const bool remoteWakeup = recipient == kRecipientDevice && value_ == kFeatureRemoteWakeup;
        const bool halt = recipient == kRecipientEndpoint && value_ == kFeatureEndpointHalt;
        if (!remoteWakeup && !halt) {
            restart("unsupported feature");
            return;
        }
        break;
    }
    case kRequestSetAddress: {
        if (value_ > 127) {
            restart("address above 127");
            return;
        }
        // ep0.c:dwc3_ep0_set_address writes the address as the setup is handled, not after the
        // status stage.
        const uint32_t dcfg = controller_->read(dwc3::kDcfg) & ~dwc3::kDcfgDevAddrMask;
        controller_->write(dwc3::kDcfg, dcfg | dwc3::kDcfgDevAddr(value_));
        char line[48];
        snprintf(line, sizeof line, "address %u", static_cast<unsigned>(value_));
        controller_->note(Controller::kStageEnum, line);
        break;
    }
    case kRequestGetDescriptor: {
        const uint8_t type = static_cast<uint8_t>(value_ >> 8);
        const uint8_t index = static_cast<uint8_t>(value_ & 0xffU);
        const uint32_t capacity = length_ < kResponseBytes ? length_ : kResponseBytes;
        uint32_t bytes = 0;
        switch (type) {
        case kDescriptorDevice:
            bytes = deviceDescriptor(response(), capacity);
            break;
        case kDescriptorConfiguration:
            bytes = configurationDescriptor(response(), capacity);
            break;
        case kDescriptorString:
            bytes = stringDescriptor(index, response(), capacity);
            break;
        case kDescriptorDeviceQualifier:
            // A high-speed-only device answers this with a stall (USB 2.0 9.6.2), which is what
            // tells the host not to look for another speed.
            restart("device qualifier");
            return;
        default:
            restart("unknown descriptor");
            return;
        }
        if (length_ != 0 && bytes == 0) {
            restart("empty descriptor");
            return;
        }
        requestIn(bytes);
        break;
    }
    case kRequestGetConfiguration: {
        const uint8_t current = configuration_;
        reply(&current, sizeof current);
        break;
    }
    case kRequestSetConfiguration: {
        if (value_ > 1) {
            restart("configuration value above 1");
            return;
        }
        configuration_ = static_cast<uint8_t>(value_);
        if (configuration_) {
            // The host has picked the one configuration, so the endpoints it names become
            // usable here and nowhere earlier: the console tunnel rides the bulk IN pair.
            char line[160];
            if (controller_->configureData(line, sizeof line)) {
                controller_->note(Controller::kStageEnum, line);
            } else {
                controller_->note(Controller::kStageEp0, line);
            }
        } else {
            controller_->note(Controller::kStageEnum, "configuration 0");
        }
        break;
    }
    case kRequestGetInterface: {
        const uint8_t alt = 0;
        reply(&alt, sizeof alt);
        break;
    }
    case kRequestSetInterface:
        if (value_ != 0) {
            restart("interface alternate setting");
            return;
        }
        break;
    default:
        restart("unsupported standard request");
        return;
    }
}

void Ep0Control::classRequest()
{
    switch (request_) {
    case kRequestSetLineCoding:
        requestOut(length_);
        break;
    case kRequestGetLineCoding:
        reply(lineCoding_, sizeof lineCoding_);
        break;
    case kRequestSetControlLine:
        // DTR/RTS: nothing is wired to them, but accepting the request is what lets a host open
        // the port.
        controller_->note(Controller::kStageEnum, "control line state");
        break;
    default:
        restart("unsupported class request");
        break;
    }
}

void Ep0Control::requestIn(uint32_t bytes)
{
    if (!threeStage_) return;
    if (bytes > length_) bytes = length_;
    if (bytes > kResponseBytes) bytes = kResponseBytes;
    inBytes_ = bytes;
    if (!controller_->startTransfer(1, responsePhys(), bytes, dwc3::kTrbCtlControlData)) {
        restart("data-in did not start");
    }
}

void Ep0Control::reply(const uint8_t *bytes, uint32_t count)
{
    if (!threeStage_) return;
    if (count > length_) count = length_;
    if (count > kResponseBytes) count = kResponseBytes;
    memcpy(response(), bytes, count);
    requestIn(count);
}

void Ep0Control::requestOut(uint32_t expected)
{
    if (!threeStage_) return;
    if (expected > kResponseBytes) {
        restart("out data stage too large");
        return;
    }
    // The controller cannot take an OUT transfer that is not a multiple of the max packet
    // (ep0.c bounces it), so the TRB is rounded up and complete_data trims the difference.
    const uint32_t rounded = roundUp(expected, dwc3::kEp0MaxPacket);
    if (!controller_->startTransfer(0, responsePhys(), rounded, dwc3::kTrbCtlControlData)) {
        restart("data-out did not start");
    }
}

void Ep0Control::dataComplete(const Event &event)
{
    const uint8_t slot = event.endpoint;
    const uint32_t status = controller_->transferStatus(slot);
    if (status == dwc3::kTrbStsSetupPending) {
        // ep0.c:dwc3_ep0_complete_data: the host sent a new SETUP instead of the data phase. The
        // core completes the status stage at once, without a packet, and only then accepts a
        // SETUP TRB again.
        controller_->note(Controller::kStageEnum, "setup pending, data stage abandoned");
        await_ = Await::Status;
        phase_ = Phase::Status;
        return;
    }

    if (slot == 0) {
        const uint32_t remaining = controller_->transferRemaining(0);
        const uint32_t rounded = roundUp(length_, dwc3::kEp0MaxPacket);
        uint32_t transferred = rounded > remaining ? rounded - remaining : 0;
        if (transferred > length_) transferred = length_;
        outData(transferred);
    } else if (inBytes_ != 0 && controller_->transferRemaining(1) != 0) {
        restart("short data-in");
        return;
    }
    await_ = Await::Status;
    phase_ = Phase::Status;
}

void Ep0Control::outData(uint32_t transferred)
{
    if ((requestType_ & kTypeMask) != kTypeClass) return;
    if (request_ != kRequestSetLineCoding) return;
    if (transferred < sizeof lineCoding_) return;

    memcpy(lineCoding_, response(), sizeof lineCoding_);
    const uint32_t baud = static_cast<uint32_t>(lineCoding_[0]) |
                          (static_cast<uint32_t>(lineCoding_[1]) << 8) |
                          (static_cast<uint32_t>(lineCoding_[2]) << 16) |
                          (static_cast<uint32_t>(lineCoding_[3]) << 24);
    char line[96];
    snprintf(line, sizeof line, "line coding %u baud, format %u, parity %u, %u bits",
             baud, static_cast<unsigned>(lineCoding_[4]),
             static_cast<unsigned>(lineCoding_[5]), static_cast<unsigned>(lineCoding_[6]));
    controller_->note(Controller::kStageEnum, line);
}

void Ep0Control::notReady(const Event &event)
{
    switch (event.status) {
    case dwc3::kDepEvtStatusControlData:
        // The data TRB is already queued; the only report that matters is the opposite direction,
        // which ep0.c answers by ending the data phase and stalling.
        if (static_cast<uint8_t>(expectIn_ ? 1 : 0) != event.endpoint) {
            restart("data phase in the wrong direction");
        }
        return;
    case dwc3::kDepEvtStatusControlStatus:
        // ep0.c:1113 ignores this unless the last thing that happened was a completed data
        // stage (or a setup with no data stage) — a STATUS report that arrives while a DATA
        // TRB is still the current one belongs to the previous transfer.
        if (phase_ != Phase::Status) return;
        statusStage(event.endpoint);
        return;
    default:
        return;
    }
}

void Ep0Control::statusStage(uint8_t endpoint)
{
    const uint32_t type = threeStage_ ? dwc3::kTrbCtlControlStatus3 : dwc3::kTrbCtlControlStatus2;
    if (!controller_->startTransfer(endpoint, controller_->bouncePhys(), 0, type)) {
        restart("status did not start");
    }
}

void Ep0Control::statusComplete()
{
    phase_ = Phase::Setup;
    await_ = Await::Data;
    threeStage_ = false;
    if (!controller_->armSetup()) {
        controller_->note(Controller::kStageEnum, "the next SETUP did not start");
    }
}

void Ep0Control::restart(const char *why)
{
    // ep0.c:dwc3_ep0_stall_and_restart: a protocol stall on EP0, then the setup phase again.
    controller_->endpointCommand(0, dwc3::kDepCmdSetStall, 0);
    phase_ = Phase::Setup;
    await_ = Await::Data;
    threeStage_ = false;
    char line[96];
    snprintf(line, sizeof line, "stall: %s", why);
    controller_->note(Controller::kStageEnum, line);
    controller_->armSetup();
}

}   // namespace usb
