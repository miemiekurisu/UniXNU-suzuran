# v85 - the CP_BOOTSTRAP_UCODE packet needs the booter stubs in the ME first

## What boot 84 showed

The v84 log proved the packet itself was right: `bootstrap: ring 0..3471, pm4 2388 pfp 1072 dwords` (the
same layout `_ringbuffer_bootstrap_ucode()` builds, submitted at `wptr = end - 2`). Then the driver thread
went silent: no "bootstrap done", no "did not complete", no self-test line, while the rest of the system
booted to userland normally. A register access after the submit never returned - the ME was wedged the
moment `CP_ME_CNTL` was cleared.

## Why

`adreno_ringbuffer_cold_start()` (Sony tree, `drivers/gpu/msm/adreno_ringbuffer.c`) does not start the ME
against an empty instruction RAM. Before `_ringbuffer_bootstrap_ucode()` it writes the first
`pm4_bstrp_size + 1` and `pfp_bstrp_size + 1` dwords of each image through the CPU windows:

```
adreno_ringbuffer_load_pm4_ucode(device, 1, pm4_bstrp_size + 1, 0);   // CP_ME_RAM_WADDR/DATA
adreno_ringbuffer_load_pfp_ucode(device, 1, pfp_bstrp_size + 1, 0);   // CP_PFP_UCODE_ADDR/DATA
```

The comment in the kernel says why: "this small microcode has dispatcher + booter; this initial microcode
enables CP to understand CP_BOOTSTRAP_UCODE packet". v84 skipped these stubs, so the ME had nothing to
execute when it was unhalted and the AHB side of the CP stopped answering. The packet was never even
parsed.

The a430 gpucore (`adreno-gpulist.h`) asks for `pm4_bstrp_size = 0x06`, `pfp_bstrp_size = 0x28` with PFP
version >= `0x4ff083`; `a420_pfp.fw` here is `0x4ff087`, so it takes the same entry.

## What v85 changes

`drivers/NativeAdreno430/NativeAdreno430.cpp`, `loadMicrocode()`:

1. Hold the ME halted, write `kA420Pm4[1..6]` to `CP_ME_RAM_WADDR = 0` / `CP_ME_RAM_DATA` and
   `kA420Pfp[1..0x28]` to `CP_PFP_UCODE_ADDR = 0` / `CP_PFP_UCODE_DATA`.
2. Park the PFP in its `mvc (ME), (ringbuffer)` loop at IRAM 0x400, clear `CP_ME_CNTL`, send the same
   packet as v84 (full images from index 1, RMW on `CP_RB_WPTR`, `CP_INTERRUPT`, submit at `end - 2`).
3. Every access after the submit now has a log line of its own - `bootstrap submitted (wptr ...)`,
   `poll returned`, `rptr ... reading wptr`, `wptr ... reading me status`, `me status ... reading ahb
   error` - so a future wedge names the register that did not answer instead of costing a blind boot.

`build-full33-sumire-v85.py` asserts `loading the PM4 and PFP bootstrap stubs` and
`bootstrap submitted (wptr` in the packed kernel; cmdline is v84's unchanged.

## What the v85 log has to say

- `bootstrap: ring 0..3471, pm4 2388 pfp 1072 dwords (stubs 6/40), pm4 0x004ff065 pfp 0x004ff087`
- `bootstrap submitted (wptr 0xd8d), polling` then `bootstrap poll returned 1`
- `bootstrap done: rptr 0xd8f wptr 0xd8f end 0xd8f, me status ..., ahb error 0x00000000`
- the unchanged self-test: `PASS, the GPU executes commands` (scratch 0x5a5a1234, both CP_MEM_WRITE values)