// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// The USB device controller of the Sony Xperia Z5 Dual (E6683, sumire, MSM8994), as a service.
//
// The phone's bootloader handed XNU a DWC3 that was already in device mode (fastboot ran on
// it), with the cable still attached. This service keeps that mode, resets and re-programs the
// parts a device role needs (event ring, EP0) and answers enumeration, so the host sees a
// CDC-ACM device: this is the first rung of USB bring-up, not a working serial port yet.
//
// Register sequences: repos/android_kernel_sony_msm8994 drivers/usb/dwc3 and
// drivers/usb/phy/phy-msm-hsusb.c (see Dwc3Regs.h and UsbController.cpp for the citations).
//
// The console log only exists once the storage stack is up, which is long after this service
// starts, so every line also goes to NativeSdhci's boot-record ring through a small queue that
// a second thread drains when the medium answers (Controller::note).
#ifndef NATIVE_TARGET_SUZURAN
#define NATIVE_TARGET_SUZURAN 1
#endif
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

#include "Ep0Control.h"
#include "UsbController.h"

extern "C" bool native_sdhci_boot_record(uint32_t stage, const char *text) __attribute__((weak));

namespace {

constexpr uint32_t kQueuedLines = 24;
constexpr uint32_t kLineBytes = 160;

struct PendingLine {
    uint32_t stage;
    char text[kLineBytes];
};

struct BootQueue {
    IOLock *lock;
    PendingLine lines[kQueuedLines];
    uint32_t head;    // next line the device thread appends
    uint32_t tail;    // next line the reporter retires
};

void queueLine(void *context, uint32_t stage, const char *text)
{
    BootQueue *queue = static_cast<BootQueue *>(context);
    if (!queue->lock) return;
    IOLockLock(queue->lock);
    if (queue->head - queue->tail >= kQueuedLines) queue->tail++;   // drop the oldest
    PendingLine &line = queue->lines[queue->head % kQueuedLines];
    line.stage = stage;
    strlcpy(line.text, text, sizeof line.text);
    queue->head++;
    IOLockUnlock(queue->lock);
}

// NativeSdhci answers false until the eMMC path is up, which took up to 30 s in boot 13
// (NativeCpuClock's early thread waits that long); a line is given two minutes before it is
// dropped so one failing write cannot hold the queue forever.
void reporter(void *context, wait_result_t)
{
    BootQueue *queue = static_cast<BootQueue *>(context);
    if (!native_sdhci_boot_record) return;
    uint32_t failures = 0;
    for (;;) {
        IOSleep(500);
        PendingLine copy;
        bool have = false;
        IOLockLock(queue->lock);
        if (queue->head != queue->tail) {
            copy = queue->lines[queue->tail % kQueuedLines];
            have = true;
        }
        IOLockUnlock(queue->lock);
        if (!have) continue;

        if (native_sdhci_boot_record(copy.stage, copy.text)) {
            failures = 0;
        } else if (++failures <= 240) {
            continue;   // the medium is not up yet: try the same line again in 500 ms
        } else {
            failures = 0;   // two minutes without an answer: drop it and move on
        }
        IOLockLock(queue->lock);
        if (queue->head != queue->tail) queue->tail++;
        IOLockUnlock(queue->lock);
    }
}

}   // namespace

class NativeUsbDevice final : public IOService {
    OSDeclareDefaultStructors(NativeUsbDevice)
    static void usbMain(void *self, wait_result_t);
public:
    bool start(IOService *provider) override;

private:
    void run();

    usb::Controller controller_;
    usb::Ep0Control ep0_;
    BootQueue queue_ = {};
};
OSDefineMetaClassAndStructors(NativeUsbDevice, IOService)

bool NativeUsbDevice::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;

    uint32_t enabled = 1;
    PE_parse_boot_argn("nativeusb", &enabled, sizeof enabled);
    if (!enabled) {
        IOLog("NativeUsb: disabled (nativeusb=0)\n");
        return true;
    }
    // 0 (the default) keeps the firmware's PHY and GCTL state and only rebuilds the device side;
    // 1 replays the kernel's full core+PHY reset path, which is the path that never enumerated.
    uint32_t reset = 0;
    PE_parse_boot_argn("nativeusb_reset", &reset, sizeof reset);
    controller_.setResetMode(reset != 0);
    IOLog("NativeUsb: %s bring-up\n", reset ? "reset" : "takeover");

    queue_.lock = IOLockAlloc();
    if (!queue_.lock) {
        IOLog("NativeUsb: no lock for the boot-record queue; running without it\n");
    }
    ep0_.attach(&controller_);
    controller_.setSink(queueLine, &queue_);

    retain();   // the device thread runs for the life of the system
    thread_t thread = nullptr;
    if (kernel_thread_start(usbMain, this, &thread) != KERN_SUCCESS) {
        IOLog("NativeUsb: no device thread\n");
        release();
        return true;
    }
    thread_deallocate(thread);
    if (kernel_thread_start(reporter, &queue_, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        IOLog("NativeUsb: no boot-record thread\n");
    }

    registerService();
    IOLog("NativeUsb: DWC3 device controller service started\n");
    return true;
}

