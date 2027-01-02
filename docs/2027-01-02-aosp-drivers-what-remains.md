# What Sony's kernel says about the devices iOS still lacks

2027-01-02. `repos/android_kernel_sony_msm8994` is Sony's published kernel source for this exact
handset (E6683, msm8994 v2.1, kitakami), so "the official firmware's Linux drivers" and "AOSP for
this phone" are the same tree at the driver level. Everything below is quoted from it with
`git show HEAD:<path>` or from our loader with `suzuran/loader/loader-v34-sumire.c`.

## 1. DDR: the BIMC clock is never voted

Sony's clock driver (`drivers/clk/qcom/clock-rpm-8994.c`) defines:

```
#define RPM_MEM_CLK_TYPE  0x326b6c63
#define BIMC_CLK_ID       0x0
DEFINE_CLK_RPM_SMD(bimc_clk, bimc_a_clk, RPM_MEM_CLK_TYPE, BIMC_CLK_ID, NULL);
static DEFINE_CLK_VOTER(bimc_msmbus_clk, &bimc_clk.c, LONG_MAX);
```

`include/soc/qcom/clock-voter.h` gives that voter the default rate `LONG_MAX`, and the bus device
`fab-bimc` in `arch/arm/boot/dts/qcom/msm8994-bus.dtsi` enables `clk_bimc_msmbus_clk` /
`clk_bimc_msmbus_a_clk` as its `bus_clk`/`bus_a_clk`. So from the first `msm_bus` client on, Linux
keeps the RPM's BIMC memory clock at the top of its table. The bus bandwidth votes (`cpubw`,
`gpubw`, MDP ports) are a second, separate mechanism on top of that clock.

Our loader never sends this request. `loader-v34-sumire.c` speaks to the RPM through
`rpm_send(set, type, id, key, value)` (line 271) and votes:

- line 328: `rpm_send(0, 0x316b6c63 /*BUS*/, 3 /*MMSSNOC_AHB*/, 0x007A484B /*KHZ*/, 40000)` --
  an AHB bus clock for the display block, not memory;
- line 979: `rpm_send(0, 0x326b6c63 /*MEM*/, 1 /*GFX3D*/, KHZ, 300000)` -- the GPU's clock source;
- nothing with `type 0x326b6c63, id 0` (BIMC).

Whether that leaves DDR at a low RPM default depends on what LK/fastboot voted before the handoff
and on the RPM's own default; the registers to read it are RPM-side, not AP-side. The measurement
is `@@mem` (v61): it copies 8 MiB between two kernel buffers four times and reports MiB/s with the
read and the write both counted. The DT's own bus table (`msm8994-gpu.dtsi`, `gpubw`) runs from
100 MHz to 1555 MHz and its top row is 11,863 (12.7 GB/s at GPU level 0), so LPDDR4-1555 is this
SoC's ceiling; a streaming copy at the top step should be in the low tens of GiB/s, while low
thousands of MiB/s means the BIMC clock is at a low step. (The 192/300/384/633 MHz figures in an
earlier revision of this note were wrong.)

If it is low, the loader change is one request after `mdss_up()` with the return code logged and
ignored (a rejected request must not be able to abort the display bring-up):

```
rpm_send(0, 0x326b6c63, 0 /*BIMC*/, 0x007A484B /*KHZ*/, 0xFFFFFFFF);
```

which mirrors Linux's `LONG_MAX` vote; the RPM clamps a request to its table. This belongs in a
loader version of its own so one boot can compare `@@mem` with and without it.

## 2. eMMC: the vendor configuration is 52 MHz SDR

Already settled in `2027-01-01-v35-storage-verdict-and-retry.md`: kitakami enables `sdhc_1`
without a `qcom,bus-speed-mode` property, `sdhci_msm_dt_parse_bus_width()` grants DDR/HS200/HS400
caps only from `"DDR_1p8v"`/`"HS200_1p8v"`/`"HS400_1p8v"` entries, and with no entries the MMC core
never selects them. Sony's kernel therefore runs this eMMC at 52 MHz SDR, 8-bit -- the same mode our
SDR fallback uses (41 MB/s measured, ~50 MB/s theoretical). The 100 MHz DDR52 trial is outside what
the board was validated for and showed a first-read CRC; `setupDdr()` keeps it retried and falls back.
There is nothing to port here; storage is at vendor parity.

## 3. USB: dwc3-msm, and what our gadget does differently

The SoC's controller driver is `drivers/usb/dwc3/` (dwc3-msm.c for the glue: GCTL refclk select,
PHY suspend/resume, HSPHY/LFPS, and the reset that re-initialises the core on cable events).
`NativeUsbDevice` does not use dwc3: it drives the controller the loader left running and exposes a
bulk pair carrying the console and the `@@` command line. That is why the iOS-side questions (adb
root, adbd dying on restart) never applied to it: there is no adbd here, the log and the commands
travel over the gadget's own endpoints. The dwc3 driver is the reference if a future bring-up has
to recover the core after a host-side reset (`nativeusb_reset=0` keeps our current behaviour).

## 4. Display: MDP bandwidth is a bus vote, but the pipe is far below it

