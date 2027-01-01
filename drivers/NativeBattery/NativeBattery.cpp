// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// The battery for iOS on the Xperia Z5 (E6683): an IOPMPowerSource, which powerd matches and reads
// (CurrentCapacity, IsCharging, ExternalConnected, ...) for the status bar and Settings > Battery.
//
// The values come from the PMI8994 (SID 2) over NativeTouch's SPMI channel (native_spmi_read),
// read-only (cityman kernel, qpnp-smbcharger.c and qpnp-fg.c):
//   - charge level: the fuel gauge's monotonic state of charge (FG_SOC 0x4009, 0-255),
//   - charger: USB_CHGPTH RT_STS bit 2 (input detected), CHGR_STS bits 2:1 (0 not charging,
//     1 pre-charge, 2 fast, 3 taper) and bit 0 (charging enabled),
//   - the input current limit (USB_CHGPTH IL_CFG) for the log.
// Charging is Sony's own setup, written through the SMB2's secure access (qpnp-smbcharger.c):
// a long boot outlasts what the bootloader leaves behind, so the poll thread keeps the input
// limit at Sony's 1500 mA and re-asserts it if a USB re-enumeration drops the register.
// @@chg dumps the charger and changes the limit live; natbatt_chg=<mA> / natbatt_fcc=<mA>
// override the defaults (0 leaves that register alone).
// The battery is the E6683 pack, 2900 mAh (Sony kitakami-sumire LG profile 1294-1251; the battery
// data carries no capacity field, this is Sony's rating). The percentage is rounded up the way
// Sony's somc_fg_ceil_capacity() does. Polled every 20 s; each change is logged. Boot-arg
// nativebattery=0 leaves it unpublished.
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

extern "C" bool native_spmi_read(uint8_t slave, uint16_t address, uint8_t *value) __attribute__((weak));
extern "C" bool native_spmi_write(uint8_t slave, uint16_t address, uint8_t value) __attribute__((weak));

