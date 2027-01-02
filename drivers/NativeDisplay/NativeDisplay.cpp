// SPDX-License-Identifier: MIT
//
// Ported from ios-sweet (https://github.com/dipa-studio/ios-sweet), xnu/patches 0046, 0056, 0061,
// 0068 and 0079 (SweetSurface / SweetFramebuffer), for the Lumia 950 XL route of this device
// repository: built as a force-loaded driver archive instead of built-in xnu files, the panel being
// the firmware's GOP framebuffer.
//
// Copyright (c) 2026 dipa-studio
//
// Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
// associated documentation files (the "Software"), to deal in the Software without restriction,
// including without limitation the rights to use, copy, modify, merge, publish, distribute,
// sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all copies or
// substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT
// NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
// NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES
// OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
// CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

/*
 * Built-in IOMobileFramebuffer for the Lumia 950: the ABL's continuous-splash
 * framebuffer (1080x2400 a8r8g8b8 in RAM, the panel scans it out by
 * itself) as the main display, driven by CoreAnimation's CPU renderer.
 *
 * IOMobileFramebuffer.framework (iOS 16.7) counts /arm-io children with
 * device_type "display-subsystem", waits for that many services matching
 * IOServiceMatching("IOMobileFramebuffer"), opens each with type 0 and
 * reads canvas-width/canvas-height from the service's provider. The class
 * here (AppleCLCD, an IOMobileFramebuffer) matches the /arm-io/disp0 nub.
 *
 * User client selectors used by CoreAnimation:
 *   3  GetLayerDefaultSurface [layer, ?] -> [IOSurface port name]
 *   4  SwapBegin -> [swap id]
 *   5  SwapEnd, struct 0x46c: +0x50 swap id, +0x54 IOSurface id per layer
 *      (4 layers), +0x64 rect a / +0xc4 rect b per layer (int x,y,w,h),
 *      +0x104 enabled layer mask
 *   6  SwapWait, 7 GetID, 8 GetDisplaySize -> [w, h],
 *   12 RequestPowerChange [state]: 0 = display off (backboardd, power
 *      button / auto-lock), else on. Off fades the panel out over a few
 *      vsyncs (halving each pixel) and keeps it black until on again;
 *      the panel itself stays powered (AMOLED black pixels are off).
 *      Boot-arg lumiafb_stayon=1 ignores off requests.
 *   18 IsMainDisplay,
 *   28 GetDotPitch, 72 Enable/DisableNotifications [func, refcon, type, 0]
 * Everything else is accepted and logged once.
 *
 * SwapEnd copies the enabled layers' surfaces into the panel memory (no
 * scaling, CPU copy), in SwapEnd itself by default so the surface is sampled
 * before backboardd redraws it (boot-arg lumiafb_sync=0 defers the copy to the
 * next vsync tick). Vsync (notification type 5) is a timer (lumiafb_vsync,
 * 30 Hz by default) that
 * sends (count, mach_absolute_time, 0) as 32-bit halves to clients that
 * enabled it, through the port they registered (IOConnectSetNotificationPort).
 *
 * The panel memory itself is published as an IOSurface and returned as the
 * default framebuffer surface. The kernel text console keeps drawing over
 * the GUI unless it is muted: on this phone it stops drawing from the first
 * presented frame on (boot-arg lumiafb_console=1 keeps it; panics draw).
 */
#include "NativeSurface.h"

extern "C" int native_console_muted;     /* osfmk/console/video_console.c (zzr overlay) */

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/system.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <sys/proc.h>

enum {
	kNativeFBGetLayerDefaultSurface  = 3,
	kNativeFBSwapBegin               = 4,
	kNativeFBSwapEnd                 = 5,
	kNativeFBSwapWait                = 6,
	kNativeFBGetID                   = 7,
	kNativeFBGetDisplaySize          = 8,
	kNativeFBRequestPowerChange      = 12,
	kNativeFBIsMainDisplay           = 18,
	kNativeFBGetDotPitch             = 28,
	kNativeFBNotifications           = 72,
};

#define NATIVE_FB_SWAP_REC_SIZE          0x46c
#define NATIVE_FB_LAYERS                 4
#define NATIVE_FB_NOTIFY_TYPES           8
#define NATIVE_FB_NOTIFY_VSYNC           5
#define NATIVE_FB_DOT_PITCH              458     /* ppi, as the iPhone X panel at 1125 pixels across */
/*
 * The iOS userland only has status bar / layout data for real iPhone
 * screens (UIKit: "No status bar visual provider for screen", the red
 * rdar://45025538 bar for 360x800 points). The display is therefore
 * presented as a real iPhone screen: by default the iPhone X's 1125x2436 (375x812
 * points @3x), or the canvas-width/canvas-height of the provider (the ADT's /arm-io/disp0,
 * which IOMobileFramebuffer.framework reads too).
 * The boot framebuffer here is the sumire panel itself (1080x1920), so by
 * default the canvas is scaled to fit it whole and centred (the ADT's 750x1334
 * canvas becomes 1079x1920 at x 0).
 * Boot-arg lumiafb_fit=0 copies it 1:1 and centred instead (top and bottom
 * cut off); lumiafb_native=1 presents the real framebuffer size.
 */
#define NATIVE_FB_LOGICAL_W              1125
#define NATIVE_FB_LOGICAL_H              2436
#define NATIVE_FB_FORMAT_BGRA            0x42475241

class IOMobileFramebuffer : public IOService {
	OSDeclareDefaultStructors(IOMobileFramebuffer);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

class IOMobileFramebufferUserClient;

class AppleCLCD : public IOMobileFramebuffer {
	OSDeclareDefaultStructors(AppleCLCD);

	IOWorkLoop         *fWorkLoop;
	IOTimerEventSource *fVsync;
	uint64_t            fVsyncCount;

	static void vsyncFired(OSObject *owner, IOTimerEventSource *sender);

public:
	uint64_t      fPhys;
	uint32_t      fWidth, fHeight, fRowBytes;
	uint32_t      fLogicalW, fLogicalH;     /* size reported to userland */
	int32_t       fOffX, fOffY;             /* logical origin of the panel */
	bool          fFit;                     /* scale the canvas into fFitX/Y/W/H */
	uint32_t      fFitX, fFitY, fFitW, fFitH;
	uintptr_t     fPixels;          /* kernel mapping of the panel memory */
	IOMemoryMap  *fMap;
	NativeSurface *fSurface;         /* the panel memory as an IOSurface */
	IOLock       *fLock;            /* swaps and client list */
	OSArray      *fClients;
	uint32_t      fSwapID;
	bool          fConsolePaused;
	uint8_t       fPending[NATIVE_FB_SWAP_REC_SIZE];     /* latest swap, not yet shown */
	bool          fDirty;
	uint32_t      fFlushTicks;    /* vsync ticks between panel copies */
	uint32_t      fVsyncUS;       /* vsync period (boot-arg lumiafb_vsync, Hz) */
	bool          fPowerOff;      /* RequestPowerChange(0) */
	bool          fOffRequested;  /* backboardd asked for off while lumiafb_stayon kept the panel on */
	uint32_t      fFadeStep;      /* fade-out steps done while off */

	/* page flip (see probeFlip): the MDSS source pipe the bootloader left scanning the panel out */
	IOMemoryMap  *fMdssMap;
	volatile uint8_t *fMdss;
	IOMemoryMap  *fMmssMap;       /* MMSS clock controller, for lumiafbmdpclk */
	uint32_t      fZeroMode;      /* lumiafb_zero: the pipe fetches the client's surface itself, nothing copied */
	uint64_t      fZeroCopies;    /* frames handed to the pipe that way */
	uint32_t      fMdpClkWant;    /* CFG_RCGR the boot argument asked for (0: never touch it) */
	bool          fMdpClkOk;      /* ... and whether it took, tried again on the first frames */
	volatile uint8_t *fMmss;
	uint32_t      fPipeOff, fCtlOff, fFlushBits;
	bool          fFlip;          /* the pipe was found: the GPU's frames are flipped to, not copied */
	NativeSurface *fPanel[2];     /* [0] the bootloader's panel memory (fSurface), [1] a second, in the GPU's pool */
	int           fFront;         /* which one the pipe shows */
	volatile bool fBackReady;     /* the other holds a frame (eagl, through NativeAdreno430) ... */
	uint32_t      fBackFor;       /* ... of this screen surface: shown when that surface is swapped to */
	uint64_t      fFlips;
	IOLock       *fFlipLock;
	IOLock       *fPresentLock;   /* one present at a time: SwapEnd's copy and the timer's */
	bool          fSyncPresent;   /* present in SwapEnd (boot-arg lumiafb_sync, default 1) */
	uintptr_t     fDrawPixels;    /* what present() writes: the panel's memory, or the back buffer */
	bool          fCpuFlip;       /* lumiafb_flip=2: the second buffer is in the panel's carveout */
	bool          fBufCleared[2]; /* each buffer is cleared once before its first frame */
	uint32_t      fLatchUS;       /* lumiafb_latch: how long a flip may wait for the pipe to leave its old buffer */
	uint32_t      fLatchMode;     /* lumiafb_latchmode: which signals end that wait (1 int, 2 line, 4 addr, 8 time) */
	uint32_t      fLatchBreak;    /* the signal that ended the last wait, or 0 when none did */
	uint64_t      fLatchWaits;
	uint64_t      fLatchTimeouts;

	/*
	 * lumiafb_scale: the panel's own pipe scales the canvas instead of the CPU (QSEED, see pipeGeometry).
	 * 0 is the software scale in presentFitted (v56 and before), 1 lays the canvas out 1:1 and lets the
	 * pipe upscale it - 4.0 MB of writes a frame instead of 8.3 MB.  Switchable with @@scale.
	 */
	uint32_t      fScaleMode;
	uint32_t      fScaleSrcW, fScaleSrcH, fScaleStride;
	uint32_t      fScaleOutW, fScaleOutH, fScaleOutX, fScaleOutY;
	bool          fScaleFrame;    /* the frame being presented is one layer holding the whole canvas */
	uint64_t      fScaleCopies, fScaleSpent, fScaleSkipped;

