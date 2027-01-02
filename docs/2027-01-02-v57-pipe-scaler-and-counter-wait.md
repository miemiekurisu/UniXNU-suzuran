# v57: the pipe's own scaler, and the flip wait's arithmetic

2027-01-02. Two things landed while the phone charges, both reversible from the boot prompt because
a boot of iOS on this phone costs ~18 minutes to the first log line and ~25 to SpringBoard:

- `flipTo()`'s frame-boundary arithmetic was wrong for every wrap point the hardware actually uses.
- the 750x1334 -> 1080x1920 upscale moved out of the CPU and into the MDP's QSEED block
  (`lumiafb_scale`, default 0, switchable with `@@scale`).

## 1. The counter wait was ending immediately

v56 ended a flip's boundary wait when either ping-pong counter had run "one panel frame" (2163) past
where it started:

```
span    = SYNC_CONFIG_HEIGHT - VSYNC_INIT_VAL          /* 2163, or 63600 with the TE default */
lineRun = line >= line0 ? line - line0 : (span - line0) + line
```

The counters are 16 bit. AOSP reads `PP_INT_COUNT_VAL` through
`mdss_mdp_intf_cmd.c:mdss_mdp_cmd_line_count()`, which maps it into `[VSYNC_INIT_VAL, height]` and
never lets it wrap 16 bits; `mdss_dsi_panel.c:mdss_panel_parse_te_params()` leaves
`SYNC_CONFIG_HEIGHT` at `0xfff0` for a TE-pin panel like this one. So the value the arithmetic divided
by is not the value the hardware wraps at, and a wrap it did not expect yields `0x10000 - line0 + line`
- some 63000 - which is `>= frame` on the first sample after the wrap. The wait returned at once,
which is behaviourally identical to `lumiafb_latch=0`: the CPU then writes the buffer the pipe is
still scanning, which is the fixed-period lower-screen snow this whole line of work started from.

v57 takes the difference modulo 65536, which is right whether the counter wraps at 0, at vtotal, or at
0xfff0. It also adds the reading that needs no wrap point at all: **the counter came back to its own
start value.** TE resets the counter there when the tear check is locked to the panel's TE pin
(`mdss_mdp_cmd_tearcheck_cfg()` BIT(20) beside BIT(19)), and a free-running counter passes it once a
frame. It has to leave a +-96 line window before returning to a +-24 one, so a frozen counter ends
nothing and the timed fallback still works.

`lumiafb_latchmode` bits are now: 1 int-counter run, 2 line-counter run, 4 address followed the pipe,
8 timed, 0x10 counter back at its start. Default `0x1F`. `@@fb mode <hex>` / `@@fb latch <us>` change
it live, and `@@fb show` prints which signal ended the last wait.

## 2. QSEED: the panel's pipe can do the upscale itself

`drivers/video/msm/mdss/mdss_mdp_hwio.h` puts the scaler at the same offsets for every pipe type -
`MDSS_MDP_REG_SCALE_CONFIG 0x204`, `PHASE_STEP_X/Y 0x210/0x214`, `INIT_PHASE_X/Y 0x220/0x224` - which
are the addresses the VIG pipes call `VIG_QSEED2_*`. `mdss_mdp_pp.c:mdss_mdp_set_scale()` programs
them for non-VIG pipes too, with bilinear filters (`MDSS_MDP_SCALE_FILTER_BIL`) whenever the source is
smaller than the destination, so an **RGB pipe upscales**; QSEED2's pixel extension (pixel repeat and
extra fetch) is the VIG-only part, and a 1:1-shaped upscale does not need it.

The step is `mdss_mdp_util.c:mdss_mdp_calc_phase_step()`:

```
phase = ((1 << PHASE_STEP_SHIFT) * src) / dst         PHASE_STEP_SHIFT = 21 (mdss_mdp.h)
```

so 750 -> 1079 is 1457705 and 1334 -> 1920 is 1457083, and the hardware interpolates between source
pixels. `MAX_UPSCALE_RATIO` is 20, so 1.44x is far inside the limit. The rest of the geometry is
`mdss_mdp_pipe.c:mdss_mdp_pipe_program_pipe_config()`'s set: `SRC_IMG_SIZE 0x004` (the whole buffer),
`SRC_SIZE 0x000` (the rectangle inside it), `OUT_SIZE 0x00C` (the destination rectangle), `SRC_XY
0x008`, `OUT_XY 0x010`, `SRC_YSTRIDE0 0x024`.

