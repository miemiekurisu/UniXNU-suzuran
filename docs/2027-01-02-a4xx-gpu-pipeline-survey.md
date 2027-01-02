# How the other a4xx XNU ports get from a cold GPU to pixels, and where this one stands

Surveyed 2027-01-02, after boot 78 wedged the GPU thread between the `RBBM_POWER_CNTL_IP` write and the first
`RBBM_POWER_STATUS` read. Sources are in `repos/` next to this checkout: `Veerhooda-iOS` (OnePlus 2, MSM8994,
**the same Adreno 430**), `UniXNU-lumia950` (MSM8992, A418, the same a4xx generation and the same XNU), `LLM-Docs`
(the newer UniXNU platforms, a6xx/a7xx) and this kernel's own vendor tree `android_kernel_sony_msm8994`.

## 1. Three ports, one ladder

Every port that reaches pixels climbs the same seven rungs, and each rung is proven by something the *hardware*
writes, never by the fact that a register write did not fault:

| Rung | Proof | OP2 (A430) | Lumia 950 (A418) | Here (A430) |
|---|---|---|---|---|
| 1. Rails, GDSC, branch clocks on | GDSC bit31 `PWR_ON`, CBCR bit0 with bit31 clear | RPM SMD vote on PMI8994 S2, `uncollapseGDSC`, three branch clocks | same, plus `RpmVotes` | loader v16/v35 does all of it; driver re-reads and gates on it |
| 2. Core out of reset | `RBBM_SW_RESET_CMD` 1/dummy-read/0, then `RBBM_STATUS` readable | yes, `initAdrenoRegisters()` | yes | **v79 adds it**; v78 skipped it |
| 3. Microcode in the ME and PFP | `CP_ME_CNTL` reads back unhalted, `RBBM_STATUS` sane | AHB: `CP_ME_RAM_WADDR`=0 + `CP_ME_RAM_DATA` stream, `CP_PFP_UCODE_ADDR`=0 + `CP_PFP_UCODE_DATA` stream, then `CP_ME_CNTL`=0 | same, `pm4::planUcodeLoad` skips the version word | v79 does the same |
| 4. The CP executes | RPTR walks to WPTR | `CP_NOP(4)` + magic, milestone 13 | `GpuBatch` submission with a fence | v78 FAILed; v79 prints rptr, `CP_SCRATCH_REG2`, two `CP_MEM_WRITE` |
| 5. Indirect buffers and fences | user command stream runs, fence completes | `msm_drm` ABI user client, `CP_INDIRECT_BUFFER_PFE`, `CACHE_FLUSH_TS` | `Submission.cpp` | user client exists, needs rung 4 |
| 6. A 2D/3D engine above it | frames out of the GPU | `op2mtl` (Mesa freedreno fd4) draws; the in-house Metal plugin does **not** (`metal=0` in their own status) | batch pipeline, no userspace GL yet | `libsuzuran.gl` + OSMesa freedreno route exists, 20-45 ms/frame, needs rung 4 |
| 7. Scanout | panel changes | `kOP2Surface` exports the bootloader's framebuffer, `kOP2Show` kicks MDP5 CTL0/DSI | — | `NativeDisplay` finds the pipe by `SSPP_SRC0_ADDR` and flips it |

The ordering is not stylistic. Rung 3 without rung 2 is what boot 78 did; rung 6 without rung 4 is why the
OpenGL route "works" only as software.

## 2. The five things that actually transfer