	void probeFlip();
	void setMdpClock(uint32_t mdpclk);
	bool applyMdpClock();
	void flipTo(int which);
	void pipeGeometry();
	bool zeroCopy(uint32_t phys, uint32_t stride);
	uint32_t panelBack();
	void panelReady(uint32_t id, uint32_t screen);

	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void addClient(IOMobileFramebufferUserClient *client);
	void removeClient(IOMobileFramebufferUserClient *client);
	void swap(const uint8_t *rec);
	void present(const uint8_t *rec);
	void presentFitted(NativeSurface *s, uintptr_t src, int32_t sx, int32_t sy, int32_t dx, int32_t dy,
	    int32_t w, int32_t h);
};

OSDefineMetaClassAndStructors(AppleCLCD, IOMobileFramebuffer);

static AppleCLCD *gNativeCLCD;

class IOMobileFramebufferUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

public:
	AppleCLCD          *fFB;
	task_t              fTask;
	mach_port_t         fPort;
	io_user_reference_t fFunc[NATIVE_FB_NOTIFY_TYPES];
	io_user_reference_t fRefcon[NATIVE_FB_NOTIFY_TYPES];

	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
	    io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	void notify(uint32_t type, const uint64_t *values, uint32_t count);
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

bool
AppleCLCD::start(IOService *provider)
{
	PE_Video video;

	if (!IOService::start(provider)) {
		return false;
	}
	fMdpClkWant = 0;
	fMdpClkOk = true;
	fZeroMode = 0;
	fZeroCopies = 0;
	PE_current_console(&video);
	fPhys = video.v_baseAddr;
	fWidth = (uint32_t)video.v_width;
	fHeight = (uint32_t)video.v_height;
	fRowBytes = (uint32_t)video.v_rowBytes;
	if (fPhys == 0 || fWidth == 0 || fHeight == 0 || fRowBytes < fWidth * 4) {
		IOLog("NativeDisplay: no boot framebuffer\n");
		return false;
	}
	int native = 0;
	PE_parse_boot_argn("lumiafb_native", &native, sizeof(native));
	fLogicalW = fWidth;
	fLogicalH = fHeight;
	/* Unless lumiafb_native=1, report the ADT canvas; fFit below scales that canvas into the panel. */
	if (!native) {
		fLogicalW = NATIVE_FB_LOGICAL_W;
		fLogicalH = NATIVE_FB_LOGICAL_H;
		OSData *cw = OSDynamicCast(OSData, provider->getProperty("canvas-width"));
		OSData *ch = OSDynamicCast(OSData, provider->getProperty("canvas-height"));
		if (cw && ch && cw->getLength() == 4 && ch->getLength() == 4) {
			uint32_t w = *(const uint32_t *)cw->getBytesNoCopy(), h = *(const uint32_t *)ch->getBytesNoCopy();
			if (w >= 320 && w <= 4096 && h >= 320 && h <= 4096) {
				fLogicalW = w;
				fLogicalH = h;
			}
		}
		IOLog("NativeDisplay: canvas %ux%u\n", fLogicalW, fLogicalH);
	}
	fOffX = (int32_t)(fLogicalW - fWidth) / 2;
	fOffY = (int32_t)(fLogicalH - fHeight) / 2;
	int fit = 1;
	PE_parse_boot_argn("lumiafb_fit", &fit, sizeof(fit));
	fFit = !native && fit && fWidth <= 4096;
	if (fFit) {
		/* Largest canvas-shaped rectangle in the framebuffer, centred. */
		fFitH = fHeight;
		fFitW = (uint32_t)(((uint64_t)fLogicalW * fHeight) / fLogicalH);
		if (fFitW > fWidth) {
			fFitW = fWidth;
			fFitH = (uint32_t)(((uint64_t)fLogicalH * fWidth) / fLogicalW);
		}
		fFitX = (fWidth - fFitW) / 2;
		fFitY = (fHeight - fFitH) / 2;
	}
	fScaleSrcW = fLogicalW;
	fScaleSrcH = fLogicalH;
	fScaleStride = fLogicalW * 4;
	fScaleOutW = fFitW;
	fScaleOutH = fFitH;
	fScaleOutX = fFitX;
	fScaleOutY = fFitY;
	{
		uint32_t scale = 0;
		PE_parse_boot_argn("lumiafb_scale", &scale, sizeof(scale));
		/*
		 * Only when the canvas is the whole panel's shape (it is: 750x1334 and 1080x1920 are both
		 * 16:9) and the packed canvas fits inside the panel buffer. Anything else keeps the CPU
		 * scale, which handles layers of any rectangle.
		 */
		if (scale == 1 && fFit && fScaleOutW != 0 && fScaleOutH != 0 &&
		    (uint64_t)fScaleStride * fScaleSrcH <= (uint64_t)fRowBytes * fHeight) {
			fScaleMode = 1;
		}
	}	{
		uint32_t zero = 0;
		PE_parse_boot_argn("lumiafb_zero", &zero, sizeof(zero));
		if (zero == 1 && fFit && fScaleOutW != 0 && fScaleOutH != 0) {
			fZeroMode = 1;
		}
	}
	fLock = IOLockAlloc();
	fPresentLock = IOLockAlloc();
	fClients = OSArray::withCapacity(4);
	fSurface = native_surface_create_physical(fPhys, fWidth, fHeight, fRowBytes, NATIVE_FB_FORMAT_BGRA);
	fPixels = fSurface != NULL ? fSurface->kernelAddress() : 0;
	fDrawPixels = fPixels;
	if (fSurface != NULL && fPixels != 0 && fPhys != 0 && fPhys + (uint64_t)fRowBytes * fHeight <= 0x100000000ULL &&
	    (fRowBytes & 127) == 0) {
		/* the panel, for the GPU to draw onto (NativeAdreno430's HAKIOS_GPU_SURFACE: eagl's present_to_panel) */
		fSurface->gpuPhys = (uint32_t)fPhys;
		fSurface->gpuKva = (uint8_t *)fPixels;
		fSurface->gpuPanel = true;
	}
	fWorkLoop = IOWorkLoop::workLoop();
	if (fLock == NULL || fPresentLock == NULL || fClients == NULL || fPixels == 0 || fWorkLoop == NULL) {
		IOLog("NativeDisplay: setup failed\n");
		OSSafeReleaseNULL(fSurface);    /* stays published: also held by the table */
		OSSafeReleaseNULL(fWorkLoop);
		return false;
	}
	fVsync = IOTimerEventSource::timerEventSource(this, &AppleCLCD::vsyncFired);
	if (fVsync == NULL || fWorkLoop->addEventSource(fVsync) != kIOReturnSuccess) {
		IOLog("NativeDisplay: no vsync timer\n");
		return false;
	}
	/*
	 * backboardd renders a frame per vsync; on one CPU its software renderer
	 * is the largest load (boot 6: up to 13 of every 20 s), so the default
	 * vsync is 30 Hz, not the panel's 60 (boot-arg lumiafb_vsync=60 restores it).
	 */
	uint32_t vsyncHz = 30;
	PE_parse_boot_argn("lumiafb_vsync", &vsyncHz, sizeof(vsyncHz));
	vsyncHz = vsyncHz < 5 ? 5 : (vsyncHz > 60 ? 60 : vsyncHz);
	fVsyncUS = 1000000 / vsyncHz;
	uint32_t hz = 10;
	PE_parse_boot_argn("lumiafb_hz", &hz, sizeof(hz));
	fFlushTicks = (hz == 0 || hz >= vsyncHz) ? 1 : vsyncHz / hz;
	uint32_t sync = 1;
	PE_parse_boot_argn("lumiafb_sync", &sync, sizeof(sync));
	fSyncPresent = sync != 0;
	fVsync->setTimeoutUS(fVsyncUS);
	IOLog("NativeDisplay: vsync %u Hz, panel copy every %u vsync(s)\n", vsyncHz, fFlushTicks);

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	setProperty("external", false);
	setProperty("DisplayPipePlaneBaseAlignment", 64ULL, 32);
	registerService();
	probeFlip();
	gNativeCLCD = this;
	IOLog("NativeDisplay: AppleCLCD %ux%u stride %u at 0x%llx, default surface %u, presented as %ux%u%s\n",
	    fWidth, fHeight, fRowBytes, fPhys, fSurface->id, fLogicalW, fLogicalH, fFit ? ", fitted" : "");
	if (fFit) {
		IOLog("NativeDisplay: canvas scaled to %ux%u at %u,%u\n", fFitW, fFitH, fFitX, fFitY);
	}
	return true;
}

/*
 * True while iOS believes the display is off (it asked for off; lumiafb_stayon kept the panel lit). iOS
 * then ignores touches until the side button wakes it; NativeHID turns a touch into that wake.
 */
extern "C" bool
native_display_off_requested(void)
{
	return gNativeCLCD != NULL && gNativeCLCD->fOffRequested;
}

/*
 * Page flip. With the GPU drawing each frame straight onto the panel memory the pipe is scanning out
 * (eagl's present_to_panel, boots 60-64), a frame was seen half drawn: tearing, and the passcode screen
 * flickering until the keyboard could not be had. The bootloader left one MDSS source pipe scanning the
 * panel memory out in video mode; it is found by its source address (SSPP_SRC0_ADDR, 0x14 into the pipe,
 * the pipes at msm8994's offsets from 0xfd900000), a second buffer is taken from the GPU's pool, eagl draws
 * into whichever is not shown, and at the next vsync tick the pipe is pointed at it (the address takes
 * effect at the panel's next frame after the CTL flush). Boot-arg lumiafb_flip=0: no flips, one buffer.
 */
static const struct {
	uint32_t off, flush;
} native_mdss_pipes[] = {
	{ 0x05000, 1u << 0 }, { 0x07000, 1u << 1 }, { 0x09000, 1u << 2 }, { 0x0b000, 1u << 18 },     /* VIG0-3 */
	{ 0x15000, 1u << 3 }, { 0x17000, 1u << 4 }, { 0x19000, 1u << 5 }, { 0x1b000, 1u << 19 },     /* RGB0-3 */
	{ 0x25000, 1u << 11 }, { 0x27000, 1u << 12 },                                               /* DMA0-1 */
};
#define NATIVE_MDSS_BASE        0xfd900000ULL
#define NATIVE_MDSS_SIZE        0x80000   /* PP0 lives at +0x71000; 0x30000 only covered the pipes */
#define NATIVE_SSPP_SRC0_ADDR   0x14
#define NATIVE_SSPP_CURRENT_SRC0_ADDR 0x0A4   /* the address the pipe is scanning, not the staged one */
#define NATIVE_SSPP_SRC_YSTRIDE 0x24
#define NATIVE_SSPP_SRC_SIZE    0x00          /* height in the high half, width in the low one */
#define NATIVE_SSPP_SRC_XY      0x08
#define NATIVE_SSPP_SRC_FORMAT  0x30
#define NATIVE_SSPP_SRC_IMG_SIZE 0x04        /* the whole buffer, for the fetch window */
#define NATIVE_SSPP_OUT_SIZE    0x0C         /* the scaled destination rectangle */
#define NATIVE_SSPP_OUT_XY      0x10
#define NATIVE_SSPP_SRC_OP_MODE 0x38
#define NATIVE_SSPP_SCALE_CONFIG 0x204       /* QSEED: bit0 x, bit1 y, filters at 8/10/12/16/18 */
#define NATIVE_SSPP_SCALE_PHASE_STEP_X 0x210
#define NATIVE_SSPP_SCALE_PHASE_STEP_Y 0x214
#define NATIVE_SSPP_SCALE_INIT_PHASE_X 0x220
#define NATIVE_SSPP_SCALE_INIT_PHASE_Y 0x224
#define NATIVE_PHASE_STEP_SHIFT 21           /* drv/video/msm/mdss/mdss_mdp.h: PHASE_STEP_SHIFT */
/* bilinear on every colour plane QSEED has (mdss_mdp_pp.c sets 8/12/16 for VIG, 8/10/16/18 for RGB) */
#define NATIVE_SCALE_BILINEAR   0x00050503u

/* mdss_mdp_util.c:mdss_mdp_calc_phase_step(): one destination pixel steps this far into the source */
static uint32_t
native_phase_step(uint32_t src, uint32_t dst)
{
	return (uint32_t)((((uint64_t)1 << NATIVE_PHASE_STEP_SHIFT) * src) / dst);
}
#define NATIVE_PP0_OFF          0x71000       /* the pingpong the loader paired with CTL0/MIXER0 */
#define NATIVE_PP_TEAR_CHECK_EN 0x00
#define NATIVE_PP_SYNC_CONFIG_VSYNC 0x04
#define NATIVE_PP_SYNC_CONFIG_HEIGHT 0x08
#define NATIVE_PP_SYNC_WRCOUNT  0x0C
#define NATIVE_PP_VSYNC_INIT_VAL 0x10
#define NATIVE_PP_INT_COUNT_VAL  0x14
#define NATIVE_PP_SYNC_THRESH   0x18
#define NATIVE_PP_START_POS     0x1C
#define NATIVE_PP_RD_PTR_IRQ    0x20
#define NATIVE_PP_LINE_COUNT    0x2C
#define NATIVE_PP_AUTOREFRESH_CONFIG 0x30
#define NATIVE_CTL_LAYER0       0x00
#define NATIVE_CTL_FLUSH        0x18
#define NATIVE_MMSS_BASE        0xfd8c0000
#define NATIVE_MMSS_SIZE        0x10000
#define NATIVE_MDP_CMD_RCGR     0x2040   /* clock-mmss-8994.c: MDP_CMD_RCGR, CFG at +4 */
#define NATIVE_MDSS_MDP_CBCR    0x231c   /* clock-mmss-8994.c: the branch that gates the MDP */
#define NATIVE_MDP_INTR_EN      0x1010   /* mdp_base is mdss_base + 0x1000, then MDSS_MDP_REG_INTR_EN */
#define NATIVE_MDP_INTR_STATUS  0x1014
#define NATIVE_MDP_INTR_CLEAR   0x1018

static inline uint32_t
native_mdss_read(volatile uint8_t *base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
native_mdss_write(volatile uint8_t *base, uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(base + off) = value;
	__asm__ volatile ("dsb sy" ::: "memory");
}

/*
 * lumiafbmdpclk: the loader leaves MDP_CMD_RCGR at GPLL0 / 7 = 85.71 MHz, the lowest OPP in
 * ftbl_mdp_clk_src[] (clock-mmss-8994.c).  A 1080x1920 pipe that PP autorefresh re-fetches on
 * every vsync needs about 124 Mpx/s, more than 85.71 MHz can push at one pixel a clock, and with
 * the QSEED upscale of lumiafb_scale the fetch is heavier still: the pipe falls behind and the
 * whole screen glitches for a few milliseconds even when nothing is drawing.  171.43 MHz is
 * GPLL0 / 3.5, the table's LOW corner, with about 38% headroom.  This runs before any of
 * probeFlip's early returns, because the scale path needs it whether or not flips are possible.
 * Same sequence as clock-local2.c __set_rate_hid: rewrite div/src of CFG_RCGR, then pulse the
 * update bit in CMD_RCGR and wait for it to clear.
 */
void
AppleCLCD::setMdpClock(uint32_t mdpclk)
{
	uint32_t cfgval;
	switch (mdpclk) {
	case 120: cfgval = 0x509; break;        /* GPLL0 / 5 */
	case 150: cfgval = 0x507; break;        /* GPLL0 / 4 */
	case 171: cfgval = 0x506; break;        /* GPLL0 / 3.5 */
	case 200: cfgval = 0x505; break;        /* GPLL0 / 3 */
	default:  cfgval = mdpclk > 0x100 ? mdpclk : 0; break;
	}
	if (cfgval == 0) {
		IOLog("NativeDisplay: mdpclk: %u is not a rate in ftbl_mdp_clk_src\n", mdpclk);
		return;
	}
	if (fMmss == NULL) {
		IOMemoryDescriptor *mm = IOMemoryDescriptor::withPhysicalAddress(NATIVE_MMSS_BASE,
		    NATIVE_MMSS_SIZE, kIODirectionInOut);
		fMmssMap = mm != NULL ? mm->map(kIOMapInhibitCache) : NULL;
		OSSafeReleaseNULL(mm);
		if (fMmssMap == NULL) {
			IOLog("NativeDisplay: mdpclk: the MMSS clock registers did not map\n");
			return;
		}
		fMmss = (volatile uint8_t *)fMmssMap->getVirtualAddress();
	}
	const uint32_t branch = native_mdss_read(fMmss, NATIVE_MDSS_MDP_CBCR);
	const uint32_t before = native_mdss_read(fMmss, NATIVE_MDP_CMD_RCGR + 4);
	const uint32_t cmdBefore = native_mdss_read(fMmss, NATIVE_MDP_CMD_RCGR);
	native_mdss_write(fMmss, NATIVE_MDP_CMD_RCGR + 4, (before & ~0x71fu) + cfgval);
	native_mdss_write(fMmss, NATIVE_MDP_CMD_RCGR, (cmdBefore & ~1u) + 1u);
	bool done = false;
	for (uint32_t i = 0; i < 1000; i++) {
		if ((native_mdss_read(fMmss, NATIVE_MDP_CMD_RCGR) & 1u) == 0) {
			done = true;
			break;
		}
		IODelay(1);
	}
	IOLog("NativeDisplay: mdpclk: branch 0x%08x, cfg 0x%x -> 0x%x, cmd 0x%x, %s\n",
	    branch, before, native_mdss_read(fMmss, NATIVE_MDP_CMD_RCGR + 4), cmdBefore,
	    done ? "updated" : "UPDATE DID NOT STICK");
}
/*
 * The same write again, later, and this time proven. start() runs before anything here knows whether the MMSS
 * clock controller will take a rate change: boot 72 read back the loader's 0x50d (GPLL0/7, 85.71 MHz) after the
 * boot argument had written 0x506, and a pipe at 85.71 MHz cannot fetch 1080x1920 at 57 Hz, which is the
 * whole-screen corruption the panel shows for a few milliseconds while nothing is drawing. Two things that
 * start() did not do: turn the branch on first (CBCR bit 0, CLK_OFF in bit 1), and keep the source select from
 * the register instead of trusting the table's copy of it. Called on the first frames, when MDP is demonstrably
 * fetching, and the verdict is the read-back, not the write.
 */
bool
AppleCLCD::applyMdpClock()
{
	if (fMdpClkWant == 0) {
		fMdpClkOk = true;
		return true;
	}
	if (fMmss == NULL) {
		IOMemoryDescriptor *mm = IOMemoryDescriptor::withPhysicalAddress(NATIVE_MMSS_BASE,
		    NATIVE_MMSS_SIZE, kIODirectionInOut);
		fMmssMap = mm != NULL ? mm->map(kIOMapInhibitCache) : NULL;
		OSSafeReleaseNULL(mm);
		if (fMmssMap == NULL) {
			IOLog("NativeDisplay: mdpclk: the MMSS clock registers did not map\n");
			return false;
		}
		fMmss = (volatile uint8_t *)fMmssMap->getVirtualAddress();
	}
	const uint32_t branchBefore = native_mdss_read(fMmss, NATIVE_MDSS_MDP_CBCR);
	if ((branchBefore & 1u) == 0) {
		native_mdss_write(fMmss, NATIVE_MDSS_MDP_CBCR, branchBefore | 1u);
		for (uint32_t i = 0; i < 1000 && (native_mdss_read(fMmss, NATIVE_MDSS_MDP_CBCR) & 2u) != 0; i++) {
			IODelay(1);
		}
	}
	const uint32_t cfgBefore = native_mdss_read(fMmss, NATIVE_MDP_CMD_RCGR + 4);
	const uint32_t want = (cfgBefore & ~0x71fu) | (fMdpClkWant & 0x71fu);
	native_mdss_write(fMmss, NATIVE_MDP_CMD_RCGR + 4, want);
	native_mdss_write(fMmss, NATIVE_MDP_CMD_RCGR, native_mdss_read(fMmss, NATIVE_MDP_CMD_RCGR) | 1u);
	bool done = false;
	for (uint32_t i = 0; i < 1000; i++) {
		if ((native_mdss_read(fMmss, NATIVE_MDP_CMD_RCGR) & 1u) == 0) {
			done = true;
			break;
		}
		IODelay(1);
	}
	const uint32_t cfgAfter = native_mdss_read(fMmss, NATIVE_MDP_CMD_RCGR + 4);
	fMdpClkOk = done && ((cfgAfter & 0x71fu) == (want & 0x71fu));
	IOLog("NativeDisplay: mdpclk: branch 0x%08x -> 0x%08x, cfg 0x%x -> 0x%x (want 0x%x), %s\n",
	    branchBefore, native_mdss_read(fMmss, NATIVE_MDSS_MDP_CBCR), cfgBefore, cfgAfter, want,
	    fMdpClkOk ? "the pipe now runs at the boot argument's rate" :
	    done ? "the update went through but the divider did not change" : "UPDATE DID NOT STICK");
	return fMdpClkOk;
}
void
AppleCLCD::probeFlip()
{
	uint32_t on = 1, gl = 0;
	PE_parse_boot_argn("suzurangl", &gl, sizeof(gl));
	PE_parse_boot_argn("lumiafb_flip", &on, sizeof(on));
	fLatchUS = 20000;
	PE_parse_boot_argn("lumiafb_latch", &fLatchUS, sizeof(fLatchUS));
	/* 0 means all four: whichever of the counters moves first wins. */
	fLatchMode = 0x1F;
	PE_parse_boot_argn("lumiafb_latchmode", &fLatchMode, sizeof(fLatchMode));
	if (fLatchMode == 0) {
		fLatchMode = 0x1F;
	}
	fCpuFlip = on == 2;
	if (on == 0 || fSurface == NULL) {
		return;
	}
	/* 1: the GPU draws into the second buffer (needs suzurangl); 2: the CPU copies into it. */
	if (on != 2 && (gl != 1 || !fSurface->gpuPanel)) {
		return;
	}
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(NATIVE_MDSS_BASE, NATIVE_MDSS_SIZE, kIODirectionInOut);
	fMdssMap = md != NULL ? md->map(kIOMapInhibitCache) : NULL;
	OSSafeReleaseNULL(md);
	if (fMdssMap == NULL) {
		IOLog("NativeDisplay: flip: MDSS registers not mapped\n");
		return;
	}
	fMdss = (volatile uint8_t *)fMdssMap->getVirtualAddress();
	int found = -1;
	for (unsigned i = 0; i < sizeof(native_mdss_pipes) / sizeof(native_mdss_pipes[0]); i++) {
		uint32_t addr = native_mdss_read(fMdss, native_mdss_pipes[i].off + NATIVE_SSPP_SRC0_ADDR);
		uint32_t stride = native_mdss_read(fMdss, native_mdss_pipes[i].off + NATIVE_SSPP_SRC_YSTRIDE) & 0xffff;
		if (addr != 0) {
			uint32_t size = native_mdss_read(fMdss, native_mdss_pipes[i].off + NATIVE_SSPP_SRC_SIZE);
			uint32_t xy = native_mdss_read(fMdss, native_mdss_pipes[i].off + NATIVE_SSPP_SRC_XY);
			/* The fetch is the panel only if this reads 1080x1920 at 0,0: a smaller source
			 * (the suzuran 720-wide stream) leaves rows of the panel to whatever was last there. */
			IOLog("NativeDisplay: flip: pipe at 0x%05x reads from 0x%08x, %u a row, %ux%u at %u,%u format 0x%08x\n",
			    native_mdss_pipes[i].off, addr, stride, size & 0xffff, size >> 16, xy & 0xffff, xy >> 16,
			    native_mdss_read(fMdss, native_mdss_pipes[i].off + NATIVE_SSPP_SRC_FORMAT));
		}
		if (addr == (uint32_t)fPhys && found < 0) {
			found = (int)i;
		}
	}
	uint32_t ctl = 0;
	for (uint32_t c = 0x2000; c <= 0x2800; c += 0x200) {
		uint32_t layer = native_mdss_read(fMdss, c + NATIVE_CTL_LAYER0);
		if (layer != 0 && ctl == 0) {
			ctl = c;
		}
		if (layer != 0) {
			IOLog("NativeDisplay: flip: ctl at 0x%04x mixer 0 0x%08x\n", c, layer);
		}
	}
	if (found < 0 || ctl == 0) {
		IOLog("NativeDisplay: flip: no pipe reads the panel memory (0x%llx)%s: one buffer\n", fPhys,
		    ctl == 0 ? ", no ctl in use" : "");
		return;
	}
	fPipeOff = native_mdss_pipes[found].off;
	fFlushBits = native_mdss_pipes[found].flush;
	fCtlOff = ctl;
	/*
	 * The pipe walks the rows with its own stride while this driver lays the panel
	 * out with fRowBytes. A bootloader stride that differs shifts the image a few
	 * bytes more every row: invisible at the top, wrecked rows across the bottom.
	 */
	uint32_t pipeStride = native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_SRC_YSTRIDE) & 0xffff;
	if (pipeStride != fRowBytes) {
		IOLog("NativeDisplay: flip: pipe stride %u does not match the panel rows %u: taking %u\n",
		    pipeStride, fRowBytes, fRowBytes);
		native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SRC_YSTRIDE,
		    (native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_SRC_YSTRIDE) & 0xffff0000u) | fRowBytes);
		native_mdss_write(fMdss, fCtlOff + NATIVE_CTL_FLUSH, fFlushBits);
	} else {
		IOLog("NativeDisplay: flip: pipe stride %u matches the panel rows\n", pipeStride);
	}
	if (fScaleMode != 0) {
		pipeGeometry();
		IOLog("NativeDisplay: scale: the pipe takes the canvas %ux%u (stride %u) to %ux%u at %u,%u, "
		    "phase step %u/%u (QSEED bilinear)\n", fScaleSrcW, fScaleSrcH, fScaleStride, fScaleOutW,
		    fScaleOutH, fScaleOutX, fScaleOutY, native_phase_step(fScaleSrcW, fScaleOutW),
		    native_phase_step(fScaleSrcH, fScaleOutH));
	}
	fFlipLock = IOLockAlloc();
	if (fFlipLock == NULL) {
		return;
	}
	fPanel[0] = fSurface;
	fFront = 0;
	fFlip = true;
	if (fCpuFlip) {
		/*
		 * The second buffer goes into the same carveout as the first (LK's continuous splash, 34 MiB
		 * from 0x03400000): the pipe's DMA reads that region and nothing else allocates from it. One
		 * frame is 0x7f8000 bytes, so the next megabyte boundary leaves the first one untouched.
		 */
		if (fPhys != 0x03400000ULL) {
			IOLog("NativeDisplay: flip: panel memory at 0x%llx is not the carveout: one buffer\n", fPhys);
			fFlip = false;
			return;
		}
		fPanel[1] = native_surface_create_physical(fPhys + 0x800000ULL, fWidth, fHeight, fRowBytes,
		    NATIVE_FB_FORMAT_BGRA);
		if (fPanel[1] == NULL || fPanel[1]->kernelAddress() == 0) {
			IOLog("NativeDisplay: flip: no second buffer at 0x%llx: one buffer\n", fPhys + 0x800000ULL);
			OSSafeReleaseNULL(fPanel[1]);
			fFlip = false;
			return;
		}
		fPanel[1]->gpuPhys = (uint32_t)(fPhys + 0x800000ULL);   /* flipTo writes it to the pipe */
		IOLog("NativeDisplay: flip: second buffer surface %u at 0x%08x (carveout)\n", fPanel[1]->id,
		    fPanel[1]->gpuPhys);
	}
	IOLog("NativeDisplay: flip: pipe at 0x%05x (flush 0x%x), ctl at 0x%04x: frames are flipped to\n", fPipeOff,
	    fFlushBits, fCtlOff);
	/*
	 * What the loader left PP0 doing.  SYNC_CONFIG_VSYNC's low bits are the vsync clocks per line
	 * (vtotal * fps must divide the 19.2 MHz vsync clock: 148 for 2163 lines at 60 Hz; 216 runs the
	 * counter at 41 Hz), height is vtotal, AUTOREFRESH_CONFIG bit 31 enables the once-per-vsync
	 * re-scan.  The tear check's row window is START_POS..WRCOUNT: mdss_mdp_intf_cmd.c derives it
	 * from yres (start_pos 1920, rd_ptr_irq 1921, wrcount start_pos + 4 + 1 = 1925), and the
	 * suzuran loader left 1280/1281/1285 there, so a 2163-row panel began fetching the next frame
	 * at row 1280 and rewrote rows it had not scanned yet: the lower-half snow.  Loader v34
	 * rewrites the window; lumiafb_pppos repeats it from here without a new boot image.
	 */
	uint32_t ppEn = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_TEAR_CHECK_EN);
	uint32_t ppSync = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_VSYNC);
	uint32_t ppHeight = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_HEIGHT);
	uint32_t ppWr = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_WRCOUNT);
	uint32_t ppInit = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_VSYNC_INIT_VAL);
	uint32_t ppThresh = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_THRESH);
	uint32_t ppStart = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_START_POS);
	uint32_t ppRd = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_RD_PTR_IRQ);
	IOLog("NativeDisplay: flip: pp tear %u sync 0x%08x (%u clks/line) height %u hi 0x%x wrcount %u init %u thresh 0x%08x start %u rd %u line %u int %u auto 0x%08x, latch %u us\n",
		ppEn, ppSync, ppSync & 0xffffu, ppHeight & 0xffffu, ppHeight >> 16, ppWr, ppInit, ppThresh,
		ppStart, ppRd, native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_LINE_COUNT),
		native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_INT_COUNT_VAL) & 0xffffu,
		native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_AUTOREFRESH_CONFIG), fLatchUS);
	/*
	 * flipTo's boundary wait is built on these two counters, and whether they advance at all is
	 * hardware state we cannot read out of a register map: sample them once, here, so the boot log
	 * says whether a flip can ever see a frame boundary. INT_COUNT_VAL is what AOSP reads as the
	 * read pointer (mdss_mdp_intf_cmd.c:mdss_mdp_cmd_line_count, [init, height] with a wrap at
	 * height); LINE_COUNT is the counter earlier builds watched. 8 ms is half a frame at 60 Hz, so
	 * neither sample should straddle more than one wrap.
	 */
	{
		uint32_t spanH = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_HEIGHT) & 0xffffu;
		uint32_t spanI = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_VSYNC_INIT_VAL) & 0xffffu;
		uint32_t span = spanH > spanI ? spanH - spanI : 0x10000u;
		uint32_t lineA = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_LINE_COUNT) & 0xffffu;
		uint32_t intA = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_INT_COUNT_VAL) & 0xffffu;
		uint64_t t0 = mach_absolute_time();
		IODelay(8000);
		uint32_t lineB = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_LINE_COUNT) & 0xffffu;
		uint32_t intB = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_INT_COUNT_VAL) & 0xffffu;
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		uint32_t lineRun = lineB >= lineA ? lineB - lineA : (span - lineA) + lineB;
		uint32_t intRun = intB >= intA ? intB - intA : (span - intA) + intB;
		IOLog("NativeDisplay: flip: pp counters over %llu us: line %u->%u (+%u), int %u->%u (+%u), span %u: %s %s\n",
		    ns / 1000, lineA, lineB, lineRun, intA, intB, intRun, span,
		    lineRun != 0 ? "line runs" : "line FROZEN", intRun != 0 ? "int runs" : "int FROZEN");
	}
	/*
	 * lumiafb_pppos re-derives the row window the way mdss_mdp_cmd_tearcheck_cfg() does with yres
	 * 1920.  0: leave PP0 alone (loader v34 already wrote these); 1: start_pos only; 2: init, start,
	 * rd and wrcount; 3: also height 2163 for the internal-vsync counter.  A running tear check may
	 * take the new window on the next frame, so read back and log what stuck.
	 */
	/*
	 * lumiafbtelock: this panel is a command-mode panel that drives its TE pin
	 * (dsi-panel-sumire.dtsi sets qcom,mdss-dsi-te-using-te-pin), and for that case
	 * mdss_mdp_intf_cmd.c:mdss_mdp_cmd_tearcheck_cfg() sets BIT(20) beside BIT(19) in
	 * PP_SYNC_CONFIG_VSYNC, which makes the tear-check line counter reset on the panel's TE pulse
	 * instead of free-running off the internal 19.2 MHz source. The same parser
	 * (mdss_dsi_panel.c:mdss_panel_parse_te_params) then leaves SYNC_CONFIG_HEIGHT at its default
	 * 0xfff0, because TE - not the counter's own wrap - marks the frame. Loader v34 writes
	 * 0x00080094 and 2163. Default 0: the values can be tried from the host first with
	 * '@@ppw 0x04 0x180094' and '@@ppw 0x08 0xfff0' (tools/phone/usb-cmd.py).
	 */
	uint32_t telock = 0;
	PE_parse_boot_argn("lumiafbtelock", &telock, sizeof(telock));
	if (telock) {
		uint32_t sync = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_VSYNC);
		native_mdss_write(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_VSYNC, sync | (1u << 20));
		native_mdss_write(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_HEIGHT, 0xfff0);
		IOLog("NativeDisplay: flip: telock: sync 0x%08x -> 0x%08x, height %u -> %u\n",
			sync, native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_VSYNC),
			ppHeight & 0xffffu,
			native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_HEIGHT) & 0xffffu);
	}
	/*
	 * lumiafbmdpclk: the loader leaves MDP_CMD_RCGR at GPLL0 / 7 = 85.71 MHz, the lowest OPP in
	 * ftbl_mdp_clk_src[] (clock-mmss-8994.c). A 1080x1920 pipe that PP autorefresh re-fetches on
	 * every vsync needs 124 Mpx/s, more than an 85.71 MHz pipe can push at one pixel a clock, so
	 * the frame is still being fetched when the next vsync arrives - the rows past the fetch
	 * frontier are whatever the panel held. 171.43 MHz is GPLL0 / 3.5, the table's "LOW" corner
	 * entry, and leaves about 38% headroom. Value: the raw CFG_RCGR contents when above 0x100,
	 * otherwise the wanted rate from that table. Default 0: leave the loader's clock alone.
	 */
	uint32_t mdpclk = 0;
	PE_parse_boot_argn("lumiafbmdpclk", &mdpclk, sizeof(mdpclk));
	if (mdpclk != 0) {
		uint32_t cfgval;
		switch (mdpclk) {
		case 120: cfgval = 0x509; break;        /* GPLL0 / 5 */
		case 150: cfgval = 0x507; break;        /* GPLL0 / 4 */
		case 171: cfgval = 0x506; break;        /* GPLL0 / 3.5 */
		case 200: cfgval = 0x505; break;        /* GPLL0 / 3 */
		default:  cfgval = mdpclk > 0x100 ? mdpclk : 0; break;
		}
		fMdpClkWant = cfgval;
		fMdpClkOk = false;
		if (cfgval == 0) {
			IOLog("NativeDisplay: flip: mdpclk: %u is not a rate in ftbl_mdp_clk_src\n", mdpclk);
		} else {
			IOMemoryDescriptor *mm = IOMemoryDescriptor::withPhysicalAddress(NATIVE_MMSS_BASE,
				NATIVE_MMSS_SIZE, kIODirectionInOut);
			fMmssMap = mm != NULL ? mm->map(kIOMapInhibitCache) : NULL;
			OSSafeReleaseNULL(mm);
			if (fMmssMap == NULL) {
				IOLog("NativeDisplay: flip: mdpclk: MMSS clock registers not mapped\n");
			} else {
				fMmss = (volatile uint8_t *)fMmssMap->getVirtualAddress();
				uint32_t before = native_mdss_read(fMmss, NATIVE_MDP_CMD_RCGR + 4);
				bool done = false;
				native_mdss_write(fMmss, NATIVE_MDP_CMD_RCGR + 4, cfgval);
				native_mdss_write(fMmss, NATIVE_MDP_CMD_RCGR,
					native_mdss_read(fMmss, NATIVE_MDP_CMD_RCGR) | 1u);
				for (uint32_t i = 0; i < 1000; i++) {
					if ((native_mdss_read(fMmss, NATIVE_MDP_CMD_RCGR) & 1u) == 0) {
						done = true;
						break;
					}
					IODelay(1);
				}
				IOLog("NativeDisplay: flip: mdpclk: MDP_CMD_RCGR cfg 0x%x -> 0x%x, %s (cmd 0x%08x)\n",
					before, native_mdss_read(fMmss, NATIVE_MDP_CMD_RCGR + 4),
					done ? "updated" : "UPDATE DID NOT STICK",
					native_mdss_read(fMmss, NATIVE_MDP_CMD_RCGR));
			}
		}
	}
	uint32_t pppos = 0;
	PE_parse_boot_argn("lumiafb_pppos", &pppos, sizeof(pppos));
	if (pppos) {
		if (pppos >= 1) {
			native_mdss_write(fMdss, NATIVE_PP0_OFF + NATIVE_PP_START_POS, 1920);
		}
		if (pppos >= 2) {
			native_mdss_write(fMdss, NATIVE_PP0_OFF + NATIVE_PP_VSYNC_INIT_VAL, 1920);
			native_mdss_write(fMdss, NATIVE_PP0_OFF + NATIVE_PP_RD_PTR_IRQ, 1921);
			native_mdss_write(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_WRCOUNT, 1925);
		}
		if (pppos >= 3) {
			native_mdss_write(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_HEIGHT, 2163);
		}
		IOLog("NativeDisplay: flip: pppos=%u: wrcount %u init %u start %u rd %u height %u line %u\n", pppos,
			native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_WRCOUNT),
			native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_VSYNC_INIT_VAL),
			native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_START_POS),
			native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_RD_PTR_IRQ),
			native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_HEIGHT) & 0xffffu,
			native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_LINE_COUNT));
	}
	/*
	 * The MDP vsync clock is the 19.2 MHz XO and this panel wants 19.2 MHz / (2163 * 60) ~ 148
	 * clocks per line. Rather than trust the loader's number, sample PP0's line counter for 8 ms:
	 * lines/s * clocks/line is the real vsync clock, and vsync_clock / (2163 * 60) is the value
	 * the panel wants. lumiafb_ppfix=1 rewrites only the low 16 bits (the counter stays on its
	 * internal source), rounding to the nearest clock so 148 does not drift to 147, and logs both.
	 */
	uint32_t ppfix = 0;
	PE_parse_boot_argn("lumiafb_ppfix", &ppfix, sizeof(ppfix));
	if (ppfix) {
		uint32_t sync = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_VSYNC);
		uint32_t height = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_HEIGHT) & 0xffffu;
		uint32_t line0 = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_LINE_COUNT) & 0xffffu;
		uint64_t began = mach_absolute_time();
		/* 8 ms is half a frame at 60 Hz, so the sample spans many lines but rarely the wrap. */
		IODelay(8000);
		uint32_t line1 = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_LINE_COUNT) & 0xffffu;
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		uint32_t vclks = sync & 0xffffu;
		uint32_t lines;
		if (line1 >= line0) {
			lines = line1 - line0;
		} else if (height > line0) {
			/* The counter counts up to sync_cfg_height and wraps: a sample that straddles the
			* wrap still measured every line the panel scanned. */
			lines = (height - line0) + line1;
		} else {
			lines = 0;
		}
		uint64_t denom = ns * 2163ull * 60ull;
		uint32_t want = (vclks != 0 && lines != 0 && denom != 0)
			? (uint32_t)(((uint64_t)lines * vclks * 1000000000ull + denom / 2) / denom) : 0;
		uint32_t mhz100 = (lines != 0 && ns != 0)
			? (uint32_t)((uint64_t)lines * vclks * 100000ull / ns) : 0;
		if (want >= 32 && want <= 4095 && want != vclks) {
			native_mdss_write(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_VSYNC,
				(sync & 0xffff0000u) | want);
			IOLog("NativeDisplay: flip: ppfix %u lines in %llu us (%u.%02u MHz): %u -> %u clks/line (sync 0x%08x)\n",
				lines, ns / 1000, mhz100 / 100, mhz100 % 100, vclks, want,
				native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_VSYNC));
		} else {
			IOLog("NativeDisplay: flip: ppfix %u lines in %llu us (%u.%02u MHz): %u clks/line kept (want %u)\n",
				lines, ns / 1000, mhz100 / 100, mhz100 % 100, vclks, want);
		}
	}
}

