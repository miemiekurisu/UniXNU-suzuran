# v78: the A430 never ran microcode at all, because a4xx loads it through CP_BOOTSTRAP_UCODE

## What v77 measured

    NativeAdreno430: ring 0x267c1000 store 0x267c9000, first dwords 0xc0104800 0x000003f7 0xc0013d00 0x267c9008
    NativeAdreno430: microcode pm4 0x004ff065 pfp 0x004ff087, ring at 0x267c1000: rptr 0x18 wptr 0x18
                     self-test 0x00000000 0x00000000 status 0x00000001: FAIL

The ring held the right dwords (a 17-word CP_ME_INIT and two CP_MEM_WRITE packets), the read pointer
walked all 24 dwords to the write pointer, RBBM_AHB_ERROR_STATUS stayed 0 and RBBM_STATUS read 1, i.e.
idle. So the front end consumed the ring and nothing reached memory. Boots 73-77 all failed this way,
with or without a write-combined ring mapping, and v75 failed identically.

## Why: on a4xx the microcode does not go through the register path

`a4xx_reg.h` has no `A4XX_CP_ME_RAM_WADDR` / `A4XX_CP_ME_RAM_DATA` at all - the only ME RAM register is
`CP_ME_RAM_RADDR` (0x226). The v73-v77 bring-up copied `kA420Pm4` and `kA420Pfp` into 0x225/0x227 and
0x223/0x224 the way a3xx does, and those writes went nowhere: the CP was running with empty instruction
RAM, which is why it could still trip over the ring (a 0x00000000 type-0 header is a legal
"write one register" packet) yet never execute a CP_MEM_WRITE.

`adreno_ringbuffer.c: _ringbuffer_bootstrap_ucode()` states the rule for this core: "In A4x, we cannot
have the PFP executing instructions while its instruction RAM is loading. We load the PFP's instruction
RAM using type-0 writes from the ME", and the ME takes both images out of the ring under
`CP_BOOTSTRAP_UCODE` while the PFP spins on a one-instruction loop:

    CP_PFP_UCODE_ADDR = 0x400
    CP_PFP_UCODE_DATA = 0x6f0009      /* mvc (ME), (ringbuffer) */
    CP_ME_CNTL = 0                    /* clear ME_HALT */
    ring: CP_BOOTSTRAP_UCODE(pfp_size, pfp_addr, pm4_size, pm4_addr, pm4[1..], pfp[1..])
          CP_REG_RMW(0x20000000 | CP_RB_WPTR, 0xffffffff, 2)
          CP_INTERRUPT(0)
    submit with wptr - 2, then wptr + 2

The RMW carries bit 29 because CP_RB_WPTR sits inside the protected range 0x200..0x206, and it adds 2 to
the CP's own write pointer so the trailing CP_INTERRUPT is stepped over rather than executed on a ring
that is still being filled. After the bootstrap idles, `_ringbuffer_load_fw()` clears the A430 chicken
bit again: `a4xx_start()` had *set* `1 << 14` in CP_DEBUG for the duration of the load (the cm-14.1 tree
for this phone sets it; clearing it for the whole boot is not what this kernel does), and the steady
state is `A4XX_CP_DEBUG_DEFAULT` = `1 << 25`.

## What v78 changes (drivers/NativeAdreno430)

- `bootstrapUcode()` implements the sequence above with `kA420Pm4[1..2388]` and `kA420Pfp[1..1072]`
  (3464 payload dwords, one packet).
- `protectInit()` is `a4xx_protect_init()`: `CP_PROTECT_CTRL = 7` and the fourteen ranges
  `4/2 8/3 10/4 20/5 40/6 80/4 200/7 580/4 cc0/0 e00/0 e60/1 2c00/10 3300/8 3400/10`, each entry
  `0x60000000 | mask_len << 24 | reg << 2`. A430 has 24 slots; the secured-MMU pair is skipped because
  this MMU is not secured.
- CP_DEBUG is `(1 << 25) | (1 << 14)` while the microcode loads and `1 << 25` after it idles.
- `RBBM_SP_REGFILE_SLEEP_CNTL_0/1 = 0x441` and `RB_GMEM_BASE_ADDR = kGmemBase >> 14`, both as
  `a4xx_start()` writes them for A430.
- The self-test now also writes `CP_SCRATCH_REG2 = 0x5a5a1234` with a type-0 packet before the two
  CP_MEM_WRITEs. A register write needs no memory path at all, so a landed scratch separates "the CP
  does not execute the ring" from "the CP executes but cannot write memory".
- Pass is now `rptr == wptr && scratch == 0x5a5a1234 && store[2] == 0xcafe430a && store[3] == 0x12345678`,
  and the summary line prints `me idle`, `scratch`, `CP_ME_STATUS` and `CP_PROTECT_STATUS`.

## What a good boot prints

    NativeAdreno430: ucode bootstrap pm4 2388 pfp 1072 dwords out of the ring: idle
    NativeAdreno430: ring at 0x...: rptr 0x... wptr 0x... me idle 1 scratch 0x5a5a1234
                     self-test 0xcafe430a 0x12345678, status 0x...: PASS, the GPU executes commands