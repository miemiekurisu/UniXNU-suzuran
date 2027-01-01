# sumire is a command-mode panel with a TE pin, and PP0 was not told so

2027-01-02. Everything below is read out of the Sony open-source kernel in
`repos/android_kernel_sony_msm8994` (`git show HEAD:<path>`), not guessed.

## The panel

`arch/arm/boot/dts/qcom/dsi-panel-sumire.dtsi`, all seven panel nodes:

- `qcom,mdss-dsi-panel-type = "dsi_cmd_mode"`, 1080x1920, 4 lanes.
- `qcom,mdss-dsi-te-pin-select = <1>`, `qcom,mdss-dsi-te-dcs-command = <1>`,
  `qcom,mdss-dsi-te-check-enable`, `qcom,mdss-dsi-te-using-te-pin`.
- Timings: h-back 8, h-pulse 8, h-front 56 (htotal 1152); v-back 8, v-pulse 2,
  v-front 233 (vtotal 2163).
- No `qcom,mdss-tear-check-*` property at all, so every tear-check value comes from
  the defaults in `mdss_dsi_panel.c:mdss_panel_parse_te_params()`.

`mdss_dsi_panel.c:1845` turns `te-using-te-pin` into `pinfo->mipi.hw_vsync_mode = 1`.
That single flag is the difference between a PP line counter that is reset by the
panel's TE pulse and one that free-runs off the internal vsync clock.

## What AOSP writes into PP0 for this panel

`mdss_mdp_intf_cmd.c:mdss_mdp_cmd_tearcheck_cfg()`:

```
cfg  = BIT(19);
if (pinfo->mipi.hw_vsync_mode) cfg |= BIT(20);      /* <- sumire takes this branch */
vclks_line = vsync_clk_hz / (vtotal * frame_rate);
vclks_line = vclks_line * frame_rate * 100 / te->refx100;
cfg |= vclks_line;
write(PP_SYNC_CONFIG_VSYNC,   cfg);
write(PP_SYNC_CONFIG_HEIGHT,  te->sync_cfg_height);
write(PP_VSYNC_INIT_VAL,      te->vsync_init_val);
write(PP_RD_PTR_IRQ,          te->rd_ptr_irq);
write(PP_START_POS,           te->start_pos);
write(PP_SYNC_THRESH,         (continue << 16) | start);
write(PP_SYNC_WRCOUNT,        start_pos + sync_threshold_start + 1);
```

With the parser defaults (start 4, continue 4, refx100 6000, init `yres`, start `yres`,
rd `yres + 1`, height `0xfff0`) and vsync clock 19.2 MHz this is:

```
SYNC_CONFIG_VSYNC  0x00180094   BIT(19) | BIT(20) | 148
SYNC_CONFIG_HEIGHT 0x0000fff0
VSYNC_INIT_VAL     0x00000780   1920
SYNC_THRESH        0x00040004
SYNC_WRCOUNT       0x00000785   1920 + 4 + 1
START_POS          0x00000780   1920
RD_PTR_IRQ         0x00000781   1921
TEAR_CHECK_EN      1
```

148 = 19200000 / (2163 * 60) * 60 * 100 / 6000, i.e. 19.2 MHz / 2163 lines rounded —
the same number the loader derived independently, so the clock arithmetic is right.

## What our loader v34 actually writes

`loader-v34-sumire.c:pp_regs`:

```
{0x04, (1<<19)|148}   0x00080094   missing BIT(20)
{0x08, 2163}          0x00000873   vtotal instead of 0xfff0
{0x0c, 1925}          0x00000785   correct
{0x10, 1920},{0x1c,1920},{0x20,1921},{0x18,0x40004},{0x00,1}   correct
```

Everything else matches AOSP, including `PP_AUTOREFRESH_CONFIG = BIT(31)|1` followed by
`CTL_START`, which is exactly `__mdss_mdp_cmd_configure_autorefresh()`.

So PP0's tear check is armed but **not locked to TE**: without BIT(20) the line counter
runs free at 148 clks/line (2163 * 148 / 19.2 MHz = 16.68 ms, close to but not exactly
the panel's 60 Hz). Any phase error between that counter and the panel's real TE lands
somewhere in the frame, and since the PP keeps writing the frame the panel has not
scanned yet, the error shows up as the rows below the write pointer being replaced
mid-refresh - the lower-half tearing/snow this port has been chasing since v28.

## Test on the handset, no rebuild needed

v54's `@@ppw` command writes PP0 directly, so both fixes can be tried live:

```
python3 tools/phone/usb-cmd.py '@@pp'
python3 tools/phone/usb-cmd.py '@@ppw 0x04 0x180094'   # lock the counter to TE
python3 tools/phone/usb-cmd.py '@@ppw 0x08 0xfff0'     # let TE define the frame, not the wrap
```

Read `@@pp` again after `0x04`: the register must read back `0x00180094`. If the lower
half calms down with BIT(20) but the top stalls, TE is not reaching the PP (the DSI side
sends `0x35` from the panel init list, so the panel should be driving it) and 0x08 is the
next variable to try. Reboot (or `@@ppw 0x04 0x80094`) puts it back.

If the live test works, v55 folds the two values into `loader-v34-sumire.c:pp_regs` and
the loader binary gets rebuilt; nothing in `NativeDisplay` has to change.

## Why this is the right suspect and not the DSI stream

v28b already fixed the DSI command stream geometry to mdss_dsi_host.c's 1080x1920 RGB888
(24 bpp) form and the PLL to a 4-lane 897.04 MHz bit clock, and v34 already moved the tear
check off suzuran's 720x1280 row. What was never checked is the one bit that makes the
tear check mean anything on a TE-pinned command-mode panel.