/*
 * The panel's pipe, laid out for what this driver writes.  Without lumiafb_scale that is the panel
 * buffer at fRowBytes, 1:1, exactly what the bootloader left.  With it the source rectangle is the
 * canvas packed at fScaleStride and the pipe's own scaler (QSEED: SCALE_CONFIG + phase steps, the same
 * block for VIG and RGB pipes on this MDP, mdss_mdp_pp.c:mdss_mdp_set_scale) upscales it to the fitted
 * rectangle, so the CPU never touches the 1080x1920 output.
 *
 * The step is one destination pixel in source coordinates, 21.21 fixed point: 750 -> 1079 gives
 * 1456k, i.e. 1.44 source pixels a destination pixel, and the hardware interpolates bilinearly.
 */
void
AppleCLCD::pipeGeometry()
{
	const uint32_t srcW = fScaleMode ? fScaleSrcW : fWidth;
	const uint32_t srcH = fScaleMode ? fScaleSrcH : fHeight;
	const uint32_t stride = fScaleMode ? fScaleStride : fRowBytes;
	const uint32_t outW = fScaleMode ? fScaleOutW : fWidth;
	const uint32_t outH = fScaleMode ? fScaleOutH : fHeight;
	const uint32_t outX = fScaleMode ? fScaleOutX : 0;
	const uint32_t outY = fScaleMode ? fScaleOutY : 0;

	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SRC_SIZE, (srcH << 16) | srcW);
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SRC_IMG_SIZE, (srcH << 16) | srcW);
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SRC_XY, 0);
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_OUT_SIZE, (outH << 16) | outW);
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_OUT_XY, (outY << 16) | outX);
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SRC_YSTRIDE,
	    (native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_SRC_YSTRIDE) & 0xffff0000u) | (stride & 0xffff));
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SCALE_CONFIG, fScaleMode ? NATIVE_SCALE_BILINEAR : 0);
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SCALE_PHASE_STEP_X,
	    fScaleMode ? native_phase_step(srcW, outW) : (1u << NATIVE_PHASE_STEP_SHIFT));
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SCALE_PHASE_STEP_Y,
	    fScaleMode ? native_phase_step(srcH, outH) : (1u << NATIVE_PHASE_STEP_SHIFT));
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SCALE_INIT_PHASE_X, 0);
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SCALE_INIT_PHASE_Y, 0);
	native_mdss_write(fMdss, fCtlOff + NATIVE_CTL_FLUSH, fFlushBits);
}

