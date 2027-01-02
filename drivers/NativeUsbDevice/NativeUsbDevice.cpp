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
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>

#include "Ep0Control.h"
#include "UsbController.h"
#include "UsbDescriptors.h"

extern "C" bool native_sdhci_boot_record(uint32_t stage, const char *text) __attribute__((weak));
// NativeDisplay owns the MDSS mapping; these are absent when the display driver did not load.
extern "C" void native_display_dump_pp(void) __attribute__((weak));
extern "C" int native_display_pp_write(uint32_t offset, uint32_t value) __attribute__((weak));
extern "C" int native_display_set_latch(int32_t microseconds, int32_t mode) __attribute__((weak));
extern "C" int native_display_mdss_write(uint32_t offset, uint32_t value) __attribute__((weak));
extern "C" int native_display_mdp_settings(uint32_t aosp) __attribute__((weak));
extern "C" int native_display_set_scale(int32_t mode) __attribute__((weak));
extern "C" int native_display_set_zero(int32_t mode) __attribute__((weak));
extern "C" void native_display_dump_pipe(void) __attribute__((weak));
extern "C" int native_display_mdp_clock(int32_t cfg) __attribute__((weak));
extern "C" const char *native_adreno_status(void) __attribute__((weak));
// NativeBattery owns the SMB2 charger through the SPMI channel; absent when it did not load.
extern "C" void native_battery_charger_dump(void) __attribute__((weak));
extern "C" int native_battery_set_input_limit(uint32_t mA) __attribute__((weak));
extern "C" int native_battery_set_fast_charge(uint32_t mA) __attribute__((weak));
extern "C" void native_cpu_report(void) __attribute__((weak));
extern "C" int native_cpu_a57(int on) __attribute__((weak));
extern "C" uint64_t native_cpu_membench(void) __attribute__((weak));
// NativeTouch owns the SPMI command channel; absent when it did not load, hence weak.
extern "C" bool native_spmi_read(uint8_t slave, uint16_t address, uint8_t *value) __attribute__((weak));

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
constexpr uint32_t kLineBytes = 224;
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

// One regulator as a short token: enable bit, status bit (! when it is not ready) and the set
// point. The USB PHY sits on PM8994 L6 (1.8 V) and L24 (3.075 V), the QMP on L28 (1.0 V), and the
// loader only turns L28 on, so a rail that reads off here is a rail the link can outlive.
void appendRegulator(char *out, size_t size, const char *tag, uint16_t base)
{
    uint8_t status = 0, vset = 0, enable = 0;
    const size_t used = strlen(out);
    if (used + 1 >= size) return;
    if (native_spmi_read == nullptr || !native_spmi_read(1, base + 0x08, &status) ||
        !native_spmi_read(1, base + 0x41, &vset) || !native_spmi_read(1, base + 0x46, &enable)) {
        snprintf(out + used, size - used, " %s ?", tag);
        return;
    }
    snprintf(out + used, size - used, " %s %s%s v%02x", tag, (enable & 0x80) ? "on" : "off",
             (status & 0x80) ? "" : "!", vset);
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

// --- the host -> device command channel ----------------------------------------------------
constexpr uint32_t kCommandLineBytes = 128;

struct CommandWindow {
    uint64_t base;
    uint32_t size;
};

// Only the register blocks this port owns are readable. A stray address in a hole aborts the
// load, and a debugging command is not a good reason to risk that.
constexpr CommandWindow kCommandWindows[] = {
    { 0xf9000000ull, 0x00100000 },   // BLSP1
    { 0xf9200000ull, 0x00010000 },   // DWC3
    { 0xf9900000ull, 0x00100000 },   // BLSP2 (the ClearPad sits at 0xf9928000)
    { 0xfc400000ull, 0x00100000 },   // GCC
    { 0xfd500000ull, 0x00004000 },   // TLMM
    // 0xfd8c0000 (MMSS clock controller) is not here on purpose: reading CFG_RCGR at +0x2044 never
    // returns on this board and takes the console down with it, so the clock code writes without reading.
    { 0xfd900000ull, 0x00080000 },   // MDSS, including PP0 at +0x71000
    { 0xfdb00000ull, 0x00040000 },   // KGSL
};

char *nextToken(char **cursor)
{
    char *s = *cursor;
    while (*s == ' ') s++;
    if (*s == 0) {
        *cursor = s;
        return nullptr;
    }
    char *token = s;
    while (*s != 0 && *s != ' ') s++;
    if (*s != 0) *s++ = 0;
    *cursor = s;
    return token;
}

bool parseHex(const char *text, uint32_t *value)
{
    if (text == nullptr || *text == 0) return false;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) text += 2;
    uint32_t v = 0, digits = 0;
    for (; *text; text++, digits++) {
        uint32_t d;
        if (*text >= '0' && *text <= '9') d = uint32_t(*text - '0');
        else if (*text >= 'a' && *text <= 'f') d = uint32_t(*text - 'a' + 10);
        else if (*text >= 'A' && *text <= 'F') d = uint32_t(*text - 'A' + 10);
        else return false;
        if (digits >= 8) return false;
        v = (v << 4) | d;
    }
    if (digits == 0) return false;
    *value = v;
    return true;
}

