# v59: the charger is driven, not inherited (SMB2 secure writes)

NativeBattery used to be read-only: it assumed the bootloader left the SMB2 charging at Sony's
defaults.  A boot that runs tens of minutes does not survive that assumption - if a USB
re-enumeration drops the input limit to the 500 mA SDP value (or suspends the input), the phone
draws more than it takes and the pack empties mid-boot.  v59 writes the charger instead.

## SMB2 layout (msm-pmi8994.dtsi and qpnp-smbcharger.c)

The PMI8994 charger is one SPMI slave (SID 2) with 0x100-byte windows: chgr 0x1000, otg 0x1100,
bat-if 0x1200, usb-chgpth 0x1300, dc-chgpth 0x1400, misc 0x1600.  Registers behind the secure
access need `SEC_ACCESS` (window + 0xD0) written with 0xA5 first, then the byte write - exactly
`smbchg_sec_masked_write()`.  Everything else is a plain read-modify-write
(`smbchg_masked_write_raw()`).

| register | offset | meaning |
| --- | --- | --- |
| USB_CHGPTH `CMD_IL` | 0x40 | bit 4 suspends USB input, bit 2 uses `IL_CFG` for the limit, bit 0 selects high-current mode |
| USB_CHGPTH `IL_CFG` | 0xF2 (sec) | bits 4:0 index into `usb_current_table[]` (300..3000 mA) |
| USB_CHGPTH `CHGPTH_CFG` | 0xF4 | bit 7 USB2/USB3 select, bit 2/1 USB51 polarity; Sony's extension writes the 5 V allowance in `USBIN_CHGR_CFG` 0xF1 |
| CHGR `FCC_CFG` | 0xF2 (sec) | fast-charge (battery-side) current, same table |
| CHGR `CHGR_CFG2` | 0xFC (sec) | bit 7 enable source (0 = command), bit 6 enable command, bit 5 P2F, bit 3 I-term, bit 2 auto-recharge, bit 0 inhibit |
| BAT_IF `CMD_CHG` | 0x42 | bit 1 `EN_BAT_CHG`, active low |
| CHGR_STS | 0x0E | bits 2:1 state (0 not charging, 1 pre, 2 fast, 3 taper), bit 0 enabled |
| USB_CHGPTH `RT_STS` | 0x10 | bit 2 input detected |

`smbchg_hw_init()` writes `CHGR_CFG2 = CHG_EN_COMMAND` with the source bit cleared, and
`smbchg_charging_en()` clears the active-low BAT_IF bit - charging is enabled by command, not by
the bootloader's pin state.  Sony's extension sets `CMD_IL` bit 2 so `IL_CFG` is the input limit.

## Sony's sumire values (msm8994-kitakami_sumire_common.dtsi)

`qcom,fastchg-current-ma = <1500>`, `qcom,iterm-ma = <150>`, step charge 2100 mA with a 65
threshold, and `somc,thermal-mitigation-usb-5v` starts at 1500 mA for levels 0-7.  1500 mA is
therefore the vendor's own 5 V level, not a number invented here.

## What the driver does

At the first poll (20 s in), and with `natbatt_chg` / `natbatt_fcc` defaulting to 1500, the poll
thread:

1. secure-writes `IL_CFG` to the largest table entry <= the requested mA, then clears
   `CMD_IL` bit 4 and sets bits 2 and 0 (register limit, high-current mode);
2. secure-writes `FCC_CFG` the same way;
3. writes `CHGR_CFG2 = CHG_EN_COMMAND` (source command, not inhibited) and clears BAT_IF
   `EN_BAT_CHG`;
4. reads `IL_CFG` back and logs the applied limit.

Every later poll re-reads `IL_CFG`; if a re-enumeration dropped the index below the requested one,
it writes the limit again and logs `input limit restored`.  AICL still protects a weak port: it
reruns every 45 s (Sony's `AICL_WL_SEL_45S`) and lowers the drawn current independently of the
register.

Live control over the USB command channel:

    @@chg                 one line: cmd_il, il_cfg, chgpth, chgr_cfg2, chgr_sts, usb_rt, bat_cmd, fcc
    @@chg 5dc            input limit 1500 mA (hex, as @@scale)
    @@chg 1f4            input limit 500 mA - back off on a weak port
    @@chg fcc 1f4        fast-charge current 500 mA

Boot args `natbatt_chg=<mA>` and `natbatt_fcc=<mA>` override the defaults; 0 leaves that register
alone.  The v59 cmdline carries `natbatt_chg=1500 natbatt_fcc=1500` explicitly.

## What to watch on the device

`@@chg` after boot should show `cmd_il` with bit 2 and bit 0 set (0x05 plus whatever the loader
left), `il_cfg` index 16 (1500 mA), and `chgr_sts` bits 2:1 = 2 while charging.  If the log says
`input suspended` while the cable is in, the command bits were lost and the next poll restores
them.  `@@chg 1f4` and a later `@@chg 5dc` is the A/B for whether the host port or the phone's own
load is the limit.
