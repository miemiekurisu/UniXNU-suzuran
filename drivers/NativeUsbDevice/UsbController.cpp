// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/system.h>
#include <kern/thread.h>
#include <libkern/libkern.h>

#include "UsbController.h"
#include "UsbDescriptors.h"

namespace usb {
namespace {

// DWC3_GCTL_PRTCAPDIR is a two-bit field (core.h); the header names the encodings, not the mask.
constexpr uint32_t kGctlPrteCapMask = 0x3U << 12;
constexpr uint32_t kDwc3Revision220a = 0x220aU;   // DWC3_REVISION_220A
constexpr uint32_t kDcfgSuperSpeed = 4U;          // DWC3_DCFG_SUPERSPEED, the STAR#9000525659 value
// core.c writes (event buffer length - 8) into GEVNTSIZ.
constexpr uint32_t kGevntSizReserved = 8;
// phy-msm-hsusb.c's register map for the PHY's own window (PORT_OFFSET(0) is 0, so these are
// the same numbers the QSCRATCH view of the core window shows at f92f8800).
constexpr uint32_t kPhyCoreVersion = 0x00;   // readl_relaxed(phy->base), version and flags
constexpr uint32_t kPhyCtrl = 0x10;          // HS_PHY_CTRL_REG(0)
constexpr uint32_t kPhyParamOverride = 0x14; // PARAMETER_OVERRIDE_X_REG(0)
constexpr uint32_t kPhyCtrlCommon = 0xec;    // HS_PHY_CTRL_COMMON_REG, only at 0x10020061 and up
constexpr uint32_t kTcsrUsb30Control = 1U << 8;   // phy-msm-hsusb.c:843, dwc3-msm.c:3564
constexpr uint32_t kDevtenDefault = dwc3::kDevtenDisconNEvtEn | dwc3::kDevtenUsbRstEn |
                                    dwc3::kDevtenConnectDoneEn | dwc3::kDevtenUlstCngEn |
                                    dwc3::kDevtenWkupEvtEn;
constexpr uint32_t kCommandError = 0x2000U;  // gadget.c: reg & 0x2000 means the command failed
constexpr uint32_t kEventTypeDevice = 0;     // core.h: DWC3_EVENT_TYPE_DEV
constexpr uint32_t kCommandTimeout = 1500;   // gadget.c: dwc3_send_gadget_ep_cmd

void barrier()
{
    __asm__ volatile("dsb sy" ::: "memory");
}

}   // namespace

// ---------------------------------------------------------------------------
// Windows
// ---------------------------------------------------------------------------
bool Window::open(uint64_t phys, uint64_t size)
{
    IOMemoryDescriptor *range = IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut);
    if (!range) return false;
    map = range->map(kIOMapInhibitCache);
    range->release();
    if (map) base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    return base != nullptr;
}

void Window::close()
{
    if (map) {
        map->release();
        map = nullptr;
    }
    base = nullptr;
}

uint32_t Window::read(uint32_t offset) const
{
    return *reinterpret_cast<volatile uint32_t *>(base + offset);
}

void Window::write(uint32_t offset, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(base + offset) = value;
    barrier();
}

// ---------------------------------------------------------------------------
// Controller
// ---------------------------------------------------------------------------
Controller::Controller()
    : memory_(nullptr), buffer_(nullptr), bufferPhys_(0), events_(nullptr), trbs_(nullptr),
      bounce_(nullptr), log_(nullptr), logPhys_(0), eventPos_(0), up_(false), reset_(false),
      logBusy_(false), logReady_(false), sink_(nullptr), sinkContext_(nullptr)
{
}

Controller::~Controller()
{
    release();
    core_.close();
    phy_.close();
    tcsr_.close();
}

void Controller::note(uint32_t stage, const char *text)
{
    IOLog("NativeUsb: %s\n", text);
    if (sink_) sink_(sinkContext_, stage, text);
}

void Controller::release()
{
    if (memory_) {
        memory_->release();
        memory_ = nullptr;
    }
    buffer_ = nullptr;
    events_ = nullptr;
    trbs_ = nullptr;
    bounce_ = nullptr;
    bufferPhys_ = 0;
    up_ = false;
}