namespace {

constexpr uint8_t kPmi = 2;
constexpr uint16_t kChgr = 0x1000, kBatIf = 0x1200, kUsbChgpth = 0x1300, kFgSoc = 0x4000;
// SMB2 windows (msm-pmi8994.dtsi): each peripheral owns 0x100 bytes; SEC_ACCESS is window + 0xD0.
constexpr uint16_t kSecAccessOffset = 0xD0;
constexpr uint8_t kSecAccessValue = 0xA5;
constexpr uint16_t kCmdIl = 0x40, kIlCfg = 0xF2, kFccCfg = 0xF2, kChgrCfg2 = 0xFC, kBatCmdChg = 0x42;
// CMD_IL: bit 4 suspends the USB input, bit 2 makes IL_CFG the limit, bit 0 picks high current.
constexpr uint8_t kUsbInSuspend = 1u << 4, kUseRegisterForCurrent = 1u << 2, kHighCurrentMode = 1u << 0;
// CHGR_CFG2: bit 7 selects the enable source (0 = the command bit), bit 6 is that command,
// bit 0 inhibits charging.
constexpr uint8_t kChgEnSrc = 1u << 7, kChgEnCommand = 1u << 6, kChargerInhibit = 1u << 0;
constexpr uint8_t kEnBatChg = 1u << 1;    // BAT_IF CMD_CHG, active low
constexpr uint32_t kDesignMAh = 2900;
constexpr uint32_t kUsbCurrentMA[] = {300, 400, 450, 475, 500, 550, 600, 650, 700, 900, 950, 1000, 1100, 1200, 1400,
                                      1450, 1500, 1600, 1800, 1850, 1880, 1910, 1930, 1950, 1970, 2000, 2050, 2100,
                                      2300, 2400, 2500, 3000};
constexpr uint32_t kUsbCurrentCount = sizeof kUsbCurrentMA / sizeof kUsbCurrentMA[0];

uint8_t readByte(uint16_t address, bool &ok)
{
    uint8_t value = 0;
    ok = native_spmi_read != nullptr && native_spmi_read(kPmi, address, &value);
    return value;
}

bool writeByte(uint16_t address, uint8_t value)
{
    return native_spmi_write != nullptr && native_spmi_write(kPmi, address, value);
}

// smbchg_masked_write_raw: read, merge under the mask, write back.
bool maskedWrite(uint16_t base, uint8_t offset, uint8_t mask, uint8_t value)
{
    bool ok = false;
    const uint8_t old = readByte(uint16_t(base + offset), ok);
    if (!ok) return false;
    const uint8_t merged = uint8_t((old & ~mask) | (value & mask));
    return merged == old || writeByte(uint16_t(base + offset), merged);
}

// smbchg_sec_masked_write: arm SEC_ACCESS on the peripheral, then the masked write.
bool secMaskedWrite(uint16_t base, uint8_t offset, uint8_t mask, uint8_t value)
{
    return writeByte(uint16_t(base + kSecAccessOffset), kSecAccessValue) && maskedWrite(base, offset, mask, value);
}

uint32_t indexForCurrent(uint32_t mA)
{
    uint32_t index = 0;
    for (uint32_t i = 0; i < kUsbCurrentCount; ++i)
        if (kUsbCurrentMA[i] <= mA) index = i;
    return index;
}

// Returns the limit the register reads back, or 0 when the write did not take.
uint32_t setInputLimit(uint32_t mA)
{
    const uint32_t index = indexForCurrent(mA);
    if (!secMaskedWrite(kUsbChgpth, kIlCfg, 0x1F, uint8_t(index))) return 0;
    if (!maskedWrite(kUsbChgpth, kCmdIl, kUsbInSuspend | kUseRegisterForCurrent | kHighCurrentMode,
                     kUseRegisterForCurrent | kHighCurrentMode)) {
        return 0;
    }
    bool ok = false;
    const uint8_t readback = readByte(uint16_t(kUsbChgpth + kIlCfg), ok);
    return ok && (readback & 0x1F) == index ? kUsbCurrentMA[index] : 0;
}

uint32_t setFastCharge(uint32_t mA)
{
    const uint32_t index = indexForCurrent(mA);
    if (!secMaskedWrite(kChgr, kFccCfg, 0x1F, uint8_t(index))) return 0;
    bool ok = false;
    const uint8_t readback = readByte(uint16_t(kChgr + kFccCfg), ok);
    return ok && (readback & 0x1F) == index ? kUsbCurrentMA[index] : 0;
}

// Charge by command (CHG_EN_SRC = 0, CHG_EN_COMMAND = 1, not inhibited) and clear BAT_IF's
// active-low EN_BAT_CHG, as smbchg_hw_init() and smbchg_charging_en() do.
bool enableCharging()
{
    return secMaskedWrite(kChgr, kChgrCfg2, kChgEnSrc | kChgEnCommand | kChargerInhibit, kChgEnCommand) &&
        maskedWrite(kBatIf, kBatCmdChg, kEnBatChg, 0);
}

struct Reading {
    bool external, charging, done;
    uint32_t percent, state, limitMA, cmdIl;
    bool operator!=(const Reading &o) const
    {
        return external != o.external || charging != o.charging || done != o.done || percent != o.percent ||
            state != o.state || cmdIl != o.cmdIl;
    }
};

bool read(Reading &r)
{
    uint8_t usbRt = 0, chgrSts = 0, ilCfg = 0, soc = 0, cmdIl = 0;
    if (!native_spmi_read || !native_spmi_read(kPmi, kUsbChgpth + 0x10, &usbRt) ||
        !native_spmi_read(kPmi, kChgr + 0x0e, &chgrSts) || !native_spmi_read(kPmi, kUsbChgpth + 0xf2, &ilCfg) ||
        !native_spmi_read(kPmi, kUsbChgpth + kCmdIl, &cmdIl) || !native_spmi_read(kPmi, kFgSoc + 0x09, &soc)) {
        return false;
    }
    r.external = (usbRt & 4) != 0;
    r.state = (chgrSts >> 1) & 3;
    r.charging = r.external && r.state != 0;
    r.percent = (soc * 100u + 254u) / 255;   // ceil, as somc_fg_ceil_capacity()
    r.done = r.external && !r.charging && r.percent >= 99;
    r.limitMA = kUsbCurrentMA[ilCfg & 31];
    r.cmdIl = cmdIl;
    return true;
}

}   // namespace

