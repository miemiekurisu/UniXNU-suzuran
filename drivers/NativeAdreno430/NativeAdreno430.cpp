// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// NativeAdreno430: the Xperia Z5 Compact's GPU (MSM8994, Adreno 430, a4xx).
//
// Bring-up (proven on the handset 2026-11-11, bare metal by gputest4 and here by the PASS line of boots 20/21):
// the loader (v16) does what needs the RPM and TrustZone before XNU runs -- the VDD_GFX corner and the RPM-owned
// gfx3d clock source, the OxiLi CX/GX power domains and branch clocks, the secure page-table pool and
// restore_sec_cfg(18) for the kgsl SMMU. This driver checks that state and only then:
//   1. soft-resets the core, the arm of adreno.c:_soft_reset() taken when the regulator was left on -- which
//      here it is, the loader turned VDD_GFX and the clocks on -- and then does what _soft_reset() does last:
//      a4xx_regulator_enable(), RBBM_POWER_CNTL_IP = 0x778000 with SW_COLLAPSE clear and a wait for SP/TP to
//      report power. kgsl's own comment says why the two belong together: "the SP/TP regulator gets turned off
//      after a soft reset". Boot 78 wrote the value with no reset in front of it and the next RBBM_POWER_STATUS
//      read never came back; boot 79 wrote it at the tail, so the whole CP bring-up ran on a collapsed SP/TP.
//   2. runs the A430 branch of mainline a4xx_hw_init, without clock gating and with interrupts masked,
//   3. gives the command processor a 32 KiB ring and loads the a420 PM4 and PFP images the way kgsl's
//      adreno_ringbuffer_cold_start() does on this a430: the dispatcher+booter stubs of both images go in
//      through the CPU windows (CP_ME_RAM_DATA / CP_PFP_UCODE_DATA), the PFP is parked in its mvc (ME),
//      (ringbuffer) loop, CP_ME_CNTL is cleared and the full images follow in one CP_BOOTSTRAP_UCODE packet
//      that the ME copies out of the ring. Boot 84 sent the packet without the stubs and the ME wedged.
//   4. sends CP_ME_INIT, then two CP_MEM_WRITE and a scratch write, and checks the ring drained and landed.
//   5. with nativegpu_ldo=2 only: the tail probe, RBBM_POWER_CNTL_IP = 0x778000 and one RBBM_POWER_STATUS read
//      after everything else, kept because that is boot 79 and its result is worth being able to reproduce.
// The kgsl SMMU's context bank is left with translation off by TrustZone, so the GPU's addresses are physical:
// buffers are physically contiguous and below 4 GiB, and a buffer's GPU address ("iova") is its physical address.
// The SMMU's global registers (0xfdb10000) are never read: CR0 hangs the bus (gputest3).
//
// Then it publishes itself (registerService) for the user client, which is Linux's msm DRM interface as calls:
// selector = the ioctl's number, structure in and out as it is, a buffer's memory = clientMemoryForType(handle)
// (MsmUapi.h; HakiOS's hakios-drm shim makes freedreno's libdrm calls of these). Fences are the sequence numbers
// the command processor writes with CACHE_FLUSH_TS after each submission; waits poll them (no interrupt yet).
// Boot-arg nativegpu=0 skips everything.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <IOKit/system.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>

#include "A420Firmware.h"
#include "MsmUapi.h"

// NativeDisplay's: the panel buffer to draw the next frame onto (an IOSurface ID), and that it now holds one.
extern "C" uint32_t native_display_panel_back(void);
extern "C" void native_display_panel_ready(uint32_t id, uint32_t screen);

// NativeSurface's (drivers/NativeDisplay): an IOSurface whose memory the GPU can address, held; null if none.
extern "C" OSObject *native_surface_gpu(uint32_t id, IOMemoryDescriptor **memory, uint8_t **kva, uint32_t *phys,
                                        uint64_t *size, uint32_t *offset, uint32_t *rowBytes, uint32_t *width,
                                        uint32_t *height, uint32_t *format, uint32_t *planes);

extern "C" uint64_t mach_continuous_time(void);
extern "C" void delay_for_interval_with_leeway(uint32_t interval, uint32_t leeway, uint32_t scale_factor);