bool commandWindowAllows(uint64_t phys, uint32_t length)
{
    const uint64_t end = phys + length;
    if (length == 0 || end < phys) return false;
    for (uint32_t i = 0; i < sizeof kCommandWindows / sizeof kCommandWindows[0]; i++) {
        const uint64_t windowEnd = kCommandWindows[i].base + kCommandWindows[i].size;
        if (phys >= kCommandWindows[i].base && end <= windowEnd) return true;
    }
    return false;
}

bool readPhysical(uint64_t phys, uint32_t length, uint8_t *out)
{
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(phys), length, kIODirectionIn);
    if (md == nullptr) return false;
    IOMemoryMap *map = md->map(kIOMapInhibitCache);
    OSSafeReleaseNULL(md);
    if (map == nullptr) return false;
    memcpy(out, reinterpret_cast<const void *>(map->getVirtualAddress()), length);
    map->release();
    return true;
}

void tunnelHexdump(BootQueue *queue, uint64_t phys, const uint8_t *bytes, uint32_t length)
{
    char text[96];
    for (uint32_t done = 0; done < length; done += 16) {
        uint32_t n = snprintf(text, sizeof text, "@@ %08llx:",
                              static_cast<unsigned long long>(phys + done));
        for (uint32_t i = 0; i < 16 && done + i < length; i++) {
            n += snprintf(text + n, sizeof text - n, " %02x", bytes[done + i]);
        }
        snprintf(text + n, sizeof text - n, "\r\n");
        tunnelDirect(queue, text);
    }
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
    void commandBytes(const uint8_t *data, uint32_t length);
    void handleCommand(char *line);
    void reply(const char *format, ...);
    char commandLine_[kCommandLineBytes] = {};
    uint32_t commandFill_ = 0;
    bool commandOverflow_ = false;
    uint32_t commands_ = 0;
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
            char line[224];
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
    uint64_t lastLinkCheck = 0;
    uint64_t linkCheckGap = 2000000000ull;
    uint64_t repowerGap = 15000000000ull;
    uint64_t lastRepower = 0;
    uint32_t linkDead = 0;
    uint32_t deadBlocks = 0;
    uint32_t repowerTries = 0;
    uint32_t lastDstsShape = 0xffffffffu;
    uint32_t shapeLogs = 0;
    uint32_t logStalls = 0;
    uint32_t eventsSeen = 0;
    uint64_t lastBeat = 0;
    uint64_t nextBeatNs = kFastBeatNs;
    uint64_t logBegan = 0;
    uint64_t lastCommandArm = 0;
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
            // One failed bring-up used to be permanent: the loop only narrated the dead core from
            // then on. Ten seconds apart is slow enough that a rail which is really gone costs
            // nothing, and it is the difference between a console that stays dead and one that
            // comes back after the host or the clock tree settles.
            if (stalled % 10 == 0 && controller_.available() && controller_.read(dwc3::kGctl) != 0xffffffffu) {
                IOLog("NativeUsb: bring-up retry %u\n", stalled / 10);
                if (controller_.bringUp()) IOLog("NativeUsb: the retry brought the link up\n");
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
            // A completed bulk OUT block is a host command; parse it outside the event ring and
            // arm the next one after the loop.
            if (!event.device && event.endpoint == usb::kEpDataOut &&
                event.endpointEvent == dwc3::kDepEvtXferComplete) {
                const uint32_t left = controller_.transferRemaining(usb::kEpDataOut);
                const uint32_t armed = controller_.commandArmed();
                uint32_t got = armed > left ? armed - left : 0;
                if (got > controller_.commandCapacity()) got = controller_.commandCapacity();
                if (got != 0) commandBytes(controller_.commandBuffer(), got);
                controller_.commandComplete();
            }
            // Ep0Control drops every endpoint above 1, so the bulk IN completion that frees the
            // console buffer is retired here.
            if (!event.device && event.endpoint == usb::kEpDataIn &&
                event.endpointEvent == dwc3::kDepEvtXferComplete) {
                const uint32_t left = controller_.transferRemaining(usb::kEpDataIn);
                logSent_ += (logInFlight_ > left) ? logInFlight_ - left : 0;
                logInFlight_ = 0;
                logBegan = 0;
                logStalls = 0;
                controller_.logComplete();
                if (logSent_ != 0 && !sawBulk) {
                    sawBulk = true;
                    controller_.note(usb::Controller::kStageEnum, "usb: bulk in completed");
                }
            }
            ep0_.handle(event);
        }
        pumpConsole();
        if (controller_.logReady() && controller_.commandIdle()) {
            uint64_t armedAgo = 0;
            if (lastCommandArm != 0) absolutetime_to_nanoseconds(now - lastCommandArm, &armedAgo);
            if (lastCommandArm == 0 || armedAgo >= 5000000000ull) {
                if (!controller_.startCommandTransfer(controller_.commandCapacity())) {
                    lastCommandArm = now;
                    controller_.note(usb::Controller::kStageEnum,
                                     "usb: the command transfer did not start");
                } else {
                    lastCommandArm = 0;
                }
            }
        }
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

        // A link the host can no longer see has to be re-established from this side: a USB device
        // only appears after it asserts the pull-up, so a halted core (or a PHY that lost its
        // power) leaves the port empty until the state machine runs again. A port that is empty
        // reads zero in every DSTS field while a running high-speed link only reads zero in the
        // speed field, so "all of DSTS is zero" is the test, and three of those in a row keep a
        // host-initiated re-enumeration from being mistaken for a dead link.
        uint64_t sinceCheck = 0;
        if (lastLinkCheck != 0) absolutetime_to_nanoseconds(now - lastLinkCheck, &sinceCheck);
        if (controller_.ready() && (lastLinkCheck == 0 || sinceCheck >= linkCheckGap)) {
            lastLinkCheck = now;
            linkCheckGap = 2000000000ull;
            const uint32_t dsts = controller_.read(dwc3::kDsts);
            const uint32_t gctl = controller_.read(dwc3::kGctl);
            // DSTS[2:0] is the negotiated speed and high speed is encoded as zero, so the field on
            // its own cannot tell a running high-speed link from an empty port: a live link also
            // fills in the SOF number and the link state. Print every change of shape, because a
            // link that keeps renegotiating looks exactly like a link that keeps dying in a log
            // that only records the teardown.
            const uint32_t shape = dsts & 0x003c0007u;
            if (shape != lastDstsShape) {
                lastDstsShape = shape;
                if (shapeLogs++ < 40) {
                    char line[160];
                    snprintf(line, sizeof line,
                             "usb: dsts %08x speed %u state %u gctl %08x gsts %08x", dsts, dsts & 7u,
                             (dsts >> 18) & 0xfu, gctl, controller_.read(dwc3::kGsts));
                    IOLog("NativeUsb: %s\n", line);
                    queueLine(&queue_, usb::Controller::kStageEnum, line);
                }
            }
            if (gctl == 0xffffffffu) {
                if (++deadBlocks == 1) {
                    char line[160];
                    snprintf(line, sizeof line,
                             "usb: the core window reads all ones (dsts %08x gsts %08x), clock or power is off",
                             dsts, controller_.read(dwc3::kGsts));
                    IOLog("NativeUsb: %s\n", line);
                    queueLine(&queue_, usb::Controller::kStageEnum, line);
                }
                linkDead = 0;
                // The dark window is the DWC3 core, whose clock and power are the USB30 GDSC and
                // the GCC branch clocks, so usbPower() is the one call that says whether this
                // side can still reach them. Retrying it slowly turns "the console is gone for
                // good" into either "the rail came back and the state machine was rebuilt" or
                // "the gdscr line still reads the same, the rail is not ours to move", and both
                // of those are worth having in a log that ends at the failure.
                uint64_t sinceRepower = 0;
                if (lastRepower != 0) absolutetime_to_nanoseconds(now - lastRepower, &sinceRepower);
                if (lastRepower == 0 || sinceRepower >= repowerGap) {
                    lastRepower = now;
                    char line[192];
                    const bool powered = controller_.usbPower(line, sizeof line);
                    if (++repowerTries <= 8) {
                        IOLog("NativeUsb: repower %u: %s\n", repowerTries, line);
                        queueLine(&queue_, usb::Controller::kStageWindow, line);
                    }
                    if (powered && controller_.read(dwc3::kGctl) != 0xffffffffu) {
                        IOLog("NativeUsb: the core answers again after a repower, reconnecting\n");
                        queueLine(&queue_, usb::Controller::kStageEnum,
                                  "usb: the core answers again after a repower, reconnecting");
                        controller_.forgetDataEndpoints();
                        controller_.setDown();
                        if (controller_.bringUp()) {
                            snprintf(line, sizeof line, "usb: reconnected after a repower, dsts %08x",
                                     controller_.read(dwc3::kDsts));
                            IOLog("NativeUsb: %s\n", line);
                            queueLine(&queue_, usb::Controller::kStageEnum, line);
                        } else {
                            IOLog("NativeUsb: the repower reconnect failed\n");
                            queueLine(&queue_, usb::Controller::kStageEnum,
                                      "usb: the repower reconnect failed");
                        }
                        deadBlocks = 0;
                        repowerTries = 0;
                        lastRepower = 0;
                        linkCheckGap = 5000000000ull;
                    }
                }
            } else if (dsts != 0) {
                linkDead = 0;
                deadBlocks = 0;
            } else if (++linkDead >= 3) {
                linkDead = 0;
                char line[160];
                snprintf(line, sizeof line,
                         "usb: the link is gone (dsts %08x gctl %08x gsts %08x), reconnecting",
                         dsts, gctl, controller_.read(dwc3::kGsts));
                IOLog("NativeUsb: %s\n", line);
                queueLine(&queue_, usb::Controller::kStageEnum, line);
                controller_.forgetDataEndpoints();
                controller_.setDown();
                if (controller_.bringUp()) {
                    snprintf(line, sizeof line, "usb: reconnected, dsts %08x",
                             controller_.read(dwc3::kDsts));
                    IOLog("NativeUsb: %s\n", line);
                    queueLine(&queue_, usb::Controller::kStageEnum, line);
                } else {
                    IOLog("NativeUsb: the reconnect failed\n");
                    queueLine(&queue_, usb::Controller::kStageEnum, "usb: the reconnect failed");
                }
                linkCheckGap = 5000000000ull;
            }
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
            // Linux's runtime PM keeps a vote on the USB30 GDSC and the branch clocks for as
            // long as the controller is in use. Nothing here re-votes after bring-up, so a
            // domain that idles out takes the core with it: the link stays electrically
            // visible while control transfers stop answering. This is a read-mostly check and
            // only writes a register whose enable bit reads back clear.
            char power[192];
            bool powerTurned = false;
            if (!controller_.usbPower(power, sizeof power, &powerTurned)) {
                IOLog("NativeUsb: usb power fell out from under the link, re-attaching\n");
                queueLine(&queue_, usb::Controller::kStageEnum,
                          "usb: power fell out from under the link, re-attaching");
                controller_.forgetDataEndpoints();
                controller_.setDown();
                controller_.bringUp();
            } else if (powerTurned) {
                IOLog("NativeUsb: usb power had been turned off: %s\n", power);
                queueLine(&queue_, usb::Controller::kStageEnum, power);
            }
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
            appendRegulator(line, sizeof line, "l6", 0x4500);
            appendRegulator(line, sizeof line, "l24", 0x5700);
            appendRegulator(line, sizeof line, "l28", 0x5b00);
            queueLine(&queue_, usb::Controller::kStageEnum, line);
            char beat[224];
            snprintf(beat, sizeof beat, "[usb] beat %u ev %u tx %u stall %u loop %llu ms",
                     alive, eventsSeen, logSent_, logStalls, loopGapMs);
            appendRegulator(beat, sizeof beat, "l6", 0x4500);
            appendRegulator(beat, sizeof beat, "l24", 0x5700);
            appendRegulator(beat, sizeof beat, "l28", 0x5b00);
            strlcat(beat, "\r\n", sizeof beat);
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
                if (++logStalls >= 2) {
                    // Two retirements in a row means the tunnel is not coming back on its own:
                    // the core stopped consuming TRBs or the host stopped polling a device it
                    // still believes exists. Re-attach: drop the pull-up, halt, rebuild the
                    // device state machine, so the host enumerates a fresh serial port.
                    char line[160];
                    snprintf(line, sizeof line,
                             "usb: the tunnel stalled twice (gsts %08x dsts %08x), re-attaching",
                             controller_.read(dwc3::kGsts), controller_.read(dwc3::kDsts));
                    IOLog("NativeUsb: %s\n", line);
                    queueLine(&queue_, usb::Controller::kStageEnum, line);
                    controller_.forgetDataEndpoints();
                    controller_.setDown();
                    if (controller_.bringUp()) {
                        IOLog("NativeUsb: the stalled tunnel re-attached\n");
                        queueLine(&queue_, usb::Controller::kStageEnum,
                                  "usb: the stalled tunnel re-attached");
                    } else {
                        IOLog("NativeUsb: the stalled tunnel re-attach failed\n");
                        queueLine(&queue_, usb::Controller::kStageEnum,
                                  "usb: the stalled tunnel re-attach failed");
                    }
                    logStalls = 0;
                    linkCheckGap = 2000000000ull;
                    lastDstsShape = 0xffffffffu;
                }
            }
        }
    }
}