bool Controller::allocate()
{
    if (memory_) return true;
    // The event ring, the TRBs and the EP0 bounce buffer in one physically contiguous block
    // below 4 GiB: the controller addresses memory physically (the usb3 node has no iommus
    // property in msm8994.dtsi), and GEVNTADRHI/DEPCMDPAR carry the upper word but 32-bit
    // addresses remove the question.
    memory_ = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryKernelUserShared |
            kIOMapWriteCombineCache,
        kAllocationBytes, 0xfffff000ULL);
    if (!memory_) {
        note(kStageWindow, "usb: no contiguous memory for the event ring and TRBs");
        return false;
    }
    buffer_ = static_cast<uint8_t *>(memory_->getBytesNoCopy());
    IOByteCount length = 0;
    bufferPhys_ = memory_->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    if (!buffer_ || !bufferPhys_ || length < kAllocationBytes || (bufferPhys_ >> 32)) {
        char line[160];
        snprintf(line, sizeof line, "usb: the ring block is unusable (phys %llx length %llu)",
                 static_cast<unsigned long long>(bufferPhys_),
                 static_cast<unsigned long long>(length));
        note(kStageWindow, line);
        release();
        return false;
    }
    bzero(buffer_, kAllocationBytes);
    events_ = buffer_ + kEventOffset;
    trbs_ = buffer_ + kTrbOffset;
    bounce_ = buffer_ + kBounceOffset;
    log_ = buffer_ + kLogOffset;
    logPhys_ = bufferPhys_ + kLogOffset;
    cmd_ = buffer_ + kCommandOffset;
    cmdPhys_ = bufferPhys_ + kCommandOffset;
    eventPos_ = 0;
    return true;
}

bool Controller::survey()
{
    if (!core_.open(dwc3::kCoreBase, dwc3::kCoreSize)) {
        note(kStageWindow, "usb: the core window at f9200000 did not map");
        return false;
    }
    if (!phy_.open(dwc3::kHsPhyBase, dwc3::kHsPhySize)) {
        note(kStageWindow, "usb: the hs phy window at f92f8800 did not map");
        return false;
    }
    // This board's hsphy node has no tcsr, and a firmware that already opened the port leaves
    // nothing for that bit to do, so a window that will not map is a note, not a stop.
    if (!tcsr_.open(dwc3::kTcsrBase, 0x1000)) {
        note(kStageWindow, "usb: the tcsr window at fd4ab000 did not map; carrying on without it");
    }
    if (!gcc_.open(0xfc400000ull, 0x10000)) {
        note(kStageWindow, "usb: the gcc window at fc400000 did not map; usb power stays unchecked");
    }

    const uint32_t snpsid = core_.read(dwc3::kGsnpsid);
    const uint32_t version = phy_.read(kPhyCoreVersion);
    char line[176];
    snprintf(line, sizeof line,
             "usb: gsnpsid %08x rev %04x phycore %08x gctl %08x gsts %08x dsts %08x",
             snpsid, snpsid & 0xffffU, version, core_.read(dwc3::kGctl), core_.read(dwc3::kGsts),
             core_.read(dwc3::kDsts));
    note(kStageWindow, line);
    snprintf(line, sizeof line,
             "usb: phyctrl %08x common %08x param %08x | gusb2phycfg %08x gusb3pipe %08x tcsr %08x",
             phy_.read(kPhyCtrl), phy_.read(kPhyCtrlCommon), phy_.read(kPhyParamOverride),
             core_.read(dwc3::kGusb2PhyCfg0), core_.read(dwc3::kGusb3PipeCtl0),
             tcsr_.valid() ? tcsr_.read(0) : 0xffffffffU);
    note(kStageWindow, line);
    // The QSCRATCH view of the same PHY, plus the device-side registers the firmware set while
    // fastboot was running: what a reset and re-programme has to end up matching.
    snprintf(line, sizeof line,
             "usb: qscratch ctl %08x gen %08x cgctl %08x | dcfg %08x dctl %08x devten %08x",
             core_.read(dwc3::kQscratchCtl), core_.read(dwc3::kQscratchGeneralCfg),
             core_.read(dwc3::kQscratchCgCtl), core_.read(dwc3::kDcfg), core_.read(dwc3::kDctl),
             core_.read(dwc3::kDevten));
    note(kStageWindow, line);

    if (snpsid == 0xffffffffU || version == 0xffffffffU) {
        note(kStageWindow, "usb: the block reads all ones, so its clock or power is off");
        return false;
    }
    if ((snpsid >> 16) != 0x5533U) {
        note(kStageWindow, "usb: gsnpsid is not a synopsys designware core, refusing to write");
        return false;
    }
    return true;
}