void NativeUsbDevice::usbMain(void *self, wait_result_t)
{
    static_cast<NativeUsbDevice *>(self)->run();
}

void NativeUsbDevice::run()
{
    // The rest of the platform is still coming up; a second also lets the previous console
    // lines settle before this driver writes any.
    IOSleep(1000);
    if (!controller_.survey()) {
        IOLog("NativeUsb: the controller is not usable; the heartbeat will say what it reads\n");
    } else {
        // The firmware's state is unknown, so a first attempt can land on a core that is mid
        // reset. Three attempts two seconds apart cost six seconds and cover that.
        for (uint32_t attempt = 1; attempt <= 3; attempt++) {
            if (controller_.bringUp()) break;
            char line[160];
            snprintf(line, sizeof line, "usb: bring-up attempt %u of 3 failed", attempt);
            IOLog("NativeUsb: %s\n", line);
            queueLine(&queue_, usb::Controller::kStageCore, line);
            IOSleep(2000);
        }
        if (!controller_.ready()) {
            IOLog("NativeUsb: bring-up failed; the host will not see a device\n");
        }
    }

    usb::Event events[8];
    uint32_t idle = 0;
    bool sawEvent = false;
    uint32_t stalled = 0;
    uint32_t alive = 0;
    uint32_t nextBeat = 5000;
    for (;;) {
        if (!controller_.ready()) {
            // Bring-up stopped early. A slow heartbeat still records what the controller looks
            // like, which is the only evidence a boot survives: the console log does not.
            IOSleep(1000);
            if (++stalled % 5 == 0 && controller_.available()) {
                char line[160];
                snprintf(line, sizeof line,
                         "usb: still down, gctl %08x gsts %08x dsts %08x dctl %08x gsnpsid %08x",
                         controller_.read(dwc3::kGctl), controller_.read(dwc3::kGsts),
                         controller_.read(dwc3::kDsts), controller_.read(dwc3::kDctl),
                         controller_.read(dwc3::kGsnpsid));
                IOLog("NativeUsb: %s\n", line);
                queueLine(&queue_, usb::Controller::kStageCore, line);
            }
            continue;
        }
        const uint32_t count = controller_.poll(events, 8);
        if (count != 0 && !sawEvent) {
            sawEvent = true;
            controller_.note(usb::Controller::kStageEnum, "usb: the event ring produced an event");
        }
        for (uint32_t i = 0; i < count; i++) ep0_.handle(events[i]);
        if (count != 0) {
            idle = 0;
            continue;
        }
        IOSleep(1);
        if (++idle >= nextBeat) {
            // Every five seconds for the first three minutes, then once a minute: the state of
            // the link (speed and address), the endpoints enabled, and whether the host has
            // configured us. The first minutes are the ones worth a boot-record line.
            idle = 0;
            alive++;
            nextBeat = (alive < 36) ? 5000 : 60000;
            IOLog("NativeUsb: alive, dsts %08x dcfg %08x dalepena %08x gevnt %u, configured %u\n",
                  controller_.read(dwc3::kDsts), controller_.read(dwc3::kDcfg),
                  controller_.read(dwc3::kDalepena),
                  controller_.read(dwc3::kGevntCount(0)) & dwc3::kGevntCountMask,
                  ep0_.configured() ? 1U : 0U);
            char line[160];
            snprintf(line, sizeof line,
                     "usb: alive, gsts %08x dsts %08x dcfg %08x dctl %08x dalepena %08x "
                     "gevnt %u cfg %u",
                     controller_.read(dwc3::kGsts), controller_.read(dwc3::kDsts),
                     controller_.read(dwc3::kDcfg), controller_.read(dwc3::kDctl),
                     controller_.read(dwc3::kDalepena),
                     controller_.read(dwc3::kGevntCount(0)) & dwc3::kGevntCountMask,
                     ep0_.configured() ? 1U : 0U);
            queueLine(&queue_, usb::Controller::kStageEnum, line);
        }
    }
}