/*
 * lumiafb_zero: point the panel's pipe at the client's own surface and let QSEED scale it, with nothing copied
 * in between. The surface is the frame CoreAnimation just finished; the pipe reads it for as long as it is on
 * screen, and the next swap points it at the other one, so the producer's own double buffer is the frame buffer.
 * That removes the whole per-frame copy from the CPU, which is where the 28.9 ms went (boot 80).
 *
 * SRC0_ADDR is a double-buffered register: it takes effect on the flush at the next frame boundary, so there is
 * no back buffer to protect and no reason to wait for one. The stride is the surface's, not the canvas's - the
 * window server pads its rows (3008 -> 3072), and the pipe has to walk that padding to find the next row.
 */
bool
AppleCLCD::zeroCopy(uint32_t phys, uint32_t stride)
{
	if (fMdss == NULL || fPipeOff == 0 || fCtlOff == 0 || fScaleSrcW == 0 || fScaleSrcH == 0 ||
	    fScaleOutW == 0 || fScaleOutH == 0) {
		return false;
	}
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SRC_SIZE, (fScaleSrcH << 16) | fScaleSrcW);
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SRC_IMG_SIZE, (fScaleSrcH << 16) | fScaleSrcW);
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SRC_XY, 0);
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_OUT_SIZE, (fScaleOutH << 16) | fScaleOutW);
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_OUT_XY, (fScaleOutY << 16) | fScaleOutX);
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SRC_YSTRIDE,
	    (native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_SRC_YSTRIDE) & 0xffff0000u) | (stride & 0xffffu));
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SCALE_CONFIG, NATIVE_SCALE_BILINEAR);
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SCALE_PHASE_STEP_X, native_phase_step(fScaleSrcW, fScaleOutW));
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SCALE_PHASE_STEP_Y, native_phase_step(fScaleSrcH, fScaleOutH));
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SCALE_INIT_PHASE_X, 0);
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SCALE_INIT_PHASE_Y, 0);
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SRC0_ADDR, phys);
	native_mdss_write(fMdss, fCtlOff + NATIVE_CTL_FLUSH, fFlushBits);
	if (fZeroCopies++ < 3 || (fZeroCopies % 500) == 0) {
		IOLog("NativeDisplay: zero %llu: pipe reads 0x%08x, %ux%u stride %u -> %ux%u at %u,%u\n",
		    fZeroCopies, phys, fScaleSrcW, fScaleSrcH, stride, fScaleOutW, fScaleOutH, fScaleOutX, fScaleOutY);
	}
	return true;
}