bool Controller::phyPrepare(char *line, size_t capacity)
{
    // msm_hsphy_init (phy-msm-hsusb.c:423): every write below is conditional on what the
    // register already holds, because the bootloader left this PHY running and a blind
    // re-initialisation would be the only thing that could stop it.
    const uint32_t version = phy_.read(kPhyCoreVersion);
    uint32_t writes = 0;

    const uint32_t ctrl = phy_.read(kPhyCtrl);
    const uint32_t wantedCtrl =
        ctrl | dwc3::kCtrlUtmiClkEn | dwc3::kCtrlClampMpmDpseDmseEnN | dwc3::kCtrlRetEnable;
    if (wantedCtrl != ctrl) {
        phy_.write(kPhyCtrl, wantedCtrl);
        IODelay(2000);
        writes++;
    }

    if (version >= dwc3::kCoreVersion120) {
        const uint32_t common = phy_.read(kPhyCtrlCommon);
        uint32_t wantedCommon = common | dwc3::kCommonOtgDisable0 | dwc3::kCommonOtgTune0Default |
                                dwc3::kCommonCommonOnN | dwc3::kCtrlFselDefault |
                                dwc3::kCommonRetEnable;
        // qcom,set-pllbtune is in this PHY's node, so msm_hsphy_init also sets these and
        // clears FSEL.
        wantedCommon |= dwc3::kCommonPllbTune | dwc3::kCommonClkCore;
        wantedCommon &= ~dwc3::kCommonFsel;
        if (wantedCommon != common) {
            phy_.write(kPhyCtrlCommon, wantedCommon);
            writes++;
        }
    }

    const uint32_t param = phy_.read(kPhyParamOverride);
    const uint32_t wantedParam = (param & ~dwc3::kParamOverrideMask) |
                                 (dwc3::kHsPhyInitSequence & dwc3::kParamOverrideMask);
    if (wantedParam != param) {
        phy_.write(kPhyParamOverride, wantedParam);
        writes++;
    }

    snprintf(line, capacity,
             "usb: phy core %08x ctrl %08x->%08x common %08x param %08x->%08x, %u writes, no phy "
             "reset (its reset line is a gcc sleep clock this driver does not own)",
             version, ctrl, phy_.read(kPhyCtrl), phy_.read(kPhyCtrlCommon), param,
             phy_.read(kPhyParamOverride), writes);
    return true;
}

bool Controller::qscratchInit(char *line, size_t capacity)
{
    // dwc3_msm_qscratch_reg_init (dwc3-msm.c:1295), which the wrapper runs on the RESET event
    // dwc3_core_reset raises just before the core and PHY soft resets.
    const uint32_t snpsid = core_.read(dwc3::kGsnpsid);
    const uint32_t generalBefore = core_.read(dwc3::kQscratchGeneralCfg);
    uint32_t general = generalBefore;
    if (snpsid < dwc3::kDwc3Revision250a) {
        general |= dwc3::kQscratchGeneralCfgXhciRev;
    }
    if (general != generalBefore) {
        core_.write(dwc3::kQscratchGeneralCfg, general);
    }

    const uint32_t cgBefore = core_.read(dwc3::kQscratchCgCtl);
    const uint32_t cg = cgBefore | dwc3::kQscratchCgCtlRamClocks;
    if (cg != cgBefore) {
        core_.write(dwc3::kQscratchCgCtl, cg);
    }

    snprintf(line, capacity,
             "usb: qscratch general %08x->%08x cgctl %08x->%08x snpsid %08x",
             generalBefore, core_.read(dwc3::kQscratchGeneralCfg), cgBefore,
             core_.read(dwc3::kQscratchCgCtl), snpsid);
    return true;
}

bool Controller::coreReset(char *line, size_t capacity)
{
    // dwc3_core_and_phy_soft_reset (core.c:147): hold the core in reset, pulse the PHY
    // resets in the core's own control registers, then let the core out again.
    const uint32_t gctl = core_.read(dwc3::kGctl);
    core_.write(dwc3::kGctl, gctl | dwc3::kGctlCoreSoftReset);

    const uint32_t pipe = core_.read(dwc3::kGusb3PipeCtl0);
    core_.write(dwc3::kGusb3PipeCtl0, pipe | dwc3::kGusb3PipeCtlPhySoftRst);
    IODelay(1000);
    core_.write(dwc3::kGusb3PipeCtl0, pipe & ~dwc3::kGusb3PipeCtlPhySoftRst);

    const uint32_t phycfg = core_.read(dwc3::kGusb2PhyCfg0);
    core_.write(dwc3::kGusb2PhyCfg0, phycfg | dwc3::kGusb2PhyCfgPhySoftRst);
    IODelay(1000);
    core_.write(dwc3::kGusb2PhyCfg0, phycfg & ~dwc3::kGusb2PhyCfgPhySoftRst);
    IODelay(300);

    core_.write(dwc3::kGctl, gctl & ~dwc3::kGctlCoreSoftReset);
    IODelay(1000);

    // core.c:424 issues the device soft reset too, and waits up to 500 ms for it.
    core_.write(dwc3::kDctl, dwc3::kDctlCsftRst);
    uint32_t waited = 0;
    while (core_.read(dwc3::kDctl) & dwc3::kDctlCsftRst) {
        if (++waited > 500) {
            snprintf(line, capacity, "usb: the device soft reset never completed (dctl %08x)",
                     core_.read(dwc3::kDctl));
            return false;
        }
        IODelay(1000);
    }

    snprintf(line, capacity, "usb: core reset, gctl %08x dctl %08x dsts %08x",
             core_.read(dwc3::kGctl), core_.read(dwc3::kDctl), core_.read(dwc3::kDsts));
    return true;
}

