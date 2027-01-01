// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/system.h>
#include <kern/thread.h>
#include <libkern/libkern.h>

#include "UsbController.h"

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
      bounce_(nullptr), eventPos_(0), up_(false), sink_(nullptr), sinkContext_(nullptr)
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
    uint32_t param1 = dwc3::kDepCfgXferCompleteEn | dwc3::kDepCfgXferNotReadyEn |
                      dwc3::kDepCfgEpNumber(endpoint);
    if (type != dwc3::kDepCmdTypeControl) param1 |= dwc3::kDepCfgXferInProgressEn;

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

bool Controller::bringUp()
{
    if (up_) return true;
    if (!core_.valid() || !phy_.valid()) {
        note(kStageWindow, "usb: bringUp before survey: no windows mapped");
        return false;
    }
    if (!allocate()) return false;

    char line[192];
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
    eventRing(line, sizeof line);
    note(kStageCore, line);

    // gadget.c:2113 __dwc3_gadget_start: DCFG keeps the firmware's other bits, loses the
    // speed field and the device address.
    const uint32_t revision = core_.read(dwc3::kGsnpsid) & 0xffffU;
    uint32_t dcfg = core_.read(dwc3::kDcfg) & ~dwc3::kDcfgSpeedMask;
    if (revision < kDwc3Revision220a) {
        // STAR#9000525659: below 2.20a, asking for USB2-only mode can leave Run/Stop
        // metastable, so those cores are always told SuperSpeed.
        dcfg |= kDcfgSuperSpeed;
    } else {
        dcfg |= dwc3::kDcfgHighSpeed;
    }
    dcfg |= dwc3::kDcfgDevAddr(0);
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

    // dwc3_gadget_run_stop: RUN_STOP connects the pull-ups; DEVCTRLHLT leaves when the
    // controller has accepted the change.
    core_.write(dwc3::kDctl, core_.read(dwc3::kDctl) | dwc3::kDctlRunStop);
    uint32_t waited = 0;
    while (core_.read(dwc3::kDsts) & dwc3::kDstsDevCtrlHlt) {
        if (++waited > 100) {
            snprintf(line, sizeof line, "usb: the controller stayed halted (dsts %08x dctl %08x)",
                     core_.read(dwc3::kDsts), core_.read(dwc3::kDctl));
            note(kStageCore, line);
            return false;
        }
        IODelay(100);
    }

    core_.write(dwc3::kDevten, kDevtenDefault);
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
        // core.h: dwc3_event_type is is_devspec:1 then type:7; a device event is the one whose
        // type is DWC3_EVENT_TYPE_DEV, and everything else is an endpoint event whose same bits
        // are endpoint_number:5 and endpoint_event:4.
        // core.h: gadget.c tests !event->type.is_devspec first: the DEV type value (0) sits
        // in bits 1-7 of an endpoint event too (endpoint number 0, event 0), so the flag, not
        // the value, is what tells the two apart.
        const bool isDevSpec = (word0 & dwc3::kEventIsDevSpec) != 0;
        event.device = !isDevSpec && (((word0 >> 1) & 0x7fU) == kEventTypeDevice);
        if (event.device) {
            event.deviceEvent = (word0 >> 1) & 0x7fU;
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