// @@chg with no argument: one line with every register the charger logic touches.
extern "C" void native_battery_charger_dump(void)
{
    bool ok = true;
    const uint8_t cmdIl = readByte(uint16_t(kUsbChgpth + kCmdIl), ok);
    const uint8_t ilCfg = readByte(uint16_t(kUsbChgpth + kIlCfg), ok);
    const uint8_t chgpth = readByte(uint16_t(kUsbChgpth + 0xF4), ok);
    const uint8_t chgrCfg2 = readByte(uint16_t(kChgr + kChgrCfg2), ok);
    const uint8_t chgrSts = readByte(uint16_t(kChgr + 0x0E), ok);
    const uint8_t usbRt = readByte(uint16_t(kUsbChgpth + 0x10), ok);
    const uint8_t batCmd = readByte(uint16_t(kBatIf + kBatCmdChg), ok);
    const uint8_t fcc = readByte(uint16_t(kChgr + kFccCfg), ok);
    if (!ok) {
        IOLog("NativeBattery: charger dump: SPMI read failed\n");
        return;
    }
    IOLog("NativeBattery: charger cmd_il 0x%02x (%s%s) il_cfg 0x%02x (%u mA) chgpth 0x%02x chgr_cfg2 0x%02x "
          "chgr_sts 0x%02x usb_rt 0x%02x bat_cmd 0x%02x fcc 0x%02x (%u mA)\n", cmdIl,
          (cmdIl & kUsbInSuspend) ? "suspended" : "input on",
          (cmdIl & kUseRegisterForCurrent) ? ", register limit" : "", ilCfg, kUsbCurrentMA[ilCfg & 31], chgpth,
          chgrCfg2, chgrSts, usbRt, batCmd, fcc, kUsbCurrentMA[fcc & 31]);
}

extern "C" int native_battery_set_input_limit(uint32_t mA)
{
    const uint32_t applied = setInputLimit(mA);
    IOLog("NativeBattery: @@chg input %u mA -> %u mA\n", mA, applied);
    return applied != 0 ? int(applied) : -1;
}

extern "C" int native_battery_set_fast_charge(uint32_t mA)
{
    const uint32_t applied = setFastCharge(mA);
    IOLog("NativeBattery: @@chg fast charge %u mA -> %u mA\n", mA, applied);
    return applied != 0 ? int(applied) : -1;
}

class NativeBattery final : public IOPMPowerSource {
    OSDeclareDefaultStructors(NativeBattery)
public:
    // The catalogue instantiates through init(OSDictionary *), which skips IOPMPowerSource::init()
    // and leaves its property dictionary and keys unset (setPSProperty faulted on a null dictionary,
    // boot 16). Run that init, then carry the personality's properties over.
    bool init(OSDictionary *dictionary) override
    {
        if (!IOPMPowerSource::init()) return false;
        OSCollectionIterator *keys = dictionary ? OSCollectionIterator::withCollection(dictionary) : nullptr;
        while (OSSymbol *key = keys ? OSDynamicCast(OSSymbol, keys->getNextObject()) : nullptr) {
            setProperty(key, dictionary->getObject(key));
        }
        OSSafeReleaseNULL(keys);
        return true;
    }