namespace {

constexpr uint64_t kMmssPhys = 0xfd8c0000, kMmssSize = 0x10000;
constexpr uint64_t kGpuPhys = 0xfdb00000, kGpuSize = 0x40000;
constexpr uint32_t kGdscGx = 0x4024, kGfx3dCbcr = 0x4028, kGdscCx = 0x4034, kAhbCbcr = 0x403c, kTimerCbcr = 0x40b0;

// a4xx registers (freedreno a4xx.xml, adreno_common.xml), dword indices
constexpr uint32_t RBBM_HW_VERSION = 0x0000, RBBM_SW_RESET_CMD = 0x0022, RBBM_CLOCK_CTL = 0x0020, RBBM_SP_HYST_CNT = 0x0021, RBBM_AHB_CTL0 = 0x0023,
    RBBM_AHB_CTL1 = 0x0024, RBBM_WAIT_IDLE_CLOCKS_CTL = 0x002b, RBBM_INTERFACE_HANG_INT_CTL = 0x002f,
    RBBM_INT_0_MASK = 0x0037, RBBM_RBBM_CTL = 0x003e, RBBM_CLOCK_CTL2 = 0x0042, RBBM_POWER_CNTL_IP = 0x0098,
    RBBM_PERFCTR_CP_0_LO = 0x009c, RBBM_PERFCTR_CP_0_HI = 0x009d, RBBM_PERFCTR_CTL = 0x0170,
    RBBM_GPU_BUSY_MASKED = 0x017a, RBBM_INT_0_STATUS = 0x017d, RBBM_AHB_ERROR_STATUS = 0x018f, RBBM_STATUS = 0x0191,
    RBBM_POWER_STATUS = 0x01b0, RBBM_WAIT_IDLE_CLOCKS_CTL2 = 0x01b8, CP_RB_BASE = 0x0200, CP_RB_CNTL = 0x0201,
    CP_RB_RPTR = 0x0204, CP_RB_WPTR = 0x0205, CP_PFP_UCODE_ADDR = 0x0223, CP_PFP_UCODE_DATA = 0x0224,
    CP_ME_RAM_WADDR = 0x0225, CP_ME_RAM_DATA = 0x0227, CP_ME_CNTL = 0x022d, CP_DEBUG = 0x022e,
    CP_PROTECT_CTRL = 0x0250, CP_PROTECT_REG_0 = 0x0240, CP_PROTECT_REG_10 = 0x0251, CP_ME_STATUS = 0x04d1, CP_HW_FAULT = 0x04d8,
    CP_PROTECT_STATUS = 0x04da, RB_GMEM_BASE_ADDR = 0x0cc0, RBBM_SP_REGFILE_SLEEP_CNTL_0 = 0x0099,
    RBBM_SP_REGFILE_SLEEP_CNTL_1 = 0x009a,
    CP_PERFCTR_CP_SEL_0 = 0x0500, CP_SCRATCH_REG2 = 0x057a, UCHE_TRAP_BASE_LO = 0x0e83, UCHE_TRAP_BASE_HI = 0x0e84,
    UCHE_CACHE_WAYS_VFD = 0x0e8c, VBIF_GATE_OFF_WRREQ_EN = 0x302a, VBIF_IN_RD_LIM_CONF0 = 0x302c,
    VBIF_IN_RD_LIM_CONF1 = 0x302d, VBIF_IN_WR_LIM_CONF0 = 0x3030, VBIF_IN_WR_LIM_CONF1 = 0x3031,
    VBIF_ROUND_ROBIN_QOS_ARB = 0x3049;
constexpr uint32_t kSpTpPwrOn = 1u << 20;
constexpr uint32_t kRingBytes = 0x8000, kRingDwords = kRingBytes / 4;
constexpr uint32_t kRbCntl = 0x0800000c;   // exactly a3xx_rb_init: ilog2(32 KiB >> 3) = 12, no RPTR shadow
// pm4 opcodes and events (adreno_pm4.xml)
constexpr uint32_t CP_WAIT_FOR_IDLE = 0x26, CP_MEM_WRITE = 0x3d, CP_INDIRECT_BUFFER_PFE = 0x3f, CP_EVENT_WRITE = 0x46,
    CP_ME_INIT = 0x48, CP_REG_RMW = 0x21, CP_INTERRUPT = 0x40, CP_BOOTSTRAP_UCODE = 0x6f;
constexpr uint32_t CACHE_FLUSH_TS = 4, HLSQ_FLUSH = 7;
constexpr uint32_t pkt0(uint32_t reg, uint32_t count) { return ((count - 1) << 16) | (reg & 0x7fff); }
constexpr uint32_t pkt3(uint32_t opcode, uint32_t count) { return 0xc0000000u | ((count - 1) << 16) | (opcode << 8); }
constexpr uint32_t kPkt2 = 0x80000000u;

// What freedreno is told (MSM_PARAM_x). The A430 of the 8994 device tree is chip id 0x04030000 (qcom,chipid).
// GMEM is OCMEM on this SoC, which nothing powers yet: freedreno must render to system memory (FD_MESA_DEBUG=sysmem).
constexpr uint32_t kGpuId = 430, kChipId = 0x04030000, kGmemSize = 0x180000, kGmemBase = 0x100000;
constexpr uint32_t kMaxFreq = 300000000;

constexpr uint64_t kMaxBufferBytes = 64ull << 20, kMaxTotalBytes = 512ull << 20;
constexpr uint32_t kMaxHandles = 4096, kMaxSubmitBos = 4096, kMaxSubmitCmds = 128;
constexpr uint64_t kMaxWaitNs = 5000000000ull, kHangNs = 3000000000ull;

struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *base = nullptr;
    bool open(uint64_t phys, uint64_t size)
    {
        IOMemoryDescriptor *range = IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut);
        if (!range) return false;
        map = range->map(kIOMapInhibitCache);
        range->release();
        if (map) base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        return base != nullptr;
    }
    uint32_t read(uint32_t offset) const { return *reinterpret_cast<volatile uint32_t *>(base + offset); }
    void write(uint32_t offset, uint32_t value)
    {
        *reinterpret_cast<volatile uint32_t *>(base + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

Window mmss, gpu;
uint32_t gr(uint32_t index) { return gpu.read(index << 2); }
void gw(uint32_t index, uint32_t value) { gpu.write(index << 2, value); }

// The GPU reads and writes RAM behind the CPU caches: push our writes out, drop stale lines before a read.
// The ring is an ordinary cached kernel buffer (boot 21 PASSed with exactly this pairing). A write-combined
// mapping plus these by-address operations is not a combination this kernel documents, and boot 75 -- the
// only build that asked for kIOMapWriteCombineCache -- still had the CP read zeros out of the ring.
void flushRange(void *start, size_t length)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = 4u << ((ctr >> 16) & 15);
    uintptr_t address = reinterpret_cast<uintptr_t>(start) & ~(line - 1);
    const uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
    for (; address < end; address += line) __asm__ volatile("dc civac, %0" :: "r"(address) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

// --- the one command ring, its memory and the fences (all under gLock) ---
IOLock *gLock;
IOBufferMemoryDescriptor *gRingMemory;
volatile uint32_t *gRing;          // kRingDwords
volatile uint32_t *gStore;         // the page after the ring: [0] fence, [2..3] self-test
uint32_t gRingPhys, gStorePhys;
uint32_t gWptr;                    // dwords
uint32_t gSubmitted;               // last fence handed out
bool gReady, gHung;
uint64_t gTotalBytes;
uint64_t gSubmits;
// wait statistics (all clients; logged when a client closes)
uint64_t gWaits, gWaitNs, gWaitMaxNs;

// For @@gpu: where the bring-up stopped and when -- a string literal and a timestamp, so that command never
// touches a register (it is asked for exactly when the bus may be wedged).
const char *gStageText = "not started";
uint64_t gStageNs;

// --- the buffer pool ---
// The GPU's addresses are physical, so every buffer is contiguous. Late in a boot the kernel rarely has 4 MB of it
// (boot 51: backboardd's first 750x1334 texture, "no contiguous memory for a 4194304-byte buffer", 140 s after power-on,
// and the window server could not draw). So memory is taken at start, while it is still in large pieces, and buffers
// are cut from it, a page at a time; a buffer that does not fit is allocated on its own as before.
// Boot-arg adrenopool=MB (default 192 with suzurangl=1, else 0: the route that needs it), taken in pieces of 64 MB, or
// 32 or 16 where 64 are not had (boot 52: not even 96 in one piece at 33 s, and 48 MB ran out once the lock screen
// drew). The window server's screen surfaces come from it too (native_gpu_memory(): NativeSurface), so the GPU draws
// into them itself.
constexpr unsigned kPoolChunks = 16;
constexpr uint32_t kChunkShift = 20;     // a buffer's place in the pool: chunk << 20 | first page
struct PoolChunk {
    IOBufferMemoryDescriptor *memory;
    uint8_t *kva;
    uint32_t phys, pages;
    uint8_t *map;                  // a byte a page: 1 = used
};
IOLock *gPoolLock;
PoolChunk gPool[kPoolChunks];
unsigned gPoolCount;
uint32_t gPoolPages, gPoolUsed;

void poolInit()
{
    uint32_t mb = 0, gl = 0;
    PE_parse_boot_argn("suzurangl", &gl, sizeof gl);
    if (gl == 1) mb = 192;
    PE_parse_boot_argn("adrenopool", &mb, sizeof mb);
    if (mb == 0 || (gPoolLock = IOLockAlloc()) == nullptr) return;
    uint32_t got = 0, piece = 64;
    while (got < mb && gPoolCount < kPoolChunks && piece >= 16) {
        const uint32_t want = mb - got < piece ? (mb - got < 16 ? 16 : mb - got) : piece;
        const uint64_t bytes = static_cast<uint64_t>(want) << 20;
        IOBufferMemoryDescriptor *pool = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryKernelUserShared | kIOMapWriteCombineCache,
            bytes, 0xfffff000ULL);
        IOByteCount length = 0;
        const uint64_t phys = pool ? pool->getPhysicalSegment(0, &length, kIOMemoryMapperNone) : 0;
        uint8_t *map = nullptr;
        if (pool && phys && length >= bytes && !(phys >> 32) && pool->getBytesNoCopy() &&
            (map = IONewZero(uint8_t, bytes >> 12)) != nullptr) {
            PoolChunk &c = gPool[gPoolCount++];
            c.memory = pool;
            c.kva = static_cast<uint8_t *>(pool->getBytesNoCopy());
            c.phys = static_cast<uint32_t>(phys);
            c.pages = static_cast<uint32_t>(bytes >> 12);
            c.map = map;
            gPoolPages += c.pages;
            got += want;
            IOLog("NativeAdreno430: buffer pool: %u MB at 0x%08x\n", want, c.phys);
            continue;
        }
        if (pool) pool->release();
        piece /= 2;
    }
    IOLog("NativeAdreno430: buffer pool of %u MB in %u pieces\n", got, gPoolCount);
}

// First fit in the first piece it fits in; returns chunk << kChunkShift | first page, or UINT32_MAX.
uint32_t poolTake(uint32_t pages)
{
    if (!gPoolCount) return UINT32_MAX;
    uint32_t found = UINT32_MAX;
    IOLockLock(gPoolLock);
    for (unsigned k = 0; k < gPoolCount && found == UINT32_MAX; ++k) {
        PoolChunk &c = gPool[k];
        uint32_t run = 0;
        for (uint32_t i = 0; i < c.pages; ++i) {
            run = c.map[i] ? 0 : run + 1;
            if (run == pages) {
                const uint32_t first = i + 1 - pages;
                for (uint32_t j = 0; j < pages; ++j) c.map[first + j] = 1;
                gPoolUsed += pages;
                found = k << kChunkShift | first;
                break;
            }
        }
    }
    IOLockUnlock(gPoolLock);
    return found;
}

void poolGive(uint32_t place, uint32_t pages)
{
    PoolChunk &c = gPool[place >> kChunkShift];
    const uint32_t first = place & ((1u << kChunkShift) - 1);
    IOLockLock(gPoolLock);
    for (uint32_t i = 0; i < pages; ++i) c.map[first + i] = 0;
    gPoolUsed -= pages;
    IOLockUnlock(gPoolLock);
}

// A part of the pool as memory of its own: retained, zeroed; its kernel and GPU addresses.
IOMemoryDescriptor *poolMemory(uint32_t place, uint64_t size, uint8_t **kva, uint32_t *phys)
{
    PoolChunk &c = gPool[place >> kChunkShift];
    const uint64_t at = static_cast<uint64_t>(place & ((1u << kChunkShift) - 1)) << 12;
    IOMemoryDescriptor *memory = IOSubMemoryDescriptor::withSubRange(c.memory, at, size, kIODirectionInOut);
    if (memory) {
        *kva = c.kva + at;
        *phys = c.phys + static_cast<uint32_t>(at);
        bzero(*kva, size);
    }
    return memory;
}

uint64_t nowNs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns;
}

uint32_t completed() { return gStore ? gStore[0] : 0; }
bool fenceDone(uint32_t fence) { return static_cast<int32_t>(completed() - fence) >= 0; }

void logState(const char *why)
{
    IOLog("NativeAdreno430: %s: fence %u of %u, rptr 0x%x wptr 0x%x, status 0x%08x int 0x%08x ahb error 0x%08x "
          "scratch2 %u\n", why, completed(), gSubmitted, gr(CP_RB_RPTR), gr(CP_RB_WPTR), gr(RBBM_STATUS),
          gr(RBBM_INT_0_STATUS), gr(RBBM_AHB_ERROR_STATUS), gr(CP_SCRATCH_REG2));
}

// Wait (without gLock) until `fence` is done or the absolute CLOCK_MONOTONIC deadline passes. A GPU whose read
// pointer and fence have not moved for kHangNs while work is outstanding is declared hung: later submissions fail
// instead of freezing their callers.
bool waitFenceLoop(uint32_t fence, uint64_t deadlineNs);
bool waitFence(uint32_t fence, uint64_t deadlineNs)
{
    if (fenceDone(fence)) return true;
    const uint64_t start = nowNs();
    const bool done = waitFenceLoop(fence, deadlineNs);
    const uint64_t took = nowNs() - start;
    ++gWaits;
    gWaitNs += took;
    if (took > gWaitMaxNs) gWaitMaxNs = took;
    return done;
}

// Fences are polled (no interrupt yet). IOSleep(1) lets the timer coalesce: under boot load a 1 ms sleep took
// 16-25 ms (gputest, boots 23/24) and a GL frame 226 ms. So: spin 1 ms, then sleep 50 us at a time with no leeway.
bool waitFenceLoop(uint32_t fence, uint64_t deadlineNs)
{
    uint64_t start = nowNs(), lastMove = start;
    uint32_t lastRptr = gr(CP_RB_RPTR), lastDone = completed();
    for (uint32_t spins = 0;; ++spins) {
        if (fenceDone(fence)) return true;
        if (gHung) return false;
        const uint64_t now = nowNs();
        if (now >= deadlineNs || now - start >= kMaxWaitNs) return false;
        const uint32_t rptr = gr(CP_RB_RPTR), done = completed();
        if (rptr != lastRptr || done != lastDone) {
            lastRptr = rptr;
            lastDone = done;
            lastMove = now;
        } else if (now - lastMove >= kHangNs) {
            IOLockLock(gLock);
            if (!gHung) {
                gHung = true;
                logState("GPU HUNG (no progress for 3 s); later submissions are refused");
            }
            IOLockUnlock(gLock);
            return false;
        }
        if (spins < 200) {
            IODelay(5);
        } else {
            delay_for_interval_with_leeway(50, 0, 1000 /* kMicrosecondScale */);
        }
    }
}

uint64_t deadlineOf(const msm::Timespec &t)
{
    if (t.sec < 0 || t.nsec < 0) return 0;
    return static_cast<uint64_t>(t.sec) * 1000000000ull + static_cast<uint64_t>(t.nsec);
}

// Ring output (gLock held). Space is (rptr - wptr - 1) mod size; packets may straddle the end.
bool ringReserve(uint32_t dwords)
{
    const uint64_t start = nowNs();
    for (;;) {
        const uint32_t rptr = gr(CP_RB_RPTR) % kRingDwords;
        const uint32_t space = (rptr + kRingDwords - gWptr - 1) % kRingDwords;
        if (space >= dwords) return true;
        if (nowNs() - start > kHangNs) {
            gHung = true;
            logState("GPU HUNG (ring full for 3 s)");
            return false;
        }
        IODelay(50);
    }
}
void emit(uint32_t value)
{
    gRing[gWptr] = value;
    gWptr = (gWptr + 1) % kRingDwords;
}
void kick()
{
    __asm__ volatile("dsb sy" ::: "memory");
    gw(CP_RB_WPTR, gWptr);
}

// --- bring-up ---

void checkpoint(const char *what)
{
    IOLog("NativeAdreno430: %s\n", what);
    gStageText = what;
    gStageNs = nowNs();
    IOSleep(1000);   // the console log reaches the eMMC once a second; a bus hang would otherwise hide this line
}

bool poweredByLoader()
{
    const uint32_t cx = mmss.read(kGdscCx), gx = mmss.read(kGdscGx), core = mmss.read(kGfx3dCbcr),
        ahb = mmss.read(kAhbCbcr), timer = mmss.read(kTimerCbcr);
    IOLog("NativeAdreno430: gdsc cx 0x%08x gx 0x%08x, cbcr gfx3d 0x%08x ahb 0x%08x rbbmtimer 0x%08x\n", cx, gx, core,
          ahb, timer);
    return (cx >> 31) && (gx >> 31) && !(core >> 31) && !(ahb >> 31) && (core & 1) && (ahb & 1);
}

// Polls RBBM_STATUS until the busy bits clear (adreno_spin_idle: ADRENO_RBBM_STATUS_BUSY_MASK = ~0x80000001).
bool waitIdle(uint32_t ms, const char *why)
{
    for (uint32_t i = 0; i < ms * 100; ++i) {
        if ((gr(RBBM_STATUS) & ~0x80000001u) == 0) return true;
        IODelay(10);
    }
    IOLog("NativeAdreno430: still busy after %u ms (%s): status 0x%08x me status 0x%08x\n", ms, why, gr(RBBM_STATUS),
          gr(CP_ME_STATUS));
    return false;
}

// a4xx_protect_init(): the registers the CP itself may no longer write once ME_INIT turns protected mode on.
// One entry per range: first dword register plus log2 of the register count, 0x60000000 marking it valid.
void protectInit()
{
    static const struct { uint32_t reg, maskLen; } kRanges[] = {
        {0x4, 2},    {0x8, 3},   {0x10, 4},   {0x20, 5},  {0x40, 6},   {0x80, 4}, {0x200, 7},
        {0x580, 4},  {0xcc0, 0}, {0xe00, 0},  {0xe60, 1}, {0x2c00, 10}, {0x3300, 8}, {0x3400, 10},
    };
    gw(CP_PROTECT_CTRL, 0x00000007);
    uint32_t index = 0;
    for (const auto &range : kRanges) {
        const uint32_t value = 0x60000000u | ((range.maskLen & 0x1f) << 24) | ((range.reg << 2) & 0xfffff);
        if (index >= 0x10)
            gw(CP_PROTECT_REG_10 + index - 0x10, value);
        else
            gw(CP_PROTECT_REG_0 + index, value);
        ++index;
    }
}

// A4xx cannot have the PFP fetch while its instruction RAM is loading, and the ME cannot parse a
// CP_BOOTSTRAP_UCODE packet until the dispatcher+booter stub of each image is already in its instruction
// RAM.  kgsl's cold start (adreno_ringbuffer.c:adreno_ringbuffer_cold_start) writes pm4_bstrp_size+1 dwords
// of PM4 and pfp_bstrp_size+1 dwords of PFP through the CPU windows (CP_ME_RAM_WADDR/DATA and
// CP_PFP_UCODE_ADDR/DATA) with the ME halted, parks the PFP in the one-instruction loop
// "mvc (ME), (ringbuffer)" (word 0x400 of its IRAM, 0x6f0009), clears CP_ME_CNTL and hands both full
// images, from index 1, over in one CP_BOOTSTRAP_UCODE packet that the ME copies out of the ring.  Boot 84
// sent the packet but skipped the stubs and the ME wedged as soon as it was unhalted.  The packet ends
// with a CP_REG_RMW on CP_RB_WPTR (+2) and a CP_INTERRUPT, and the submit stops two dwords short so that
// the RMW, not the CPU's wptr, moves the CP onto the interrupt packet.  a430 asks for pfp_bstrp_size 0x28
// with PFP version >= 0x4ff083 (adreno-gpulist.h); a420_pfp.fw here is 0x4ff087 and the PM4 stub is 0x06
// in both entries.
bool loadMicrocode(uint32_t haltValue, bool haltFirst, bool stubs, uint32_t waitMs)
{
    constexpr uint32_t kPfpLoopWord = 0x400, kPfpLoopMvc = 0x6f0009, kPm4Stub = 0x06, kPfpStub = 0x28;
    const uint32_t pm4Words = sizeof kA420Pm4 / 4, pfpWords = sizeof kA420Pfp / 4;
    const uint32_t pm4Payload = pm4Words - 1, pfpPayload = pfpWords - 1;
    const uint32_t payload = pm4Payload + pfpPayload + 4;   // two size/address pairs and both images
    // 0xd0000000 is what the bootloader leaves in CP_ME_CNTL and therefore the halt the core comes out of a
    // reset with; nativegpu_halt=1 writes 1 instead, the value the OnePlus 2 port halts with, and
    // nativegpu_halt=2 leaves the register alone, the way kgsl's _ringbuffer_bootstrap_ucode() does.
    if (haltFirst) gw(CP_ME_CNTL, haltValue);
    else IOLog("NativeAdreno430: CP_ME_CNTL left as the reset left it (nativegpu_halt=2)\n");
    checkpoint("loading the PM4 and PFP bootstrap stubs");
    // adreno_ringbuffer_cold_start(): with the ME held halted, the first pm4_bstrp_size and pfp_bstrp_size
    // dwords of each image (the dispatcher and the booter) go into the instruction RAMs through the CPU
    // windows.  Only then does the ME understand CP_BOOTSTRAP_UCODE; the packet below rewrites both RAMs
    // from index 1 with the full images anyway.
    if (stubs) {
        gw(CP_ME_RAM_WADDR, 0);
        for (uint32_t i = 1; i <= kPm4Stub; ++i) gw(CP_ME_RAM_DATA, kA420Pm4[i]);
        gw(CP_PFP_UCODE_ADDR, 0);
        for (uint32_t i = 1; i <= kPfpStub; ++i) gw(CP_PFP_UCODE_DATA, kA420Pfp[i]);
    } else {
        IOLog("NativeAdreno430: bootstrap stubs skipped (nativegpu_stub=0)\n");
    }
    checkpoint("parking the PFP and starting the ME's booter");
    gw(CP_PFP_UCODE_ADDR, kPfpLoopWord);
    gw(CP_PFP_UCODE_DATA, kPfpLoopMvc);
    gw(CP_ME_CNTL, 0);            // ME_HALT off: the booter runs, and it is what reads the packet below
    const uint32_t start = gWptr;
    emit(pkt3(CP_BOOTSTRAP_UCODE, payload));
    emit(pfpPayload);
    emit(0);
    emit(pm4Payload);
    emit(0);
    for (uint32_t i = 1; i < pm4Words; ++i) emit(kA420Pm4[i]);
    for (uint32_t i = 1; i < pfpWords; ++i) emit(kA420Pfp[i]);
    emit(pkt3(CP_REG_RMW, 3));
    emit(0x20000000 | CP_RB_WPTR);
    emit(0xffffffff);
    emit(0x00000002);
    emit(pkt3(CP_INTERRUPT, 1));
    emit(0);
    const uint32_t end = gWptr;
    IOLog("NativeAdreno430: bootstrap: ring %u..%u, pm4 %u pfp %u dwords (stubs %u/%u), pm4 0x%08x pfp 0x%08x\n",
          start, end, pm4Payload, pfpPayload, kPm4Stub, kPfpStub, kA420Pm4[1], kA420Pfp[5]);
    flushRange(const_cast<uint32_t *>(gRing), kRingBytes + 0x1000);
    gw(CP_RB_WPTR, (end + kRingDwords - 2) % kRingDwords);   // everything but the CP_INTERRUPT
    // Boot 84 lost this thread inside one of the accesses below and the console could only show that
    // "bootstrap: ring ..." was the last line, so each step gets a line of its own: the one before a
    // silent gap names the register that did not answer.
    IOLog("NativeAdreno430: bootstrap submitted (wptr 0x%x), polling\n", (end + kRingDwords - 2) % kRingDwords);
    const bool idle = waitIdle(waitMs, "microcode bootstrap");
    IOLog("NativeAdreno430: bootstrap poll returned %d\n", idle ? 1 : 0);
    gw(CP_DEBUG, 1u << 25);   // chicken bit off once the bootstrap idled, as adreno_ringbuffer.c does
    const uint32_t rptr = gr(CP_RB_RPTR);
    const uint32_t wptrNow = gr(CP_RB_WPTR);
    const uint32_t meStatus = gr(CP_ME_STATUS);
    const uint32_t ahbError = gr(RBBM_AHB_ERROR_STATUS);
    const uint32_t intStatus = gr(RBBM_INT_0_STATUS);
    const uint32_t hwFault = gr(CP_HW_FAULT);
    const uint32_t protectStatus = gr(CP_PROTECT_STATUS);
    // _ringbuffer_bootstrap_ucode()'s verdict is adreno_spin_idle() and nothing else. rptr/wptr cannot make one
    // here: the RPTR shadow is off (CP_RB_CNTL bit 27) and the submit deliberately stops two dwords short, so
    // rptr == end is not a state kgsl ever checks. me status, the interrupt latch, the protect status and
    // CP_HW_FAULT are recorded for this one line and do not veto either: the CP_MEM_WRITE self-test after
    // ME_INIT is the proof that the ME executes commands. (v85 halted the CP over idle && rptr == end and
    // never sent ME_INIT at all.)
    IOLog("NativeAdreno430: bootstrap: idle %d rptr 0x%x wptr 0x%x end 0x%x int 0x%08x hw fault 0x%08x "
          "protect 0x%08x me status 0x%08x ahb error 0x%08x\n",
          idle ? 1 : 0, rptr, wptrNow, end, intStatus, hwFault, protectStatus, meStatus, ahbError);
    return idle;
}

// nativegpu_path=1: the sequence adreno::initializeQueue() uses in the A418 port of this same tree, the only
// a4xx bring-up here proven to execute PM4 on real hardware. ME held halted while both images go in through the
// CPU windows, ring registers set afterwards, ME_HALT cleared last, and no bootstrap packet at all.
bool loadWindow(uint32_t haltValue, bool haltFirst)
{
    const uint32_t pm4Words = sizeof kA420Pm4 / 4, pfpWords = sizeof kA420Pfp / 4;
    if (haltFirst) gw(CP_ME_CNTL, haltValue);
    else IOLog("NativeAdreno430: CP_ME_CNTL left as the reset left it (nativegpu_halt=2)\n");
    checkpoint("loading the PM4 and PFP microcode through the AHB window (nativegpu_path=1)");
    gw(CP_ME_RAM_WADDR, 0);
    for (uint32_t i = 1; i < pm4Words; ++i) gw(CP_ME_RAM_DATA, kA420Pm4[i]);
    gw(CP_PFP_UCODE_ADDR, 0);
    for (uint32_t i = 1; i < pfpWords; ++i) gw(CP_PFP_UCODE_DATA, kA420Pfp[i]);
    gw(CP_RB_CNTL, kRbCntl);
    gw(CP_RB_BASE, gRingPhys);
    gw(CP_RB_WPTR, gWptr);
    gw(CP_ME_CNTL, 0);
    IODelay(100);
    IOLog("NativeAdreno430: window load: pm4 %u pfp %u dwords in, me cntl 0x%08x status 0x%08x ahb error 0x%08x\n",
          pm4Words - 1, pfpWords - 1, gr(CP_ME_CNTL), gr(RBBM_STATUS), gr(RBBM_AHB_ERROR_STATUS));
    return true;
}

void hwInit(bool chicken)
{
    gw(VBIF_GATE_OFF_WRREQ_EN, 0x00000001);
    gw(VBIF_IN_RD_LIM_CONF0, 0x18181818);
    gw(VBIF_IN_RD_LIM_CONF1, 0x00000018);
    gw(VBIF_IN_WR_LIM_CONF0, 0x18181818);
    gw(VBIF_IN_WR_LIM_CONF1, 0x00000018);
    gw(VBIF_ROUND_ROBIN_QOS_ARB, 0x00000003);
    gw(RBBM_GPU_BUSY_MASKED, 0xffffffff);
    gw(RBBM_SP_HYST_CNT, 0x10);
    gw(RBBM_WAIT_IDLE_CLOCKS_CTL, 0x10);
    gw(RBBM_WAIT_IDLE_CLOCKS_CTL2, 0x30);
    gw(RBBM_AHB_CTL0, 0x00000001);
    gw(RBBM_AHB_CTL1, 0xa6ffffff);
    gw(RBBM_RBBM_CTL, 0x00000030);
    gw(RBBM_INTERFACE_HANG_INT_CTL, (1u << 30) | 0xffff);
    gw(RBBM_PERFCTR_CTL, 0x01);
    gw(CP_PERFCTR_CP_SEL_0, 0);   // CP_ALWAYS_COUNT: MSM_PARAM_TIMESTAMP
    gw(UCHE_CACHE_WAYS_VFD, 0x07);
    gw(UCHE_TRAP_BASE_LO, 0xffff0000);
    gw(UCHE_TRAP_BASE_HI, 0xffff0000);
    // a4xx_start() sets the A430 bootstrap chicken bit (1 << 14) before any microcode is loaded and
    // _ringbuffer_load_fw() clears it again once the bootstrap has idled; the bit keeps the ME from racing
    // its own loader.
    gw(CP_DEBUG, chicken ? ((1u << 25) | (1u << 14)) : (1u << 25));
    // A430 only, as a4xx_start(): SP regfile sleep. The GMEM base is in 16 KiB units; rendering still has to
    // stay in system memory because nothing powers OCMEM yet.
    gw(RBBM_SP_REGFILE_SLEEP_CNTL_0, 0x00000441);
    gw(RBBM_SP_REGFILE_SLEEP_CNTL_1, 0x00000441);
    gw(RB_GMEM_BASE_ADDR, kGmemBase >> 14);
    gw(RBBM_CLOCK_CTL, 0);    // hardware clock gating off for bring-up
    gw(RBBM_CLOCK_CTL2, 0);
    gw(RBBM_INT_0_MASK, 0);   // polled
}

bool bringUp()
{
    // Every behaviour a mismatch could be hiding behind is a boot-arg, so an A/B is a repack (30 s) and not a
    // rebuild: nativegpu_reset=0 skips the soft reset (boot 78's precondition), nativegpu_halt=1 halts the ME
    // with 1 instead of 0xd0000000, nativegpu_probe=0 skips the tail RBBM_POWER_CNTL_IP probe.
    // nativegpu_halt: 0/absent halts with what the bootloader leaves (0xd0000000), 1 halts with 1, 2 leaves
    // CP_ME_CNTL alone (kgsl's bootstrap never writes it), 3 halts with 1 << 28, the value the A418 port in this
    // tree uses. nativegpu_chicken=0 keeps the A430 bootstrap chicken bit clear, nativegpu_stub=0 skips the
    // PM4/PFP stubs, nativegpu_protect=0 programs the CP protect ranges after the self-test instead of before,
    // nativegpu_protmode=0 sends ME_INIT word 14 as zero instead of 0x20000000 (protected mode), nativegpu_path=1
    // replays the A418 order -- both images through the CPU windows, ring setup afterwards, ME cleared last --
    // and nativegpu_bwait is the bootstrap's idle wait in ms.
    uint32_t doReset = 1, haltMode = 0, doProbe = 1, ldo = 1, chicken = 1, stubs = 1, protect = 1;
    uint32_t path = 0, protMode = 1, waitMs = 3000;
    PE_parse_boot_argn("nativegpu_reset", &doReset, sizeof doReset);
    // nativegpu_ldo=0 never touches RBBM_POWER_CNTL_IP, =1 takes SP/TP out of collapse right after the soft
    // reset exactly where adreno.c:_soft_reset() does it, =2 leaves boot 79's tail probe as it was.
    PE_parse_boot_argn("nativegpu_ldo", &ldo, sizeof ldo);
    PE_parse_boot_argn("nativegpu_halt", &haltMode, sizeof haltMode);
    PE_parse_boot_argn("nativegpu_probe", &doProbe, sizeof doProbe);
    PE_parse_boot_argn("nativegpu_chicken", &chicken, sizeof chicken);
    PE_parse_boot_argn("nativegpu_stub", &stubs, sizeof stubs);
    PE_parse_boot_argn("nativegpu_protect", &protect, sizeof protect);
    PE_parse_boot_argn("nativegpu_path", &path, sizeof path);
    PE_parse_boot_argn("nativegpu_protmode", &protMode, sizeof protMode);
    PE_parse_boot_argn("nativegpu_bwait", &waitMs, sizeof waitMs);
    if (waitMs == 0) waitMs = 3000;
    const uint32_t haltValue = haltMode == 1 ? 1u : (haltMode == 3 ? 0x10000000u : (path ? 0x10000000u : 0xd0000000u));
    if (!mmss.open(kMmssPhys, kMmssSize)) {
        IOLog("NativeAdreno430: mmss window did not map\n");
        return false;
    }
    checkpoint("reading the oxili power domains");
    if (!poweredByLoader()) {
        IOLog("NativeAdreno430: the loader did not power the GPU (needs loader v16); nothing touched\n");
        return false;
    }
    if (!gpu.open(kGpuPhys, kGpuSize)) {
        IOLog("NativeAdreno430: kgsl window did not map\n");
        return false;
    }
    checkpoint("first read of the kgsl window");
    IOLog("NativeAdreno430: hw version 0x%08x status 0x%08x power status 0x%08x me cntl 0x%08x ahb error 0x%08x\n",
          gr(RBBM_HW_VERSION), gr(RBBM_STATUS), gr(RBBM_POWER_STATUS), gr(CP_ME_CNTL), gr(RBBM_AHB_ERROR_STATUS));
    // adreno.c:_soft_reset(), the branch taken when the regulator was left on -- the loader leaves it on. The
    // dummy read in between is kgsl's: it gives the reset one AHB cycle to take effect. Everything the CPU wrote
    // into RBBM before this is gone afterwards, so it has to come before hwInit, and it does.
    if (doReset) {
        checkpoint("asserting the RBBM soft reset");
        gw(RBBM_SW_RESET_CMD, 1);
        (void)gr(RBBM_SW_RESET_CMD);
        gw(RBBM_SW_RESET_CMD, 0);
        IODelay(100);
        checkpoint("soft reset released");
    } else {
        IOLog("NativeAdreno430: soft reset skipped (nativegpu_reset=0)\n");
    }
    // No RBBM_POWER_STATUS read on this line: that is the access boot 78 never came back from, so it is made
    // only where kgsl makes it, in the regulator step below.
    IOLog("NativeAdreno430: after the reset: status 0x%08x me cntl 0x%08x ahb error 0x%08x\n",
          gr(RBBM_STATUS), gr(CP_ME_CNTL), gr(RBBM_AHB_ERROR_STATUS));
    // _soft_reset() does not end with the reset. Its last act is gpudev->regulator_enable(), which is
    // a4xx_regulator_enable(): RBBM_POWER_CNTL_IP = 0x778000 (SW_COLLAPSE = 0) and then wait for SP/TP to
    // report power, because -- as the comment in _soft_reset puts it -- "the SP/TP regulator gets turned off
    // after a soft reset". In kgsl everything after that point runs with SP/TP up: a4xx_start(), then the ring
    // and then the microcode. Boot 78 wrote the same value with no reset in front of it, and boot 79 wrote it
    // at the very tail, so the whole CP bring-up ran against a collapsed SP/TP. This is the order kgsl uses.
    if (ldo == 1) {
        checkpoint("taking SP/TP out of collapse, as _soft_reset does");
        gw(RBBM_POWER_CNTL_IP, 0x778000);
        bool on = false;
        for (int i = 0; i < 2000 && !on; ++i) {
            on = (gr(RBBM_POWER_STATUS) & kSpTpPwrOn) != 0;
            if (!on) IODelay(5);
        }
        IOLog("NativeAdreno430: sp/tp %s (power status 0x%08x)\n", on ? "on" : "NOT on",
              gr(RBBM_POWER_STATUS));
    }

    // Ring + store page: contiguous, below 4 GiB, ordinary cached memory kept coherent with flushRange().
    // Boot 21 ran the CP self-test to PASS with this exact descriptor; see the note above flushRange().
    gRingMemory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, kRingBytes + 0x1000, 0xfffff000ULL);
    if (!gRingMemory) {
        IOLog("NativeAdreno430: no memory for the ring\n");
        return false;
    }
    IOByteCount length = 0;
    const uint64_t phys = gRingMemory->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    gRing = static_cast<volatile uint32_t *>(gRingMemory->getBytesNoCopy());
    if (!gRing || !phys || length < kRingBytes + 0x1000 || (phys >> 32)) {
        IOLog("NativeAdreno430: ring memory unusable (phys 0x%llx, %llu contiguous bytes)\n", phys,
              static_cast<unsigned long long>(length));
        return false;
    }
    gStore = gRing + kRingDwords;
    gRingPhys = static_cast<uint32_t>(phys);
    gStorePhys = gRingPhys + kRingBytes;
    for (uint32_t i = 0; i < kRingDwords + 1024; ++i) gRing[i] = 0;

    hwInit(chicken != 0);
    if (protect) protectInit();
    bool loaded;
    if (path) {
        loaded = loadWindow(haltValue, haltMode != 2);
    } else {
        gw(CP_RB_CNTL, kRbCntl);
        gw(CP_RB_BASE, gRingPhys);
        loaded = loadMicrocode(haltValue, haltMode != 2, stubs != 0, waitMs);
    }
    // v85 stopped here whenever the bootstrap did not report idle, re-halted the ME and never sent ME_INIT, so a
    // wrong verdict looked like a dead GPU. The self-test below is the real proof: let it decide.
    if (!loaded) IOLog("NativeAdreno430: the load did not report idle; sending ME_INIT anyway, the self-test decides\n");
    if (!protect) {
        checkpoint("programming the CP protect ranges after the load (nativegpu_protect=0)");
        protectInit();
    }

    // a3xx_rb_init() is the ME init for a4xx too (adreno_a4xx.c: .rb_init = a3xx_rb_init). Word 14 carries
    // 0x20000000, "enable protected mode registers for A3XX/A4XX". The ring continues where the bootstrap
    // stopped, exactly as kgsl's cold start does.
    uint32_t meInit[17] = {0x000003f7, 0, 0, 0, 0x00000080, 0x00000100, 0x00000180, 0x00006600, 0x00000150,
                           0x0000014e, 0x00000154, 0x00000001, 0, 0, 0x20000000, 0, 0};
    if (!protMode) meInit[14] = 0;
    emit(pkt3(CP_ME_INIT, 17));
    for (uint32_t value : meInit) emit(value);
    flushRange(const_cast<uint32_t *>(gRing), kRingBytes + 0x1000);
    kick();
    const bool meIdle = waitIdle(3000, "ME init");
    // A register write needs no memory path at all: if this scratch lands, the CP executed our ring and
    // anything still wrong is in the memory path alone.
    emit(pkt0(CP_SCRATCH_REG2, 1));
    emit(0x5a5a1234);
    emit(pkt3(CP_MEM_WRITE, 2));
    emit(gStorePhys + 8);
    emit(0xcafe430a);
    emit(pkt3(CP_MEM_WRITE, 2));
    emit(gStorePhys + 12);
    emit(0x12345678);
    checkpoint("CP_ME_INIT and the CP_MEM_WRITE self-test");
    // Printed before the kick: if the bridge wedges this is the only line that survives, and the physical
    // addresses are the one thing we cannot recover afterwards.
    IOLog("NativeAdreno430: ring 0x%08x store 0x%08x, first dwords 0x%08x 0x%08x 0x%08x 0x%08x\n", gRingPhys,
          gStorePhys, gRing[0], gRing[1], gRing[18], gRing[19]);
    flushRange(const_cast<uint32_t *>(gRing), kRingBytes + 0x1000);
    kick();
    bool drained = false, landed = false;
    for (int i = 0; i < 2000 && !landed; ++i) {
        drained = gr(CP_RB_RPTR) == gWptr;
        if (drained) {
            flushRange(const_cast<uint32_t *>(gStore), 0x1000);
            landed = gStore[3] == 0x12345678;
        }
        if (!landed) IOSleep(1);
    }
    flushRange(const_cast<uint32_t *>(gStore), 0x1000);
    const uint32_t scratch = gr(CP_SCRATCH_REG2);
    const bool pass = drained && scratch == 0x5a5a1234 && gStore[2] == 0xcafe430a && gStore[3] == 0x12345678;
    IOLog("NativeAdreno430: ring at 0x%08x: rptr 0x%x wptr 0x%x me idle %d scratch 0x%08x self-test 0x%08x 0x%08x, "
          "status 0x%08x me status 0x%08x protect status 0x%08x: %s\n", gRingPhys, gr(CP_RB_RPTR), gWptr, meIdle,
          scratch, gStore[2], gStore[3], gr(RBBM_STATUS), gr(CP_ME_STATUS), gr(CP_PROTECT_STATUS),
          pass ? "PASS, the GPU executes commands" : "FAIL");
    // The access that has never returned, kept for last: with every line above already on the card, take SP/TP
    // out of collapse the way a4xx_regulator_enable() does and read the status once. A wedge here costs nothing.
    if (doProbe && ldo == 2) {
        checkpoint("probing RBBM_POWER_CNTL_IP = 0x778000, last");
        gw(RBBM_POWER_CNTL_IP, 0x778000);
        const uint32_t powerAfter = gr(RBBM_POWER_STATUS);
        IOLog("NativeAdreno430: sp/tp power status 0x%08x: %s\n", powerAfter,
              (powerAfter & kSpTpPwrOn) ? "on" : "NOT on");
    } else {
        IOLog("NativeAdreno430: tail SP/TP probe skipped (nativegpu_probe=0 or nativegpu_ldo=%u)\n", ldo);
    }
    if (!pass && doProbe && ldo == 2) {
        // Nothing new is submitted: the ring still holds ME_INIT and the two CP_MEM_WRITE, so if the regulator
        // was the only thing missing the CP drains it by itself now. Say whether it did, in this same boot.
        for (int i = 0; i < 1000 && gr(CP_RB_RPTR) != gWptr; ++i) IOSleep(1);
        flushRange(const_cast<uint32_t *>(gStore), 0x1000);
        IOLog("NativeAdreno430: after the regulator: rptr 0x%x wptr 0x%x store 0x%08x 0x%08x scratch 0x%08x\n",
              gr(CP_RB_RPTR), gWptr, gStore[2], gStore[3], gr(CP_SCRATCH_REG2));
    }
    if (!pass) {
        // Writes only. Boot 74's read-back of RBBM_POWER_CNTL_IP wedged the AHB bridge: the console stopped
        // at the hw-version line and never came back, so the failure path must not add any new read.
        IOLog("NativeAdreno430: CP me cntl 0x%08x; halting the CP and collapsing SP/TP\n", gr(CP_ME_CNTL));
        gw(CP_ME_CNTL, 0xd0000000);   // the halt value both boots read at entry
        if (ldo) gw(RBBM_POWER_CNTL_IP, 0);   // SP/TP back into collapse, if this boot took it out
    }
    return pass;
}

} // namespace

