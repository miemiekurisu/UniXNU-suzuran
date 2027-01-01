// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// The USB device controller of the Sony Xperia Z5 Dual (E6683, sumire, MSM8994), as a service.
//
// The phone's bootloader handed XNU a DWC3 that was already in device mode (fastboot ran on
// it), with the cable still attached. This service keeps that mode, resets and re-programs the
// parts a device role needs (event ring, EP0) and answers enumeration, so the host sees a
// CDC-ACM device. Once the host configures it, the same link carries the kernel's own log lines
// back over the bulk IN pair: a serial console that exists from the first second of boot.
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
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

#include "Ep0Control.h"
#include "UsbController.h"
#include "UsbDescriptors.h"

extern "C" bool native_sdhci_boot_record(uint32_t stage, const char *text) __attribute__((weak));

// video_console.c keeps every character printf produced in this ring, muted by the GUI or not,
// with a "<sec.ms> " stamp at the start of each line. Forwarding the ring instead of this
// driver's own lines turns the tunnel into the kernel console: every driver's IOLog arrives on
// the host's serial port, live, including the ones written before this service started.
extern "C" {
extern char native_console_ring[];
extern const uint32_t native_console_ring_bytes;
extern volatile uint64_t native_console_ring_head;
}

namespace {

constexpr uint32_t kQueuedLines = 24;
constexpr uint32_t kLineBytes = 160;
constexpr uint32_t kTunnelBytes = 8192;
constexpr uint64_t kFastBeatNs = 5000000000ull;    // every five seconds for the first three minutes
constexpr uint64_t kSlowBeatNs = 60000000000ull;   // then once a minute
constexpr uint64_t kLogHoldNs = 20000000000ull;    // a bulk IN TRB no host collected in twenty seconds
constexpr uint32_t kSpinLimit = 64;                // event batches before the loop yields

struct PendingLine {
    uint32_t stage;
    char text[kLineBytes];
};

// Every line has two destinations: NativeSdhci's boot-record ring, which survives a stop, and
// the console tunnel, which only moves while the host has the serial port open. One lock covers
// both because every producer already takes it.
struct BootQueue {
    IOLock *lock;
    PendingLine lines[kQueuedLines];
    uint32_t head;    // next line the device thread appends
    uint32_t tail;    // next line the reporter retires
    uint8_t tunnel[kTunnelBytes];
    uint32_t tunnelHead;   // bytes ever appended
    uint32_t tunnelTail;   // bytes ever drained by the USB thread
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

// Writes one line straight into the console tunnel, around the console ring: the heartbeat has
// to arrive even when nothing else in this loop (or in pumpConsole) is making progress.
void tunnelDirect(BootQueue *queue, const char *text)
{
    if (!queue->lock) return;
    const size_t n = strlen(text);
    IOLockLock(queue->lock);
    for (size_t i = 0; i < n; i++) {
        if (queue->tunnelHead - queue->tunnelTail >= kTunnelBytes) queue->tunnelTail++;
        queue->tunnel[queue->tunnelHead++ % kTunnelBytes] = static_cast<uint8_t>(text[i]);
    }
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
    // Copies what the tunnel holds into the block the core reads from, oldest bytes first.
    // Returns how many were copied.
    uint32_t drainTunnel(uint8_t *out, uint32_t capacity);
    // Moves whatever the console wrote since the last pass into the tunnel ring, CRLF included.
    void pumpConsole();

    usb::Controller controller_;
    usb::Ep0Control ep0_;
    BootQueue queue_ = {};
    uint32_t logInFlight_ = 0;   // bytes handed to the core and not yet completed
    uint32_t logSent_ = 0;       // bytes the host actually collected
    uint64_t consoleCursor_ = 0; // console characters already handed to the tunnel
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

uint32_t NativeUsbDevice::drainTunnel(uint8_t *out, uint32_t capacity)
{
    if (!out || !capacity) return 0;
    IOLock *lock = queue_.lock;
    if (!lock) return 0;
    IOLockLock(lock);
    uint32_t count = queue_.tunnelHead - queue_.tunnelTail;
    if (count > capacity) {
        // The host fell behind: the newest bytes are the ones worth reading.
        queue_.tunnelTail += count - capacity;
        count = capacity;
    }
    for (uint32_t i = 0; i < count; i++) {
        out[i] = queue_.tunnel[queue_.tunnelTail++ % kTunnelBytes];
    }
    IOLockUnlock(lock);
    return count;
}

void NativeUsbDevice::pumpConsole()
{
    IOLock *lock = queue_.lock;
    const uint32_t ringBytes = native_console_ring_bytes;
    if (!lock || !ringBytes) return;
    const uint64_t mask = ringBytes - 1;
    const uint64_t head = __atomic_load_n(&native_console_ring_head, __ATOMIC_ACQUIRE);
    if (head <= consoleCursor_) return;
    // If the console got more than the tunnel can hold ahead of us, jump to the newest part
    // instead of spending the CPU to copy characters that would be dropped a moment later.
    if (head - consoleCursor_ > ringBytes - kTunnelBytes / 2) {
        consoleCursor_ = head - kTunnelBytes / 2;
    }

    char chunk[512];
    uint32_t count = 0;
    while (consoleCursor_ < head && count + 2 < sizeof chunk) {
        char c = native_console_ring[consoleCursor_++ & mask];
        if (c == '\r') continue;            // the ring only ever holds LF
        if (c == '\n') chunk[count++] = '\r';
        chunk[count++] = c;
    }
    if (!count) return;

    IOLockLock(lock);
    for (uint32_t i = 0; i < count; i++) {
        if (queue_.tunnelHead - queue_.tunnelTail >= kTunnelBytes) queue_.tunnelTail++;
        queue_.tunnel[queue_.tunnelHead++ % kTunnelBytes] = static_cast<uint8_t>(chunk[i]);
    }
    IOLockUnlock(lock);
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
    bool sawEvent = false;
    bool sawBulk = false;
    uint32_t stalled = 0;
    uint32_t alive = 0;
    uint32_t spins = 0;
    uint32_t eventsSeen = 0;
    uint64_t lastBeat = 0;
    uint64_t nextBeatNs = kFastBeatNs;
    uint64_t logBegan = 0;
    uint64_t loopBegan = mach_absolute_time();
    uint64_t loopGapMs = 0;
    for (;;) {
        const uint64_t loopNow = mach_absolute_time();
        uint64_t gapNs = 0;
        absolutetime_to_nanoseconds(loopNow - loopBegan, &gapNs);
        loopBegan = loopNow;
        loopGapMs = gapNs / 1000000;
        if (gapNs > 1500000000ull) {
            IOLog("NativeUsb: the loop did not run for %llu ms\n", loopGapMs);
        }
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
        const uint64_t now = mach_absolute_time();
        if (lastBeat == 0) lastBeat = now;

        const uint32_t count = controller_.poll(events, 8);
        eventsSeen += count;
        if (count != 0 && !sawEvent) {
            sawEvent = true;
            controller_.note(usb::Controller::kStageEnum, "usb: the event ring produced an event");
        }
        for (uint32_t i = 0; i < count; i++) {
            const usb::Event &event = events[i];
            // Ep0Control drops every endpoint above 1, so the bulk IN completion that frees the
            // console buffer is retired here.
            if (!event.device && event.endpoint == usb::kEpDataIn &&
                event.endpointEvent == dwc3::kDepEvtXferComplete) {
                const uint32_t left = controller_.transferRemaining(usb::kEpDataIn);
                logSent_ += (logInFlight_ > left) ? logInFlight_ - left : 0;
                logInFlight_ = 0;
                logBegan = 0;
                controller_.logComplete();
                if (logSent_ != 0 && !sawBulk) {
                    sawBulk = true;
                    controller_.note(usb::Controller::kStageEnum, "usb: bulk in completed");
                }
            }
            ep0_.handle(event);
        }
        pumpConsole();
        if (controller_.logReady() && controller_.logIdle()) {
            const uint32_t bytes = drainTunnel(controller_.logBuffer(),
                                               controller_.logCapacity());
            if (bytes != 0) {
                if (controller_.startLogTransfer(bytes)) {
                    logInFlight_ = bytes;
                    logBegan = now;
                } else {
                    controller_.note(usb::Controller::kStageEnum,
                                     "usb: the tunnel transfer did not start");
                }
            }
        }
        if (count == 0) {
            IOSleep(1);
        } else if (++spins >= kSpinLimit) {
            // An endpoint the host polls with no TRB queued can keep the ring non-empty for as
            // long as the host keeps polling; yielding here keeps this one thread from owning
            // the CPU, and the beat below no longer depends on the loop ever going quiet.
            spins = 0;
            IOSleep(1);
        }

        // The heartbeat runs on the clock, not on idleness: an event storm used to keep `count`
        // non-zero forever, which starved it and left the tunnel silent right after the host
        // opened the port.
        uint64_t since = 0;
        absolutetime_to_nanoseconds(now - lastBeat, &since);
        if (since >= nextBeatNs) {
            lastBeat = now;
            alive++;
            nextBeatNs = (alive < 36) ? kFastBeatNs : kSlowBeatNs;
            IOLog("NativeUsb: alive, dsts %08x dcfg %08x dalepena %08x gevnt %u, configured %u, "
                  "ev %u, log busy %u tx %u\n",
                  controller_.read(dwc3::kDsts), controller_.read(dwc3::kDcfg),
                  controller_.read(dwc3::kDalepena),
                  controller_.read(dwc3::kGevntCount(0)) & dwc3::kGevntCountMask,
                  ep0_.configured() ? 1U : 0U, eventsSeen, logInFlight_ ? 1U : 0U, logSent_);
            char line[160];
            snprintf(line, sizeof line,
                     "usb: alive, gsts %08x dsts %08x dcfg %08x dctl %08x dalepena %08x "
                     "gevnt %u cfg %u ev %u tx %u",
                     controller_.read(dwc3::kGsts), controller_.read(dwc3::kDsts),
                     controller_.read(dwc3::kDcfg), controller_.read(dwc3::kDctl),
                     controller_.read(dwc3::kDalepena),
                     controller_.read(dwc3::kGevntCount(0)) & dwc3::kGevntCountMask,
                     ep0_.configured() ? 1U : 0U, eventsSeen, logSent_);
            queueLine(&queue_, usb::Controller::kStageEnum, line);
            char beat[192];
            snprintf(beat, sizeof beat, "[usb] beat %u ev %u tx %u loop %llu ms\r\n",
                     alive, eventsSeen, logSent_, loopGapMs);
            tunnelDirect(&queue_, beat);
            eventsSeen = 0;
        }
        if (controller_.logReady() && !controller_.logIdle() && logBegan != 0) {
            uint64_t held = 0;
            absolutetime_to_nanoseconds(now - logBegan, &held);
            if (held >= kLogHoldNs) {
                // No host collected the TRB in twenty seconds: retire it so the next line starts
                // from the freshest bytes instead of a stale head.
                controller_.endLogTransfer();
                logInFlight_ = 0;
                logBegan = 0;
            }
        }
    }
}