bool Controller::selectDeviceMode(char *line, size_t capacity)
{
    // core.c:76: the port capability direction, plus the "retry SuperSpeed three times" bit
    // that costs nothing on a USB2 bus.
    uint32_t gctl = core_.read(dwc3::kGctl);
    gctl = (gctl & ~kGctlPrteCapMask) | dwc3::kGctlPrteCapDir(dwc3::kGctlPrteCapDevice);
    gctl |= dwc3::kGctlU2RstEcn;
    // core.c:441-464: no scale-down, scramble on, and clock gating disabled, which is the state
    // dwc3-msm's POST_INITIALIZATION_EVENT leaves the core in.
    gctl &= ~(dwc3::kGctlScaleDownMask | dwc3::kGctlDisScramble);
    gctl |= dwc3::kGctlDsblClkGtng;
    core_.write(dwc3::kGctl, gctl);
    IODelay(1000);

    // dwc3-msm.c:3564 opens the primary port; phy-msm-hsusb.c:843 sets the same bit.
    if (tcsr_.valid()) {
        const uint32_t tcsr = tcsr_.read(0);
        if (!(tcsr & kTcsrUsb30Control)) tcsr_.write(0, tcsr | kTcsrUsb30Control);
    }

    snprintf(line, capacity, "usb: device mode, gctl %08x tcsr %08x", core_.read(dwc3::kGctl),
             tcsr_.valid() ? tcsr_.read(0) : 0xffffffffU);
    return true;
}

bool Controller::eventRing(char *line, size_t capacity)
{
    const uint64_t phys = bufferPhys_ + kEventOffset;
    core_.write(dwc3::kGevntAdrLo(0), static_cast<uint32_t>(phys));
    core_.write(dwc3::kGevntAdrHi(0), static_cast<uint32_t>(phys >> 32));
    core_.write(dwc3::kGevntSiz(0), (dwc3::kEventBufferBytes - kGevntSizReserved) & 0xffffU);
    core_.write(dwc3::kGevntCount(0), 0);
    eventPos_ = 0;

    const uint32_t count = core_.read(dwc3::kGevntCount(0)) & dwc3::kGevntCountMask;
    snprintf(line, capacity, "usb: event ring at %llx, %u bytes, count %u",
             static_cast<unsigned long long>(phys), dwc3::kEventBufferBytes, count);
    return true;
}

bool Controller::configureEp(uint8_t endpoint, uint32_t maxPacket, uint32_t type,
                             bool startConfig, char *line, size_t capacity)
{
    if (startConfig) {
        // gadget.c:500: ep0 gets DEPSTARTCFG with XferRscIdx 0; ep1 skips it. Endpoints above
        // ep1 need DEPSTARTCFG with XferRscIdx 2, once, which is what a data endpoint will add.
        const int ret = endpointCommand(0, dwc3::kDepCmdStartCfg, 0);
        if (ret != 0) {
            snprintf(line, capacity, "usb: STARTCFG failed (%d)", ret);
            return false;
        }
    }

    // gadget.c:522: DEPCFG param0/param1, with the FIFO number only for an IN endpoint.
    uint32_t param0 = dwc3::kDepCfgEpType(type) | dwc3::kDepCfgMaxPacketSize(maxPacket);
    if (endpoint & 1) param0 |= dwc3::kDepCfgFifoNumber(endpoint >> 1);
    // gadget.c:dwc3_gadget_set_ep_config: XferNotReadyEn belongs to EP0/EP1 and to isochronous
    // endpoints only. On the interrupt IN endpoint the host polls (EP3 here) it fires on every
    // poll that finds no TRB queued, and the host polls that endpoint as soon as it opens the
    // port: the resulting event storm kept the device thread so busy that its heartbeat never
    // ran, which is what silenced the console tunnel the moment a reader attached.
    uint32_t param1 = dwc3::kDepCfgXferCompleteEn | dwc3::kDepCfgEpNumber(endpoint);
    if (type != dwc3::kDepCmdTypeControl) param1 |= dwc3::kDepCfgXferInProgressEn;
    if (endpoint <= 1) param1 |= dwc3::kDepCfgXferNotReadyEn;
    if (type == dwc3::kDepCmdTypeInterrupt) {
        param1 |= dwc3::kDepCfgBintervalM1(kNotifyInterval - 1);
    }

    int ret = endpointCommand(endpoint, dwc3::kDepCmdSetEpConfig, param0, param1);
    if (ret != 0) {
        snprintf(line, capacity, "usb: DEPCFG ep%u failed (%d) p0 %08x p1 %08x", endpoint, ret,
                 param0, param1);
        return false;
    }
    ret = endpointCommand(endpoint, dwc3::kDepCmdSetXferResource, dwc3::kDepXferCfgNumXferRes(1));
    if (ret != 0) {
        snprintf(line, capacity, "usb: DEPXFERCFG ep%u failed (%d)", endpoint, ret);
        return false;
    }
    core_.write(dwc3::kDalepena, core_.read(dwc3::kDalepena) | (1U << endpoint));
    return true;
}

bool Controller::armSetup()
{
    return startTransfer(0, bouncePhys(), 8, dwc3::kTrbCtlControlSetup);
}