// @@gpu: what the bring-up recorded, as text. No register is read here on purpose: this is asked for exactly
// when the AHB bus may be wedged, so it touches nothing but our own memory.
extern "C" const char *
native_adreno_status(void)
{
    static char text[384];
    snprintf(text, sizeof text,
        "adreno430: stage \"%s\" %llu ms ago, ready %d hung %d submits %llu, ring 0x%08x wptr 0x%x submitted 0x%x\n",
        gStageText, gStageNs ? (nowNs() - gStageNs) / 1000000ull : 0ull, gReady ? 1 : 0, gHung ? 1 : 0,
        gSubmits, gRingPhys, gWptr, gSubmitted);
    return text;
}

// ============================================================================================================
// The service
// ============================================================================================================

class NativeAdreno430 final : public IOService {
    OSDeclareDefaultStructors(NativeAdreno430)
    static void bringUpThread(void *self, wait_result_t);
public:
    bool start(IOService *provider) override;
};
OSDefineMetaClassAndStructors(NativeAdreno430, IOService)

void NativeAdreno430::bringUpThread(void *self, wait_result_t)
{
    NativeAdreno430 *service = static_cast<NativeAdreno430 *>(self);
    // nativegpu_at=MS moves the bring-up in time. The default runs it ten seconds in, after NativeTouch and
    // NativeCpuClock; a much later start is worth being able to ask for, because nothing here votes for the
    // GPU's power domain once the loader has handed over, so a domain the RPM has collapsed again by the time
    // the thread runs is indistinguishable from a register that does not answer.
    uint32_t at = 10000;
    PE_parse_boot_argn("nativegpu_at", &at, sizeof at);
    IOSleep(at);
    if (bringUp()) {
        gReady = true;
        service->setProperty("GPU", "Adreno 430");
        service->registerService();
        IOLog("NativeAdreno430: ready for clients\n");
    }
    service->release();
}