// --- command parsing ----------------------------------------------------------------------

void NativeUsbDevice::reply(const char *format, ...)
{
    char text[256];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    tunnelDirect(&queue_, text);
}

void NativeUsbDevice::commandBytes(const uint8_t *data, uint32_t length)
{
    for (uint32_t i = 0; i < length; i++) {
        const char c = static_cast<char>(data[i]);
        if (c == '\r') continue;
        if (c == '\n') {
            if (commandOverflow_) {
                commandOverflow_ = false;
                commandFill_ = 0;
                reply("@@ line too long\r\n");
            } else if (commandFill_ != 0) {
                commandLine_[commandFill_] = 0;
                handleCommand(commandLine_);
                commandFill_ = 0;
            }
            continue;
        }
        if (commandFill_ + 1 < sizeof commandLine_) commandLine_[commandFill_++] = c;
        else commandOverflow_ = true;
    }
}

// Commands are lines that start with @@ so a stray byte from a terminal never reaches this.
// Everything here runs on the USB thread and must stay bounded: no loops that wait on hardware.
void NativeUsbDevice::handleCommand(char *line)
{
    char *cursor = line;
    char *command = nextToken(&cursor);
    if (command == nullptr || command[0] != '@' || command[1] != '@') return;
    command += 2;
    commands_++;

    if (strcmp(command, "help") == 0) {
        reply("@@ commands: help | ver | pp | ppw <off> <val> | fb [show|latch <us>|mode <bits>] | pipe | scale <0|1> | zero <0|1> | mdw <off> <val> | mdpset <0|1> | gpu | log <cursor> | clk [<cfg>] | chg [<mA>|fcc <mA>] | cpu [a57 <0|1>] | mem | ldo [<base>...] | md <phys> <len> | echo <text>\r\n");
    } else if (strcmp(command, "ver") == 0) {
        reply("@@ usbcmd 1, " __DATE__ " " __TIME__ ", %u command(s)\r\n", commands_);
    } else if (strcmp(command, "pp") == 0) {
        if (native_display_dump_pp != nullptr) native_display_dump_pp();
        else reply("@@ pp: NativeDisplay is not loaded\r\n");
    } else if (strcmp(command, "ppw") == 0) {
        uint32_t offset = 0, value = 0;
        char *a = nextToken(&cursor), *b = nextToken(&cursor);
        if (!parseHex(a, &offset) || !parseHex(b, &value)) {
            reply("@@ ppw: usage: @@ppw <pp0 offset> <value>\r\n");
        } else if (native_display_pp_write == nullptr) {
            reply("@@ ppw: NativeDisplay is not loaded\r\n");
        } else {
            const int ret = native_display_pp_write(offset, value);
            reply("@@ ppw +0x%x = 0x%x -> %d\r\n", offset, value, ret);
        }
    } else if (strcmp(command, "fb") == 0) {
        char *sub = nextToken(&cursor);
        if (sub == nullptr || strcmp(sub, "show") == 0) {
            if (native_display_dump_pp != nullptr) native_display_dump_pp();
            else reply("@@ fb: NativeDisplay is not loaded\r\n");
        } else if (strcmp(sub, "latch") == 0) {
            uint32_t us = 0;
            if (!parseHex(nextToken(&cursor), &us)) {
                reply("@@ fb latch: usage: @@fb latch <microseconds, hex, 0 turns the wait off>\r\n");
            } else if (native_display_set_latch == nullptr) {
                reply("@@ fb: NativeDisplay is not loaded\r\n");
            } else {
                reply("@@ fb latch 0x%x -> %d\r\n", us, native_display_set_latch((int32_t)us, -1));
            }
        } else if (strcmp(sub, "mode") == 0) {
            uint32_t mode = 0;
            if (!parseHex(nextToken(&cursor), &mode)) {
                reply("@@ fb mode: usage: @@fb mode <bits: 1 int, 2 line, 4 addr, 8 time, 0x10 int back to start, 0 all>\r\n");
            } else if (native_display_set_latch == nullptr) {
                reply("@@ fb: NativeDisplay is not loaded\r\n");
            } else {
                reply("@@ fb mode 0x%x -> %d\r\n", mode, native_display_set_latch(-1, (int32_t)mode));
            }
        } else {
            reply("@@ fb: usage: @@fb [show|latch <us>|mode <bits>]\r\n");
        }
    } else if (strcmp(command, "pipe") == 0) {
        if (native_display_dump_pipe != nullptr) native_display_dump_pipe();
        else reply("@@ pipe: NativeDisplay is not loaded\r\n");
    } else if (strcmp(command, "scale") == 0) {
        char *a = nextToken(&cursor);
        uint32_t mode = 0;
        if (a == nullptr || !parseHex(a, &mode)) {
            if (native_display_set_scale != nullptr) native_display_set_scale(-1);
            reply("@@ scale: usage: @@scale <0 cpu | 1 pipe>\r\n");
        } else if (native_display_set_scale == nullptr) {
            reply("@@ scale: NativeDisplay is not loaded\r\n");
        } else {
            reply("@@ scale %u -> %d\r\n", mode, native_display_set_scale((int32_t)mode));
        }
    } else if (strcmp(command, "zero") == 0) {
        char *a = nextToken(&cursor);
        uint32_t mode = 0;
        if (a == nullptr || !parseHex(a, &mode)) {
            if (native_display_set_zero != nullptr) native_display_set_zero(-1);
            reply("@@ zero: usage: @@zero <0 copy | 1 the pipe reads the client's surface>\r\n");
        } else if (native_display_set_zero == nullptr) {
            reply("@@ zero: NativeDisplay is not loaded\r\n");
        } else {
            reply("@@ zero %u -> %d\r\n", mode, native_display_set_zero((int32_t)mode));
        }
    } else if (strcmp(command, "mdw") == 0) {
        uint32_t offset = 0, value = 0;
        char *a = nextToken(&cursor), *b = nextToken(&cursor);
        if (!parseHex(a, &offset) || !parseHex(b, &value)) {
            reply("@@ mdw: usage: @@mdw <mdss offset> <value>\r\n");
        } else if (native_display_mdss_write == nullptr) {
            reply("@@ mdw: NativeDisplay is not loaded\r\n");
        } else {
            reply("@@ mdw +0x%x = 0x%x -> %d\r\n", offset, value, native_display_mdss_write(offset, value));
        }
    } else if (strcmp(command, "mdpset") == 0) {
        uint32_t aosp = 0;
        if (!parseHex(nextToken(&cursor), &aosp)) {
            reply("@@ mdpset: usage: @@mdpset <0 twrp | 1 aosp>\r\n");
        } else if (native_display_mdp_settings == nullptr) {
            reply("@@ mdpset: NativeDisplay is not loaded\r\n");
        } else {
            reply("@@ mdpset %u -> %d\r\n", aosp, native_display_mdp_settings(aosp));
        }
    } else if (strcmp(command, "gpu") == 0) {
        if (native_adreno_status != nullptr) reply("@@ %s", native_adreno_status());
        else reply("@@ gpu: NativeAdreno430 is not loaded\r\n");
    } else if (strcmp(command, "log") == 0) {
        // @@log <absolute byte cursor> [<bytes>]: the console ring as it was before this link attached.
        // pumpConsole() forwards the live tail; this replays what the tunnel was never up for, one window
        // per command, so the host can pull a boot's whole log over a link that came up late.
        char *a = nextToken(&cursor), *b = nextToken(&cursor);
        uint32_t from = 0, want = 768;
        if (a == nullptr || !parseHex(a, &from)) {
            reply("@@ log: usage: @@log <cursor, hex> [<bytes>]\r\n");
        } else if (native_console_ring_bytes == 0) {
            reply("@@ log: no console ring\r\n");
        } else {
            if (b != nullptr) { uint32_t n = 0; if (parseHex(b, &n) && n >= 64 && n <= 768) want = n; }
            const uint64_t ringBytes = native_console_ring_bytes;
            const uint64_t head = __atomic_load_n(&native_console_ring_head, __ATOMIC_ACQUIRE);
            const uint64_t oldest = head > ringBytes ? head - ringBytes : 0;
            uint64_t at = from;
            if (at < oldest) at = oldest;
            const uint64_t began = at;
            static char chunk[800];
            uint32_t count = 0;
            while (at < head && count + 2 < sizeof chunk && count < want) {
                char c = native_console_ring[at++ & (ringBytes - 1)];
                if (c == '\r') continue;
                if (c == '\n') chunk[count++] = '\r';
                chunk[count++] = c;
            }
            chunk[count] = 0;
            reply("@@ log %llu..%llu of %llu\r\n", (unsigned long long)began, (unsigned long long)at,
                  (unsigned long long)head);
            if (count != 0) tunnelDirect(&queue_, chunk);
        }
    } else if (strcmp(command, "clk") == 0) {
        char *clkArg = nextToken(&cursor);
        uint32_t clkCfg = 0;
        if (clkArg == nullptr) {
            if (native_display_mdp_clock == nullptr) reply("@@ clk: NativeDisplay is not loaded\r\n");
            else reply("@@ clk: cfg 0x%x (cached; MMSS is write-only on this board)\r\n", native_display_mdp_clock(-1));
        } else if (!parseHex(clkArg, &clkCfg)) {
            reply("@@ clk: usage: @@clk [<raw cfg: 0x50d GPLL0/7, 0x506 GPLL0/3.5>]\r\n");
        } else if (native_display_mdp_clock == nullptr) {
            reply("@@ clk: NativeDisplay is not loaded\r\n");
        } else {
            reply("@@ clk 0x%x -> 0x%x written\r\n", clkCfg, native_display_mdp_clock((int32_t)clkCfg));
        }
    } else if (strcmp(command, "chg") == 0) {
        char *a = nextToken(&cursor);
        if (a == nullptr) {
            if (native_battery_charger_dump != nullptr) native_battery_charger_dump();
            else reply("@@ chg: NativeBattery is not loaded\r\n");
        } else if (strcmp(a, "fcc") == 0) {
            uint32_t ma = 0;
            if (!parseHex(nextToken(&cursor), &ma)) {
                reply("@@ chg fcc: usage: @@chg fcc <mA, hex>\r\n");
            } else if (native_battery_set_fast_charge == nullptr) {
                reply("@@ chg: NativeBattery is not loaded\r\n");
            } else {
                reply("@@ chg fcc %u -> %d mA\r\n", ma, native_battery_set_fast_charge(ma));
            }
        } else {
            uint32_t ma = 0;
            if (!parseHex(a, &ma)) {
                reply("@@ chg: usage: @@chg [<input mA, hex>|fcc <mA>]\r\n");
            } else if (native_battery_set_input_limit == nullptr) {
                reply("@@ chg: NativeBattery is not loaded\r\n");
            } else {
                reply("@@ chg input %u -> %d mA\r\n", ma, native_battery_set_input_limit(ma));
            }
        }
    } else if (strcmp(command, "cpu") == 0) {
        char *a = nextToken(&cursor);
        if (a == nullptr) {
            if (native_cpu_report != nullptr) native_cpu_report();
            else reply("@@ cpu: NativeCpuClock is not loaded\r\n");
        } else if (strcmp(a, "a57") == 0) {
            uint32_t on = 0;
            if (!parseHex(nextToken(&cursor), &on)) {
                reply("@@ cpu a57: usage: @@cpu a57 <0 633.6 MHz | 1 960 MHz>\r\n");
            } else if (native_cpu_a57 == nullptr) {
                reply("@@ cpu: NativeCpuClock is not loaded\r\n");
            } else {
                reply("@@ cpu a57 %u -> %d\r\n", on, native_cpu_a57(int(on)));
            }
        } else {
            reply("@@ cpu: usage: @@cpu [a57 <0|1>]\r\n");
        }
    } else if (strcmp(command, "mem") == 0) {
        if (native_cpu_membench == nullptr) reply("@@ mem: NativeCpuClock is not loaded\r\n");
        else {
            const uint64_t mibs = native_cpu_membench();
            if (mibs != 0) reply("@@ mem: %llu MiB/s (8 MiB copy, read + write)\r\n", mibs);
            else reply("@@ mem: could not allocate the buffers\r\n");
        }
    } else if (strcmp(command, "ldo") == 0) {
        uint16_t bases[8];
        uint32_t count = 0;
        char *a = nextToken(&cursor);
        if (a == nullptr) {
            bases[count++] = 0x4500;   // L6, the PHY's 1.8 V
            bases[count++] = 0x5700;   // L24, the PHY's 3.075 V
            bases[count++] = 0x5b00;   // L28, the QMP's 1.0 V
        }
        while (a != nullptr && count < 8) {
            uint32_t base = 0;
            if (!parseHex(a, &base)) {
                reply("@@ ldo: usage: @@ldo [<pm8994 rail base, hex>...]\r\n");
                return;
            }
            bases[count++] = static_cast<uint16_t>(base);
            a = nextToken(&cursor);
        }
        for (uint32_t i = 0; i < count; i++) {
            uint8_t type = 0, subtype = 0, status = 0, range = 0, vset = 0, mode = 0, enable = 0;
            if (native_spmi_read == nullptr || !native_spmi_read(1, bases[i] + 0x04, &type) ||
                !native_spmi_read(1, bases[i] + 0x05, &subtype) ||
                !native_spmi_read(1, bases[i] + 0x08, &status) ||
                !native_spmi_read(1, bases[i] + 0x40, &range) ||
                !native_spmi_read(1, bases[i] + 0x41, &vset) ||
                !native_spmi_read(1, bases[i] + 0x45, &mode) ||
                !native_spmi_read(1, bases[i] + 0x46, &enable)) {
                reply("@@ ldo %04x: SPMI read failed\r\n", bases[i]);
                continue;
            }
            reply("@@ ldo %04x: type %02x/%02x status %02x %s range %u vset %02x mode %02x "
                  "enable %02x %s\r\n", bases[i], type, subtype, status,
                  (status & 0x80) ? "ready" : "not-ready", range, vset, mode, enable,
                  (enable & 0x80) ? "on" : "off");
        }
    } else if (strcmp(command, "md") == 0) {
        uint32_t phys = 0, length = 0;
        char *a = nextToken(&cursor), *b = nextToken(&cursor);
        uint8_t bytes[256];
        if (!parseHex(a, &phys) || !parseHex(b, &length) || length == 0 ||
            length > sizeof bytes || (length & 3) != 0) {
            reply("@@ md: usage: @@md <phys> <bytes, multiple of 4, <=256>\r\n");
        } else if (!commandWindowAllows(phys, length)) {
            reply("@@ md: %x+%u is outside the readable windows\r\n", phys, length);
        } else if (!readPhysical(phys, length, bytes)) {
            reply("@@ md: %x+%u did not map\r\n", phys, length);
        } else {
            tunnelHexdump(&queue_, phys, bytes, length);
            reply("@@ md: %u bytes at %x\r\n", length, phys);
        }
    } else if (strcmp(command, "echo") == 0) {
        while (*cursor == ' ') cursor++;
        reply("@@ %s\r\n", cursor);
    } else {
        reply("@@ unknown command '%s'\r\n", command);
    }
}