bool Controller::configureData(char *line, size_t capacity)
{
    if (logReady_) return true;
    // gadget.c:888 __dwc3_gadget_ep_enable for every endpoint the configuration names, in the
    // order the descriptor lists them. DEPSTARTCFG already ran for ep0, and gadget.c:564 skips
    // it for anything else, so these only need DEPCFG plus their transfer resource.
    struct {
        uint8_t endpoint;
        uint32_t maxPacket;
        uint32_t type;
    } const endpoints[] = {
        {kEpNotify, kNotifyMaxPacket, dwc3::kDepCmdTypeInterrupt},
        {kEpDataOut, kDataMaxPacket, dwc3::kDepCmdTypeBulk},
        {kEpDataIn, kDataMaxPacket, dwc3::kDepCmdTypeBulk},
    };
    for (uint32_t i = 0; i < sizeof endpoints / sizeof endpoints[0]; i++) {
        if (!configureEp(endpoints[i].endpoint, endpoints[i].maxPacket, endpoints[i].type, false,
                         line, capacity)) {
            return false;
        }
    }
    // A bulk IN endpoint can only move data through a TX FIFO, and which FIFOs exist is the
    // bootloader's choice, not ours: the numbers go in the record so a transfer that never
    // completes can be told apart from an endpoint that was never wired up.
    snprintf(line, capacity,
             "usb: data endpoints on, dalepena %08x tx0 %08x tx1 %08x tx2 %08x tx3 %08x rx0 %08x",
             core_.read(dwc3::kDalepena), core_.read(dwc3::kGtxFifoSiz(0)),
             core_.read(dwc3::kGtxFifoSiz(1)), core_.read(dwc3::kGtxFifoSiz(2)),
             core_.read(dwc3::kGtxFifoSiz(3)), core_.read(dwc3::kGrxFifoSiz(0)));
    logReady_ = true;
    outBusy_ = false;
    outArmed_ = 0;
    return true;
}

bool Controller::startLogTransfer(uint32_t count)
{
    if (!logReady_ || logBusy_ || count == 0) return false;
    if (count >= kLogBytes) count = kLogBytes - 1;   // always end on a short packet
    logBusy_ = true;
    if (!startTransfer(kEpDataIn, logPhys_, count, dwc3::kTrbCtlNormal)) {
        logBusy_ = false;
        return false;
    }
    return true;
}

void Controller::endLogTransfer()
{
    if (!logBusy_) return;
    // gadget.c: dwc3_stop_active_transfer uses ENDTRANSFER with the force bit clear and then
    // waits for the command; a bulk IN TRB the host never asked for is retired the same way.
    endpointCommand(kEpDataIn, dwc3::kDepCmdEndTransfer, 0);
    logBusy_ = false;
}

bool Controller::startCommandTransfer(uint32_t count)
{
    if (!logReady_ || outBusy_ || count == 0) return false;
    if (count > kCommandBytes) count = kCommandBytes;
    outBusy_ = true;
    outArmed_ = count;
    // gadget.c: a queued request only becomes visible to the core when the endpoint is
    // kicked; for OUT that is the same STARTTRANSFER used for IN, pointing at the TRB.
    if (!startTransfer(kEpDataOut, cmdPhys_, count, dwc3::kTrbCtlNormal)) {
        outBusy_ = false;
        outArmed_ = 0;
        return false;
    }
    return true;
}

// The GCC register set this driver has to keep an eye on, all from clock-gcc-8994.c and
// msm-gdsc.dtsi (gdsc_usb30 sits at fc401e84, so +0x1e84 in this window).
namespace {
constexpr uint32_t kGccUsb30Gdscr = 0x1e84;
constexpr uint32_t kGccUsb30MasterCbcr = 0x03c8;
constexpr uint32_t kGccUsb30SleepCbcr = 0x03cc;
constexpr uint32_t kGccUsb30MockUtmiCbcr = 0x03d0;
constexpr uint32_t kGccSysNocUsb3AxiCbcr = 0x03fc;
constexpr uint32_t kGccUsb3PhyAuxCbcr = 0x1408;
constexpr uint32_t kGccUsb3PhyPipeCbcr = 0x140c;
constexpr uint32_t kGccUsbPhyCfgAhb2PhyCbcr = 0x1a84;
constexpr uint32_t kGdscPowerOn = 1u << 31;   // PWR_ON_MASK in gdsc.c
constexpr uint32_t kGdscSwCollapse = 1u;      // SW_COLLAPSE_MASK in gdsc.c
}   // namespace