bool NativeAdreno430::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    uint32_t enabled = 1;
    PE_parse_boot_argn("nativegpu", &enabled, sizeof enabled);
    if (!enabled) {
        IOLog("NativeAdreno430: skipped (nativegpu=0)\n");
        return true;
    }
    gLock = IOLockAlloc();
    if (!gLock) return false;
    poolInit();
    setProperty(kIOUserClientClassKey, "NativeAdreno430UserClient");
    retain();
    thread_t thread = nullptr;
    if (kernel_thread_start(bringUpThread, this, &thread) != KERN_SUCCESS) {
        release();
        IOLog("NativeAdreno430: no bring-up thread\n");
        return true;
    }
    thread_deallocate(thread);
    IOLog("NativeAdreno430: bring-up scheduled, nativegpu_at default 10000 ms\n");
    return true;
}

// ============================================================================================================
// The user client: msm DRM calls
// ============================================================================================================

namespace {
struct Buffer {
    IOMemoryDescriptor *memory;    // its own, or a part of the pool
    uint8_t *kva;                  // the kernel's address of it
    uint64_t size;
    uint32_t phys, flags, lastFence;
    uint32_t poolPage;             // UINT32_MAX: not from the pool
    OSObject *owner;               // an IOSurface whose memory this is (HAKIOS_GPU_SURFACE), held while the buffer is
};
}