void
AppleCLCD::flipTo(int which)
{
	NativeSurface *s = fPanel[which];
	if (!fFlip || s == NULL || which == fFront) {
		return;
	}
	uint32_t old = fPanel[fFront] != NULL ? fPanel[fFront]->gpuPhys : 0;
	native_mdss_write(fMdss, fPipeOff + NATIVE_SSPP_SRC0_ADDR, s->gpuPhys);
	native_mdss_write(fMdss, fCtlOff + NATIVE_CTL_FLUSH, fFlushBits);
	/*
	 * The pipe latches SRC0_ADDR at a frame boundary: the loader left PP0's autorefresh running, one
	 * frame per vsync, so for up to a frame the pipe still scans the buffer just replaced, and
	 * writing that buffer early puts new pixels under rows the panel has not scanned yet. The only
	 * thing that matters here is knowing that a boundary has passed. Three registers can say so and which of them moves depends on
	 * the state the bootloader left PP0 in, so sample all of them instead of trusting one:
	 *
	 *   PP_INT_COUNT_VAL (0x14)  the read pointer AOSP waits on. mdss_mdp_intf_cmd.c:
	 *                            mdss_mdp_cmd_line_count() runs it over [VSYNC_INIT_VAL,
	 *                            SYNC_CONFIG_HEIGHT] and wraps it at height.
	 *   PP_LINE_COUNT    (0x2c)  the counter this file watched before v56.
	 *   CURRENT_SRC0_ADDR        the staged address aliasing the live one, and whether it was ever
	 *                            seen on the buffer being replaced.
	 *
	 * lumiafb_latchmode chooses (1 int, 2 line, 4 addr, 8 time, 0 = all). A counter ends the wait
	 * once it has run a full panel frame, 2163 lines, past where it started: that is a frame
	 * boundary whether the counter wraps at height or at 0x10000. If nothing moves the wait runs
	 * its full lumiafb_latch and the log says which registers were frozen, so a wrong guess about
	 * the hardware shows up as data instead of as a 20 ms stall nobody can see.
	 */
	if (fLatchUS != 0) {
		const uint32_t height = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_HEIGHT) & 0xffffu;
		const uint32_t init = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_VSYNC_INIT_VAL) & 0xffffu;
		const uint32_t span = height > init ? height - init : 0x10000u;
		const uint32_t frame = 2163;    /* the panel's vtotal, in counter units per frame */
		const uint32_t line0 = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_LINE_COUNT) & 0xffffu;
		const uint32_t int0 = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_INT_COUNT_VAL) & 0xffffu;
		uint64_t began = mach_absolute_time();
		bool sawOld = false, leftWindow = false;
		uint32_t broke = 0;
		for (uint32_t waited = 0; waited < fLatchUS && broke == 0; waited += 50) {
			const uint32_t cur = native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_CURRENT_SRC0_ADDR);
			const uint32_t line = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_LINE_COUNT) & 0xffffu;
			const uint32_t intc = native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_INT_COUNT_VAL) & 0xffffu;
			/*
			 * 16-bit modular differences. The counters are 16 bit and wrap wherever the bootloader
			 * left them (at vtotal, or at 0xfff0 with the TE default), so a difference that ignores
			 * the wrap point is the only one right for all of them. v56 scaled it by
			 * SYNC_CONFIG_HEIGHT - VSYNC_INIT_VAL instead, which reports a wrap as some 63000 lines
			 * and ends the wait on the first sample past it - a flip that never waited at all.
			 */
			const uint32_t lineRun = (uint32_t)(uint16_t)(line - line0);
			const uint32_t intRun = (uint32_t)(uint16_t)(intc - int0);
			/*
			 * The other reading of "a boundary passed": the counter came back to its own start
			 * value. TE resets it there when the tear check is locked to the panel's TE pin, and a
			 * free-running counter passes it once a frame, so this holds without knowing the wrap
			 * point. It has to leave the window first, or a frozen counter would end every wait.
			 */
			const int32_t near = (int32_t)(int16_t)(intc - init);
			if (old != 0 && cur == old) {
				sawOld = true;
			}
			if ((fLatchMode & 0x10) != 0 && leftWindow && near >= -24 && near <= 24) {
				broke = 0x10;
			} else if ((fLatchMode & 2) && lineRun >= frame) {
				broke = 2;
			} else if ((fLatchMode & 1) && intRun >= frame) {
				broke = 1;
			} else if ((fLatchMode & 4) && sawOld && cur == s->gpuPhys) {
				broke = 4;
			}
			if (near < -96 || near > 96) {
				leftWindow = true;
			}
			IODelay(50);
		}
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		if (broke == 0) {
			fLatchTimeouts++;
			if (fLatchMode & 8) {
				broke = 8;      /* the wait itself was the boundary */
			}
		}
		fLatchWaits++;
		fLatchBreak = broke;
		if (fLatchWaits <= 8 || (fLatchWaits % 512) == 0 || fLatchTimeouts <= 4) {
			IOLog("NativeDisplay: flip %llu: %s after %llu us (int %u->%u, line %u->%u, span %u, mode 0x%x)\n",
			    fLatchWaits,
			    broke == 1 ? "int crossed a frame" : broke == 2 ? "line crossed a frame" :
			    broke == 4 ? "address followed the pipe" : broke == 8 ? "waited a frame blindly" :
			    broke == 0x10 ? "int came back to its start" :
			    "NOTHING MOVED",
			    ns / 1000,
			    int0, native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_INT_COUNT_VAL) & 0xffffu,
			    line0, native_mdss_read(fMdss, NATIVE_PP0_OFF + NATIVE_PP_LINE_COUNT) & 0xffffu,
			    span, fLatchMode);
		}
	}
	fFront = which;
	if (++fFlips <= 3 || fFlips % 1000 == 0) {
		IOLog("NativeDisplay: flip %llu: surface %u (0x%08x)\n", fFlips, s->id, s->gpuPhys);
	}
}

uint32_t
AppleCLCD::panelBack()
{
	if (!fFlip) {
		return fSurface != NULL ? fSurface->id : 0;
	}
	IOLockLock(fFlipLock);
	if (fPanel[1] == NULL && fCpuFlip) {
		IOLog("NativeDisplay: flip: the carveout buffer is missing: one buffer\n");
		fFlip = false;
		IOLockUnlock(fFlipLock);
		return fSurface->id;
	}
	if (fPanel[1] == NULL) {
		fPanel[1] = native_surface_create_gpu_panel(fWidth, fHeight, fRowBytes, NATIVE_FB_FORMAT_BGRA);
		if (fPanel[1] == NULL) {
			IOLog("NativeDisplay: flip: no second buffer in the GPU's pool: one buffer\n");
			fFlip = false;
			IOLockUnlock(fFlipLock);
			return fSurface->id;
		}
		IOLog("NativeDisplay: flip: second buffer surface %u at 0x%08x\n", fPanel[1]->id, fPanel[1]->gpuPhys);
	}
	uint32_t id = fPanel[1 - fFront]->id;
	IOLockUnlock(fFlipLock);
	return id;
}

void
AppleCLCD::panelReady(uint32_t id, uint32_t screen)
{
	if (!fFlip) {
		return;
	}
	IOLockLock(fFlipLock);
	if (fPanel[1] != NULL && fPanel[1 - fFront]->id == id) {
		fBackFor = screen;
		fBackReady = true;
	}
	IOLockUnlock(fFlipLock);
}

extern "C" uint32_t
native_display_panel_back(void)
{
	return gNativeCLCD != NULL ? gNativeCLCD->panelBack() : 0;
}

extern "C" void
native_display_panel_ready(uint32_t id, uint32_t screen)
{
	if (gNativeCLCD != NULL) {
		gNativeCLCD->panelReady(id, screen);
	}
}

/*
 * Where the presented canvas lands in the framebuffer, for the touch screen
 * (NativeHID): framebuffer size, the canvas rectangle in it, canvas size.
 * False until AppleCLCD has started.
 */
extern "C" bool
native_display_geometry(uint32_t *fbW, uint32_t *fbH, int32_t *x, int32_t *y, uint32_t *w, uint32_t *h,
    uint32_t *canvasW, uint32_t *canvasH)
{
	AppleCLCD *fb = gNativeCLCD;
	if (fb == NULL) {
		return false;
	}
	*fbW = fb->fWidth;
	*fbH = fb->fHeight;
	*canvasW = fb->fLogicalW;
	*canvasH = fb->fLogicalH;
	if (fb->fFit) {
		*x = (int32_t)fb->fFitX;
		*y = (int32_t)fb->fFitY;
		*w = fb->fFitW;
		*h = fb->fFitH;
	} else {
		*x = -fb->fOffX;
		*y = -fb->fOffY;
		*w = fb->fLogicalW;
		*h = fb->fLogicalH;
	}
	return true;
}

void
AppleCLCD::vsyncFired(OSObject *owner, IOTimerEventSource *sender)
{
	AppleCLCD *fb = (AppleCLCD *)owner;
	uint64_t now = mach_absolute_time();
	uint64_t count = ++fb->fVsyncCount;
	/*
	 * Re-arm before the frame copy. setTimeoutUS counts from now, so re-arming after a copy that
	 * took 50-110 ms made the period 83-143 ms (7-12 fps) instead of the 33 ms asked for; the
	 * copy now only delays the work, not the clock.
	 */
	sender->setTimeoutUS(fb->fVsyncUS);
	uint64_t values[6] = {
		(uint32_t)count, (uint32_t)(count >> 32),
		(uint32_t)now, (uint32_t)(now >> 32),
		0, 0,
	};

	IOLockLock(fb->fLock);
	for (unsigned int i = 0; i < fb->fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *client =
		    (IOMobileFramebufferUserClient *)fb->fClients->getObject(i);
		client->notify(NATIVE_FB_NOTIFY_VSYNC, values, 6);
	}
	if (fb->fPowerOff) {
		/* Fade out: halve every channel each vsync, then black, then idle. */
		uint32_t step = fb->fFadeStep;
		if (step <= 6) {
			fb->fFadeStep = step + 1;
		}
		IOLockUnlock(fb->fLock);
		if (step <= 6) {
			for (uint32_t y = 0; y < fb->fHeight; y++) {
				volatile uint32_t *row = (volatile uint32_t *)(fb->fPixels + (uint64_t)y * fb->fRowBytes);
				for (uint32_t x = 0; x < fb->fWidth; x++) {
					row[x] = step < 6 ? (row[x] >> 1) & 0x7f7f7f7f : 0;
				}
			}
		}
		return;
	}
	bool flush = fb->fDirty && (count % fb->fFlushTicks) == 0;
	uint8_t *rec = NULL;
	if (flush) {
		rec = (uint8_t *)IOMallocData(NATIVE_FB_SWAP_REC_SIZE);
		if (rec != NULL) {
			memcpy(rec, fb->fPending, NATIVE_FB_SWAP_REC_SIZE);
			fb->fDirty = false;
		}
	}
	IOLockUnlock(fb->fLock);
	if (rec != NULL) {
		IOLockLock(fb->fPresentLock);
		fb->present(rec);
		IOLockUnlock(fb->fPresentLock);
		IOFreeData(rec, NATIVE_FB_SWAP_REC_SIZE);
	}
}

void
AppleCLCD::addClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	fClients->setObject(client);
	IOLockUnlock(fLock);
}

void
AppleCLCD::removeClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	unsigned int i = fClients->getNextIndexOfObject(client, 0);
	if (i != (unsigned int)-1) {
		fClients->removeObject(i);
	}
	IOLockUnlock(fLock);
}

static uint32_t
get32(const uint8_t *p, uint32_t off)
{
	uint32_t v;
	memcpy(&v, p + off, 4);
	return v;
}

static uint32_t native_fb_swaps_logged;
static uint64_t native_fb_swap_count;

/* Copy each enabled layer's surface into the panel memory (1:1, or scaled when fitted). */
/*
 * A swap only records the frame: copying 10 MB into the panel on every
 * swap (backboardd presents at 60 Hz) took the whole CPU. The vsync timer
 * shows the latest frame every fFlushTicks ticks (boot-arg lumiafb_hz,
 * default 10 Hz).
 */