bool Controller::usbPower(char *line, size_t capacity, bool *turnedOn)
{
    if (turnedOn) *turnedOn = false;
    if (!gcc_.valid()) {
        snprintf(line, capacity, "usb: no gcc window, usb power unknown");
        return false;
    }
    bool turned = false;
    const uint32_t gdscr = gcc_.read(kGccUsb30Gdscr);
    if (!(gdscr & kGdscPowerOn)) {
        // gdsc.c gdsc_enable: clear SW_COLLAPSE, then poll PWR_ON for up to 100 * 100 us.
        gcc_.write(kGccUsb30Gdscr, gdscr & ~kGdscSwCollapse);
        for (uint32_t i = 0; i < 100; i++) {
            if (gcc_.read(kGccUsb30Gdscr) & kGdscPowerOn) break;
            IODelay(100);
        }
        turned = true;
    }
    const uint32_t branches[] = {
        kGccUsb30MasterCbcr, kGccUsb30SleepCbcr, kGccUsb30MockUtmiCbcr,
        kGccSysNocUsb3AxiCbcr, kGccUsb3PhyAuxCbcr, kGccUsb3PhyPipeCbcr,
        kGccUsbPhyCfgAhb2PhyCbcr,
    };
    for (uint32_t i = 0; i < sizeof branches / sizeof branches[0]; i++) {
        const uint32_t value = gcc_.read(branches[i]);
        if (!(value & 1u)) {   // branch CBCR bit 0 is the enable
            gcc_.write(branches[i], value | 1u);
            turned = true;
        }
    }
    snprintf(line, capacity,
             "usb: usb power gdscr %08x master %08x sleep %08x utmi %08x axi %08x aux %08x "
             "pipe %08x ahb %08x%s",
             gcc_.read(kGccUsb30Gdscr), gcc_.read(kGccUsb30MasterCbcr),
             gcc_.read(kGccUsb30SleepCbcr), gcc_.read(kGccUsb30MockUtmiCbcr),
             gcc_.read(kGccSysNocUsb3AxiCbcr), gcc_.read(kGccUsb3PhyAuxCbcr),
             gcc_.read(kGccUsb3PhyPipeCbcr), gcc_.read(kGccUsbPhyCfgAhb2PhyCbcr),
             turned ? ", turned on" : "");
    if (turnedOn) *turnedOn = turned;
    return (gcc_.read(kGccUsb30Gdscr) & kGdscPowerOn) != 0;
}

bool Controller::bringUp()
{
    if (up_) return true;
    if (!core_.valid() || !phy_.valid()) {
        note(kStageWindow, "usb: bringUp before survey: no windows mapped");
        return false;
    }
    if (!allocate()) return false;

    char line[192];
    usbPower(line, sizeof line);
    note(kStageWindow, line);
    if (reset_) {
        phyPrepare(line, sizeof line);
        note(kStageCore, line);
        qscratchInit(line, sizeof line);
        note(kStageCore, line);
        if (!coreReset(line, sizeof line)) {
            note(kStageCore, line);
            return false;
        }
        note(kStageCore, line);
        selectDeviceMode(line, sizeof line);
        note(kStageCore, line);
    } else {
        // The firmware was serving fastboot on this very controller moments ago, so its PHY and
        // its GCTL mode are known good. Only the device-side state machine is rebuilt: the core
        // soft reset plus the two PHY soft resets throw away the PHY programming that made
        // fastboot work, and there is no way back from here to that state. What the host needs
        // is the opposite of a reset: a visible disconnect followed by a fresh attach.
        snprintf(line, sizeof line,
                 "usb: takeover, gctl %08x gsts %08x dsts %08x dctl %08x dcfg %08x dalepena %08x",
                 core_.read(dwc3::kGctl), core_.read(dwc3::kGsts), core_.read(dwc3::kDsts),
                 core_.read(dwc3::kDctl), core_.read(dwc3::kDcfg), core_.read(dwc3::kDalepena));
        note(kStageWindow, line);
        // dwc3-msm.c DWC3_CONTROLLER_POST_INITIALIZATION_EVENT: this SoC has a documented bug
        // where the core's internal RAM clock wedges if it is allowed to gate itself.
        core_.write(dwc3::kGctl, core_.read(dwc3::kGctl) | dwc3::kGctlDsblClkGtng);
        if (!haltDevice(line, sizeof line)) {
            note(kStageCore, line);
            return false;
        }
        note(kStageCore, line);
        if (!deviceSoftReset(line, sizeof line)) {
            note(kStageCore, line);
            return false;
        }
        note(kStageCore, line);
    }
    eventRing(line, sizeof line);
    note(kStageCore, line);

    // gadget.c:2113 __dwc3_gadget_start: DCFG keeps the firmware's other bits, loses the
    // speed field and the device address. The address matters: fastboot enumerated on address
    // 6, and a device that answers on 6 while the host drives address 0 never sees a SETUP.
    const uint32_t revision = core_.read(dwc3::kGsnpsid) & 0xffffU;
    uint32_t dcfg = core_.read(dwc3::kDcfg) & ~(dwc3::kDcfgSpeedMask | dwc3::kDcfgDevAddrMask);
    if (revision < kDwc3Revision220a) {
        // STAR#9000525659: below 2.20a, asking for USB2-only mode can leave Run/Stop
        // metastable, so those cores are always told SuperSpeed.
        dcfg |= kDcfgSuperSpeed;
    } else {
        dcfg |= dwc3::kDcfgHighSpeed;
    }
    core_.write(dwc3::kDcfg, dcfg);

    if (!configureEp(0, dwc3::kEp0MaxPacket, dwc3::kDepCmdTypeControl, true, line, sizeof line)) {
        note(kStageEp0, line);
        return false;
    }
    if (!configureEp(1, dwc3::kEp0MaxPacket, dwc3::kDepCmdTypeControl, false, line, sizeof line)) {
        note(kStageEp0, line);
        return false;
    }
    if (!armSetup()) {
        note(kStageEp0, "usb: the first SETUP transfer did not start");
        return false;
    }

    // dwc3_runtime_resume clears SUSPHY before the controller runs; a phy the firmware left in
    // suspend would hold the pull-up back and the host would see nothing at all.
    const uint32_t phycfg = core_.read(dwc3::kGusb2PhyCfg0);
    if (phycfg & dwc3::kGusb2PhyCfgSusPhy) {
        core_.write(dwc3::kGusb2PhyCfg0, phycfg & ~dwc3::kGusb2PhyCfgSusPhy);
        snprintf(line, sizeof line, "usb: the phy was suspended, gusb2phycfg %08x->%08x", phycfg,
                 core_.read(dwc3::kGusb2PhyCfg0));
        note(kStageEp0, line);
    }

    // DEVTEN before the pull-up: USBRst and ConnectDone are the first two events a fresh
    // attach produces, and they would be lost if the mask went in afterwards.
    core_.write(dwc3::kDevten, kDevtenDefault);
    // gadget.c: dwc3_gadget_pullup is a run_stop(false) followed by a run_stop(true); giving the
    // controller the disconnect explicitly is what makes the host enumerate us from scratch.
    IODelay(20000);
    if (!connectLink(line, sizeof line)) {
        note(kStageEp0, line);
        return false;
    }
    up_ = true;

    snprintf(line, sizeof line,
             "usb: connected, dcfg %08x dctl %08x dsts %08x dalepena %08x devten %08x rev %04x",
             core_.read(dwc3::kDcfg), core_.read(dwc3::kDctl), core_.read(dwc3::kDsts),
             core_.read(dwc3::kDalepena), core_.read(dwc3::kDevten), revision);
    note(kStageEp0, line);
    snprintf(line, sizeof line, "usb: link gsts %08x gusb2phycfg %08x guctl %08x gctl %08x",
             core_.read(dwc3::kGsts), core_.read(dwc3::kGusb2PhyCfg0),
             core_.read(dwc3::kGuctl), core_.read(dwc3::kGctl));
    note(kStageEp0, line);
    return true;
}