class NativeAdreno430UserClient final : public IOUserClient {
    OSDeclareDefaultStructors(NativeAdreno430UserClient)
    task_t fTask = nullptr;
    Buffer **fBuffers = nullptr;   // index = handle - 1
    // fBuffers and what hangs off it, for the calls of one client: Mesa allocates from one thread while its submit
    // thread looks buffers up. With all 8 cores running (boot 40) two GEM_NEWs could take the same free slot, and Mesa's
    // first submission hung the GPU. Never held while waiting for the GPU.
    IOLock *fTableLock = nullptr;
    uint32_t fCount = 0, fNextQueue = 0;
    // what this client asked to wait for: calls, and how many found the GPU still busy (the rest were done already)
    uint64_t fSubmits = 0, fCuts = 0, fFenceWaits = 0, fFenceBusy = 0, fPreps = 0, fPrepBusy = 0, fPrepNoSync = 0;
    char fName[32] = {};
    int fPid = 0;
    uint64_t fBytes = 0;

    Buffer *buffer(uint32_t handle)
    {
        return handle >= 1 && handle <= kMaxHandles ? fBuffers[handle - 1] : nullptr;
    }
    void freeBuffer(uint32_t handle);
    Buffer *detach(uint32_t handle);
    void destroy(Buffer *b);
    IOReturn gemNew(msm::GemNew &r);
    IOReturn gemInfo(msm::GemInfo &r);
    IOReturn submit(msm::Submit &r);
    IOReturn param(msm::Param &r);
    IOReturn surface(msm::Surface &r);

public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    void free() override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
};
OSDefineMetaClassAndStructors(NativeAdreno430UserClient, IOUserClient)