`INIT_PHASE_X/Y = 0` was checked against the vendor driver, not assumed. The `(phase_step -
1.0) / 2` formula in `mdss_mdp_pp.c:mdss_mdp_hscl_setup()` belongs to the MDP v2.0 VIG horizontal
scaler; `mdss_mdp_scale_setup()` uses the QSEED2 common path on this MDP. For a non-VIG pipe,
`mdss_mdp_overlay.c:__mdss_mdp_overlay_setup_scaling()` does `memset(&pipe->scale, 0, ...)` and
computes only `phase_step_x/y`, so `init_phase_x/y` stay zero unless userspace explicitly supplies
pixel extension. `SCALE_CONFIG = 0x00050503` is likewise exact: bits 0/1 enable X/Y scaling and
`MDSS_MDP_SCALE_FILTER_BIL << 8/10/16/18` places bilinear on RGB and alpha. This is the vendor's
`src_w <= dst_w` and `src_h <= dst_h` branch.

What that buys, per presented frame of the iPhone 8 identity (canvas 750x1334, panel 1080x1920):

| path | CPU stores a frame | per-pixel work |
| --- | --- | --- |
| `lumiafb_scale=0` (v56 and before) | 8.3 MB into write-combined carveout | column gather, 1079 picks a row |
| `lumiafb_scale=1` (v57) | 4.0 MB, rows are straight `memcpy` | none; the pipe reads 4.0 MB and scales |

`presentFitted()`'s own log line (`N fitted copies, X us each`) is the number to compare against
`N canvas copies, X us each`.

Only one shape is handled: a frame with exactly one layer that holds the whole canvas. That is what
backboardd presents on this identity; anything else is left on screen instead of being mixed into the
packed layout the pipe was programmed for, and counted as `frames left out` in the log.

## 3. Boot args and commands

- `lumiafb_scale=1` - start with the pipe scaling (default 0).
- `@@scale 0|1` - switch live; `pipeGeometry()` reprograms the pipe and flushes the CTL.
- `@@pipe` - every register of the scanning pipe: source/destination rectangles, strides, format,
  opmode, staged and current address, `SCALE_CONFIG`, both phase steps, both init phases.
- `@@fb show`, `@@fb mode <hex>`, `@@fb latch <us>` - as in v56, now with bit 0x10.

## 4. What one boot should tell us

1. The boot-time sample line (`pp counters over N us: line a->b (+n), int a->b (+n), span S: ...`)
   says whether each counter moves. `line FROZEN` retires the line counter for good;
   `int runs` confirms the AOSP read pointer.
2. `flip N: <signal> after X us` - the signal names are now `int crossed a frame`,
   `line crossed a frame`, `address followed the pipe`, `int came back to its start`,
   `waited a frame blindly`, `NOTHING MOVED`. A healthy flip ends on one of the counter signals in
   2-17 ms; `NOTHING MOVED` every time means both counters are frozen in this PP state and only the
   address watch or the timer can work.
3. `@@fb latch 0` vs `@@fb latch 20000` with the home screen idle: if the picture is the same, the
   wait is pure latency and can go (the CPU is a whole vsync away from reusing a buffer anyway).
4. `@@scale 1` then `@@scale 0`: does the canvas copy log ~half the fitted copy's microseconds, and
   does the picture look the same apart from bilinear smoothing? Then leave it on.
5. `@@pipe` before and after a `@@scale` switch: `SRC_SIZE` 750x1334, `OUT_SIZE` 1079x1920,
   `SCALE_CONFIG 0x00050503`, steps 1457705/1457083 in mode 1, and 1080x1920 / step 2097152 in mode 0.

## 5. Risks

- Reprogramming a live pipe is one `CTL_FLUSH`; a wrong `SRC_YSTRIDE0` shows as a skewed or torn
  image, not a hang. The flush is the same one the flip already does.
- `SCALE_CONFIG`'s low bits are the only ones this driver sets beyond the filters; the LUT/history
  blocks of QSEED2 are untouched, and mode 0 restores `SCALE_CONFIG 0`, `step 1.0`, `SRC/OUT` at the
  panel's own size - the state the bootloader left.
- The packed canvas (750*4*1334 = 4,002,000 B) sits inside the 8,355,840 B panel buffer, so the
  second buffer at carveout +0x800000 is untouched by it.

## 6. Image

`loader-xnu-full33-sumire-v57.img`, sha256 `77dd6047fb4eeaef411bf82215db85466735267f0df5953f9e4a67531905ef53`,
57,733,120 B, kernel `b13e661fe0fefbe87d60cebd9fae33d20d6b3878ffeb30b637023107d85e613a`. The cmdline is
v55/v56's unchanged, so a boot without any `@@` command behaves like v56.

Roll back: v56 `8943862879ad3e62b2c8a8488de9f24d4a8b9194087438548d70fc52c245d2c9`, v55
`20084de9...d238f4a9`, v54 `8377dc65...82e5ed8`.