// ---------------------------------------------------------------------------
// Link transitions
// ---------------------------------------------------------------------------
bool Controller::haltDevice(char *line, size_t capacity)
{
    // gadget.c: dwc3_gadget_run_stop(is_on = 0). Clearing RUN_STOP removes the D+ pull-up and
    // DEVCTRLHLT going high is the core confirming that the device controller is halted. A host
    // that still believes it is talking to the device from the previous enumeration only
    // re-enumerates after it has seen that disconnect.
    const uint32_t dctl = core_.read(dwc3::kDctl);
    if (dctl & dwc3::kDctlRunStop) {
        core_.write(dwc3::kDctl, dctl & ~dwc3::kDctlRunStop);
        uint32_t waited = 0;
        while (!(core_.read(dwc3::kDsts) & dwc3::kDstsDevCtrlHlt)) {
            if (++waited > 100) {
                snprintf(line, capacity,
                         "usb: the device controller would not halt (dsts %08x dctl %08x)",
                         core_.read(dwc3::kDsts), core_.read(dwc3::kDctl));
                return false;
            }
            IODelay(100);
        }
    }
    snprintf(line, capacity, "usb: disconnected for a fresh attach, dsts %08x dctl %08x",
             core_.read(dwc3::kDsts), core_.read(dwc3::kDctl));
    return true;
}

bool Controller::deviceSoftReset(char *line, size_t capacity)
{
    // gadget.c: dwc3_gadget_run_stop issues the device soft reset on every connect, and that is
    // what clears the endpoint state and the address the previous enumeration left behind.
    core_.write(dwc3::kDctl, core_.read(dwc3::kDctl) | dwc3::kDctlCsftRst);
    uint32_t waited = 0;
    while (core_.read(dwc3::kDctl) & dwc3::kDctlCsftRst) {
        if (++waited > 500) {
            snprintf(line, capacity, "usb: the device soft reset never completed (dctl %08x)",
                     core_.read(dwc3::kDctl));
            return false;
        }
        IODelay(1000);
    }
    snprintf(line, capacity, "usb: device soft reset, dcfg %08x dsts %08x",
             core_.read(dwc3::kDcfg), core_.read(dwc3::kDsts));
    return true;
}