bool NativeAdreno430UserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
    if (!IOUserClient::initWithTask(owningTask, securityID, type)) return false;
    fPid = proc_selfpid();
    proc_selfname(fName, sizeof fName);
    fTask = owningTask;
    return true;
}

bool NativeAdreno430UserClient::start(IOService *provider)
{
    if (!gReady || !IOUserClient::start(provider)) return false;
    fBuffers = IONewZero(Buffer *, kMaxHandles);
    fTableLock = IOLockAlloc();
    return fBuffers != nullptr && fTableLock != nullptr;
}

// Out of the table (fTableLock held, or no other caller left)
Buffer *NativeAdreno430UserClient::detach(uint32_t handle)
{
    Buffer *b = buffer(handle);
    if (!b) return nullptr;
    fBuffers[handle - 1] = nullptr;
    --fCount;
    fBytes -= b->size;
    return b;
}

void NativeAdreno430UserClient::freeBuffer(uint32_t handle)
{
    destroy(detach(handle));
}

void NativeAdreno430UserClient::destroy(Buffer *b)
{
    if (!b) return;
    // The GPU may still use it: wait for its last submission (outside the lock). A hung GPU keeps its memory.
    if (!fenceDone(b->lastFence) && !waitFence(b->lastFence, nowNs() + 2000000000ull)) {
        IOLog("NativeAdreno430: buffer at 0x%08x (%llu bytes) still in use by the GPU; not freed\n", b->phys,
              static_cast<unsigned long long>(b->size));
        IODelete(b, Buffer, 1);
        return;
    }
    if (!b->owner) {                 // (an IOSurface's memory is not counted in: boot 56's count went below 0)
        IOLockLock(gLock);
        gTotalBytes -= b->size;
        IOLockUnlock(gLock);
    }
    b->memory->release();
    if (b->poolPage != UINT32_MAX) poolGive(b->poolPage, static_cast<uint32_t>(b->size >> 12));
    if (b->owner) b->owner->release();
    IODelete(b, Buffer, 1);
}

IOReturn NativeAdreno430UserClient::clientClose()
{
    IOLog("NativeAdreno430: %s[%d] closes: %llu submissions (%llu waits for idle put before Mesa's fence writes); WAIT_FENCE %llu (%llu busy), CPU_PREP %llu (%llu busy, %llu "
          "nosync); all clients: %llu submissions, %llu waits, %llu ms waited, longest %llu us\n", fName, fPid, fSubmits, fCuts,
          fFenceWaits, fFenceBusy, fPreps, fPrepBusy, fPrepNoSync, gSubmits, gWaits, gWaitNs / 1000000, gWaitMaxNs / 1000);
    if (fBuffers) {
        for (uint32_t h = 1; h <= kMaxHandles; ++h) freeBuffer(h);
    }
    terminate();
    return kIOReturnSuccess;
}

void NativeAdreno430UserClient::free()
{
    if (fBuffers) {
        for (uint32_t h = 1; h <= kMaxHandles; ++h) freeBuffer(h);
        IODelete(fBuffers, Buffer *, kMaxHandles);
    }
    if (fTableLock) IOLockFree(fTableLock);
    IOUserClient::free();
}