    bool start(IOService *provider) override
    {
        uint32_t enabled = 1;
        PE_parse_boot_argn("nativebattery", &enabled, sizeof enabled);
        if (!enabled) {
            IOLog("NativeBattery: not published (nativebattery=0)\n");
            return false;
        }
        if (!IOPMPowerSource::start(provider)) return false;
        setBatteryInstalled(true);
        setExternalChargeCapable(true);
        setMaxCapacity(100);
        setCurrentCapacity(100);
        setNumber("DesignCapacity", kDesignMAh);
        setNumber("NominalChargeCapacity", kDesignMAh);
        setNumber("AppleRawMaxCapacity", kDesignMAh);
        updateStatus();
        registerService();
        thread_t thread = nullptr;
        if (kernel_thread_start(pollThread, this, &thread) != KERN_SUCCESS) {
            IOLog("NativeBattery: no poll thread\n");
            return true;
        }
        thread_deallocate(thread);
        IOLog("NativeBattery: published, polling every 20 s\n");
        return true;
    }

private:
    void setNumber(const char *key, uint32_t value)
    {
        const OSSymbol *symbol = OSSymbol::withCString(key);
        OSNumber *number = OSNumber::withNumber(value, 32);
        if (symbol && number) setPSProperty(symbol, number);
        OSSafeReleaseNULL(number);
        OSSafeReleaseNULL(symbol);
    }

    void setFlag(const char *key, bool value)
    {
        const OSSymbol *symbol = OSSymbol::withCString(key);
        if (symbol) setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(symbol);
    }

    static void pollThread(void *owner, wait_result_t)
    {
        NativeBattery *self = static_cast<NativeBattery *>(owner);
        uint32_t inputMA = 1500, fastMA = 1500;
        PE_parse_boot_argn("natbatt_chg", &inputMA, sizeof inputMA);
        PE_parse_boot_argn("natbatt_fcc", &fastMA, sizeof fastMA);
        const uint32_t inputIndex = indexForCurrent(inputMA);
        bool applied = false, warned = false;
        Reading last = {};
        bool first = true;
        uint32_t failures = 0;
        for (;; IOSleep(20000)) {
            if (!applied && inputMA) {
                const uint32_t got = setInputLimit(inputMA);
                if (got) {
                    const uint32_t fast = fastMA ? setFastCharge(fastMA) : 0;
                    IOLog("NativeBattery: input limit %u mA (natbatt_chg), fast charge %u mA, charging %s\n", got,
                          fast, enableCharging() ? "enabled" : "write failed");
                    applied = true;
                } else if (!warned) {
                    IOLog("NativeBattery: charger write failed, will retry\n");
                    warned = true;
                }
            } else if (applied) {
                bool ok = false;
                const uint8_t ilCfg = readByte(uint16_t(kUsbChgpth + kIlCfg), ok);
                if (ok && (ilCfg & 0x1F) < inputIndex) {
                    const uint32_t got = setInputLimit(inputMA);
                    if (got) IOLog("NativeBattery: input limit restored to %u mA (was index %u)\n", got, ilCfg & 0x1F);
                }
            }
            Reading now = {};
            if (!read(now)) {
                if (failures++ < 3) IOLog("NativeBattery: PMI8994 read failed\n");
                continue;
            }
            if (!first && !(now != last)) continue;
            static const char *const kState[] = {"not charging", "pre-charge", "fast charge", "taper"};
            IOLog("NativeBattery: %u%%, usb %s, %s%s, input limit %u mA%s\n", now.percent,
                  now.external ? "present" : "absent", kState[now.state], now.done ? " (full)" : "", now.limitMA,
                  (now.cmdIl & kUsbInSuspend) ? ", input suspended" : "");
            self->apply(now);
            last = now;
            first = false;
        }
    }

    void apply(const Reading &r)
    {
        setExternalConnected(r.external);
        setIsCharging(r.charging);
        setCurrentCapacity(r.percent);
        setFlag("FullyCharged", r.done);
        setFlag("AppleRawExternalConnected", r.external);
        setNumber("AppleRawCurrentCapacity", r.percent * kDesignMAh / 100);
        setAtWarnLevel(r.percent <= 20);
        setAtCriticalLevel(r.percent <= 5);
        updateStatus();
    }
};
OSDefineMetaClassAndStructors(NativeBattery, IOPMPowerSource)
