# v84 - the A430 microcode is loaded by the ME, not by the CPU

## What the old path did

v78-v80 loaded `a420_pm4.fw` and `a420_pfp.fw` by writing `CP_ME_RAM_WADDR/DATA` and
`CP_PFP_UCODE_ADDR/DATA` from the CPU, then clearing `CP_ME_CNTL`. Boot 80 showed the contradiction that
mattered: the ME consumed the ring (`rptr == wptr == 0x1a`) but `CP_SCRATCH_REG2` stayed 0 and both
`CP_MEM_WRITE` stores stayed 0. A register write through the ring needs no memory path at all, so if the
ME were executing PM4 at all, the scratch would have landed. The ring draining without execution is what
a bootstrap ROM that walks packet headers and skips what it does not recognise looks like.

## What the phone's own kernel does

`repos/android_kernel_sony_msm8994/drivers/gpu/msm/adreno_ringbuffer.c`,
`_ringbuffer_bootstrap_ucode()`:

```
In A4x, we cannot have the PFP executing instructions while its instruction RAM is loading. We load the
PFP's instruction RAM using type-0 writes from the ME. To make sure the PFP is not fetching instructions
at the same time, we put it in a one-instruction loop: mvc (ME), (ringbuffer)
```

The sequence (all registers verified against rnndb a4xx.xml):

1. Park the PFP: `CP_PFP_UCODE_ADDR = 0x400`, `CP_PFP_UCODE_DATA = 0x6f0009` (the `mvc` loop).
2. `CP_ME_CNTL = 0` - the ME's bootstrap ROM starts.
3. One ring packet `CP_BOOTSTRAP_UCODE` (opcode 0x6f), payload
   `pfp_size, pfp_addr, pm4_size, pm4_addr`, then **the PM4 image, then the PFP image**
   (both from index 1: word 0 is the version).
4. `CP_REG_RMW` (0x21) on `0x20000000 | CP_RB_WPTR`, mask `0xffffffff`, value `2`, then `CP_INTERRUPT`.
5. Submit with `wptr -= 2` so the CPU's wptr stops before the interrupt packet; the RMW is what moves
   `CP_RB_WPTR` onto it. Wait for idle.
6. Clear the A430 bootstrap chicken bit: `CP_DEBUG = (1 << 25)` (`& ~(1 << 14)`). a4xx_start() set bit 14
   before the load; adreno_ringbuffer.c clears it only after the bootstrap idled.
7. `a3xx_rb_init()` (CP_ME_INIT, 17 dwords) - unchanged from v80.

The bootstrap needs `pfp_fw[5] >= 0x4ff083` (`adreno-gpulist.h`, a430 entry, ADRENO_USE_BOOTSTRAP).
`a420_pfp.fw` here is 0x4ff087.

## Image matching

`A420Firmware.h` PM4 sha256 equals `tmp-fw/pm4_2.fw` (version 0x4ff065, the same image as the OnePlus 2's
0x4ff064 with 6 bytes different), PFP equals Veerhooda's `a420_pfp.fw`. Same release pair, not a mix of
unrelated firmware. Both are the images kgsl loads on a430.

## What the v84 log has to say

- `bootstrap: ring ... pm4 2388 pfp 1072 dwords, pm4 0x004ff065 pfp 0x004ff087`
- `bootstrap done: rptr ... wptr ... end ...` (rptr must equal end, and wptr must equal end)
- then the unchanged self-test line: `PASS, the GPU executes commands` (scratch 0x5a5a1234 and both
  CP_MEM_WRITE values present).

If the bootstrap does not idle, the failure line prints `me status` and `ahb error`, and the existing
failure path halts the CP and collapses SP/TP again - nothing new is read on that path.