IOReturn NativeAdreno430UserClient::gemNew(msm::GemNew &r)
{
    if (r.size == 0 || r.size > kMaxBufferBytes) return kIOReturnBadArgument;
    const uint64_t size = (r.size + 0xfff) & ~0xfffull;
    uint32_t slot = 0;
    while (slot < kMaxHandles && fBuffers[slot]) ++slot;
    if (slot == kMaxHandles) return kIOReturnNoResources;
    IOLockLock(gLock);
    const bool room = gTotalBytes + size <= kMaxTotalBytes;
    if (room) gTotalBytes += size;
    IOLockUnlock(gLock);
    if (!room) {
        IOLog("NativeAdreno430: refused a %llu-byte buffer: %llu MB of GPU memory in use\n",
              static_cast<unsigned long long>(size), static_cast<unsigned long long>(gTotalBytes >> 20));
        return kIOReturnNoMemory;
    }
    // From the pool if it fits there (zeroed here), else contiguous on its own (the GPU's addresses are physical while
    // the SMMU does not translate), below 4 GiB, write-combined like Linux's msm buffers; comes zeroed.
    const uint32_t pages = static_cast<uint32_t>(size >> 12);
    const uint32_t first = poolTake(pages);
    IOMemoryDescriptor *memory = nullptr;
    uint8_t *kva = nullptr;
    uint64_t phys = 0;
    IOByteCount length = 0;
    if (first != UINT32_MAX) {
        uint32_t at = 0;
        memory = poolMemory(first, size, &kva, &at);
        if (memory) {
            phys = at;
            length = size;
        } else {
            poolGive(first, pages);
        }
    }
    if (!memory) {
        IOBufferMemoryDescriptor *own = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryKernelUserShared | kIOMapWriteCombineCache,
            size, 0xfffff000ULL);
        memory = own;
        kva = own ? static_cast<uint8_t *>(own->getBytesNoCopy()) : nullptr;
        phys = own ? own->getPhysicalSegment(0, &length, kIOMemoryMapperNone) : 0;
    }
    if (!memory || !phys || length < size || (phys >> 32)) {
        IOLog("NativeAdreno430: no contiguous memory for a %llu-byte buffer (pool: %u of %u pages used)\n",
              static_cast<unsigned long long>(size), gPoolUsed, gPoolPages);
        if (memory) memory->release();
        IOLockLock(gLock);
        gTotalBytes -= size;
        IOLockUnlock(gLock);
        return kIOReturnNoMemory;
    }
    Buffer *b = IONew(Buffer, 1);
    if (!b) {
        memory->release();
        if (first != UINT32_MAX) poolGive(first, pages);
        IOLockLock(gLock);
        gTotalBytes -= size;
        IOLockUnlock(gLock);
        return kIOReturnNoMemory;
    }
    b->memory = memory;
    b->kva = kva;
    b->poolPage = first;
    b->owner = nullptr;
    b->size = size;
    b->phys = static_cast<uint32_t>(phys);
    b->flags = r.flags;
    b->lastFence = completed();
    fBuffers[slot] = b;
    ++fCount;
    fBytes += size;
    r.handle = slot + 1;
    return kIOReturnSuccess;
}

IOReturn NativeAdreno430UserClient::gemInfo(msm::GemInfo &r)
{
    Buffer *b = buffer(r.handle);
    if (!b) return kIOReturnBadArgument;
    switch (r.info) {
    case msm::INFO_GET_OFFSET:
        r.value = r.handle;   // the shim maps by handle (clientMemoryForType)
        return kIOReturnSuccess;
    case msm::INFO_GET_IOVA:
        r.value = b->phys;
        return kIOReturnSuccess;
    case msm::INFO_GET_FLAGS:
        r.value = b->flags;
        return kIOReturnSuccess;
    case msm::INFO_SET_NAME:
        return kIOReturnSuccess;
    case msm::INFO_GET_NAME:
        r.len = 0;
        return kIOReturnSuccess;
    default:
        return kIOReturnUnsupported;
    }
}

IOReturn NativeAdreno430UserClient::param(msm::Param &r)
{
    switch (r.param) {
    case msm::PARAM_GPU_ID: r.value = kGpuId; return kIOReturnSuccess;
    case msm::PARAM_GMEM_SIZE: r.value = kGmemSize; return kIOReturnSuccess;
    case msm::PARAM_CHIP_ID: r.value = kChipId; return kIOReturnSuccess;
    case msm::PARAM_MAX_FREQ: r.value = kMaxFreq; return kIOReturnSuccess;
    case msm::PARAM_GMEM_BASE: r.value = kGmemBase; return kIOReturnSuccess;
    case msm::PARAM_PRIORITIES: r.value = 1; return kIOReturnSuccess;
    case msm::PARAM_PP_PGTABLE: case msm::PARAM_FAULTS: case msm::PARAM_SUSPENDS: r.value = 0; return kIOReturnSuccess;
    case msm::PARAM_TIMESTAMP: {
        uint32_t hi, lo;
        do {
            hi = gr(RBBM_PERFCTR_CP_0_HI);
            lo = gr(RBBM_PERFCTR_CP_0_LO);
        } while (hi != gr(RBBM_PERFCTR_CP_0_HI));
        r.value = (static_cast<uint64_t>(hi) << 32) | lo;
        return kIOReturnSuccess;
    }
    default:
        return kIOReturnBadArgument;   // EINVAL: what Linux answers for a parameter it does not have
    }
}

// Mesa writes its own fence (pipe->control->fence) with CP_EVENT_WRITE CACHE_FLUSH_TS at the end of each batch and
// trusts it: gltri made 101 submissions and not one WAIT_FENCE or CPU_PREP (boot 32). On the A4xx that event is not
// preceded by a wait for idle, so the fence can land while a draw is still in the pipeline: boot 25 read a frame with
// the clear but without the triangle. Each top-level command buffer is therefore cut before every CACHE_FLUSH_TS
// event write, and HLSQ_FLUSH + CP_WAIT_FOR_IDLE go in between (as before the kernel's own fence). Packets are walked
// by their headers; anything unknown ends the walk, leaving the rest uncut.
constexpr uint32_t kMaxCuts = 4;

// Off by default: the cut hung the GPU on Mesa's first submission (boot 33). Boot-arg adrenocut=1 turns it on.
static bool cutsWanted()
{
    static int wanted = -1;
    if (wanted < 0) {
        uint32_t value = 0;
        PE_parse_boot_argn("adrenocut", &value, sizeof value);
        wanted = value ? 1 : 0;
    }
    return wanted == 1;
}

static uint32_t findTimestampWrites(const uint32_t *ib, uint32_t dwords, uint32_t *at)
{
    uint32_t found = 0, i = 0;
    while (i < dwords && found < kMaxCuts) {
        const uint32_t header = ib[i], type = header >> 30;
        uint32_t length;
        if (type == 3) {
            length = ((header >> 16) & 0x3fff) + 2;
            if (((header >> 8) & 0xff) == CP_EVENT_WRITE && i > 0 && i + 1 < dwords &&
                (ib[i + 1] & 0x3f) == CACHE_FLUSH_TS) {
                at[found++] = i;
            }
        } else if (type == 0) {
            length = ((header >> 16) & 0x3fff) + 2;
        } else if (type == 2) {
            length = 1;
        } else {
            break;
        }
        i += length;
    }
    return found;
}

IOReturn NativeAdreno430UserClient::submit(msm::Submit &r)
{
    if (r.nrBos > kMaxSubmitBos || r.nrCmds == 0 || r.nrCmds > kMaxSubmitCmds) return kIOReturnBadArgument;
    if (r.flags & msm::SUBMIT_FENCE_SN_IN) return kIOReturnUnsupported;
    msm::SubmitBo *bos = r.nrBos ? IONew(msm::SubmitBo, r.nrBos) : nullptr;
    msm::SubmitCmd *cmds = IONew(msm::SubmitCmd, r.nrCmds);
    Buffer **used = r.nrBos ? IONew(Buffer *, r.nrBos) : nullptr;
    uint32_t *cuts = IONew(uint32_t, r.nrCmds * (kMaxCuts + 1));   // per command: count, then dword offsets
    IOReturn ret = kIOReturnSuccess;
    uint32_t totalCuts = 0;
    if ((r.nrBos && (!bos || !used)) || !cmds || !cuts) {
        ret = kIOReturnNoMemory;
    } else if ((r.nrBos && copyin(static_cast<user_addr_t>(r.bos), bos, r.nrBos * sizeof *bos)) ||
               copyin(static_cast<user_addr_t>(r.cmds), cmds, r.nrCmds * sizeof *cmds)) {
        ret = kIOReturnBadArgument;
    }
    for (uint32_t i = 0; ret == kIOReturnSuccess && i < r.nrBos; ++i) {
        used[i] = buffer(bos[i].handle);
        if (!used[i]) ret = kIOReturnBadArgument;
    }
    for (uint32_t i = 0; ret == kIOReturnSuccess && i < r.nrCmds; ++i) {
        const msm::SubmitCmd &c = cmds[i];
        if (c.type < msm::SUBMIT_CMD_BUF || c.type > msm::SUBMIT_CMD_CTX_RESTORE_BUF || c.submitIdx >= r.nrBos ||
            (c.size & 3) || (c.submitOffset & 3) || c.size == 0 ||
            static_cast<uint64_t>(c.submitOffset) + c.size > used[c.submitIdx]->size) {
            ret = kIOReturnBadArgument;
        } else if (c.nrRelocs) {
            IOLog("NativeAdreno430: a submission with relocations (this driver only does softpin)\n");
            ret = kIOReturnUnsupported;
        } else {
            uint32_t *mine = cuts + i * (kMaxCuts + 1);
            mine[0] = 0;
            if (c.type == msm::SUBMIT_CMD_BUF && cutsWanted()) {
                const uint8_t *base = used[c.submitIdx]->kva;
                if (base) {
                    mine[0] = findTimestampWrites(reinterpret_cast<const uint32_t *>(base + c.submitOffset),
                                                  c.size / 4, mine + 1);
                }
            }
            totalCuts += mine[0];
        }
    }
    if (ret == kIOReturnSuccess) {
        IOLockLock(gLock);
        if (gHung) {
            ret = kIOReturnNotReady;
        } else if (!ringReserve(r.nrCmds * 4 + totalCuts * 8 + 12)) {
            ret = kIOReturnTimeout;
        } else {
            for (uint32_t i = 0; i < r.nrCmds; ++i) {
                const msm::SubmitCmd &c = cmds[i];
                if (c.type == msm::SUBMIT_CMD_IB_TARGET_BUF) continue;
                const uint32_t *mine = cuts + i * (kMaxCuts + 1);
                const uint32_t start = used[c.submitIdx]->phys + c.submitOffset, dwords = c.size / 4;
                uint32_t from = 0;
                for (uint32_t k = 0; k <= mine[0]; ++k) {
                    const uint32_t to = k < mine[0] ? mine[1 + k] : dwords;
                    if (to > from) {
                        emit(pkt3(CP_INDIRECT_BUFFER_PFE, 2));
                        emit(start + from * 4);
                        emit(to - from);
                        emit(kPkt2);
                    }
                    if (k < mine[0]) {
                        emit(pkt3(CP_EVENT_WRITE, 1));
                        emit(HLSQ_FLUSH);
                        emit(pkt3(CP_WAIT_FOR_IDLE, 1));
                        emit(0);
                    }
                    from = to;
                }
            }
            const uint32_t fence = ++gSubmitted;
            emit(pkt0(CP_SCRATCH_REG2, 1));
            emit(fence);
            emit(pkt3(CP_EVENT_WRITE, 1));    // flush HLSQ lazy updates before the timestamp
            emit(HLSQ_FLUSH);
            emit(pkt3(CP_WAIT_FOR_IDLE, 1));
            emit(0);
            emit(pkt3(CP_EVENT_WRITE, 3));
            emit(CACHE_FLUSH_TS);
            emit(gStorePhys);
            emit(fence);
            for (uint32_t i = 0; i < r.nrBos; ++i) used[i]->lastFence = fence;
            kick();
            ++gSubmits;
            fCuts += totalCuts;
            r.fence = fence;
            r.fenceFd = -1;
        }
        IOLockUnlock(gLock);
    }
    if (bos) IODelete(bos, msm::SubmitBo, r.nrBos);
    if (used) IODelete(used, Buffer *, r.nrBos);
    if (cmds) IODelete(cmds, msm::SubmitCmd, r.nrCmds);
    if (cuts) IODelete(cuts, uint32_t, r.nrCmds * (kMaxCuts + 1));
    return ret;
}