**2.1 A soft reset is not optional when the regulator was left on.** `adreno.c:_soft_reset()` is called from
`_adreno_start()` exactly when `regulator_is_enabled()` was true at entry - the loader leaves VDD_GFX and the
OxiLi clocks on for us, so we are that case. Its comment states the consequence: *"The SP/TP regulator gets turned
off after a soft reset"*, and `a4xx_regulator_enable()` (A430/A418 only) exists to write `RBBM_POWER_CNTL_IP =
0x778000` and wait for `RBBM_POWER_STATUS` bit 20 **immediately after** that reset. Boot 78 wrote 0x778000 with the
reset skipped, i.e. into a power FSM that was already out of collapse, and the next status read never returned.
OP2 sidesteps the whole question: it resets, then never touches `RBBM_POWER_CNTL_IP` at all, and its A430 executes
PM4. Both facts point the same way for v79: reset first, and treat the 0x778000 write as an experiment.

**2.2 The microcode path has to match the target kernel's feature set, not the newest one.** The ring-bootstrap
route (`CP_BOOTSTRAP_UCODE`) only exists when the firmware's PFP carries a booter and the kernel advertises
`ADRENO_USE_BOOTSTRAP`; the bootstrap opcode is itself decoded by microcode that must already be in the ME. On a
cold ME it is a type-0 no-op. This Sony 3.10 a4xx has no `ADRENO_USE_BOOTSTRAP`, so its own cold start takes the
`else` branch: both images through the AHB window at address 0, then `CP_ME_CNTL = 0`. OP2 and the Lumia 950 port
do the same. v78's comment ("the only path on this core") had it backwards.

**2.3 Power handoff is a contract with a readback gate, and the gate must be cheap.** OP2's driver refuses to
touch `0xfdb00000` unless GDSC and CBCR read back the way the loader promised ("skipping Adreno MMIO to prevent
AXI bus hang"). That is the right shape: one read of MMSS state, and a hard stop. The failure mode on MSM8994 is
a *synchronous* AXI stall - the reading CPU never returns, no watchdog runs, the console just stops - so the gate
must come before every other GPU access, and the driver must not add new reads on a failure path.

**2.4 Put every risky probe after the output it could destroy.** A hanging register read ends the whole boot's
information. Boot 74 lost everything after the hw-version line because the read was in the middle of bring-up.
v79 keeps the one access that has never returned (`RBBM_POWER_CNTL_IP` + `RBBM_POWER_STATUS`) at the very end,
after the ring, the microcode and the self-test have printed, and re-polls the ring afterwards in case the
regulator was the only thing missing.

**2.5 Do not write a Metal driver first; bring up the `msm_drm` ABI and let Mesa's freedreno drive the silicon.**
OP2 built the whole `IOAcceleratorES` + `OP2Metal.bundle` path and their own status says it renders nothing; the
frames came from `op2mtl`, i.e. Mesa's fd4 userspace over the same kernel ring. Their milestone 14/16 still needed
`kOP2Surface`/`kOP2Show` for scanout. For us the equivalent stack already exists (`userland/eagl`, `libsuzuran.gl`,
`docs/suzuran-gl-route.md`) and is blocked on rung 4, not on a shim. The Metal plugin only has to be *discoverable*
for SpringBoard; it does not have to draw.

## 3. Rendering-side lessons from the newer ports (a6xx/a7xx, `LLM-Docs`)

- **The display is the measuring instrument.** Frame rate is counted at the display controller's flip, not by the
  client. Our `lumiafb_hz`/`@@fb` counters are the same idea.
- **A swap that reports a zero timestamp leaks `CAImageQueue` slots and stalls `CAMetalLayer` after three to six
  frames.** Their C2 root cause was `presented_host_time == 0` because the framebuffer driver never wrote the
  swap-time field. Any scanout path we build must report a real completion time, or the symptom looks like a GPU
  hang while the GPU is fine.
- **Never retire a swap before the controller has latched the next buffer** in direct-scanout mode, or the
  producer overwrites the buffer being scanned out: tearing and, at 30 Hz, a visible flicker band. This is the
  first hypothesis to test for the half-screen flicker we still see, before blaming the GPU.
- **Every behaviour behind a boot-arg with a `=0` escape**, so an A/B is one binary, not two builds.

## 4. What v79 changes, mapped to the ladder

1. `RBBM_SW_RESET_CMD` 1 / dummy read / 0, `IODelay(100)`, then log status, power status, ME control, AHB error.
2. `hwInit()` unchanged (VBIF, RBBM, UCHE, CP_DEBUG with the A430 chicken bit, SP regfile sleep, GMEM base).
3. Ring, `CP_RB_CNTL`, `CP_RB_BASE`, `protectInit()` in the vendor order (protect before the load, as
   `a4xx_start()` does).
4. `loadMicrocode()`: `CP_ME_CNTL = 0xd0000000`, `CP_ME_RAM_WADDR = 0` + PM4 image, `CP_PFP_UCODE_ADDR = 0` + PFP
   image, `CP_ME_CNTL = 0`, read back ME control, status and AHB error.
5. `CP_ME_INIT` (17 dwords, word 14 `0x20000000`), then `CP_SCRATCH_REG2` and two `CP_MEM_WRITE`, wait for the
   ring to drain, judge on rptr + scratch + both store dwords.
6. Last: `RBBM_POWER_CNTL_IP = 0x778000`, one `RBBM_POWER_STATUS` read, and if we had failed, a re-poll of the same
   queued ring - the packets are still there, so a CP that was only waiting for power drains them by itself.

## 5. If v79 still fails, in this order

1. rptr stays 0 and scratch stays 0 with a clean `CP_ME_CNTL` readback -> the ME has microcode but is not fetching:
   compare `CP_ME_STATUS` and `RBBM_STATUS` bits against OP2's post-load line (they log both), and try
   `CP_ME_CNTL = 1` before the load instead of `0xd0000000` (OP2 halts with 1).
2. rptr advances but the store page stays zero -> the CP runs and the memory path is wrong: check that the ring's
   physical address is what `CP_RB_BASE` holds, and that the store page is inside the same contiguous descriptor
   (it is: ring 32 KiB + 4 KiB, one allocation).
3. `CP_PROTECT_STATUS` non-zero -> a protected register was written from the ring; compare our table with
   `a4xx_protect_init()` (the Lumia 950 port also has `{0x4000, 14}`, we do not).
4. Everything reads back but nothing executes and the power probe says `NOT on` -> move `0x778000` into the loader,
   which already owns the RPM vote and can wait without XNU's mapping in the way.

## 6. Why the flicker is a separate problem

Rung 4 has never passed, so nothing in the UI has ever been drawn by this GPU: the "flicker" and the "tearing"
are the software canvas copy racing the MDP scanout, not a GPU render artefact. Section 3's third bullet is the
concrete test (latch before retire, and a real swap timestamp). Do not fold the two investigations together: the
GPU work is a single log line away from being answerable, and the display work needs its own A/B (`lumiafb_flip`,
`lumiafb_sync`, `lumiafb_latch`) with the GPU still disabled so the two cannot mask each other.
## 7. Correction to section 4: `_soft_reset()` is not just the reset (v80)

Reading `adreno.c:_soft_reset()` to the end changes the order in section 4. The function does assert and release
`RBBM_SW_RESET_CMD`, do the dummy read, and then **call `gpudev->regulator_enable()` as its last act**:

```c
adreno_writereg(adreno_dev, ADRENO_REG_RBBM_SW_RESET_CMD, 1);
adreno_readreg (adreno_dev, ADRENO_REG_RBBM_SW_RESET_CMD, &reg);
adreno_writereg(adreno_dev, ADRENO_REG_RBBM_SW_RESET_CMD, 0);
/* The SP/TP regulator gets turned off after a soft reset */
if (gpudev->regulator_enable)
        gpudev->regulator_enable(adreno_dev);      /* a4xx: RBBM_POWER_CNTL_IP = 0x778000, wait SP_TP_PWR_ON */
