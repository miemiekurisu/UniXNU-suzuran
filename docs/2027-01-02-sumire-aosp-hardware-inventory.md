# The rest of the board: Sony's drivers, block by block

2027-01-02. Companion to `2027-01-02-aosp-drivers-what-remains.md`; it replaces that note's
sensor paragraph and pins the GPU ladder to the v2.1 device tree this handset actually boots.
Every path below is in `repos/android_kernel_sony_msm8994` (Sony's cm-14.1 tree) and was read
with `git show HEAD:<path>` or `git grep ... HEAD`. The DTS is the board's authoritative
description because the stock firmware runs this exact code.

## Board map

| Block | Where the Linux driver lives | What the DTS says | XNU today |
|---|---|---|---|
| CPU / thermal | `drivers/thermal/tsens`, `drivers/clk/qcom/clock-rpm-8994.c` | 4xA57 + 4xA53, tsens 0xfc4a8000 | `NativeCpuClock`, `@@cpu` (v60) |
| GPU | `drivers/gpu/msm/` (kgsl, A4xx) | A430, chip id 0x04030002 (v2.1), 630/400/300/150/27 MHz, initial 300 | `NativeAdreno430`, PASS, at 300 |
| Display | `drivers/video/msm/mdss/` | 1080x1920 cmd-mode DSI, 4 lanes, vtotal 2163, 60 fps spec | `NativeMdss`/`NativeDisplay`, 30 Hz |
| Storage | `drivers/mmc/host/sdhci-msm.c` | sdhc_1, 52 MHz SDR, 8-bit | `NativeSdhci`, ~41 MB/s |
| USB | `drivers/usb/dwc3/` | dwc3@f9200000 | `NativeUsbDevice` gadget (console + `@@`) |
| Charger | `drivers/power/qcom/smb2` | SMB2 only; SMB1357 disabled; 1500 mA at 5 V | `NativeBattery`, `@@chg` (v59) |
| Touch | `drivers/input/touchscreen/clearpad` | i2c@f9928000, addr 0x2c | `NativeTouch`/`NativeHID` |
| Audio | `sound/soc/msm/msm8994.c`, `wcd9330.c` | WCD9330 on Slimbus, Q6 in the path | none |
| Camera | `camera_v2` + `sony_camera_v4l2.c` | rear 25 MP module on CCI0, front on CCI1 | none |
| WiFi | `drivers/net/wireless/bcmdhd/` | BCM4356 over PCIe | none |
| Sensors | `drivers/sensors/sensors_ssc.c` | ADSP sensor core (SSC), not AP I2C | none |
| NFC | `drivers/misc/pn547.c` | PN547 | none |
| Fingerprint | `drivers/input/misc/fpc1145_tee.c` | FPC1145 over SPI, through TEE | none |

## GPU: 630 MHz is the v2.1 top, 300 is where we are

- `msm8994-gpu.dtsi` (v2.0 base): chip id 0x04030000, five levels 600/400/300/150/27,
  `qcom,initial-pwrlevel = <2>` (300 MHz), `qcom,clk-map = 0x86` (core, iface, rbbmtimer),
  GX/CX from `gdsc_oxili_gx`/`gdsc_oxili_cx`.
- `msm8994-v2.1.dtsi` overrides the chip id to 0x04030002 and level 0 to **630 MHz**. The sumire
  defconfig appends both v2.0 and v2.1 DTBs; this handset is v2.1, so 630 is its top.
- Bus votes: level 0 uses gpubw case 8, 12,748,800 KB/s (the table's top row is 11,863 at
  1555 MHz); level 2 uses case 4, 4,224,000 KB/s. Without an AP bus vote the GPU gets whatever
  the BIMC clock is at.
- Our loader votes GFX3D (`0x326b6c63`, id 1) at 300,000 kHz, i.e. exactly the DT's initial
  level. `NativeAdreno430` then enables GX/CX and runs the a420 microcode; PASS is green.
- There is no runtime GPU clock command yet. To try 630: change the loader's GFX3D vote to
  630,000 kHz (or add a `@@gpu` command), and only expect a win once `@@mem` shows the BIMC
  clock is high; at 630 the DT asks for 12.7 GB/s of DDR. OCMEM is still optional (bandwidth and
  latency, not execution).

## Display: seven panel nodes, selected by GPIO 56 plus an ADC voltage

- `dsi-panel-sumire.dtsi` carries JDI Novatek, LGD Novatek, Sharp Novatek and AUO Novatek
  families: panel names "7", "9", "2", "3", "4", and two "default" fallbacks. All are
  `dsi_cmd_mode`, 1080x1920, 24 bpp, four lanes, 60 fps in the DT, t-clk 0x21/0x2B, and all
  share h-front 56, h-back 8, h-pulse 8, v-front 233, v-back 8, v-pulse 2 (vtotal 2163).
- `mdss_dsi_panel_driver.c:mdss_dsi_panel_parse_dt()` reads `somc,dric-gpio` (GPIO 56) as
  `somc,lcd-id`, compares the kernel cmdline `lcdid_adc=` value (microvolts, scaled by
  `somc,mul-channel-scaling = <3>`) against each node's `somc,lcd-id-adc` range, and instantiates
  the matching node. The board's table is:

| node | family | lcd-id | ADC range (uV) | display-clock | driver-ic vbp/vfp |
|---|---|---|---|---|---|
| "7" | JDI Novatek | 1 | 353000-414000 | 16660000 | 8 / 8 |
| "9" | LGD Novatek | 1 | 0-57000 | 16660000 | 4 / 10 |
| "2" | LGD Novatek | 1 | 1420000-1594000 | 16660000 | 4 / 10 |
| "3" | Sharp Novatek | 1 | 1236000-1395000 | 16660000 | 6 / 2 |
| "4" | AUO Novatek | 1 | 1087000-1231000 | 16660000 | 48 / 6 |
| "default" | GPIO 0 / 1 | 0 / 1 | 0-0x7fffffff | - | - |

- Our loader uses node "7"'s init sequence verbatim (`initcmds[]` in `loader-v20-sumire.c`) and
  this unit displays correctly, so the ADC-selected panel here is JDI Novatek "7". A future loader
  can parse `lcdid_adc=` from `/chosen` and log the selected node instead of assuming it.
- All sumire init sequences contain `39 01 00 00 00 00 03 44 03 00`: DCS 0x44 with
  `{0x03, 0x00}` sets the panel's TE output row to **768**. The vendor driver rewrites that
  command through `somc,te-c-mode-pos = <3 1>`: below `somc,fps-threshold = <47400>` (47.4 fps)
  it sends `{0x04, 0xFF}`, moving TE to row **1279** (45 fps). We run the pipe at 30 Hz but never
  send the 45 fps form, so our TE remains at 768.
- AOSP's TE-pin default is `sync_cfg_height = 0xfff0`, `vsync_init_val = yres = 1920`,
  `start_pos = 1920`, `rd_ptr_irq = 1921`, exactly the window our loader programs
  (`1920/1921/1925`). The TE row at 768 and the read pointer at 1920 are therefore a
  vendor-validated pair; `lumiafbtelock=0` (the free-running 19.2 MHz counter, without BIT(20))
  is the conservative default. If `lumiafbtelock=1` is ever tried, send `44 04 FF` first so the
  lock's TE row matches the 30 Hz path.
- QSEED2 on this MDP is not the MDP v2.0 horizontal scaler: `mdss_mdp_scale_setup()` takes the
  non-VIG path, and `mdss_mdp_overlay.c` clears `pipe->scale` before computing only the phase
  steps. `INIT_PHASE_X/Y` are therefore **0** unless userspace supplies pixel extension, which
  is exactly what `NativeDisplay::pipeGeometry()` writes. `SCALE_CONFIG = 0x00050503` is also
  bit-for-bit the vendor RGB upscale value: X/Y enable plus bilinear filters at bits 8/10/16/18.
- The UI flicker is not a missing driver: in cmd mode the panel scans out while the AP writes.
  A partial frame write therefore shows as a band. The levers are `@@scale` (pipe scaler vs CPU
  fitted copy), dirty-rectangle updates and TE-synced flips; all are in `NativeDisplay`.

## Audio: WCD9330 on Slimbus, with the Q6 in the path

- `slim@fe12f000` (Slimbus NGD), codec elemental address `00 01 30 01 17 02`, reset GPIO 68,
  MCLK 9.6 MHz, supplies: S5 2.15 V (buck), S4 1.8 V (tx/rx/vddpx), L11 1.2 V (a/vddcx).
- `sound/soc/codecs/wcd9330.c` is 8.2k lines plus 1.7k lines of tables and the `wcd9xxx-*`
  core; `sound/soc/msm/msm8994.c` is 3.4k lines and uses q6afe/q6asm, i.e. the ADSP firmware.
- Porting audio means LPASS Slimbus + AVTIMER + the Q6/ADSP protocol (or a from-scratch
  Slimbus + codec path that ignores the ADSP, which the machine driver never does). Its own
  project; not a blocker for the UI.

## Camera: Sony's own V4L2 wrapper, 25 MP rear

- `sony_camera_v4l2.c` (1.6k lines) is Sony's sensor front end; the heavy ISP/CSID/CSIPHY/CCI
  stack is the usual `camera_v2` tree.
- Rear `sony_camera_0`: CCI master 0, I2C 0x20, EEPROM 0xA0, CSIPHY0/CSID0, rails L3 1.1 V /
  L17 2.2 V / LVS1 / L23 2.8 V, MCLK0 GPIO 13, reset GPIO 88, modules SOI25BS0..4
  (6048x4264 total, 25 MP class).
- Front `sony_camera_1`: CCI master 1, I2C 0x6c, EEPROM 0xA0, CSIPHY2/CSID2, rails L27 1.2 V /
  L29 2.7 V / LVS1, MCLK2 GPIO 15, reset GPIO 104, modules LGI05BN0/SEM05BN0 (2608x2000).
- The sensor register sequences are not in the kernel: Sony's HAL sends them over V4L2. A port
  needs CCI + CSIPHY/CSID + ISP + a userspace that speaks that V4L2 dialect. Very large.

## WiFi: BCM4356 over PCIe

- `CONFIG_BCMDHD_PCIE=y`, `CONFIG_BCM4356=y`; `dhd_pcie.c` has the BCM4356 revision handling;
  firmware is `/system/etc/firmware/wlan/bcmdhd/fw_bcmdhd.bin`, NVRAM `bcmdhd.cal`.
- The host side is `drivers/pci/host/pci-msm.c` (5k lines). Neither the PCIe host nor bcmdhd
  exists on the XNU side, and the firmware blobs come from the stock vendor partition. Large.

## Sensors: the ADSP owns them (correction)

- kitakami enables only `CONFIG_SENSORS_SSC=y`; `drivers/sensors/sensors_ssc.c` and
  `sensors_class.c` talk to the ADSP sensor core, and the DTS node is `qcom,msm-ssc-sensors`.
- The tree also has `bma2x2`, `akm09911` and `cm36283` drivers, but they are enabled only in the
  generic `msm`/`msm-perf` defconfigs and nothing instantiates them on kitakami. The AP has no
  I2C path to the sensors on this board.
- Porting sensors means either bringing up the ADSP and the SSC/QMI protocol, or writing new
  AP-side drivers for chips this tree does not name (the wiring is not in the DTS). Not a
  small project.

## Small blocks

- NFC: `drivers/misc/pn547.c`, `CONFIG_NFC_PN547=y`.
- Fingerprint: FPC1145 on `spi@f9923000` (`fpc1145@1`), driver `fpc1145_tee.c`; it goes through
  the TEE, so it is not portable without Sony's trustzone images.
- MHL: SII8620 on `i2c@f9967000`; not needed.
- Charger: SMB1357 is present but `status = "disabled"` on kitakami; SMB2 is the only charger.
  The DT's thermal mitigation caps USB 5 V at 1500 mA (9 V at 1800 mA), which is exactly what
  v59's `natbatt_chg=1500` uses.

## What to do next

1. `@@mem` (v61) with the A57 at 633.6 and again at 960; if the numbers do not move with the
   CPU clock, the loader's missing BIMC vote is the first fix (one `rpm_send` after `mdss_up`).
2. Once DDR is known good: a loader variant voting GFX3D at 630,000 kHz (the v2.1 top). No
   kernel change is needed to measure; `NativeAdreno430` already brings up the domains.
3. Display/GL: `@@scale` A/B, then dirty rectangles and TE-synced flips; the remaining flicker
   is scanout timing.
4. Audio is the next big experience win after the UI; camera, WiFi, sensors and fingerprint are
   each their own project and none of them block the core.