// HAKIOS_GPU_SURFACE: an IOSurface as a buffer of this client's (Mesa's drmPrimeFDToHandle, the "file descriptor" being the
// surface's ID), or with handle 0xffffffff only what it would be like. Only surfaces whose memory came from the pool are
// the GPU's to address (NativeSurface: the window server's big ones, with suzurangl=1). A 'b3a8' one (blue-first pixels,
// a second plane of compression bookkeeping nothing here uses) is described as its plane 0 of 'BGRA'.
IOReturn NativeAdreno430UserClient::surface(msm::Surface &r)
{
    uint32_t phys = 0, rowBytes = 0, offset = 0, width = 0, height = 0, format = 0, planes = 0;
    uint64_t size = 0;
    uint8_t *kva = nullptr;
    IOMemoryDescriptor *memory = nullptr;
    OSObject *owner = native_surface_gpu(r.surface, &memory, &kva, &phys, &size, &offset, &rowBytes, &width, &height,
                                         &format, &planes);
    static unsigned said;
    if (!owner) {
        if (said++ < 8) IOLog("NativeAdreno430: surface %u is not the GPU's\n", r.surface);
        return kIOReturnUnsupported;
    }
    r.size = size;
    r.offset = offset;
    r.rowBytes = rowBytes;
    r.width = width;
    r.height = height;
    r.pixelFormat = format;
    r.planes = planes;
    if (r.handle == 0xffffffffu) {
        memory->release();
        owner->release();
        return kIOReturnSuccess;
    }
    uint32_t slot = 0;
    while (slot < kMaxHandles && fBuffers[slot]) ++slot;
    Buffer *b = slot < kMaxHandles ? IONew(Buffer, 1) : nullptr;
    if (!b) {
        memory->release();
        owner->release();
        return kIOReturnNoResources;
    }
    b->memory = memory;
    b->kva = kva;
    b->size = size;
    b->phys = phys;
    b->flags = 0;
    b->lastFence = completed();
    b->poolPage = UINT32_MAX;
    b->owner = owner;
    fBuffers[slot] = b;
    ++fCount;
    fBytes += size;
    r.handle = slot + 1;
    if (said++ < 8) IOLog("NativeAdreno430: surface %u as buffer %u: %llu bytes at 0x%08x, %u a row\n", r.surface, r.handle,
                          static_cast<unsigned long long>(size), phys, rowBytes);
    return kIOReturnSuccess;
}

IOReturn NativeAdreno430UserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
    IOLockLock(fTableLock);
    Buffer *b = buffer(type);
    if (b) b->memory->retain();
    IOLockUnlock(fTableLock);
    if (!b) return kIOReturnBadArgument;
    *memory = b->memory;
    // (a part of the pool, or an IOSurface's memory taken from it, has no cache mode of its own)
    *options = b->poolPage != UINT32_MAX || b->owner ? kIOMapWriteCombineCache : 0;
    return kIOReturnSuccess;
}

IOReturn NativeAdreno430UserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                                   IOExternalMethodDispatch *, OSObject *, void *)
{
    union {
        msm::Param param;
        msm::GemNew gemNew;
        msm::GemInfo gemInfo;
        msm::GemCpuPrep cpuPrep;
        msm::Submit submit;
        msm::WaitFence wait;
        msm::GemMadvise madvise;
        msm::SubmitQueue queue;
        msm::SubmitQueueQuery query;
        msm::GemClose close;
        msm::Log log;
        msm::Surface surface;
    } r;
    const uint32_t size = args->structureInputSize;
    if (!args->structureInput || size > sizeof r || !fBuffers) return kIOReturnBadArgument;
    if (!gReady) return kIOReturnNotReady;
    bzero(&r, sizeof r);
    memcpy(&r, args->structureInput, size);

    IOReturn ret = kIOReturnSuccess;
    // the table lock for everything but WAIT_FENCE; CPU_PREP and GEM_CLOSE drop it before they wait
    bool locked = selector != msm::kWaitFence;
    if (locked) IOLockLock(fTableLock);
    switch (selector) {
    case msm::kGetParam:
        ret = param(r.param);
        break;
    case msm::kSetParam:
    case msm::kGemCpuFini:
    case msm::kSubmitQueueClose:
        break;
    case msm::kGemNew:
        ret = gemNew(r.gemNew);
        break;
    case msm::kGemInfo:
        ret = gemInfo(r.gemInfo);
        break;
    case msm::kGemCpuPrep: {
        Buffer *b = buffer(r.cpuPrep.handle);
        const uint32_t fence = b ? b->lastFence : 0;
        IOLockUnlock(fTableLock);
        locked = false;
        ++fPreps;
        if (b && !fenceDone(fence)) {
            ++fPrepBusy;
            if (r.cpuPrep.op & msm::PREP_NOSYNC) ++fPrepNoSync;
        }
        if (!b) {
            ret = kIOReturnBadArgument;
        } else if (!fenceDone(fence) &&
                   ((r.cpuPrep.op & msm::PREP_NOSYNC) || !waitFence(fence, deadlineOf(r.cpuPrep.timeout)))) {
            ret = kIOReturnBusy;
        }
        break;
    }
    case msm::kGemSubmit:
        ret = submit(r.submit);
        if (ret == kIOReturnSuccess) ++fSubmits;
        break;
    case msm::kWaitFence:
        ++fFenceWaits;
        if (!fenceDone(r.wait.fence)) ++fFenceBusy;
        if (static_cast<int32_t>(r.wait.fence - gSubmitted) > 0) {
            ret = kIOReturnBadArgument;   // never issued: never done
        } else if (!waitFence(r.wait.fence, deadlineOf(r.wait.timeout))) {
            ret = kIOReturnTimeout;
        }
        break;
    case msm::kGemMadvise:
        r.madvise.retained = 1;
        break;
    case msm::kSubmitQueueNew:
        r.queue.id = ++fNextQueue;
        break;
    case msm::kSubmitQueueQuery:
        if (r.query.data && r.query.len) {
            const uint64_t zero = 0;
            copyout(&zero, static_cast<user_addr_t>(r.query.data), r.query.len < 8 ? r.query.len : 8);
        }
        break;
    case msm::kGemClose: {
        Buffer *b = detach(r.close.handle);
        IOLockUnlock(fTableLock);
        locked = false;
        if (!b) {
            ret = kIOReturnBadArgument;
        } else {
            destroy(b);
        }
        break;
    }
    case msm::kSurface:
        ret = surface(r.surface);
        break;
    case msm::kPanelBack:
        r.surface.surface = native_display_panel_back();
        ret = r.surface.surface ? kIOReturnSuccess : kIOReturnNotReady;
        break;
    case msm::kPanelReady:
        native_display_panel_ready(r.surface.surface, r.surface.handle);   // (handle: the screen surface it holds)
        ret = kIOReturnSuccess;
        break;
    case msm::kLog:
        r.log.text[sizeof r.log.text - 1] = 0;
        IOLog("gpu client: %s\n", r.log.text);
        break;
    default:
        IOLog("NativeAdreno430: call 0x%x (%u bytes) is not known here\n", selector, size);
        ret = kIOReturnUnsupported;
        break;
    }
    if (locked) IOLockUnlock(fTableLock);
    if (ret == kIOReturnSuccess && args->structureOutput) {
        if (args->structureOutputSize > size) args->structureOutputSize = size;
        memcpy(args->structureOutput, &r, args->structureOutputSize);
    }
    return ret;
}

// For NativeSurface: memory from the GPU's pool (zeroed, retained; *place to give it back with), or null.
extern "C" IOMemoryDescriptor *native_gpu_memory(uint64_t size, uint8_t **kva, uint32_t *phys, uint32_t *place)
{
    size = (size + 0xfff) & ~0xfffull;
    const uint32_t pages = static_cast<uint32_t>(size >> 12);
    const uint32_t first = poolTake(pages);
    if (first == UINT32_MAX) return nullptr;
    IOMemoryDescriptor *memory = poolMemory(first, size, kva, phys);
    if (!memory) {
        poolGive(first, pages);
        return nullptr;
    }
    *place = first;
    return memory;
}

extern "C" void native_gpu_memory_free(uint32_t place, uint64_t size)
{
    poolGive(place, static_cast<uint32_t>(((size + 0xfff) & ~0xfffull) >> 12));
}