```

and `kgsl_pwrctrl_enable()` calls `regulator_enable()` before it, so the two are in sequence on every power-on
that finds the rail already up. The whole of `a4xx_start()` (VBIF, hysteresis, AHB error reporting, hang detect,
GMEM base, perf counters, UCHE ways, `CP_DEBUG` with the A430 chicken bit, SP regfile sleep, clock gating,
protect) and then the ring, the microcode and `CP_ME_INIT` all run **with SP/TP already reporting power**.

So the three arrangements we have tried are:

| Boot | reset | `0x778000` + SP/TP poll | CP bring-up runs with SP/TP |
| --- | --- | --- | --- |
| 78 | no | before everything | unknown; the first `RBBM_POWER_STATUS` read never returned |
| 79 | yes | after everything | **collapsed** — the reset switched the LDO off and nothing turned it back on |
| 80 | yes | immediately after the reset, as `_soft_reset()` does | **up** — the kgsl order |

This also explains 78 without any new theory: writing `SW_COLLAPSE = 0` into a power FSM that has no reset in
front of it does not move it, and the status read behind it hangs the AHB bridge rather than returning. The
lesson that transfers to any a4xx/a5xx port is that these two writes are one operation and must not be split,
and that the vendor's own comment names the coupling.

`nativegpu_ldo` keeps all three reachable from one binary: `0` never touches the register, `1` (default) is the
`_soft_reset()` order, `2` is boot 79's tail probe.