# v35: the data verdict that lands late, a DDR52 retry, and a timeline that outlives a stall

Date: 2027-01-01. Board: sumire (Xperia Z5 Dual E6683). Kernel: xnu-8796, iOS 16.7.16 (20H392).

## 1. What the vendor kernel actually runs on this eMMC

`arch/arm/boot/dts/qcom/msm8994.dtsi` leaves `sdhc_1` disabled; the kitakami board files enable it
without ever declaring `qcom,bus-speed-mode`. `sdhci_msm_dt_parse_bus_width` sets
`MMC_CAP_1_8V_DDR | MMC_CAP_UHS_DDR50` only from a `"DDR_1p8v"` entry in that property, and
`MMC_CAP2_HS200_*`/`HS400` only from `"HS200_1p8v"`/`"HS400_1p8v"`. No entry means no caps, so the
MMC core never selects DDR for the card: **Sony's own kernel runs this eMMC at 52 MHz SDR, 8-bit**.

That is the context for the DDR52 verdict in the v34 boot record: our 100 MHz DDR is a mode the board
was not validated in, so a marginal first read is expected rather than surprising. It also means the
SDR fallback we keep is exactly the vendor configuration, not a degraded one.

## 2. Register order compared with `sdhci-msm` (no change needed)

- UHS mode: `sdhci_set_ios()` clears `SDHCI_CLOCK_CARD_EN`, calls `set_uhs_signaling()` (HOST_CONTROL2
  bits 2:0), then re-enables the clock. `setBusClock()` already clears `kClockSdClockEnable` before
  writing HOST_CONTROL1/2 and re-enables at the end, so the order matches.
- DLL: `sdhci_msm_set_uhs_signaling()` disables the DLL for `clock <= 100 MHz` by setting
  `CORE_DLL_RST|CORE_DLL_PDN`; `setBusClock()` writes the same two bits of `0x100`.
- VENDOR_SPEC: default MCLK, `HC_SELECT_IN` off, `PWRSAVE_DLL` cleared in `VENDOR_SPEC3` -- all three
  already match `sdhci_msm_set_clock()`'s non-HS400 branch.
- DDR switch: `mmc_select_hsddr()` writes BUS_WIDTH=6 to the card and then changes the host timing; so
  does `switchDdr()`. Changing the host first would sample the CMD6 status poll with the wrong edges.

So the earlier suspicion that the host was programmed "in the opposite order to Linux" does not hold
and nothing here was changed.

## 3. The defect the v34 record exposed: a verdict that lands after the completion bit

`PollingHost::moveData()` waited for `kIntTransferComplete` and returned success. `waitStatus()` does
check `kErrorStatus`, but only on the reads it happens to perform, and the QSDCC host can latch the
data verdict after the completion bit: boot 34 logged `status 0x00200000` (data CRC) together with
`host error 0` (`HostError::None`), and the corruption was only found by the caller's `memcmp`.

`settleDataVerdict()` now reads the status for a short window (8 x `delayUs`, 80 us) after the
completion bit on both the ADMA2 and the PIO path and fails the transfer with
`HostError::Controller` if any error bit is set. `check-polling-host` grew a fake that emits
`kErrDataCrc` one poll after the completion bit, for DMA and for PIO.

## 4. A failed DDR52 attempt is now retried

The same image read DDR52 data with a CRC error on the first start after power-on and read the same
16 MiB cleanly on the next start, so `setupDdr()` repeats the whole trial up to three times. Between
attempts the host goes back to 50 MHz SDR and the card back to BUS_WIDTH=2 before the next switch,
and each failure is logged with its status. Only after the last attempt does it fall back to SDR (and
only if the SDR reads still disagree does it drop to PIO). The verdict line records which attempt
succeeded.

## 5. The boot timeline now outlives a stall

`kTimelineSamples = 220` should have covered 18 minutes, but the v34 record stops at `t=18000 ms`
(first start) and `t=6000 ms` (second start) -- in both, just after the 4K signature pass finished
(`blobs 0 -> 1`, or `hit 1`). A timeline thread that is merely *slow* keeps writing; one that stops
writing is not being scheduled, or is blocked on the storage gate that `appendBootRecord()` takes.

The timeline is therefore 5 s for the first 24 samples (two minutes) and 30 s for 56 more (40 minutes
in total), and each line now carries:

- `pages` -- `cs_native4k_page_checks`, so a stall in page-fault validation is distinguishable from a
  stall before it;
- `gated` -- how many periods the storage gate was held by another thread. The sampler tries the lock
  (`IOLockTryLock`) and counts instead of blocking, so a transfer that never returns shows up as a
  growing `gated` rather than as silence;
- `n` -- the sample number, paired with `t` so the time base itself can be checked. A record write
  that fails no longer ends the loop: the next period is still worth seeing.

## 6. Image

- `suzuran/loader-xnu-full33-sumire-v35.img` sha256
  `e785801784304a427e7dc224fc8f2cc3dbfc21ffd0d88850878c52cd00166f03`
- kernel.macho `f1666a166f4c0a35ac3d3c4a978b707b0efd21e0467936f5ffb48bbf0bf46c04` (56,672,256 B)
- cmdline: v34's (`nativea53=0 nativegpu=0`), so any change against v34 is the storage driver's.

## 7. A control image beside v35

v35 keeps DDR52 on and loads an existing hash cache. Both are the two things a boot can get wrong for
reasons outside this driver's control, so `loader-xnu-full33-sumire-v35safe.img` is the same kernel
with two boot-args added:

- `sdhciddr=0` -- stay at 50 MHz SDR, the timing Sony's kernel actually runs this eMMC at;
- `cs4kcache=2` -- ignore `/private/var/db/native4k-*.bin` and rewrite it, so a cache saved while
  reads were returning data whose CRC verdict landed late cannot poison the next boot.

Its sha256 is `c41c012be9c1b484c0e9f9adf1425946affbde77c2bba91b11a028a6f94c46ae`. Booting it answers
one question: does the stall past `blobs 0 -> 1` follow the DDR/cache pair or not.
Boot it with `fastboot boot`; the record is read back from userdata with
`tools/phone/pull-bootrec.sh` / `parse-bootrec.py`.