bool Controller::connectLink(char *line, size_t capacity)
{
    // gadget.c: dwc3_gadget_run_stop(is_on = 1): KEEP_CONNECT is cleared on 1.94a and later so
    // the connect is driven from scratch, then RUN_STOP raises the pull-up.
    const uint32_t dctl = core_.read(dwc3::kDctl) & ~dwc3::kDctlKeepConnect;
    core_.write(dwc3::kDctl, dctl | dwc3::kDctlRunStop);
    uint32_t waited = 0;
    while (core_.read(dwc3::kDsts) & dwc3::kDstsDevCtrlHlt) {
        if (++waited > 100) {
            snprintf(line, capacity, "usb: the controller stayed halted (dsts %08x dctl %08x)",
                     core_.read(dwc3::kDsts), core_.read(dwc3::kDctl));
            return false;
        }
        IODelay(100);
    }
    snprintf(line, capacity, "usb: connect, dctl %08x dsts %08x gsts %08x",
             core_.read(dwc3::kDctl), core_.read(dwc3::kDsts), core_.read(dwc3::kGsts));
    return true;
}

int Controller::endpointCommand(uint8_t endpoint, uint32_t command, uint32_t param0,
                                uint32_t param1, uint32_t param2)
{
    core_.write(dwc3::kDepCmdPar0(endpoint), param0);
    core_.write(dwc3::kDepCmdPar1(endpoint), param1);
    core_.write(dwc3::kDepCmdPar2(endpoint), param2);
    core_.write(dwc3::kDepCmd(endpoint), command | dwc3::kDepCmdCmdAct);
    for (uint32_t spin = 0; spin < kCommandTimeout; spin++) {
        const uint32_t reg = core_.read(dwc3::kDepCmd(endpoint));
        if (!(reg & dwc3::kDepCmdCmdAct)) return (reg & kCommandError) ? -2 : 0;
        IODelay(1);
    }
    return -1;
}

bool Controller::startTransfer(uint8_t slot, uint64_t buffer, uint32_t length, uint32_t trbType)
{
    volatile uint32_t *trb = reinterpret_cast<volatile uint32_t *>(trbs_ + slot * 16);
    trb[0] = static_cast<uint32_t>(buffer);
    trb[1] = static_cast<uint32_t>(buffer >> 32);
    trb[2] = length & dwc3::kTrbSizeMask;
    // ep0.c:84 dwc3_ep0_start_trans sets exactly these four control bits on every TRB.
    trb[3] = dwc3::kTrbCtrlTrbCtl(trbType) | dwc3::kTrbCtrlHwo | dwc3::kTrbCtrlLst |
             dwc3::kTrbCtrlIoc | dwc3::kTrbCtrlIspImi;
    barrier();

    const uint64_t phys = bufferPhys_ + kTrbOffset + slot * 16;
    return endpointCommand(slot, dwc3::kDepCmdStartTransfer,
                           static_cast<uint32_t>(phys >> 32),
                           static_cast<uint32_t>(phys)) == 0;
}

uint32_t Controller::transferRemaining(uint8_t slot) const
{
    const volatile uint32_t *trb = reinterpret_cast<volatile uint32_t *>(trbs_ + slot * 16);
    return trb[2] & dwc3::kTrbSizeMask;
}

uint32_t Controller::transferStatus(uint8_t slot) const
{
    const volatile uint32_t *trb = reinterpret_cast<volatile uint32_t *>(trbs_ + slot * 16);
    return dwc3::kTrbSizeTrbSts(trb[2]);
}

uint32_t Controller::poll(Event *out, uint32_t max)
{
    if (!up_ || !out || max == 0) return 0;
    uint32_t count = core_.read(dwc3::kGevntCount(0)) & dwc3::kGevntCountMask;
    uint32_t taken = 0;
    while (count >= dwc3::kEventBytes && taken < max) {
        const volatile uint32_t *words =
            reinterpret_cast<volatile uint32_t *>(events_ + eventPos_);
        const uint32_t word0 = words[0];
        Event &event = out[taken];
        // gadget.c:4378 dwc3_process_event_entry: !is_devspec is an endpoint event, and a
        // device event is is_devspec set with the DEV type. core.h:1426 says the device-event
        // record keeps device_event (bits 7:1) at 0x00 and puts the real event in devt.type
        // (bits 11:8); reading bits 7:1 here instead made every device event look like
        // Disconnect, so no bus reset was ever acted on and EP0 was never re-armed.
        const bool isDevSpec = (word0 & dwc3::kEventIsDevSpec) != 0;
        event.device = isDevSpec && (((word0 >> 1) & 0x7fU) == kEventTypeDevice);
        if (event.device) {
            event.deviceEvent = (word0 >> 8) & 0x0fU;
            event.endpoint = 0;
            event.endpointEvent = 0;
            event.status = 0;
        } else {
            event.deviceEvent = 0;
            event.endpoint = static_cast<uint8_t>((word0 >> 1) & 0x1fU);
            event.endpointEvent = static_cast<uint8_t>((word0 >> 6) & 0x0fU);
            event.status = static_cast<uint8_t>((word0 >> 12) & 0x0fU);
        }

        taken++;
        eventPos_ = (eventPos_ + dwc3::kEventBytes) % dwc3::kEventBufferBytes;
        count -= dwc3::kEventBytes;
        // gadget.c:3559 returns the consumed bytes: a write to GEVNTCOUNT subtracts.
        core_.write(dwc3::kGevntCount(0), dwc3::kEventBytes);
    }
    return taken;
}

}   // namespace usb
