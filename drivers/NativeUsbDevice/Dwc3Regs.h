// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// DWC3 register offsets and field encodings for the Sony Xperia Z5 Dual (E6683, sumire, MSM8994).
//
// Every constant here is quoted from the msm8994 kernel tree that ships for this phone
// (repos/android_kernel_sony_msm8994): drivers/usb/dwc3/{core.h,gadget.h,ep0.c,core.c},
// drivers/usb/dwc3/dwc3-msm.c, drivers/usb/phy/phy-msm-hsusb.c and
// arch/arm/boot/dts/qcom/msm8994.dtsi. Nothing here is inferred from another SoC or from
// memory: a bring-up that guesses a bit position writes to whatever that bit really is.
#ifndef NATIVE_USB_DWC3_REGS_H
#define NATIVE_USB_DWC3_REGS_H

#include <stdint.h>

namespace dwc3 {

// ---------------------------------------------------------------------------
// Where the blocks are (msm8994.dtsi)
// ---------------------------------------------------------------------------
// usb3: ssusb@f9200000, reg = <0xf9200000 0xfc000>, <0xfd4ab000 0x4>
constexpr uint64_t kCoreBase  = 0xf9200000ULL;
constexpr uint64_t kCoreSize  = 0xfc000ULL;
constexpr uint64_t kTcsrBase  = 0xfd4ab000ULL;   // reg entry 1: "Enable USB3 on the primary USB port"
constexpr uint64_t kTcsrSize  = 0x4ULL;
// hsphy0: hsphy@f92f8800, reg = <0xf92f8800 0x3ff>, <0xf9b3a000 0x110>
constexpr uint64_t kHsPhyBase = 0xf92f8800ULL;
constexpr uint64_t kHsPhySize = 0x400ULL;
// qcom,hsphy-init for this board, not the msm8994 default: msm8994.dtsi:1574 says 0x00d191a4,
// msm8994-kitakami_sumire_common.dtsi:962 overrides it with 0x00fbdfa7 (the host value is
// 0x00fbc7a7). PARAMETER_OVERRIDE_X_REG only takes the low 26 bits (phy-msm-hsusb.c:414).
constexpr uint32_t kHsPhyInitSequence = 0x00fbdfa7U;

// The controller's own view of the PHY sits in the QSCRATCH window inside the DWC3 block
// (dwc3-msm.c: QSCRATCH_REG_OFFSET).
constexpr uint32_t kQscratch             = 0x000f8800U;
constexpr uint32_t kQscratchGeneralCfg   = kQscratch + 0x08U;
constexpr uint32_t kQscratchHsPhyCtrl    = kQscratch + 0x10U;
constexpr uint32_t kQscratchParamOverride = kQscratch + 0x14U;
constexpr uint32_t kQscratchCgCtl        = kQscratch + 0x28U;
constexpr uint32_t kQscratchHsPhyCommon  = kQscratch + 0xecU;
constexpr uint32_t kQscratchCtl          = kQscratch + 0x04U;
// dwc3-msm.c:1297: cores below 2.50a need XHCI_REV (BIT(2)) set in GENERAL_CFG.
constexpr uint32_t kQscratchGeneralCfgXhciRev = 1U << 2;
// dwc3-msm.c:1307: master clock for the RAMs, so BAM can reach them while GCTL gates the rest.
constexpr uint32_t kQscratchCgCtlRamClocks = 0x18U;

// HS_PHY_CTRL_REG bits (phy-msm-hsusb.c)
constexpr uint32_t kCtrlRetEnable            = 1U << 1;
constexpr uint32_t kCtrlFselDefault          = 0x3U << 4;
constexpr uint32_t kCtrlCommonOnN            = 1U << 11;
constexpr uint32_t kCtrlOtgDisable0          = 1U << 12;
constexpr uint32_t kCtrlUtmiClkEn            = 1U << 21;
constexpr uint32_t kCtrlClampMpmDpseDmseEnN  = 1U << 26;

// HS_PHY_CTRL_COMMON_REG bits (phy-msm-hsusb.c; these are a different register with its own
// numbering, so OTGDISABLE0 here is bit 11 while HS_PHY_CTRL_REG's is bit 12)
constexpr uint32_t kCommonRetEnable      = 1U << 3;
constexpr uint32_t kCommonFsel           = 0x7U << 4;
constexpr uint32_t kCommonCommonOnN      = 1U << 7;
constexpr uint32_t kCommonOtgTune0Default = 0x4U << 8;
constexpr uint32_t kCommonOtgDisable0    = 1U << 11;
constexpr uint32_t kCommonClkCore        = 1U << 14;
constexpr uint32_t kCommonPllbTune       = 1U << 15;

constexpr uint32_t kParamOverrideMask = 0x03ffffffU;
constexpr uint32_t kCoreVersion120    = 0x10020061U;   // MSM_CORE_VER_120

// DWC3 revisions, compared against the whole GSNPSID (core.h:856).
constexpr uint32_t kDwc3Revision194a = 0x5533194aU;
constexpr uint32_t kDwc3Revision250a = 0x5533250aU;

// ---------------------------------------------------------------------------
// Global registers (core.h)
// ---------------------------------------------------------------------------
constexpr uint32_t kGctl         = 0xc110;
constexpr uint32_t kGsts         = 0xc118;
constexpr uint32_t kGsnpsid      = 0xc120;
constexpr uint32_t kGuctl        = 0xc12c;
constexpr uint32_t kGusb2PhyCfg0 = 0xc200;
constexpr uint32_t kGusb3PipeCtl0 = 0xc2c0;
constexpr uint32_t kGtxFifoSiz(uint32_t n)
{
    return 0xc300 + (n) * 0x04;
}
constexpr uint32_t kGrxFifoSiz(uint32_t n)
{
    return 0xc380 + (n) * 0x04;
}
constexpr uint32_t kGevntAdrLo(uint32_t n)
{
    return 0xc400 + (n) * 0x10;
}
constexpr uint32_t kGevntAdrHi(uint32_t n)
{
    return 0xc404 + (n) * 0x10;
}
constexpr uint32_t kGevntSiz(uint32_t n)
{
    return 0xc408 + (n) * 0x10;
}
constexpr uint32_t kGevntCount(uint32_t n)
{
    return 0xc40c + (n) * 0x10;
}

constexpr uint32_t kGctlCoreSoftReset = 1U << 11;
constexpr uint32_t kGctlPrteCapDir(uint32_t n)
{
    return (n) << 12;
}
constexpr uint32_t kGctlPrteCapHost   = 1;
constexpr uint32_t kGctlPrteCapDevice = 2;
constexpr uint32_t kGctlPrteCapOtg    = 3;
constexpr uint32_t kGctlDisScramble   = 1U << 3;
constexpr uint32_t kGctlScaleDownMask = 0x3U << 4;
constexpr uint32_t kGctlU2RstEcn      = 1U << 16;
// core.c:441 clears SCALEDOWN and DISSCRAMBLE; dwc3-msm's POST_INITIALIZATION_EVENT then sets
// DSBLCLKGTNG, which is the state the vendor driver leaves the core in (this RTL otherwise gets
// its internal RAM clock stuck when it enters a low power mode).
constexpr uint32_t kGctlDsblClkGtng   = 1U << 0;

constexpr uint32_t kGusb2PhyCfgPhySoftRst = 1U << 31;
constexpr uint32_t kGusb2PhyCfgSusPhy     = 1U << 6;
constexpr uint32_t kGusb3PipeCtlPhySoftRst = 1U << 31;

constexpr uint32_t kGevntCountMask = 0xfffcU;
constexpr uint32_t kGevntSizIntMask = 1U << 31;
constexpr uint32_t kGevntSizSize(uint32_t n)
{
    return (n) & 0xffffU;
}

// ---------------------------------------------------------------------------
// Device registers (core.h)
// ---------------------------------------------------------------------------
constexpr uint32_t kDcfg      = 0xc700;
constexpr uint32_t kDctl      = 0xc704;
constexpr uint32_t kDevten    = 0xc708;
constexpr uint32_t kDsts      = 0xc70c;
constexpr uint32_t kDalepena  = 0xc720;
constexpr uint32_t kDepCmd(uint32_t n)
{
    return 0xc80c + (n) * 0x10;
}
constexpr uint32_t kDepCmdPar0(uint32_t n)
{
    return 0xc808 + (n) * 0x10;
}
constexpr uint32_t kDepCmdPar1(uint32_t n)
{
    return 0xc804 + (n) * 0x10;
}
constexpr uint32_t kDepCmdPar2(uint32_t n)
{
    return 0xc800 + (n) * 0x10;
}

constexpr uint32_t kDcfgDevAddr(uint32_t n)
{
    return ((n) & 0x7fU) << 3;
}
constexpr uint32_t kDcfgDevAddrMask = 0x7fU << 3;
constexpr uint32_t kDcfgHighSpeed   = 0U << 0;   // DWC3_DCFG_HIGHSPEED is 0 in this tree
constexpr uint32_t kDcfgSpeedMask   = 0x7U;

constexpr uint32_t kDctlRunStop = 1U << 31;
constexpr uint32_t kDctlCsftRst = 1U << 30;
// core.h:283; gadget.c:1889 clears it so the connect is re-driven from scratch.
constexpr uint32_t kDctlKeepConnect = 1U << 19;

constexpr uint32_t kDevtenDisconNEvtEn   = 1U << 0;
constexpr uint32_t kDevtenUsbRstEn       = 1U << 1;
constexpr uint32_t kDevtenConnectDoneEn  = 1U << 2;
constexpr uint32_t kDevtenUlstCngEn      = 1U << 3;
constexpr uint32_t kDevtenWkupEvtEn      = 1U << 4;

constexpr uint32_t kDstsCoreIdle    = 1U << 23;
constexpr uint32_t kDstsDevCtrlHlt  = 1U << 22;
constexpr uint32_t kDstsConnectSpdMask = 0x7U;

// ---------------------------------------------------------------------------
// Endpoint commands (gadget.h / core.h)
// ---------------------------------------------------------------------------
constexpr uint32_t kDepCmdCmdAct   = 1U << 10;
constexpr uint32_t kDepCmdCmdIoc   = 1U << 8;
constexpr uint32_t kDepCmdParam(uint32_t x)
{
    return (x) << 16;
}
constexpr uint32_t kDepCmdStatus(uint32_t x)
{
    return ((x) >> 15) & 1U;
}

constexpr uint32_t kDepCmdSetEpConfig    = 0x01U;
constexpr uint32_t kDepCmdSetXferResource = 0x02U;
constexpr uint32_t kDepCmdGetEpState     = 0x03U;
constexpr uint32_t kDepCmdSetStall       = 0x04U;
constexpr uint32_t kDepCmdClearStall     = 0x05U;
constexpr uint32_t kDepCmdStartTransfer  = 0x06U;
constexpr uint32_t kDepCmdUpdateTransfer = 0x07U;
constexpr uint32_t kDepCmdEndTransfer    = 0x08U;
constexpr uint32_t kDepCmdStartCfg       = 0x09U;

constexpr uint32_t kDepCmdTypeControl = 0;
constexpr uint32_t kDepCmdTypeBulk    = 2;
constexpr uint32_t kDepCmdTypeInterrupt = 3;

// DEPCFG fields: param0 (gadget.h / core.h)
constexpr uint32_t kDepCfgEpType(uint32_t n)
{
    return ((n) & 0x3U) << 1;
}
constexpr uint32_t kDepCfgMaxPacketSize(uint32_t n)
{
    return ((n) & 0x7ffU) << 3;
}
constexpr uint32_t kDepCfgFifoNumber(uint32_t n)
{
    return ((n) & 0x1fU) << 17;
}
// DEPCFG fields: param1
constexpr uint32_t kDepCfgXferCompleteEn   = 1U << 8;
constexpr uint32_t kDepCfgXferInProgressEn = 1U << 9;
constexpr uint32_t kDepCfgXferNotReadyEn   = 1U << 10;
constexpr uint32_t kDepCfgBintervalM1(uint32_t n)
{
    return ((n) & 0xffU) << 16;
}
constexpr uint32_t kDepCfgEpNumber(uint32_t n)
{
    return ((n) & 0x1fU) << 25;
}
constexpr uint32_t kDepXferCfgNumXferRes(uint32_t n)
{
    return (n) & 0xffffU;
}

// ---------------------------------------------------------------------------
// Transfer requests (core.h)
// ---------------------------------------------------------------------------
constexpr uint32_t kTrbCtrlHwo    = 1U << 0;
constexpr uint32_t kTrbCtrlLst    = 1U << 1;
constexpr uint32_t kTrbCtrlChn    = 1U << 2;
constexpr uint32_t kTrbCtrlCsp    = 1U << 3;
constexpr uint32_t kTrbCtrlTrbCtl(uint32_t n)
{
    return ((n) & 0x3fU) << 4;
}
constexpr uint32_t kTrbCtrlIspImi = 1U << 10;
constexpr uint32_t kTrbCtrlIoc    = 1U << 11;
constexpr uint32_t kTrbSizeMask   = 0x00ffffffU;
constexpr uint32_t kTrbSizeTrbSts(uint32_t n)
{
    return ((n) >> 28) & 0xfU;
}
constexpr uint32_t kTrbStsSetupPending = 2;

constexpr uint32_t kTrbCtlNormal        = 1;
constexpr uint32_t kTrbCtlControlSetup  = 2;
constexpr uint32_t kTrbCtlControlStatus2 = 3;
constexpr uint32_t kTrbCtlControlStatus3 = 4;
constexpr uint32_t kTrbCtlControlData   = 5;

// ---------------------------------------------------------------------------
// Events (core.h: the bitfields are little-endian words)
// ---------------------------------------------------------------------------
// struct dwc3_event_type { is_devspec:1; type:7; }
constexpr uint32_t kEventIsDevSpec = 1U << 0;
// struct dwc3_event_devt { one_bit:1; device_event:7; type:4; ... }
constexpr uint32_t kDeviceEventDisconnect   = 0;
constexpr uint32_t kDeviceEventUsbReset     = 1;
constexpr uint32_t kDeviceEventConnectDone  = 2;
constexpr uint32_t kDeviceEventUlstChange   = 3;
constexpr uint32_t kDeviceEventWakeup       = 4;
constexpr uint32_t kDeviceEventEopf         = 6;
constexpr uint32_t kDeviceEventSof          = 7;
constexpr uint32_t kDeviceEventErrticErr    = 9;
constexpr uint32_t kDeviceEventCmdCmplt     = 10;
constexpr uint32_t kDeviceEventEvntOverflow = 11;
// struct dwc3_event_depevt { one_bit:1; endpoint_number:5; endpoint_event:4; ... status:4; params:16 }
constexpr uint32_t kDepEvtXferComplete   = 0x01;
constexpr uint32_t kDepEvtXferInProgress = 0x02;
constexpr uint32_t kDepEvtXferNotReady   = 0x03;
constexpr uint32_t kDepEvtRxTxFifo       = 0x04;
constexpr uint32_t kDepEvtStream         = 0x06;
constexpr uint32_t kDepEvtEpCmdCmplt     = 0x07;
constexpr uint32_t kDepEvtStatusControlData   = 1;
constexpr uint32_t kDepEvtStatusControlStatus = 2;

constexpr uint32_t kEventBufferBytes = 4096;   // DWC3_EVENT_BUFFERS_SIZE
constexpr uint32_t kEventBytes       = 4;      // core.h:4413 evt->lpos + 4
constexpr uint32_t kEp0MaxPacket     = 64;     // high speed control endpoint
constexpr uint32_t kEp0BounceBytes   = 2048;   // DWC3_EP0_BOUNCE_SIZE

}   // namespace dwc3

#endif   // NATIVE_USB_DWC3_REGS_H