void
AppleCLCD::swap(const uint8_t *rec)
{
	/*
	 * The page flip, here and not at eagl's word: eagl puts a frame on the buffer not shown whenever
	 * CoreAnimation flushes, also partway through a frame (boot 67: frames seen with half their layers),
	 * and only a swap says the frame is whole. The buffer is shown if it holds the surface swapped to.
	 */
	if (fFlip && !fZeroMode) {
		IOLockLock(fFlipLock);
		for (uint32_t layer = 0; layer < NATIVE_FB_LAYERS && fBackReady; layer++) {
			if (get32(rec, 0x54 + 4 * layer) == fBackFor) {
				fBackReady = false;
				flipTo(1 - fFront);
			}
		}
		IOLockUnlock(fFlipLock);
	}
	if (fSyncPresent) {
		/*
		 * Present here, before backboardd draws the next frame into the same surface. The copy
		 * used to wait for the next vsync tick, up to 33 ms, and backboardd was by then partway
		 * through the next frame: sampling that surface showed the old frame above the draw
		 * frontier and half-drawn or garbage rows below it - the flicker along the lower screen.
		 */
		IOLockLock(fPresentLock);
		if (fFlip && fCpuFlip && !fZeroMode && fPanel[1] != NULL) {
			/* Copy into the buffer the pipe is not scanning, then point the pipe at it. */
			int back = 1 - fFront;
			fDrawPixels = fPanel[back]->kernelAddress();
			if (!fBufCleared[back]) {
				bzero((void *)fDrawPixels, (size_t)fRowBytes * fHeight);
				fBufCleared[back] = true;
			}
			present(rec);
			IOLockLock(fFlipLock);
			flipTo(back);
			IOLockUnlock(fFlipLock);
		} else {
			present(rec);
		}
		IOLockUnlock(fPresentLock);
		return;
	}
	IOLockLock(fLock);
	memcpy(fPending, rec, NATIVE_FB_SWAP_REC_SIZE);
	fDirty = true;
	IOLockUnlock(fLock);
	if ((++native_fb_swap_count % 1000) == 0) {
		IOLog("NativeDisplay: %llu swaps\n", native_fb_swap_count);
	}
}

/*
 * Every distinct surface layout the window server presents, once: the screen ('BGRA' 750x1334), the wallpaper
 * and whatever CoreAnimation makes for an app are not the same thing, and a format this driver copies as if it
 * were 4-byte BGRA when it is not shows up as wrong colours on that surface alone. One line a layout, so the
 * log answers 'which surfaces does this boot present, and how are they laid out' without a register dump.
 */
static uint32_t native_fb_layouts[8];
static unsigned native_fb_layout_count;

static void
logSurfaceOnce(NativeSurface *s)
{
	if (s == NULL) {
		return;
	}
	uint32_t key = s->pixelFormat ^ (s->width << 20) ^ (s->height << 4) ^ (s->bytesPerRow << 8) ^ s->planeCount;
	for (unsigned i = 0; i < native_fb_layout_count; i++) {
		if (native_fb_layouts[i] == key) {
			return;
		}
	}
	if (native_fb_layout_count < sizeof(native_fb_layouts) / sizeof(native_fb_layouts[0])) {
		native_fb_layouts[native_fb_layout_count++] = key;
	}
	IOLog("NativeDisplay: layout '%c%c%c%c' %ux%u bpr %u bpe %u planes %u offset %u gpu %u\n",
	    s->pixelFormat >> 24, (s->pixelFormat >> 16) & 0xff, (s->pixelFormat >> 8) & 0xff, s->pixelFormat & 0xff,
	    s->width, s->height, s->bytesPerRow, s->bytesPerElement, s->planeCount, s->offset, s->gpuPhys ? 1 : 0);
}

/*
 * One read of the surface through both mappings, once: the copy's cost is the pixels coming out of the client's
 * memory, and whether the cached alias NativeSurface::readAddress() makes is really cached is a property of this
 * pmap, not of the request. 1 MiB from each, in 16-byte steps, says it in microseconds instead of in a boot and
 * a look at the screen.
 */
static void
benchSurface(NativeSurface *s)
{
	size_t bytes = 1u << 20;
	if (s == NULL || s->allocSize < bytes) {
		return;
	}
	uintptr_t wc = s->kernelAddress();
	uintptr_t cached = s->readAddress();
	if (wc == 0 || cached == 0) {
		IOLog("NativeDisplay: read bench: no mapping (write-combined 0x%lx, cached 0x%lx)\n", wc, cached);
		return;
	}
	uint64_t began = mach_absolute_time();
	uint32_t sum = 0;
	for (size_t i = 0; i < bytes; i += 16) {
		sum += *(volatile const uint32_t *)(wc + i);
	}
	uint64_t nsWC = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - began, &nsWC);
	began = mach_absolute_time();
	uint32_t sum2 = 0;
	for (size_t i = 0; i < bytes; i += 16) {
		sum2 += *(volatile const uint32_t *)(cached + i);
	}
	uint64_t nsCached = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - began, &nsCached);
	IOLog("NativeDisplay: read bench %u KiB: write-combined %llu us (%llu MB/s), cached %llu us (%llu MB/s)%s\n",
	    (unsigned)(bytes >> 10), nsWC / 1000,
	    nsWC ? (uint64_t)bytes * 1000 / nsWC : 0, nsCached / 1000,
	    nsCached ? (uint64_t)bytes * 1000 / nsCached : 0,
	    (sum ^ sum2) == 0 ? "" : " (the two reads differ: the producer was writing)");
}

void
AppleCLCD::present(const uint8_t *rec)
{
	uint32_t mask = get32(rec, 0x104);

	/*
	 * What the pipe the bootloader left us is pointed at, on the first frame presented: the register dump at
	 * boot goes to a console this log starts after, and whether the flip path is live at all is the first
	 * thing to know when a frame tears.
	 */
	/*
	 * The clock write start() does may land before the MMSS clock controller will take one (boot 72 left the
	 * loader's 85.71 MHz in place after the argument had written 171). Now MDP is demonstrably fetching, so the
	 * same write means something; five frames is enough to tell, and the read-back says which happened.
	 */
	if (!fMdpClkOk) {
		static unsigned clockTries;
		if (clockTries < 5) {
			clockTries++;
			applyMdpClock();
		}
	}
	static bool pipeLogged;
	if (!pipeLogged) {
		pipeLogged = true;
		IOLog("NativeDisplay: present: flip %u cpu-flip %u pipe 0x%05x ctl 0x%04x front %u fit %u scale %u sync %u\n",
		    fFlip, fCpuFlip, fPipeOff, fCtlOff, fFront, fFit, fScaleMode, fSyncPresent);
		if (fMdss != NULL && fPipeOff != 0) {
			uint32_t format = native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_SRC_FORMAT);
			IOLog("NativeDisplay: present: pipe format 0x%08x (fmt %u unpack %u), stride %u, src %ux%u at %u,%u, "
			    "out %ux%u at %u,%u, addr 0x%08x current 0x%08x\n",
			    format, format & 0xf, (format >> 13) & 0x3,
			    native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_SRC_YSTRIDE) & 0xffff,
			    native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_SRC_SIZE) & 0xffff,
			    native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_SRC_SIZE) >> 16,
			    native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_SRC_XY) & 0xffff,
			    native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_SRC_XY) >> 16,
			    native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_OUT_SIZE) & 0xffff,
			    native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_OUT_SIZE) >> 16,
			    native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_OUT_XY) & 0xffff,
			    native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_OUT_XY) >> 16,
			    native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_SRC0_ADDR),
			    native_mdss_read(fMdss, fPipeOff + NATIVE_SSPP_CURRENT_SRC0_ADDR));
		}
	}

	if (fScaleMode != 0) {
		/* The pipe was programmed for exactly one layer holding the whole canvas: count them. */
		uint32_t shown = 0;
		for (uint32_t layer = 0; layer < NATIVE_FB_LAYERS; layer++) {
			uint32_t id = get32(rec, 0x54 + 4 * layer);
			if ((mask & (1u << layer)) != 0 && id != 0 && (fSurface == NULL || id != fSurface->id)) {
				shown++;
			}
		}
		fScaleFrame = shown == 1;
	}

	if (!fConsolePaused) {
		int keep = 0;
		fConsolePaused = true;
		if (!PE_parse_boot_argn("lumiafb_console", &keep, sizeof(keep)) || keep == 0) {
			/* Not PE_initialize_console(kPEDisableScreen): its console switch
			 * writes the read-only-late cons_ops_index and panics. */
			native_console_muted = 1;
			/* The centred canvas never paints the bands around it: clear the
			 * console text out of them once. */
			for (uint32_t y = 0; y < fHeight; y++) {
				bzero((void *)(fDrawPixels + (uint64_t)y * fRowBytes), (size_t)fWidth * 4);
			}
		}
	}

	bool clearBars = false;
	for (uint32_t layer = 0; layer < NATIVE_FB_LAYERS; layer++) {
		uint32_t id = get32(rec, 0x54 + 4 * layer);
		const uint8_t *a = rec + 0x64 + 16 * layer;
		const uint8_t *b = rec + 0xc4 + 16 * layer;
		int32_t sx = (int32_t)get32(a, 0), sy = (int32_t)get32(a, 4);
		int32_t dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
		int32_t w = (int32_t)get32(b, 8), h = (int32_t)get32(b, 12);

		if (!(mask & (1u << layer)) || id == 0) {
			continue;
		}
		NativeSurface *s = native_surface_copy(id);
		logSurfaceOnce(s);
		static bool benched;
		if (!benched && s != NULL) {
			benched = true;
			benchSurface(s);
		}
		if (native_fb_swaps_logged < 16) {
			native_fb_swaps_logged++;
			IOLog("NativeDisplay: swap %u layer %u surface %u %ux%u fmt 0x%x bpr %u a %d,%d %ux%u b %d,%d %dx%d\n",
			    get32(rec, 0x50), layer, id, s ? s->width : 0, s ? s->height : 0,
			    s ? s->pixelFormat : 0, s ? s->bytesPerRow : 0, sx, sy, get32(a, 8),
			    get32(a, 12), dx, dy, w, h);
		}
		if (s == NULL || s == fSurface) {
			OSSafeReleaseNULL(s);
			continue;
		}
		if (s->gpuPool && native_surface_gpu_presents) {
			/* the GPU has scaled this frame onto the panel itself (eagl): nothing to copy */
			s->release();
			continue;
		}
		if (fFlip && !fCpuFlip && fFront != 0) {
			IOLockLock(fFlipLock);
			fBackReady = false;
			flipTo(0);      /* a frame the CPU copies goes to the bootloader's panel memory: show that */
			IOLockUnlock(fFlipLock);
		}
		uintptr_t src = s->readAddress();
		uint32_t bpe = s->bytesPerElement ? s->bytesPerElement : 4;
		/*
		 * A surface with planes ('b3a8', what CoreAnimation's OpenGL ES renderer draws the screen
		 * into on this identity): the pixels are plane 0, four bytes each, at its own offset
		 * (the other plane is the compression's bookkeeping, which nothing here writes).
		 */
		if (src != 0 && s->planeCount > 0) {
			src += s->planes[0].offset;
			bpe = s->planes[0].bytesPerElement;
		}
		if (w <= 0 || h <= 0) {
			w = (int32_t)s->width;
			h = (int32_t)s->height;
		}
		if (sx < 0 || sy < 0) {
			sx = sy = 0;
		}
		if (dx < 0 || dy < 0) {
			dx = dy = 0;
		}
		/*
		 * lumiafb_zero: the pipe fetches the frame out of the client's own surface and scales it itself, so not
		 * one byte of it is copied. Two things have to hold - the layer is the canvas (full screen at 0,0, at
		 * least canvas-sized, rows at least canvas-wide) and the surface is one physical run the MDP can walk.
		 * When either fails the copy below runs instead, and the log says which one, once.
		 */
		if (fZeroMode && fFlip && fScaleSrcW != 0 && bpe == 4 && sx == 0 && sy == 0 &&
		    w >= (int32_t)fScaleSrcW && h >= (int32_t)fScaleSrcH &&
		    s->width >= fScaleSrcW && s->height >= fScaleSrcH && s->bytesPerRow >= fScaleStride) {
			uint32_t phys = 0;
			uint64_t run = 0;
			const uint64_t need = (uint64_t)s->offset + (uint64_t)s->bytesPerRow * fScaleSrcH;
			if (s->physicalRun(&phys, &run) && run >= need) {
				if (zeroCopy(phys + s->offset, s->bytesPerRow)) {
					s->release();
					continue;
				}
			} else {
				static bool saidZero;
				if (!saidZero) {
					saidZero = true;
					IOLog("NativeDisplay: zero: surface %u is not one physical run (%llu of %llu bytes needed): copying\n",
					    s->id, run, need);
				}
			}
		}		if (fFit) {
			if (bpe == 4) {
				presentFitted(s, src, sx, sy, dx, dy, w, h);
			}
			s->release();
			clearBars = true;
			continue;
		}
		/* Logical (presented) display coordinates -> panel coordinates. */
		dx -= fOffX;
		dy -= fOffY;
		if (dx < 0) {
			sx -= dx;
			w += dx;
			dx = 0;
		}
		if (dy < 0) {
			sy -= dy;
			h += dy;
			dy = 0;
		}
		if (w > (int32_t)s->width - sx) {
			w = (int32_t)s->width - sx;
		}
		if (h > (int32_t)s->height - sy) {
			h = (int32_t)s->height - sy;
		}
		if (w > (int32_t)fWidth - dx) {
			w = (int32_t)fWidth - dx;
		}
		if (h > (int32_t)fHeight - dy) {
			h = (int32_t)fHeight - dy;
		}
		uint64_t last = (uint64_t)s->offset + (uint64_t)(sy + h - 1) * s->bytesPerRow +
		    (uint64_t)(sx + w) * 4;
		if (w <= 0 || h <= 0 || s->elementWidth != 1 || s->elementHeight != 1 ||
		    s->memory == NULL || last > s->memory->getLength()) {
			src = 0;
		}
		if (src != 0 && bpe == 4) {
			for (int32_t y = 0; y < h; y++) {
				memcpy((void *)(fDrawPixels + (uint64_t)(dy + y) * fRowBytes + (uint64_t)dx * 4),
				    (const void *)(src + s->offset + (uint64_t)(sy + y) * s->bytesPerRow + (uint64_t)sx * 4),
				    (size_t)w * 4);
			}
		}
		s->release();
	}
	/*
	 * The bars around the fitted canvas belong to no layer: clear them on every presented frame, so
	 * kernel console text written there (other CPUs, the time before the first frame) never lingers.
	 */
	if (clearBars && fScaleMode == 0) {
		for (uint32_t y = 0; y < fHeight; y++) {
			uint8_t *row = (uint8_t *)(fDrawPixels + (uint64_t)y * fRowBytes);
			if (y < fFitY || y >= fFitY + fFitH) {
				bzero(row, (size_t)fWidth * 4);
				continue;
			}
			bzero(row, (size_t)fFitX * 4);
			bzero(row + (uint64_t)(fFitX + fFitW) * 4, (size_t)(fWidth - fFitX - fFitW) * 4);
		}
	}
}

