# What the AOSP kernel says about this phone's GPU and OCMEM

2027-01-02. Everything here is quoted out of `repos/android_kernel_sony_msm8994`
(`git show HEAD:<path>`), so the GPU phase does not have to re-derive it. The display work does
not depend on any of it.

## The GPU node: `arch/arm/boot/dts/qcom/msm8994-gpu.dtsi`

```
reg = <0xfdb00000 0x40000>          kgsl_3d0_reg_memory
interrupts = <0 33 0>               kgsl_3d0_irq
qcom,chipid = <0x04030000>          overridden to 0x04030002 by msm8994-v2.1.dtsi
qcom,clk-map = <0x00000086>
clocks = <clk_oxili_gfx3d_clk>, <clk_oxilicx_ahb_clk>, <clk_oxili_rbbmtimer_clk>
clock-names = core_clk, iface_clk, rbbmtimer_clk
vddcx-supply = <&gdsc_oxili_cx>
vdd-supply  = <&gdsc_oxili_gx>
```

So 0x86 is the whole clock set: core (0x2), iface (0x4), rbbmtimer (0x80). There is no
`mem_clk` and no `alt_mem_clk` on this SoC; memory bandwidth is a bus vote, not a clock.
`NativeAdreno430` already maps 0xfdb00000 for 0x40000 and reads the same GDSC registers
(0xfd8c4024 gx, 0xfd8c4034 cx), so the base and the domains were right.

Power levels, `msm8994-v2.1.dtsi` overriding index 0 of the five in `msm8994-gpu.dtsi`:

```
level  gpu-freq    bus-freq  bus-min/max (indices into gpubw's bw-tbl)
0      630 MHz     8         7..8
1      400 MHz     6         5..7
2      300 MHz     4         2..5
3      150 MHz     2         1..3
4       27 MHz     0         0..0
```

`gpubw` (`compatible = "qcom,devbw"`, ports 26 -> 512) is the bandwidth table those indices
point into: 0, 762, 1144, 1525, 2288, 3509, 4066, 5126, 5928, 7904, 9887, 11863 KBps. Level 0
therefore votes 12.7 GB/s of DDR, which is the number to keep in mind when the GPU is asked to
run at 630 MHz without OCMEM.

## KGSL's power-on order: `drivers/gpu/msm/kgsl_pwrctrl.c:kgsl_pwrctrl_enable()`

```
kgsl_pwrctrl_pwrlevel_change(device, level);     /* set the clock rate first */
kgsl_pwrctrl_pwrrail(device, KGSL_PWRFLAGS_ON);  /* gdsc gx, then gdsc cx */
kgsl_pwrctrl_clk(device, KGSL_PWRFLAGS_ON, ...); /* core, iface, rbbmtimer */
kgsl_pwrctrl_axi(device, KGSL_PWRFLAGS_ON);      /* the gpubw vote */
device->ftbl->regulator_enable(device);          /* a4xx's own regulator step */
```

and `kgsl_pwrctrl_pwrrail()` enables `gpu_reg` (gx) **before** `gpu_cx` (cx), which is what
`loader-v19.c` already does. The order matters only if a step is moved: the rate is programmed
before the domain comes up, and the bus vote comes after the clocks.

## OCMEM: `arch/arm/boot/dts/qcom/msm8994.dtsi`

```
ocmem: qcom,ocmem@fdd00000 {
    reg = <0xfdd00000 0x2000>,   ocmem_ctrl_physical
          <0xfdd02000 0x2000>,   dm_ctrl_physical
          <0xfe039000 0x400>,    br_ctrl_physical
          <0xfec00000 0x200000>; ocmem_physical
    qcom,ocmem-num-regions = <0x4>;
    qcom,ocmem-num-macros = <0x20>;
    qcom,resource-type = <0x706d636f>;
    clocks = <clk_ocmemgx_core_clk>, <clk_ocmemcx_ocmemnoc_clk>;
    clock-names = "core_clk", "iface_clk";
    partition@0      { reg = <0x0 0x180000>;      qcom,ocmem-part-name = "graphics"; min 0x80000; }
    partition@100000 { reg = <0x180000 0x80000>;  qcom,ocmem-part-name = "video";    min 0x55000; }
};
```

1.5 MB of GMEM for graphics at 0xfec00000, 0.5 MB for video. The controller is 8 macros per
region (`0x20 / 4`), 64 KiB per macro doubled by the driver to 128 KiB, so a region is 1 MB and
the graphics partition is region 0 plus half of region 1.

### How Linux powers it: `drivers/soc/qcom/ocmem_core.c`

Power is **not** a register write; it is an RPM request. The driver creates one request per
region on the ACTIVE_SET:

```c
req = msm_rpm_create_request(MSM_RPM_CTX_ACTIVE_SET, rsc_type, i, num_banks);
...
msm_rpm_add_kvp_data(req, macro_index, &rpm_state, 4);   /* for every bank */
msm_rpm_send_request(req);
```

with `rsc_type = 0x706d636f` from the DTS, `macro_index` 0..7, and

```
rpm_macro_off = 0, rpm_macro_retain = 1, rpm_macro_on = 2
```

After the RPM request the driver only touches `OC_PSGSC_CTL (0x3c)`; everything else in
0xfdd00000 is status (`OC_HW_VERS 0x0`, `OC_HW_PROFILE 0x4`, `OC_GEN_STATUS 0xc`,
`OC_PSGSC_STATUS 0x38`) and the region mode controls at `0x1000`.

Two consequences for this port:

- `loader-v19.c:rpm_send()` packs **one** key/value per message. OCMEM needs eight keys in one
  request, so powering it means adding a multi-key send. Until then GMEM cannot be used and
  `NativeAdreno430` should keep saying so (freedreno renders to system memory).
- The clocks the DTS names are RPM-owned (`ocmemgx_core_clk`) and MMSS-owned
  (`ocmemcx_ocmemnoc_clk`), i.e. the same two-step vote the display already uses, not a GDSC.

`NativeAdreno430` writes `0xFDD01008 = 0x17F000`, which lands in the region mode control block
(0x1000 + 8), not in the power path; that write does not power anything.