`drivers/video/msm/mdss/mdss_mdp.c` registers bus clients for the MDP ports and votes per
configuration; `mdss_mdp_bus_scale_set_quota` covers the RGB/DMA/VIG pipes and the VBIF. We have no
bus vote, but the panel path reads one 1080x1920 RGB plane at 30 Hz, about 250 MB/s, well inside
even a 192 MHz BIMC. The GL route's flicker was a flip/tear problem (see
`2027-01-02-sumire-cmd-mode-tear-check.md` and the v56/v57 counter work), not starvation. So there
is no display driver left to port from this tree; what remains is the userspace GL route's layering.

## 5. GPU: the kernel side is already past this tree's power-on

`docs/gpu-bringup.md`, `docs/native-gpu-batch.md` and `2027-01-02-aosp-kgsl-ocmem-facts.md` cover the
details. Two facts worth repeating here:

- A430 loads the a420 microcode: `drivers/gpu/msm/adreno-gpulist.h` names `a420_pm4.fw` /
  `a420_pfp.fw` for the A430 entries, which is exactly what `NativeAdreno430` embeds and what its
  PASS self-test executes. No firmware is missing.
- The v2.1 DT, which this handset boots, overrides level 0 to 630 MHz and the chip id to
  0x04030002; the initial level is still 2 = 300 MHz, exactly what the loader votes.
- OCMEM only buys bandwidth and latency for the GPU (Linux votes 12.7 GB/s of DDR at the top level
  without it); it is not needed to execute commands. The blocker for OCMEM remains the multi-key
  RPM request (eight macro keys in one ACTIVE_SET message), which `rpm_send()` cannot express yet.

The proven GL route (lock screen, home screen and Settings on freedreno, 20-45 ms a frame) is
paused on two userspace problems, not on a missing kernel driver: layers missing from some frames
and the home screen's icons not reaching the GL layer. Restarting it on top of v57/v58's display
work (present at swap, canvas guard, pipe scaler) is the shortest path to GPU-rendered UI; the
software path keeps improving meanwhile.

## 6. Order of work

1. `@@mem` on v61 with the A57s at 633.6 MHz and again after `@@cpu a57 1`. Memory-bound numbers
   that do not move with the CPU clock mean the BIMC question above is worth a loader version.
2. If DDR is low: loader v35 with the BIMC vote, `@@mem` A/B on the same kernel.
3. Resume the GL route against the current display driver; fix the layer set and the icon path
   before touching OCMEM.
4. OCMEM multi-key RPM request, then `NativeAdreno430` may take the 1.5 MB GMEM partition.

## 7. Not planned yet, and where the drivers are

For when the UI is fast enough that the rest matters. All paths verified in the same tree:

- audio: `sound/soc/msm/msm8994.c` (the machine driver) and `sound/soc/codecs/wcd9330.c` + tables
  (the codec). This is an ASoC graph; porting it means an XNU audio family on top of the LPASS
  Slimbus/AVTIMER, which is its own project.
- camera: `drivers/media/platform/msm/camera_v2/` (ISP, CSID, CCI, JPEG, FD) plus the sensor
  drivers; the main sensor on this handset is the IMX300. Very large; not a near-term goal.
- WiFi: `drivers/net/wireless/bcmdhd/` over PCIe (BCM4356, `dhd_pcie.c`, `CONFIG_BCMDHD_PCIE=y`),
  not SDIO. Firmware comes from the stock system partition
  (`/system/etc/firmware/wlan/bcmdhd/`); neither the blobs nor the PCIe host driver
  (`drivers/pci/host/pci-msm.c`) exist on the iOS side.
- sensors: not AP I2C on this board. kitakami enables only `CONFIG_SENSORS_SSC`;
  `drivers/sensors/sensors_ssc.c` talks to the ADSP sensor core (`qcom,msm-ssc-sensors`), and the
  `bma2x2`/`akm09911`/`cm36283` drivers are only enabled in the generic msm defconfigs and not
  wired on kitakami. The full inventory is `2027-01-02-sumire-aosp-hardware-inventory.md`.

None of these block "iOS feels like an iPhone"; CPU clocks, DDR, the GL route and the display
finish first.

## Images

- v60 (`@@cpu`, KiB/s labels): `loader-xnu-full33-sumire-v60.img` sha256
  `d24785d173ac414026c0c158dc9ce72a25df1e7fda6ccae0b4d4353d94a74bcc`,
  kernel `da910473958db7d8130e5c9fa82fd53eb9d50033d6406f7c4407fb3d4f4e8bec`.
- v61 (adds `@@mem` and repeats `@@cpu a57 1` as a confirmation): `loader-xnu-full33-sumire-v61.img`
  sha256 `880d913988357eda13487561b26cb8afcae9a84e5df0500ce531d6bc591a7333`,
  kernel `a1d1a951bed81bc3cfee92d2490eb45a97ce24821492b5c4d50f055b506be687`.
- v62 (loader v35, same kernel, adds the BIMC `LONG_MAX` vote): `loader-xnu-full33-sumire-v62.img`
  sha256 `a97dc66ff8b6dcc28d97eda46d2fc2e774b5839c9f8aa15556dbc9fe19415391`; the loader is
  `Image-loader-v35-sumire` sha256
  `70a7c9d4ddec0989e8591adb3a2d48e3ded975c7d98ccd8d8dcc5eb2cbcef124`. Details in
  `2027-01-02-v62-bimc-vote.md`.