/*
 * Nearest-neighbour scale of one layer (logical rectangle dx,dy,w,h, read
 * 1:1 from the surface at sx,sy) into the fitted canvas rectangle: every
 * framebuffer pixel of the rectangle takes the canvas pixel it covers.
 */
void
AppleCLCD::presentFitted(NativeSurface *s, uintptr_t src, int32_t sx, int32_t sy, int32_t dx, int32_t dy,
    int32_t w, int32_t h)
{
	/*
	 * lumiafb_scale=1: lay the canvas out 1:1, packed, and let the panel's pipe upscale it (pipeGeometry).
	 * 4.0 MB of write-combined stores a frame instead of the 8.3 MB the fitted scale below writes, and
	 * no per-column picking. A frame that is not one full-canvas layer is left on screen rather than
	 * mixed into the packed layout, which the pipe could only read as garbage.
	 */
	if (fScaleMode != 0) {
		/*
		 * The copy below reads fScaleStride bytes from every surface row, so the surface itself
		 * has to be at least the canvas: w/h are the layer's rectangle in the presented frame and
		 * say nothing about how the surface is laid out. A surface narrower than the canvas would
		 * have its rows read past into the next one (a sheared image, and the last row past the end
		 * of the buffer); a bytesPerRow below fScaleStride does the same.
		 */
		if (!fScaleFrame || sx != 0 || sy != 0 || w < (int32_t)fScaleSrcW || h < (int32_t)fScaleSrcH ||
		    (int32_t)s->width < (int32_t)fScaleSrcW || (int32_t)s->height < (int32_t)fScaleSrcH ||
		    s->bytesPerRow < fScaleStride ||
		    (s->bytesPerElement != 0 && s->bytesPerElement != 4) || s->elementWidth != 1 ||
		    s->elementHeight != 1 || s->memory == NULL || src == 0 ||
		    (uint64_t)s->offset + (uint64_t)fScaleSrcH * s->bytesPerRow > s->memory->getLength()) {
			fScaleSkipped++;
			return;
		}
		uint64_t began = mach_absolute_time();
		uint8_t *dst = (uint8_t *)fDrawPixels;
		for (uint32_t y = 0; y < fScaleSrcH; y++) {
			memcpy(dst + (uint64_t)y * fScaleStride,
			    (const void *)(src + s->offset + (uint64_t)y * s->bytesPerRow), (size_t)fScaleStride);
		}
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		fScaleSpent += ns;
		if (++fScaleCopies <= 3 || (fScaleCopies % 300) == 0) {
			IOLog("NativeDisplay: %llu canvas copies, %llu us each (the pipe scales; %llu frames left out)\n",
			    fScaleCopies, fScaleSpent / 1000 / fScaleCopies, fScaleSkipped);
		}
		return;
	}
	static int32_t cols[4096];      /* surface column per framebuffer column, -1 = not this layer */
	static uint32_t row[4096];      /* one surface row, read whole */
	static uint32_t outrow[4096];   /* one framebuffer row, assembled in cached memory */

	if (w > (int32_t)s->width - sx) {
		w = (int32_t)s->width - sx;
	}
	if (h > (int32_t)s->height - sy) {
		h = (int32_t)s->height - sy;
	}
	if (src == 0 || w <= 0 || h <= 0 || w > 4096 || s->elementWidth != 1 || s->elementHeight != 1 ||
	    s->memory == NULL ||
	    (uint64_t)s->offset + (uint64_t)(sy + h - 1) * s->bytesPerRow + (uint64_t)(sx + w) * 4 >
	    s->memory->getLength()) {
		return;
	}
	for (uint32_t px = 0; px < fFitW; px++) {
		int32_t lx = (int32_t)(((uint64_t)px * fLogicalW) / fFitW);
		cols[px] = (lx >= dx && lx < dx + w) ? sx + (lx - dx) : -1;
	}
	/*
	 * The layer covers one contiguous span of the canvas row. Assemble that span in `outrow`, in
	 * cached memory, and copy it to the panel in one go: the panel is write-combined, so a store a
	 * pixel at a time (1079 branches and four-byte stores a row) was the cost of every frame.
	 */
	uint32_t px0 = (uint32_t)(((uint64_t)dx * fFitW + fLogicalW - 1) / fLogicalW);
	uint32_t px1 = (uint32_t)(((uint64_t)(dx + w) * fFitW + fLogicalW - 1) / fLogicalW);
	if (px0 > fFitW) {
		px0 = fFitW;
	}
	if (px1 > fFitW) {
		px1 = fFitW;
	}
	if (px1 <= px0) {
		return;
	}
	uint32_t span = px1 - px0;
	/*
	 * A row of the surface is read whole into `row` first, then picked from: a surface in the GPU's
	 * memory (write-combined, not cached: the window server's screen with zero copy, boot 57) read a
	 * pixel at a time made every frame's copy slow; read in one go it streams. A row the vertical
	 * scale repeats (1920 of 1334 here) is picked once and copied again.
	 */
	int32_t read = -1, built = -1;
	uint64_t began = mach_absolute_time();
	for (uint32_t py = 0; py < fFitH; py++) {
		int32_t ly = (int32_t)(((uint64_t)py * fLogicalH) / fFitH);
		if (ly < dy || ly >= dy + h) {
			continue;
		}
		if (ly != built) {
			if (ly != read) {
				memcpy(row, (const void *)(src + s->offset + (uint64_t)(sy + (ly - dy)) * s->bytesPerRow + (uint64_t)sx * 4),
				    (size_t)w * 4);
				read = ly;
			}
			for (uint32_t px = px0; px < px1; px++) {
				outrow[px] = row[cols[px] - sx];
			}
			built = ly;
		}
		memcpy((void *)(fDrawPixels + (uint64_t)(fFitY + py) * fRowBytes + (uint64_t)(fFitX + px0) * 4),
		    outrow + px0, (size_t)span * 4);
	}
	/* how long the copies take: a line for every 300 */
	static uint64_t spent, count, longest;
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
	spent += ns;
	longest = ns > longest ? ns : longest;
	if (++count % 300 == 0 || count <= 3) {
		IOLog("NativeDisplay: %llu fitted copies, %llu us each, longest %llu us (surface %u%s)\n", count,
		    spent / 1000 / count, longest / 1000, s->id, s->gpuPhys ? ", in the GPU's memory" : "");
	}
}

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService *provider)
{
	fFB = OSDynamicCast(AppleCLCD, provider);
	if (fFB == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fFB->addClient(this);
	return true;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fFB != NULL) {
		fFB->removeClient(this);
		IOLockLock(fFB->fLock);
		mach_port_t old = fPort;
		fPort = MACH_PORT_NULL;
		IOLockUnlock(fFB->fLock);
		if (old != MACH_PORT_NULL) {
			releaseNotificationPort(old);
		}
	}
	terminate();
	return kIOReturnSuccess;
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, __unused UInt32 type,
    __unused io_user_reference_t refCon)
{
	mach_port_t old;
	IOLockLock(fFB->fLock);
	old = fPort;
	fPort = port;
	IOLockUnlock(fFB->fLock);
	if (old != MACH_PORT_NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

/* Called with the framebuffer lock held. */
void
IOMobileFramebufferUserClient::notify(uint32_t type, const uint64_t *values, uint32_t count)
{
	OSAsyncReference64 ref;

	if (type >= NATIVE_FB_NOTIFY_TYPES || fFunc[type] == 0 || fPort == MACH_PORT_NULL) {
		return;
	}
	bzero(ref, sizeof(ref));
	setAsyncReference64(ref, fPort, (mach_vm_address_t)fFunc[type], fRefcon[type], fTask);
	sendAsyncResult64WithOptions(ref, kIOReturnSuccess, (io_user_reference_t *)values, count,
	    kIOUserNotifyOptionCanDrop);
}

static uint64_t native_fb_logged;        /* selectors already logged (< 64) */

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	IOReturn ret = kIOReturnSuccess;
	uint64_t out[2] = { 0, 0 };
	uint32_t outCount = 0;

	switch (selector) {
	case kNativeFBGetLayerDefaultSurface:
		out[0] = native_surface_port_in_task(fFB->fSurface, fTask);
		outCount = 1;
		break;
	case kNativeFBSwapBegin:
		IOLockLock(fFB->fLock);
		out[0] = ++fFB->fSwapID;
		IOLockUnlock(fFB->fLock);
		outCount = 1;
		break;
	case kNativeFBSwapEnd: {
		uint8_t rec[NATIVE_FB_SWAP_REC_SIZE];
		if (args->structureInputDescriptor != NULL ||
		    args->structureInputSize < NATIVE_FB_SWAP_REC_SIZE) {
			ret = kIOReturnBadArgument;
			break;
		}
		memcpy(rec, args->structureInput, sizeof(rec));
		fFB->swap(rec);
		break;
	}
	case kNativeFBGetID:
		out[0] = 0;
		outCount = 1;
		break;
	case kNativeFBGetDisplaySize:
		out[0] = fFB->fLogicalW;
		out[1] = fFB->fLogicalH;
		outCount = 2;
		break;
	case kNativeFBIsMainDisplay:
		out[0] = 1;
		outCount = 1;
		break;
	case kNativeFBGetDotPitch:
		out[0] = NATIVE_FB_DOT_PITCH * fFB->fLogicalW / NATIVE_FB_LOGICAL_W;   /* same physical size */
		outCount = 1;
		break;
	case kNativeFBNotifications:
		if (args->scalarInputCount >= 3 && args->scalarInput[2] < NATIVE_FB_NOTIFY_TYPES) {
			uint32_t type = (uint32_t)args->scalarInput[2];
			IOLockLock(fFB->fLock);
			fFunc[type] = args->scalarInput[0];
			fRefcon[type] = args->scalarInput[1];
			IOLockUnlock(fFB->fLock);
			char name[32];
			proc_selfname(name, sizeof(name));
			IOLog("NativeDisplay: %s notifications type %u %s\n", name, type,
			    args->scalarInput[0] ? "on" : "off");
		}
		break;
	case kNativeFBRequestPowerChange:
		if (args->scalarInputCount >= 1) {
			bool off = args->scalarInput[0] == 0;
			/* lumiafb_stayon=1: keep showing the last frame through display-off requests,
			 * while nothing can wake the display again (no buttons, touch or power source). */
			char who[32];
			proc_selfname(who, sizeof(who));
			uint32_t stayOn = 0;
			if (off && PE_parse_boot_argn("lumiafb_stayon", &stayOn, sizeof(stayOn)) && stayOn) {
				fFB->fOffRequested = true;
				IOLog("NativeDisplay: %s display off ignored (lumiafb_stayon)\n", who);
				break;
			}
			if (!off) {
				fFB->fOffRequested = false;
			}
			IOLockLock(fFB->fLock);
			if (off != fFB->fPowerOff) {
				fFB->fPowerOff = off;
				fFB->fFadeStep = 0;
				fFB->fDirty = true;     /* on: redraw the latest frame */
			}
			IOLockUnlock(fFB->fLock);
			IOLog("NativeDisplay: %s display %s\n", who, off ? "off" : "on");
		}
		break;
	case kNativeFBSwapWait:
	default:
		break;
	}

	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = i < outCount ? out[i] : 0;
	}
	if (args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	if (selector >= 64 || !(native_fb_logged & (1ULL << selector))) {
		if (selector < 64) {
			native_fb_logged |= 1ULL << selector;
		}
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("NativeDisplay: %s sel %u in %u/%u out %u/%u -> 0x%x\n", name, selector,
		    args->scalarInputCount, args->structureInputSize,
		    args->scalarOutputCount, args->structureOutputSize, ret);
	}
	return ret;
}

/*
 * The USB command channel reaches PP0 through these two (@@pp and @@ppw in NativeUsbDevice).
 * Both stay quiet until the page-flip path has mapped MDSS.
 */
extern "C" void
native_display_dump_pp(void)
{
	AppleCLCD *fb = gNativeCLCD;
	if (fb == NULL || fb->fMdss == NULL) {
		IOLog("NativeDisplay: pp: MDSS is not mapped\n");
		return;
	}
	volatile uint8_t *base = fb->fMdss;
	const uint32_t sync = native_mdss_read(base, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_VSYNC);
	IOLog("NativeDisplay: pp: tear %u sync 0x%08x (%u clks/line) height %u wrcount %u init %u "
	    "thresh 0x%08x start %u rd %u line %u int %u auto 0x%08x latch %u us\n",
	    native_mdss_read(base, NATIVE_PP0_OFF + NATIVE_PP_TEAR_CHECK_EN), sync, sync & 0xffff,
	    native_mdss_read(base, NATIVE_PP0_OFF + NATIVE_PP_SYNC_CONFIG_HEIGHT) & 0xffff,
	    native_mdss_read(base, NATIVE_PP0_OFF + NATIVE_PP_SYNC_WRCOUNT),
	    native_mdss_read(base, NATIVE_PP0_OFF + NATIVE_PP_VSYNC_INIT_VAL),
	    native_mdss_read(base, NATIVE_PP0_OFF + NATIVE_PP_SYNC_THRESH),
	    native_mdss_read(base, NATIVE_PP0_OFF + NATIVE_PP_START_POS),
	    native_mdss_read(base, NATIVE_PP0_OFF + NATIVE_PP_RD_PTR_IRQ),
	    native_mdss_read(base, NATIVE_PP0_OFF + NATIVE_PP_LINE_COUNT),
	    native_mdss_read(base, NATIVE_PP0_OFF + NATIVE_PP_INT_COUNT_VAL) & 0xffff,
	    native_mdss_read(base, NATIVE_PP0_OFF + NATIVE_PP_AUTOREFRESH_CONFIG), fb->fLatchUS);
	IOLog("NativeDisplay: pp: latch mode 0x%x, last break 0x%x, %llu waits %llu timeouts\n",
	    fb->fLatchMode, fb->fLatchBreak, fb->fLatchWaits, fb->fLatchTimeouts);
}

extern "C" int
native_display_pp_write(uint32_t offset, uint32_t value)
{
	AppleCLCD *fb = gNativeCLCD;
	if (fb == NULL || fb->fMdss == NULL) {
		return -1;
	}
	switch (offset) {
	case NATIVE_PP_TEAR_CHECK_EN:
	case NATIVE_PP_SYNC_CONFIG_VSYNC:
	case NATIVE_PP_SYNC_CONFIG_HEIGHT:
	case NATIVE_PP_SYNC_WRCOUNT:
	case NATIVE_PP_VSYNC_INIT_VAL:
	case NATIVE_PP_SYNC_THRESH:
	case NATIVE_PP_START_POS:
	case NATIVE_PP_RD_PTR_IRQ:
	case NATIVE_PP_AUTOREFRESH_CONFIG:
		break;
	default:	/* INT_COUNT_VAL and LINE_COUNT are read-only counters */
		return -2;
	}
	native_mdss_write(fb->fMdss, NATIVE_PP0_OFF + offset, value);
	const uint32_t readback = native_mdss_read(fb->fMdss, NATIVE_PP0_OFF + offset);
	IOLog("NativeDisplay: pp write +0x%02x = %u (0x%08x), reads %u (0x%08x)\n",
	    offset, value, value, readback, readback);
	return 0;
}

/*
 * @@fb latch <us> / @@fb mode <bits>, from NativeUsbDevice. Which signal really marks a frame
 * boundary is the one thing in the flip path that cannot be read out of a register dump, so it
 * has to be tunable while the phone is up: a wrong guess otherwise costs a reboot to find out.
 * Negative means "leave this one alone".
 */
extern "C" int
native_display_set_latch(int32_t microseconds, int32_t mode)
{
	AppleCLCD *fb = gNativeCLCD;
	if (fb == NULL || fb->fMdss == NULL) {
		return -1;
	}
	if (microseconds >= 0) {
		fb->fLatchUS = (uint32_t)microseconds;
	}
	if (mode >= 0) {
		fb->fLatchMode = mode != 0 ? (uint32_t)mode : 0x1Fu;
	}
	IOLog("NativeDisplay: latch %u us, mode 0x%x, last break 0x%x, %llu waits %llu timeouts\n",
	    fb->fLatchUS, fb->fLatchMode, fb->fLatchBreak, fb->fLatchWaits, fb->fLatchTimeouts);
	return 0;
}

/*
 * @@scale <0|1>: the CPU's fitted scale or the pipe's own. Reprogramming the pipe live is one flush, so
 * the A/B costs a command, not a boot: 2.5 minutes of iOS boot is a bad price for a register experiment.
 */extern "C" int
native_display_set_scale(int32_t mode)
{
	AppleCLCD *fb = gNativeCLCD;
	if (fb == NULL || fb->fMdss == NULL || fb->fPipeOff == 0) {
		return -1;
	}
	if (mode >= 0) {
		fb->fZeroMode = 0;
		fb->fScaleMode = (mode != 0) ? 1u : 0u;
		fb->fScaleCopies = fb->fScaleSpent = fb->fScaleSkipped = 0;
		fb->pipeGeometry();
	}
	IOLog("NativeDisplay: scale %u: pipe 0x%05x takes %ux%u (stride %u) to %ux%u at %u,%u, step %u/%u\n",
	    fb->fScaleMode, fb->fPipeOff, fb->fScaleMode ? fb->fScaleSrcW : fb->fWidth,
	    fb->fScaleMode ? fb->fScaleSrcH : fb->fHeight, fb->fScaleMode ? fb->fScaleStride : fb->fRowBytes,
	    fb->fScaleMode ? fb->fScaleOutW : fb->fWidth, fb->fScaleMode ? fb->fScaleOutH : fb->fHeight,
	    fb->fScaleMode ? fb->fScaleOutX : 0, fb->fScaleMode ? fb->fScaleOutY : 0,
	    native_phase_step(fb->fScaleMode ? fb->fScaleSrcW : fb->fWidth,
	    fb->fScaleMode ? fb->fScaleOutW : fb->fWidth),
	    native_phase_step(fb->fScaleMode ? fb->fScaleSrcH : fb->fHeight,
	    fb->fScaleMode ? fb->fScaleOutH : fb->fHeight));
	return (int)fb->fScaleMode;
}

/*
 * @@zero <0|1>: the pipe reads the client's surface itself (no copy) or the copy path. Live, because the copy is
 * 28.9 ms a frame and whether the MDP can walk the window server's memory is exactly the question that should
 * cost a command instead of a boot. Turning it off puts the pipe back on the canvas geometry.
 */
extern "C" int
native_display_set_zero(int32_t mode)
{
	AppleCLCD *fb = gNativeCLCD;
	if (fb == NULL || fb->fMdss == NULL || fb->fPipeOff == 0) {
		return -1;
	}
	if (mode >= 0) {
		fb->fZeroMode = (mode != 0) ? 1u : 0u;
		fb->fZeroCopies = 0;
		if (fb->fZeroMode == 0 && fb->fScaleMode == 0) {
			fb->pipeGeometry();
		}
	}
	IOLog("NativeDisplay: zero %u: %s, pipe 0x%05x, canvas %ux%u -> %ux%u at %u,%u\n", fb->fZeroMode,
	    fb->fZeroMode ? "the pipe reads the client's surface, nothing copied" : "the CPU copies into the canvas",
	    fb->fPipeOff, fb->fScaleSrcW, fb->fScaleSrcH, fb->fScaleOutW, fb->fScaleOutH, fb->fScaleOutX, fb->fScaleOutY);
	return (int)fb->fZeroMode;
}
/*
 * @@pipe: every register of the pipe the panel is scanned out by, scaler included. The boot log only
 * prints a few of them, and which ones the loader set and this driver has to keep is the question the
 * scale work keeps asking.
 */
extern "C" void
native_display_dump_pipe(void)
{
	AppleCLCD *fb = gNativeCLCD;
	if (fb == NULL || fb->fMdss == NULL) {
		IOLog("NativeDisplay: pipe: MDSS is not mapped\n");
		return;
	}
	volatile uint8_t *base = fb->fMdss;
	const uint32_t off = fb->fPipeOff;
	IOLog("NativeDisplay: pipe 0x%05x: src %ux%u img %ux%u at %u,%u dst %ux%u at %u,%u stride %u "
	    "format 0x%08x opmode 0x%08x addr 0x%08x current 0x%08x\n",
	    off,
	    native_mdss_read(base, off + NATIVE_SSPP_SRC_SIZE) & 0xffff,
	    native_mdss_read(base, off + NATIVE_SSPP_SRC_SIZE) >> 16,
	    native_mdss_read(base, off + NATIVE_SSPP_SRC_IMG_SIZE) & 0xffff,
	    native_mdss_read(base, off + NATIVE_SSPP_SRC_IMG_SIZE) >> 16,
	    native_mdss_read(base, off + NATIVE_SSPP_SRC_XY) & 0xffff,
	    native_mdss_read(base, off + NATIVE_SSPP_SRC_XY) >> 16,
	    native_mdss_read(base, off + NATIVE_SSPP_OUT_SIZE) & 0xffff,
	    native_mdss_read(base, off + NATIVE_SSPP_OUT_SIZE) >> 16,
	    native_mdss_read(base, off + NATIVE_SSPP_OUT_XY) & 0xffff,
	    native_mdss_read(base, off + NATIVE_SSPP_OUT_XY) >> 16,
	    native_mdss_read(base, off + NATIVE_SSPP_SRC_YSTRIDE) & 0xffff,
	    native_mdss_read(base, off + NATIVE_SSPP_SRC_FORMAT),
	    native_mdss_read(base, off + NATIVE_SSPP_SRC_OP_MODE),
	    native_mdss_read(base, off + NATIVE_SSPP_SRC0_ADDR),
	    native_mdss_read(base, off + NATIVE_SSPP_CURRENT_SRC0_ADDR));
	IOLog("NativeDisplay: pipe 0x%05x: scale 0x%08x step x %u y %u init x %u y %u, mode %u, "
	    "%llu copies %llu skipped\n", off,
	    native_mdss_read(base, off + NATIVE_SSPP_SCALE_CONFIG),
	    native_mdss_read(base, off + NATIVE_SSPP_SCALE_PHASE_STEP_X),
	    native_mdss_read(base, off + NATIVE_SSPP_SCALE_PHASE_STEP_Y),
	    native_mdss_read(base, off + NATIVE_SSPP_SCALE_INIT_PHASE_X),
	    native_mdss_read(base, off + NATIVE_SSPP_SCALE_INIT_PHASE_Y),
	    fb->fScaleMode, fb->fScaleCopies, fb->fScaleSkipped);
}

/*
 * @@mdw <mdss offset> <value>: any register in the mapped 512 KiB of MDSS, and the readback.
 * @@mdpset <0|1>: the MDP AXI memory-type/QoS pairs. msm8994-mdss.dtsi gives sumire
 * 0x0117c 0x5555 and 0x01184 0xc000ff00; the table this loader inherited from the suzuran
 * bring-up writes 0xffff and 0xff00 there. Those nibbles pick the AXI memory type the pipe's
 * reads and writes use, so a mismatch with the CPU's mapping can hand the pipe stale lines -
 * worth a live A/B before blaming the tear check for the snow. Values from
 * msm8994-mdss.dtsi:qcom,mdp-settings and loader-v34-sumire.c:top_regs.
 */
static const struct {
	uint32_t off, aosp, twrp;
} native_mdp_memtype[] = {
	{ 0x0117c, 0x00005555, 0x0000ffff },
	{ 0x01184, 0xc000ff00, 0x0000ff00 },
	{ 0x011e4, 0x00000000, 0x00000000 },
};

extern "C" int
native_display_mdss_write(uint32_t offset, uint32_t value)
{
	AppleCLCD *fb = gNativeCLCD;
	if (fb == NULL || fb->fMdss == NULL) {
		return -1;
	}
	if ((offset & 3) != 0 || offset >= NATIVE_MDSS_SIZE) {
		return -2;
	}
	native_mdss_write(fb->fMdss, offset, value);
	IOLog("NativeDisplay: mdss write +0x%05x = 0x%08x, reads 0x%08x\n",
	    offset, value, native_mdss_read(fb->fMdss, offset));
	return 0;
}

extern "C" int
native_display_mdp_settings(uint32_t aosp)
{
	AppleCLCD *fb = gNativeCLCD;
	if (fb == NULL || fb->fMdss == NULL) {
		return -1;
	}
	for (uint32_t i = 0; i < sizeof native_mdp_memtype / sizeof native_mdp_memtype[0]; i++) {
		const uint32_t want = aosp ? native_mdp_memtype[i].aosp : native_mdp_memtype[i].twrp;
		const uint32_t had = native_mdss_read(fb->fMdss, native_mdp_memtype[i].off);
		native_mdss_write(fb->fMdss, native_mdp_memtype[i].off, want);
		IOLog("NativeDisplay: mdpset %s +0x%05x 0x%08x -> 0x%08x (reads 0x%08x)\n",
		    aosp ? "aosp" : "twrp", native_mdp_memtype[i].off, had, want,
		    native_mdss_read(fb->fMdss, native_mdp_memtype[i].off));
	}
	return 0;
}

/*
 * The MDP command clock is what decides whether the panel's pipe can re-fetch
 * a 1080x1920 frame every vsync. The loader leaves GPLL0/7 (85.71 MHz) there,
 * which is not enough for a frame that QSEED also upscales: the pipe falls
 * behind and the whole screen glitches for a few milliseconds every so often,
 * even when nothing is drawing. lumiafbmdpclk=171 asks for GPLL0/3.5 instead,
 * and this lets the host read and set the same register without a new boot:
 * '@@clk' shows it, '@@clk 0x506' sets it.
 */
extern "C" int
native_display_mdp_clock(int32_t cfg)
{
	AppleCLCD *fb = gNativeCLCD;
	if (fb == NULL) {
		return -1;
	}
	if (cfg >= 0) {
		fb->fMdpClkWant = (uint32_t)cfg;
		fb->fMdpClkOk = false;
		fb->applyMdpClock();
	}
	if (fb->fMmss == NULL) {
		return (int)cfg;
	}
	const uint32_t now = native_mdss_read(fb->fMmss, NATIVE_MDP_CMD_RCGR + 4);
	IOLog("NativeDisplay: mdpclk: cfg now 0x%x, branch 0x%08x, %s\n", now,
	    native_mdss_read(fb->fMmss, NATIVE_MDSS_MDP_CBCR), fb->fMdpClkOk ? "took" : "did not take");
	return (int)now;
}