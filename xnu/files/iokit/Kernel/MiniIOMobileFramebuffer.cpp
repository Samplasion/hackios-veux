/*
 * MiniIOMobileFramebuffer: a stand-in for Apple's display driver family, as seen by
 * IOMobileFramebuffer.framework (and through it by CoreAnimation's window server).
 *
 * The display is the framebuffer the boot loader left us (the one the kernel's text console
 * draws on). There is no hardware behind it that we drive: a "swap" copies the pixels of the
 * surfaces of its layers into that memory, and "vsync" is a timer.
 *
 * The protocol (selectors and the layout of the swap request) was worked out from the
 * user-space side of Darwin userland 16.5. Everything not implemented is logged once.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <kern/thread_call.h>
#include <sys/sysctl.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <vm/vm_kern.h>
#include <vm/pmap.h>

extern "C" {
#include <console/video_console.h>
extern struct vc_info vinfo;            /* the boot framebuffer, as the text console knows it */
}

#include <IOKit/IOBufferMemoryDescriptor.h>

#include "MiniIOSurface.h"

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);
extern "C" uint64_t kvtophys(vm_offset_t va);
extern "C" void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);

/* IOConnectCallMethod selectors of the framebuffer user client (Darwin userland 16.5) */
enum {
	kFBMethodGetLayerDefaultSurface = 3,
	kFBMethodSwapBegin              = 4,
	kFBMethodSwapEnd                = 5,
	kFBMethodSwapWait               = 6,
	kFBMethodGetID                  = 7,
	kFBMethodGetDisplaySize         = 8,
	kFBMethodRequestPowerChange     = 12,
	kFBMethodSwapSignal             = 20,
	kFBMethodGetDigitalOutState     = 25,
	kFBMethodGetDotPitch            = 28,
	kFBMethodGetDisplayArea         = 29,
	kFBMethodSwapCancel             = 52,
	kFBMethodGetColorRemapMode      = 57,
	kFBMethodNotifications          = 72,
	kFBMethodChangeFrameInfo        = 73,
	kFBMethodSupportedFrameInfo     = 74,
	kFBMethodGetCurrentAbsoluteTime = 77,
	kFBMethodGetBlock               = 79,
	kFBMethodSwapCancelAll          = 81,
	kFBMethodGetProtectionOptions   = 82,
};

/* The swap request (IOMobileFramebufferSwapEnd): 0x46c bytes, of which we read these. */
#define SWAP_SIZE               0x46c
#define SWAP_ID                 0x50
#define SWAP_SURFACE(layer)     (0x54 + 4 * (layer))    /* surface number, 0 = none */
#define SWAP_SOURCE(layer)      (0x64 + 16 * (layer))   /* x, y, width, height in the surface */
#define SWAP_ENABLED(layer)     (0xa4 + 4 * (layer))
#define SWAP_DEST(layer)        (0xc4 + 16 * (layer))   /* x, y, width, height on the display */
#define SWAP_LAYERS_SET         0x104                   /* bit per layer given in this swap */
#define SWAP_LAYERS_CLEARED     0x108
#define SWAP_LAYERS             4

#define kFBNotifyVSync          5
#define kFBNotifyTypes          8
#define kFBRefreshHz            60                      /* unless boot-arg fb_hz says otherwise */

#define FRAME_TIMES             64                      /* milliseconds told apart between two frames */
#define FRAME_PAUSE             90                      /* from so many on, nothing was moving: not a slow frame */
#define SWAP_GPU_MS             500                     /* a frame the GPU has not drawn by then is shown as it is */
#define SWAP_HELD_MS            700                     /* a swap that cannot be taken by then is not shown at all */

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static uint64_t gFBLogged[2];           /* selectors already reported */
static uint8_t  gFBCalls[128];          /* how many calls of each selector were traced */

/*
 * The display user space is told about. The system carries the identity of the iPhone X
 * (see the loader), and Darwin knows what screen that phone has: with any other size
 * MobileGestalt reports an unknown screen class and the user interface has no layout for it.
 * So the display is always the iPhone's, and a swap scales the picture to the panel that is
 * really there (in QEMU the loader makes the panel exactly this size and nothing is scaled).
 * Boot-args fbwidth= and fbheight= change the size reported.
 */
#define kFBDefaultWidth         1125
#define kFBDefaultHeight        2436
#define kFBDotsPerInch          458

static TUNABLE(uint32_t, gFBWidth, "fbwidth", kFBDefaultWidth);
static TUNABLE(uint32_t, gFBHeight, "fbheight", kFBDefaultHeight);
/*
 * Boot-arg fbscale=2: the same 375 x 812 points drawn at two pixels a point instead of three.
 * Everything that is drawn is drawn by the processor, and this is 2.25 times fewer pixels to
 * draw; the picture is then enlarged to the panel and is that much less sharp.
 */
#define kFBPointsWide           375
#define kFBPointsHigh           812
#define kFBDefaultScale         3
static TUNABLE(uint32_t, gFBScale, "fbscale", 0);
/*
 * Boot-arg fbsubtype=N with fbscale and fbwidth/fbheight: a screen of another iPhone's class -- its pixels (fbwidth x
 * fbheight, as given, not 375 x 812 points at fbscale), its scale and its artwork-device-subtype (the device tree's
 * /product, what MobileGestalt's screen class, corner radius and artwork come from). UIKit picks the status bar's look
 * by width, scale and corner radius together and has none for the iPhone X's 375 points at 2 ("No status bar visual
 * provider ... rdar://45025538", a red bar), and PosterBoard drew no wallpaper there (2 November). fbwidth=828
 * fbheight=1792 fbscale=2 fbsubtype=1792 is the iPhone XR's: 1.85 times fewer pixels than this one's to draw.
 */
static TUNABLE(uint32_t, gFBSubtype, "fbsubtype", 0);
/* Boot-arg fbtrace=N: log the first N calls of every selector (default 3). */
static TUNABLE(uint32_t, gFBTrace, "fbtrace", 3);

/*
 * A recording of the screen, for a machine one cannot look at while it runs (the phone is
 * reached only through the boot loader, before and after the kernel).
 * Boot-args rec_secs=N [rec_start=S] [rec_mb=M]: from S seconds after the first frame, for N
 * seconds, every frame that is shown is also kept -- one pixel of every REC_STEP in each
 * direction, three bytes a pixel -- in a piece of memory of M megabytes (default 480, which
 * is 520 frames) that is left in place when the kernel returns to the loader. The loader
 * hands it to the host ("xl recording"), where tools/recording.py makes a video of it.
 *
 *   struct rec_header, then per frame: struct rec_frame, width * height pixels (R, G, B)
 *
 * Boot-arg rec_ring=1: when the memory is full the recording does not stop but goes on over its
 * oldest frames, so that what it holds at the end is the last of the run: for something that
 * happens once in a long session, the run is ended right after it (five fingers) and the frames
 * before it are there. The header ("RWREC003") says where the oldest frame is (frames are all
 * the same size, one after the other) and when the recording began, in the kernel's time, for the
 * frames to be matched with what the window server's per-frame lines (glframes=1,
 * userland/src/eagl.c) say. rec_step=N (2 to 8, default 3) keeps one pixel of every N instead of 3:
 * N = 4 holds 1.8 times as many frames, 6 four times. The memory is taken from the system's for the
 * whole run: 640 MB of it under a long session of applications had Darwin killing processes for
 * memory, SpringBoard and the window server among them (two respring in one run); 256 did not.
 */
static TUNABLE(uint32_t, gRecSeconds, "rec_secs", 0);
static TUNABLE(uint32_t, gRecStart, "rec_start", 0);
static TUNABLE(uint32_t, gRecMegabytes, "rec_mb", 480);
static TUNABLE(uint32_t, gRecRing, "rec_ring", 0);
static TUNABLE(uint32_t, gRecStep, "rec_step", 3);
static TUNABLE(uint32_t, gDiff, "fb_diff", 0);
/*
 * Boot-arg fb_filter=0: the picture is scaled to the panel nearest neighbour, as it once was. The
 * iPhone's 1125 x 2436 on this panel's 1080 x 2400 is 45 columns and 36 rows fewer: nearest
 * neighbour leaves out every 25th column and every 67th row, and where one of them goes through a
 * letter or a slanting line, that is a step in it or a stroke a pixel thinner -- text and lines a
 * little crooked, here and there and never in the same places twice. By default every pixel of the
 * panel is worked out from the four of the picture around where it falls (bilinear).
 */
static TUNABLE(uint32_t, gFilter, "fb_filter", 2);
/*
 * fb_filter=2 (the default): nearest neighbour while frames come, bilinear once they stop. Bilinear costs: a frame
 * took 3.6 ms to scale onto the panel as a rule and 11 ms for one in ten, at any priority (fb_pri), against 1.7 and
 * 4.3 by nearest neighbour (touch_lat=1, 30 October) -- and at 120 Hz a refresh is 8.3 ms. What nearest neighbour
 * gets wrong (a column in 25 and a row in 67 left out) does not show while the picture moves; so a frame drawn so is
 * drawn again, filtered, when no other has come for SETTLE_MS: what stands still on the screen is the bilinear one.
 *
 * Frames that come slowly are filtered at once. The home screen's clock asks for 10 frames a second, and each was drawn
 * by nearest neighbour and 40 ms later by bilinear: 51 frames and 51 drawn again in 5 seconds, every edge of a still screen
 * moving back and forth (4 November, "the screen jerks all the time"). Nearest neighbour is for FAST_FRAMES in a row and on.
 */
#define SETTLE_MS       40
#define FAST_FRAMES     2
static TUNABLE(uint32_t, gRefreshHz, "fb_hz", kFBRefreshHz);
/*
 * Boot-arg fb_ca_hz=N: the refresh rate told to CoreAnimation (IOMFBDisplayRefresh) when it is not to be fb_hz's. On
 * this system CoreAnimation draws at half the rate it is told unless something asks it for more: told 120 it gave 60
 * (tools/frames.py: frames every 16.7 ms, with or without CADisableMinimumFrameDurationOnPhone, CA_FORCE_120HZ and
 * CA_ENABLE_HIGH_FRAME_RATE_RESTRICTION=0, 30 October). The refreshes themselves still come at fb_hz.
 */
static TUNABLE(uint32_t, gCARefreshHz, "fb_ca_hz", 0);
static TUNABLE(uint32_t, gOnTheBeat, "fb_beat", 1);
/*
 * Boot-arg fb_threads=N (1 to 8): so many processors scale a frame onto the panel together (see
 * drawRows()). Three by default: a frame is in the panel's memory 3 ms after its turn instead of 9
 * to 10 (the phone, 15 October; fb_threads=1 is how it was).
 */
static TUNABLE(uint32_t, gThreads, "fb_threads", 3);
/*
 * Boot-arg fb_pri=N: the scheduling priority of the threads that put frames on the panel (the presenter and its
 * helpers); 0 is the kernel's default for its threads. By default 92 (BASEPRI_PREEMPT): at the kernel's they lost the
 * processors to the window server's own real-time threads under load, and a frame took 3.6 ms to put on the panel
 * as a rule but 10.9 for one in ten (touch_lat=1, 30 October), more than the whole of a refresh at 120 Hz.
 */
static TUNABLE(uint32_t, gThreadPriority, "fb_pri", 92);
extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void * parameter, integer_t priority,
    thread_t * new_thread);
/* a thread of the panel's, at fb_pri */
static kern_return_t
panel_thread_start(thread_continue_t continuation, void * parameter, thread_t * thread)
{
	if (gThreadPriority >= 1 && gThreadPriority <= 95) {
		return kernel_thread_start_priority(continuation, parameter, (integer_t) gThreadPriority, thread);
	}
	return kernel_thread_start(continuation, parameter, thread);
}
/* kern.hakios.fb_surface: the IOSurface on the panel, for a picture of what is there (SpringBoard's wallpaper_freeze=1) */
SYSCTL_DECL(_kern_hakios);
static uint32_t gShownSurface;
SYSCTL_UINT(_kern_hakios, OID_AUTO, fb_surface, CTLFLAG_RD | CTLFLAG_LOCKED, &gShownSurface, 0, "the IOSurface last put on the panel");

#define SWAP_QUEUE              2                       /* frames that may wait for the panel at most (fb_queue) */
static TUNABLE(uint32_t, gQueue, "fb_queue", 2);
static inline unsigned
swapQueue(void)
{
	return gQueue >= 1 && gQueue <= SWAP_QUEUE ? gQueue : 1;
}
/*
 * Boot-arg touch_lat=1: a line for every swap handed over ("tl: s ID at US") and for every frame
 * put on the panel ("tl: v ID ready US shown US done US": the GPU done with it, its beat come, the
 * pixels in the panel's memory), in microseconds of mach_absolute_time, for measuring how long a
 * touch takes to show (tools/latency.py; the touch's own lines: drivers/input/hakios.input.c).
 */
static TUNABLE(uint32_t, gTouchLat, "touch_lat", 0);
/* Boot-arg fbsolid=1: paint the whole panel magenta before every hand-over. The loader's screenshot
 * reads the same physical memory the display scans, so if it shows apple and not magenta, the kernel's
 * writes are not reaching DRAM (cache or wrong address), not a CoreAnimation problem. */
static TUNABLE(uint32_t, gFBSolid, "fbsolid", 0);
/*
 * Boot-arg fb_brightness=N (0 to 100): the picture is dimmed in software to N per cent. The panel's own
 * brightness is a DCS command (dt: bl_ctrl_dcs) sent over DSI, which this driver cannot send yet; the
 * boot loader's level stands. This scales what is drawn, and 100 (the default) costs nothing.
 */
static TUNABLE_WRITEABLE(uint32_t, gBrightness, "fb_brightness", 100);
/*
 * Boot-arg fb_dsi_bl=0/1/2: MIPI-DSI DCS 0x51 hardware panel brightness for SM6375 / veux
 * (Panel_k6s_38_0c_0a_fhdp_dsc_vid: 2-byte MSB-first DBV 4..2047, video mode HS).
 * 0 = off (software pixel dimming), 1 = read-only DSI0 probe, 2 = active hardware brightness.
 * Ported from upstream oosexgang/hakios-xnu-kernel common (drivers/board/backlight.c & backlight_core.h).
 */
static TUNABLE(uint32_t, gDsiBl, "fb_dsi_bl", 0);
static TUNABLE(uint32_t, gDsiBlMax, "bl_max", 2047);
static volatile bool gDsiBlActive = false;
static IOLock * gDsiBlLock = NULL;
static volatile uint32_t gDsiBlPokes = 0;

static int
sysctlBrightness SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t val = gBrightness;
	int changed = 0;
	int err = sysctl_io_number(req, val, sizeof(val), &val, &changed);

	if (err == 0 && changed) {
		if (val > 100) {
			val = 100;
		}
		gBrightness = val;
		if (gDsiBlLock != NULL) {
			IOLockLock(gDsiBlLock);
			gDsiBlPokes++;
			IOLockWakeup(gDsiBlLock, (void *) &gDsiBlPokes, true);
			IOLockUnlock(gDsiBlLock);
		}
	}
	return err;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, brightness, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY,
    NULL, 0, sysctlBrightness, "IU",
    "how many per cent of its brightness the panel or picture is at (0 to 100)");

#define SM6375_GCC_BASE                 0x01400000UL
#define SM6375_GCC_DISP_AHB_CBCR        0x1700c
#define SM6375_DISPCC_BASE              0x05f00000UL
#define SM6375_DISPCC_MDSS_GDSCR        0x1004
#define SM6375_DISPCC_MDSS_AHB_CBCR     0x104c
#define SM6375_DSI0_BASE                0x05e94000UL
#define DSI_SIZE                        0x400
#define DSI_HW_VERSION                  0x000
#define DSI_CTRL                        0x004
#define   DSI_CTRL_ENABLE               (1u << 0)
#define   DSI_CTRL_VIDEO_MODE           (1u << 1)
#define   DSI_CTRL_CMD_MODE             (1u << 2)
#define DSI_STATUS                      0x008
#define   DSI_STATUS_CMD_MDP_BUSY       (1u << 2)
#define DSI_COMMAND_MODE_DMA_CTRL       0x03c
#define   DMA_CTRL_EMBEDDED             (1u << 28)
#define   DMA_CTRL_LOW_POWER            (1u << 26)
#define   DMA_CTRL_BROADCAST            (3u << 30)
#define DSI_DMA_CMD_LENGTH              0x04c
#define DSI_CMD_MODE_DMA_SW_TRIGGER     0x090
#define DSI_INT_CTRL                    0x110
#define   INT_CMD_DMA_DONE              (1u << 0)
#define   INT_VIDEO_DONE                (1u << 16)
#define   INT_ERROR                     (1u << 24)
#define   INT_STATUS_BITS               (0x1u | 0x100u | 0x400u | 0x1000u | 0x4000u | 0x10000u | 0x100000u | \
	                                 0x1000000u | 0x10000000u | 0x40000000u)
#define DSI_TEST_PATTERN_GEN_CTRL       0x15c
#define   TPG_CMD_DMA_FIFO              ((1u << 1) | (1u << 2) | (3u << 16))
#define DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL 0x17c
#define DSI_TPG_DMA_FIFO_RESET          0x1ec
#define CBCR_ENABLE                     (1u << 0)
#define CBCR_OFF                        (1u << 31)
#define GDSC_POWER_ON                   (1u << 31)

static vm_offset_t gDsiRegs = 0, gGccRegs = 0, gDispccRegs = 0;
static bool gDsiVideoMode = true;
static bool gDsiFoundKnown = false, gDsiFoundCmdMode = false;
static uint32_t gDsiFoundDmaCtrl = 0;
static uint32_t gDsiUnsent = 0, gDsiSentLog = 0, gDsiLastRaw = ~0u;

static inline uint32_t
dsiRd(vm_offset_t addr)
{
	uint32_t v = *(volatile uint32_t *) addr;
	__builtin_arm_dsb(0xf);
	return v;
}

static inline void
dsiWr(vm_offset_t addr, uint32_t val)
{
	__builtin_arm_dsb(0xf);
	*(volatile uint32_t *) addr = val;
	__builtin_arm_dsb(0xf);
}

static inline uint64_t
dsiNowUs(void)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

static bool
dsiReachable(bool mayEnable)
{
	if (gGccRegs == 0 || gDispccRegs == 0 || gDsiRegs == 0) {
		return false;
	}
	uint32_t found = dsiRd(gGccRegs + SM6375_GCC_DISP_AHB_CBCR);
	if (!(found & CBCR_ENABLE)) {
		if (!mayEnable) {
			return false;
		}
		dsiWr(gGccRegs + SM6375_GCC_DISP_AHB_CBCR, found | CBCR_ENABLE);
		IODelay(1000);
		if (!(dsiRd(gGccRegs + SM6375_GCC_DISP_AHB_CBCR) & CBCR_ENABLE)) {
			dsiWr(gGccRegs + SM6375_GCC_DISP_AHB_CBCR, found);
			return false;
		}
	}
	if (!(dsiRd(gDispccRegs + SM6375_DISPCC_MDSS_GDSCR) & GDSC_POWER_ON)) {
		return false;
	}
	uint32_t clk = dsiRd(gDispccRegs + SM6375_DISPCC_MDSS_AHB_CBCR);
	if (clk & CBCR_OFF) {
		if (!mayEnable) {
			return false;
		}
		dsiWr(gDispccRegs + SM6375_DISPCC_MDSS_AHB_CBCR, clk | CBCR_ENABLE);
		IODelay(1000);
		if (dsiRd(gDispccRegs + SM6375_DISPCC_MDSS_AHB_CBCR) & CBCR_OFF) {
			return false;
		}
	}
	return true;
}

static void
dsiIntClear(uint32_t bits)
{
	dsiWr(gDsiRegs + DSI_INT_CTRL, (dsiRd(gDsiRegs + DSI_INT_CTRL) & ~INT_STATUS_BITS) | bits);
}

static bool
dsiIntWait(uint32_t bit, uint64_t us)
{
	uint64_t until = dsiNowUs() + us;
	while (!(dsiRd(gDsiRegs + DSI_INT_CTRL) & bit)) {
		if (dsiNowUs() > until) {
			return false;
		}
		IODelay(20);
	}
	return true;
}

/* Perceptual gamma curve (level 0..1000 -> 0..65535, level^2.2) from upstream backlight_core.h. */
static uint32_t
dsiPercentToRaw(uint32_t percent)
{
	static const uint32_t gamma[17] = {
		0, 147, 676, 1648, 3104, 5072, 7574, 10632,
		14263, 18482, 23303, 28739, 34802, 41503, 48853, 56860, 65535
	};
	const uint32_t rawMin = 4;
	const uint32_t rawMax = gDsiBlMax > rawMin && gDsiBlMax <= 0xffff ? gDsiBlMax : 2047;
	uint32_t level = percent >= 100 ? 1000 : percent * 10;
	uint32_t q16;

	if (percent == 0) {
		return 0;
	}
	if (level >= 1000) {
		q16 = gamma[16];
	} else {
		uint32_t at = level * 16 * 256 / 1000;
		uint32_t i = at >> 8, part = at & 255;
		q16 = gamma[i] + (uint32_t) (((uint64_t) (gamma[i + 1] - gamma[i]) * part) >> 8);
	}
	return rawMin + (uint32_t) (((uint64_t) (rawMax - rawMin) * q16 + 32767) / 65535);
}

static bool
dsiSendBrightness(uint32_t raw)
{
	if (!dsiReachable(true)) {
		return false;
	}
	uint32_t ctrl = dsiRd(gDsiRegs + DSI_CTRL);
	if (!(ctrl & DSI_CTRL_ENABLE)) {
		hakios_tl("fb: dsi_bl: DSI controller off, falling back to software brightness\n");
		gDsiBlActive = false;
		return false;
	}
	if (gDsiVideoMode) {
		dsiIntClear(INT_VIDEO_DONE);
		(void) dsiIntWait(INT_VIDEO_DONE, 40000);
	} else {
		uint64_t until = dsiNowUs() + 20000;
		while ((dsiRd(gDsiRegs + DSI_STATUS) & DSI_STATUS_CMD_MDP_BUSY) && dsiNowUs() < until) {
			IODelay(50);
		}
	}
	if (!gDsiFoundKnown) {
		gDsiFoundDmaCtrl = dsiRd(gDsiRegs + DSI_COMMAND_MODE_DMA_CTRL);
		gDsiFoundCmdMode = (ctrl & DSI_CTRL_CMD_MODE) != 0;
		gDsiFoundKnown = true;
	}
	if (!gDsiFoundCmdMode) {
		dsiWr(gDsiRegs + DSI_CTRL, ctrl | DSI_CTRL_CMD_MODE);
	}
	/* 2-byte MSB-first DCS Long Write 0x39: [0x51, raw>>8, raw&0xff], padded with 0xff to 8 bytes (2 words) */
	uint32_t w0 = 0xc0390003u;
	uint32_t w1 = 0xff000051u | (((raw >> 8) & 0xffu) << 8) | ((raw & 0xffu) << 16);

	dsiIntClear(INT_CMD_DMA_DONE | INT_ERROR);
	dsiWr(gDsiRegs + DSI_TEST_PATTERN_GEN_CTRL, 0);
	dsiWr(gDsiRegs + DSI_TPG_DMA_FIFO_RESET, 1);
	IODelay(1);
	dsiWr(gDsiRegs + DSI_TPG_DMA_FIFO_RESET, 0);
	dsiWr(gDsiRegs + DSI_TEST_PATTERN_GEN_CTRL, TPG_CMD_DMA_FIFO);
	dsiWr(gDsiRegs + DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL, w0);
	dsiWr(gDsiRegs + DSI_TEST_PATTERN_GEN_CMD_DMA_INIT_VAL, w1);
	dsiWr(gDsiRegs + DSI_COMMAND_MODE_DMA_CTRL,
	    (gDsiFoundDmaCtrl & ~(DMA_CTRL_BROADCAST | DMA_CTRL_LOW_POWER)) | DMA_CTRL_EMBEDDED);
	dsiWr(gDsiRegs + DSI_DMA_CMD_LENGTH, 8);
	dsiWr(gDsiRegs + DSI_CMD_MODE_DMA_SW_TRIGGER, 1);
	bool sent = dsiIntWait(INT_CMD_DMA_DONE, 20000);

	dsiWr(gDsiRegs + DSI_TEST_PATTERN_GEN_CTRL, 0);
	dsiWr(gDsiRegs + DSI_TPG_DMA_FIFO_RESET, 1);
	IODelay(1);
	dsiWr(gDsiRegs + DSI_TPG_DMA_FIFO_RESET, 0);
	dsiWr(gDsiRegs + DSI_COMMAND_MODE_DMA_CTRL, gDsiFoundDmaCtrl);
	if (!gDsiFoundCmdMode) {
		dsiWr(gDsiRegs + DSI_CTRL, dsiRd(gDsiRegs + DSI_CTRL) & ~DSI_CTRL_CMD_MODE);
	}
	uint32_t intr = dsiRd(gDsiRegs + DSI_INT_CTRL);
	dsiIntClear(INT_CMD_DMA_DONE);
	if (!sent) {
		if (++gDsiUnsent >= 3) {
			gDsiBlActive = false;
		}
		hakios_tl("fb: dsi_bl: brightness %u NOT SENT in 20 ms (int %#x, status %#x)%s\n",
		    raw, intr, dsiRd(gDsiRegs + DSI_STATUS), !gDsiBlActive ? ": disabled" : "");
		return false;
	}
	gDsiUnsent = 0;
	if (gDsiSentLog++ < 12) {
		hakios_tl("fb: dsi_bl: sent DCS 0x51 raw=%u (%#06x) for %u%% (int %#x)\n", raw, raw, gBrightness, intr);
	}
	return true;
}

static void
dsiBlThread(__unused void * arg, __unused wait_result_t wr)
{
	uint32_t seen = ~0u;

	for (;;) {
		IOLockLock(gDsiBlLock);
		while (gDsiBlActive && gDsiBlPokes == seen) {
			IOLockSleep(gDsiBlLock, (void *) &gDsiBlPokes, THREAD_UNINT);
		}
		if (!gDsiBlActive) {
			IOLockUnlock(gDsiBlLock);
			return;
		}
		seen = gDsiBlPokes;
		uint32_t pct = gBrightness;
		IOLockUnlock(gDsiBlLock);

		uint32_t raw = dsiPercentToRaw(pct);
		if (raw != gDsiLastRaw) {
			if (dsiSendBrightness(raw)) {
				gDsiLastRaw = raw;
			}
		}
	}
}

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

static void
dsiBlStart(void)
{
	if (gDsiBl == 0) {
		return;
	}
	gGccRegs = ml_io_map(SM6375_GCC_BASE, 0x20000);
	gDispccRegs = ml_io_map(SM6375_DISPCC_BASE, 0x4000);
	gDsiRegs = ml_io_map(SM6375_DSI0_BASE, DSI_SIZE);
	if (!dsiReachable(gDsiBl >= 2)) {
		hakios_tl("fb: dsi_bl: display clocks/GDSC not reachable (mode %u)\n", gDsiBl);
		return;
	}
	uint32_t ver = dsiRd(gDsiRegs + DSI_HW_VERSION);
	uint32_t ctrl = dsiRd(gDsiRegs + DSI_CTRL);
	hakios_tl("fb: dsi_bl: DSI0 at %#lx: version %u.%u (%#x), ctrl %#x (%s%s%s), status %#x, dma_ctrl %#x, int %#x\n",
	    SM6375_DSI0_BASE, ver >> 28, (ver >> 16) & 0xfff, ver, ctrl,
	    (ctrl & DSI_CTRL_ENABLE) ? "on" : "OFF",
	    (ctrl & DSI_CTRL_VIDEO_MODE) ? ", video" : "",
	    (ctrl & DSI_CTRL_CMD_MODE) ? ", command" : "",
	    dsiRd(gDsiRegs + DSI_STATUS), dsiRd(gDsiRegs + DSI_COMMAND_MODE_DMA_CTRL), dsiRd(gDsiRegs + DSI_INT_CTRL));
	if (gDsiBl < 2 || (ver >> 28) != 2 || ((ver >> 16) & 0xfff) < 2 || !(ctrl & DSI_CTRL_ENABLE)) {
		return;
	}
	gDsiVideoMode = (ctrl & DSI_CTRL_VIDEO_MODE) != 0;
	gDsiBlLock = IOLockAlloc();
	gDsiBlActive = true;
	thread_t th;
	if (kernel_thread_start(dsiBlThread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
		hakios_tl("fb: dsi_bl: active (DCS 0x51, 2B MSB, 4..%u, %s mode)\n",
		    gDsiBlMax, gDsiVideoMode ? "video" : "command");
	} else {
		gDsiBlActive = false;
	}
}

static inline uint64_t
micros(uint64_t absolute)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(absolute, &ns);
	return ns / 1000;
}

/*
 * Boot-arg fb_measure=1: how often the panel is really refreshed. The boot loader leaves the display controller running
 * and this driver only writes into the memory it scans, so fb_hz says how often frames are made, not how often the
 * panel shows one. The frame counter of the controller's DSI interface (SM7325's DPU: INTF_1 at 0x0ae36000,
 * INTF_FRAME_COUNT at 0xac, as Linux's catalogue for sc7280 has them) is read twice, a second apart, and the
 * difference printed. Reads only, once, a minute after the driver starts (what the kernel says in its first minute
 * does not come back with the phone's log), in a thread of its own; off by default.
 */
static TUNABLE(uint32_t, gMeasure, "fb_measure", 0);
#define DPU_SC7280_INTF1        0x0ae36000UL            /* SM7325 (sc7280): INTF_1, what the panel of redwood is on */
#define INTF_TIMING_ENGINE_EN   0x000
#define INTF_FRAME_COUNT        0x0ac
#define INTF_LINE_COUNT         0x0b0                   /* the line the interface is scanning (Linux's dpu_hw_intf.c) */
/*
 * Boot-arg fb_beam=0: frames written to the panel's memory whenever their beat comes, as before. The panel reads the
 * very memory this driver writes (one buffer, and it takes the scan 8.3 ms to read it, this driver 3 to write it): a
 * frame written across the line being read came out torn, a piece of the last frame and a piece of this one, moving
 * bands with doubled icons and text wherever something moved (3 November, seen on the phone and in screenshots).
 * Now each thread's share of the rows waits for the scan to have passed it and is written behind the line being read,
 * in time for the next scan to read all of the new frame: that scan shows the whole frame, nothing is ever read half
 * written. The line comes from the interface's own counter; reads only. It is looked at a minute after the driver
 * starts, with fb_measure's reads, and if it does not count as a line counter should, frames stay on their beat.
 */
static TUNABLE(uint32_t, gBeam, "fb_beam", 1);
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, uint32_t flags);
#ifndef VM_WIMG_WCOMB
#define VM_WIMG_WCOMB 0x6       /* VM_MEM_COHERENT | VM_MEM_NOT_CACHEABLE (arm/memory_types.h is not on IOKit's path) */
#endif
static inline uint32_t refreshHz(void);

/*
 * Boot-arg fb_intf=PHYSICAL: the registers of the display interface the panel is on, for a port. Without it the SoC the kernel
 * was configured for says (hakios_kver, CONFIG_SOC): SM7325's address read on another SoC is somebody else's registers, or an
 * abort a minute after boot, so on a SoC not known here nothing is read and frames stay on their beat.
 */
static TUNABLE(uint64_t, gIntfPhysical, "fb_intf", 0);

/*
 * Boot-arg fb_flip=1: double/triple-buffered DPU page flipping (ported from upstream hakios-xnu-kernel common 8aa0667c,
 * adapted for veux / SM6375 DPU 6.9). Frames are drawn into a write-combined <4 GB buffer the panel is not reading,
 * then shown by changing the active SSPP pipe's SRC0_ADDR and flushing CTL_INTF_FLUSH + CTL_FLUSH (without CTL_START).
 * Underruns on INTF_1 (MDP_SSPP_TOP0_INTR bit 26 on DPU 6.9) in the first 30 flips automatically undo flipping back to
 * the firmware's framebuffer.
 */
static TUNABLE(uint64_t, gSecondPhysical, "fb2_pa", 0);
static TUNABLE(uint32_t, gFlip, "fb_flip", 1);
#define FLIP_BUFFERS            3
#define FLIP_NONE               (~0u)

/*
 * Boot-arg fb_dpu=1: a read-only look at the layer registers of the display controller, to see whether a second
 * buffer and a flip are within reach (the panel then reads one buffer while the next frame is written to the other).
 * Offsets from veux.dts / Linux dpu_6_9_sm6375.h (SM6375 / DPU 6.9).
 */
static TUNABLE(uint32_t, gDpuProbe, "fb_dpu", 0);
static TUNABLE(uint32_t, gScanout, "fb_scanout", 1);
#define MDSS_MDP_PHYSICAL       0x5e00000UL
#define MDSS_MDP_SIZE           0x8f030UL
#define MDP_TOP_OFF             0x1000                  /* qcom,sde-off */
#define MDP_INTR_STATUS         0x014                   /* dpu_hwio.h: MDP_SSPP_TOP0_INTR */
#define MDP_INTR_CLEAR          0x018
#define MDP_INTR_INTF1_UNDERRUN (1u << 26)              /* dpu_6_9_sm6375.h: INTF_1 underrun */
#define SSPP_VIG_OFF            0x5000                  /* qcom,sde-sspp-off[0]: VIG0 (CTL_FLUSH bit 0) */
#define SSPP_DMA_OFF            0x25000                 /* qcom,sde-sspp-off[1]: DMA0 (CTL_FLUSH bit 11) */
#define MIXER_OFF               0x45000
#define SSPP_SRC_SIZE           0x00
#define SSPP_SRC_XY             0x08
#define SSPP_SRC0_ADDR          0x14
#define SSPP_SRC0_STRIDE        0x24
#define SSPP_SRC_FORMAT         0x30
#define SSPP_SRC_OP_MODE        0x38
#define SSPP_FETCH_CONFIG       0x48
#define SSPP_SW_PIX_EXT         0x100                   /* C0, C1C2, C3 at 0x10 apart: LR, TB, REQ_PIXELS */
#define QSEED                   0xa00                   /* SM6375 QSEED3Lite (qcom,sde-sspp-qseed-off = 0xa00, ver 0x3000) */
#define QSEED_OP_MODE           (QSEED + 0x04)
#define QSEED_PHASE_STEP_Y_H    (QSEED + 0x10)
#define QSEED_PHASE_STEP_Y_V    (QSEED + 0x14)
#define QSEED_PHASE_STEP_UV_H   (QSEED + 0x18)
#define QSEED_PHASE_STEP_UV_V   (QSEED + 0x1c)
#define QSEED_PRELOAD           (QSEED + 0x20)
#define QSEED_SRC_SIZE_Y_RGB_A  (QSEED + 0x40)
#define QSEED_SRC_SIZE_UV       (QSEED + 0x44)
#define QSEED_DST_SIZE          (QSEED + 0x48)
#define QSEED_PHASE_INIT_Y_H    (QSEED + 0x90)          /* ... Y_V, UV_H, UV_V after it */
#define LM_OUT_SIZE             0x04
#define CTL_OFF                 0x2000                  /* qcom,sde-ctl-off: CTL_0 */
#define CTL_FLUSH               0x18
#define CTL_START               0x1c
#define CTL_INTF_FLUSH          0x110                   /* DPU 5+/6.9 active CTL interface flush */
#define CTL_FLUSH_INTF          (1u << 31)              /* dpu_hw_ctl.c: INTF_IDX */
#define CTL_INTF_INDEX          1u                      /* INTF_1 (0x6b800) on veux / SM6375 */

static vm_offset_t
panelInterface(void)
{
	char version[128] = "";
	uint64_t physical = gIntfPhysical;

	if (physical == 0 && PE_parse_boot_argn("hakios_kver", version, sizeof(version)) && strnstr(version, "-sc7280-", sizeof(version)) != NULL) {
		physical = DPU_SC7280_INTF1;
	}
	return physical != 0 ? ml_io_map((vm_offset_t) (physical & ~0x3fffULL), 0x4000) + (vm_offset_t) (physical & 0x3fffULL) : 0;
}

static void
measurePanel(__unused void * arg, __unused wait_result_t wr)
{
	vm_offset_t intf;
	uint32_t on, first, second;

	IOSleep(60000);
	intf = panelInterface();
	if (intf == 0) {
		IOLog("MiniIOMobileFramebuffer: fb_measure: no display interface known for this SoC (fb_intf=)\n");
		return;
	}
	on = *(volatile uint32_t *)(intf + INTF_TIMING_ENGINE_EN);
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	IOSleep(1000);
	second = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	IOLog("MiniIOMobileFramebuffer: the panel: DSI interface's timing engine %s, %u refreshes in one second "
	    "(frames are made at %u a second: fb_hz)\n", (on & 1) ? "on" : "OFF", second - first, refreshHz());
}

static inline uint32_t
refreshHz(void)
{
	return gRefreshHz >= 1 && gRefreshHz <= 240 ? gRefreshHz : kFBRefreshHz;
}
static inline uint32_t
recStep(void)
{
	return gRecStep >= 2 && gRecStep <= 8 ? gRecStep : 3;
}
#define REC_STEP        recStep()

struct rec_header {
	char     magic[8];              /* "RWREC003" */
	uint32_t width, height;
	uint32_t frames;
	uint32_t oldest;                /* the place of the oldest frame (rec_ring; 0 until the memory has once been full) */
	uint64_t began;                 /* when the first frame was recorded, in nanoseconds of the kernel's time */
};
struct rec_frame {
	uint64_t nanoseconds;           /* since the first frame of the recording */
};

extern "C" uint64_t loader_recording[3];        /* { physical address, bytes, kernel address }: osfmk/arm64/loader_return.c */

static uint32_t
swapWord(const uint8_t * swap, unsigned offset)
{
	uint32_t value;

	memcpy(&value, swap + offset, sizeof(value));
	return value;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct RowJob;

class IOMobileFramebuffer : public IOService
{
	OSDeclareDefaultStructors(IOMobileFramebuffer);

public:
	IOLock *        fLock;
	uint8_t *       fBase;                  /* the boot framebuffer: the panel */
	uint8_t *       fDraw;                  /* where the next frame is drawn: the buffer the panel is not reading */
	uint64_t        fBasePhys, fDrawPhys;   /* ... their physical addresses (the pipe reads by physical address) */
	IOBufferMemoryDescriptor * fFlipMemory[FLIP_BUFFERS]; /* physically contiguous <4 GB WC flip buffers */
	uint8_t *       fFlipVirt[FLIP_BUFFERS];
	uint64_t        fFlipPhys[FLIP_BUFFERS];
	unsigned        fFlipCount, fFront, fPending;
	uint32_t        fFlipBit, fFlipChecks;
	MiniIOSurface * fFrontSurface, * fPendingSurface;
	uint32_t        fPipeSaved[13];
	uint32_t        fScaledW, fScaledH, fScaledStride;
	bool            fScanoutOK, fPipeScaled, fLastScanned;
	uint32_t        fStatFlips, fStatScanned, fStatFlushLate, fStatUnderruns, fStatSettleZero;
	uint64_t        fStatSettleWaitUs;
	volatile uint32_t * fPipeRegs, * fCtlRegs, * fMdpTopRegs; /* active SSPP pipe, CTL_0, MDP TOP */
	uint32_t        fPanelWidth, fPanelHeight, fRowBytes;
	uint32_t        fWidth, fHeight;        /* the display as user space sees it */
	MiniIOSurface * fDefaultSurface;
	uint32_t        fSwapID;
	uint32_t        fSwapsShown;
	uint32_t        fLayersShown;           /* which layers the last swap had a surface in */
	bool            fGraphics;              /* the text console has been told to stop */
	/*
	 * A frame goes to the panel when the GPU is done with it: a thread of ours waits for that
	 * and copies it there, and whoever made the frame is back at the next one meanwhile. One
	 * frame waits at a time: the swap after it is held, in SwapEnd, until this one is being
	 * copied to the panel. Whoever draws is so at most two frames ahead of the panel, and
	 * needs a third surface to be that: CoreAnimation makes itself a new one for every frame.
	 * By default two frames may wait (boot-arg fb_queue=1: one, as before): CoreAnimation draws on a
	 * clock of its own, and a SwapEnd held past its next tick makes that tick late, the clock going
	 * on from there (rc.jobs.fps: 28% of the frames over 16.7 ms with two, 33% with one).
	 */
	IOLock *        fSwapLock;              /* around the next five */
	uint8_t         fSwap[SWAP_QUEUE][SWAP_SIZE];   /* the swaps on their way to the panel (fb_queue), from fSwapFirst on */
	MiniIOSurface * fSwapSurfaces[SWAP_QUEUE][SWAP_LAYERS]; /* ... their surfaces, held from SwapEnd on: their maker may let go of them */
	unsigned        fSwapFirst, fSwapsWaiting;
	/*
	 * ... and not whenever the GPU happens to be done, but on a beat of the refresh rate
	 * (boot-arg fb_beat=0: at once): frames then follow each other at an even pace whatever
	 * each took to draw, as long as there is one for every beat. The beat is this driver's own.
	 * (CoreAnimation does not go by the refresh notifications of this driver -- it never asks
	 * for them -- but by a clock of its own at the rate it reads here; and where the panel's
	 * scan is nobody can read: the display block's register clock is off.) It starts with a
	 * frame that comes later than a beat and a half after the one before -- the first after a
	 * pause, or every one of a renderer that does not keep up, the software one: such a frame
	 * is shown at once, a beat would only make it later still -- and gives way by an eighth of
	 * what a frame is early or late, so that frames are ready some six milliseconds before
	 * their beat: neither a slow one nor a quick one then lands on the wrong side of it.
	 */
	uint64_t        fBeat;                  /* the beat the last frame was shown on */
	vm_offset_t     fBeamIntf;              /* fb_beam: the DSI interface's registers, once they were seen to count */
	uint32_t        fBeamLines;             /* ... lines of a scan, blanking included */
	uint64_t        fBeamPeriod;            /* ... how long a scan takes */
	uint64_t        fBeamScan;              /* ... when the scan that shows the frame being written begins */
	uint64_t        fBeamShare;             /* ... how long a thread's share of the rows takes to write */
	uint32_t        fStatScans, fStatScansMissed;   /* ... frames in time for the next scan, and those that were not */
	/* ... for each thread's share of the rows: how many, their time, begun after the scan reached them or not done before it left them, and done after it reached them */
	uint64_t        fStatShareTime[8];
	uint32_t        fStatShares[8], fStatShareTorn[8], fStatShareClose[8];
	uint32_t        fStatSettleReused;      /* ... frames not drawn again filtered: the GPU had their surface for the next frame */
	uint64_t        fReady;                 /* when the last frame was ready to be shown */
	uint32_t        fStatOnBeat;            /* frames that waited for a refresh, and for how long together */
	uint32_t        fStatSettled;           /* frames drawn again, filtered, once they stood still (fb_filter=2) */
	uint64_t        fStatBeatWait;
	uint32_t        fStatSurfaces[8];       /* the first different surfaces the bottom layer was given */
	uint32_t        fStatHeld, fStatLost;   /* swaps that waited for the one before; that gave up waiting */
	uint64_t        fSwapTime;              /* when the last swap was handed over */
	uint32_t        fStatSwapsLate;         /* swaps that came more than a refresh and a quarter after the one before (and no pause) */
	uint64_t        fStatWaiting;           /* how long frames waited for the GPU here */
	/* how the display is doing: frames and time spent drawing them here since fStatSince */
	uint32_t        fStatFrames;
	uint64_t        fStatSince, fStatDrawing;
	/* ... and how evenly: the time from each frame to the next, counted by the millisecond (the last count: longer) */
	uint64_t        fLastFrame;
	uint32_t        fFrameTimes[FRAME_TIMES + 1], fFramePauses, fFrameLongest;
	/* boot-arg fb_diff=1: which pixels of the panel each frame changed (it costs: the panel's memory is slow to read) */
	bool            fDiff;
	uint64_t        fDiffPixels;
	uint32_t        fDiffLeft, fDiffTop, fDiffRight, fDiffBottom;
	/* the screen recording, if one was asked for */
	uint32_t *      fColumn;                /* drawLayer(): source column for every panel column */
	uint16_t *      fColumnWeight;          /* ... with fb_filter: how much of the column after it, of 256 */
	uint32_t *      fBlendRow;              /* ... and a row of the picture blended from two (fBlendRowSize pixels) */
	uint32_t        fBlendRowSize;
	uint8_t *       fRecBase;
	uint64_t        fRecSize, fRecUsed;
	uint64_t        fFirstFrame, fRecFirst; /* when the first frame was shown, and the first recorded */
	bool            fRecDone;
	bool            fRecWrapped;            /* (rec_ring) the memory has been full once: frames go over the oldest */
	uint64_t        fRecCost, fRecCostMax;  /* what copying the recorded frames took (mach_absolute_time), and the worst */
	uint32_t        fRecCosted;             /* ... of how many frames: a line every 120 */

	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	void publishModes(void);
	void publishRefresh(void);
	MiniIOSurface * defaultSurface(void);
	void present(const uint8_t * swap);
	void show(const uint8_t * swap, MiniIOSurface ** surfaces);
	void flipStart(void);
	void flipSettle(void);
	unsigned flipBack(void);
	void flipShow(unsigned buffer);
	void pipeScaled(MiniIOSurface * s);
	void pipeUnscaled(void);
	void flipShowSurface(MiniIOSurface * s, uint64_t address);
	MiniIOSurface * scanoutOf(const uint8_t * swap, MiniIOSurface ** surfaces, uint64_t * address);
	void settle(const uint8_t * swap, MiniIOSurface ** surfaces);
	bool fSettling;                 /* drawing the last frame again, filtered (fb_filter=2) */
	bool fFilterFrame;              /* this frame came slowly: filtered as it is (fb_filter=2) */
	void presenter(void);
	static void presenterMain(void * self, wait_result_t result);
	void reportFrameTimes(void);
	void drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst);
	void drawRows(const struct RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow);
	static void helperMain(void * self, wait_result_t result);
	static void beamProbeMain(void * self, wait_result_t result);
	void beamProbe(void);
	static void dpuProbeMain(void * self, wait_result_t result);
	void dpuProbe(void);
	uint64_t beamNextScan(uint64_t now);
	void beamWait(const struct RowJob * job, int32_t lastRow);
	void beamShareDone(const struct RowJob * job, unsigned share, int32_t firstRow, int32_t lastRow, uint64_t began);
	/* the scaling shared out (fb_threads): fThreads drawers, the presenter and fThreads - 1 helpers */
	unsigned        fThreads;
	IOLock *        fHelperLock;
	const struct RowJob * fHelperJob;
	uint64_t        fHelperGeneration;
	unsigned        fHelpersBusy, fHelpersStarted;
	uint32_t *      fHelperBlend[7];
	void record(MiniIOSurface * s);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

static void
setNumber(OSDictionary * dict, const char * key, uint64_t value)
{
	OSNumber * n = OSNumber::withNumber(value, 32);

	if (n != NULL) {
		dict->setObject(key, n);
		n->release();
	}
}

/*
 * The modes of the display, the way CoreAnimation reads them (the properties TimingElements
 * and ColorElements; without a mode it draws nothing). One timing, the panel's size at
 * 60 Hz (boot-arg fb_hz=N: at N), with one colour mode, 8-bit RGB. The identifiers are what "the current mode"
 * (block 0x40) answers with.
 */
#define kFBTimingID     1
#define kFBColorID      1

/*
 * The refresh the window server clocks its frames by: the property IOMFBDisplayRefresh, a dictionary of the shortest
 * interval between refreshes, the longest, and the step between them (QuartzCore, windowserver-apple-display.cpp:
 * displayMinRefreshInterval, displayRefreshStepMachTime; CoreMedia's FPSupport: displayMaxRefreshInterval,
 * displayRefreshStep). Without it CoreAnimation takes a built-in panel for a 60 Hz one whatever its timing says: the
 * mode it makes is "internal_panel (fixed)" at 60, UIScreen's maximumFramesPerSecond is 60, and frames came at 60 on
 * the 120 Hz panel (userland/src/fps_info.m, 30 October).
 * The intervals are in units of 2^-32 of a second (32.32 fixed point), not in mach_absolute_time's: given 1/120 s in
 * the phone's ticks (160000 of 19.2 MHz) CoreAnimation answered a refresh rate of 26844 a second, which is
 * 2^32 / 160000. Only the step whose name says MachTime is in ticks. This panel does not vary its rate, so all of
 * them are the one interval, fb_hz's.
 */
void
IOMobileFramebuffer::publishRefresh(void)
{
	OSDictionary * refresh = OSDictionary::withCapacity(4);
	uint32_t told = gCARefreshHz >= 1 && gCARefreshHz <= 480 ? gCARefreshHz : refreshHz();
	uint64_t interval = (1ULL << 32) / told, ticks;

	if (refresh == NULL) {
		return;
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC / told, &ticks);
	setNumber(refresh, "displayMinRefreshInterval", interval);
	setNumber(refresh, "displayMaxRefreshInterval", interval);
	setNumber(refresh, "displayRefreshStep", interval);
	setNumber(refresh, "displayRefreshStepMachTime", ticks);
	setProperty("IOMFBDisplayRefresh", refresh);
	refresh->release();
	IOLog("MiniIOMobileFramebuffer: IOMFBDisplayRefresh: %u Hz (the panel: %u), an interval of %llu (2^-32 s), %llu ticks\n",
	    told, refreshHz(), interval, ticks);
}

void
IOMobileFramebuffer::publishModes(void)
{
	OSDictionary * timing = OSDictionary::withCapacity(8);
	OSDictionary * horizontal = OSDictionary::withCapacity(4);
	OSDictionary * vertical = OSDictionary::withCapacity(4);
	OSDictionary * color = OSDictionary::withCapacity(8);
	OSArray * timings = OSArray::withCapacity(1);
	OSArray * colors = OSArray::withCapacity(1);
	const uint32_t rate = refreshHz() << 16;                /* 16.16 fixed point */

	if (timing == NULL || horizontal == NULL || vertical == NULL || color == NULL || timings == NULL || colors == NULL) {
		return;
	}
	setNumber(color, "ID", kFBColorID);
	setNumber(color, "PixelEncoding", 0);                   /* RGB 4:4:4 */
	setNumber(color, "Depth", 8);
	setNumber(color, "Colorimetry", 1);
	setNumber(color, "EOTF", 1);
	setNumber(color, "DynamicRange", 0);
	setNumber(color, "Score", 1);
	color->setObject("IsVirtual", kOSBooleanFalse);
	colors->setObject(color);

	setNumber(horizontal, "Active", fWidth);
	setNumber(horizontal, "Total", fWidth);
	setNumber(horizontal, "SyncRate", rate);
	setNumber(horizontal, "PreciseSyncRate", rate);
	setNumber(vertical, "Active", fHeight);
	setNumber(vertical, "Total", fHeight);
	setNumber(vertical, "SyncRate", rate);
	setNumber(vertical, "PreciseSyncRate", rate);
	setNumber(timing, "ID", kFBTimingID);
	setNumber(timing, "Score", 1);
	timing->setObject("IsVirtual", kOSBooleanFalse);
	timing->setObject("IsOverscanned", kOSBooleanFalse);
	timing->setObject("HorizontalAttributes", horizontal);
	timing->setObject("VerticalAttributes", vertical);
	timing->setObject("ColorModes", colors);
	timings->setObject(timing);

	setProperty("TimingElements", timings);
	setProperty("ColorElements", colors);
	publishRefresh();
	OSSafeReleaseNULL(timings);
	OSSafeReleaseNULL(colors);
	OSSafeReleaseNULL(timing);
	OSSafeReleaseNULL(horizontal);
	OSSafeReleaseNULL(vertical);
	OSSafeReleaseNULL(color);
}

bool
IOMobileFramebuffer::start(IOService * provider)
{
	thread_t thread;

	if (!IOService::start(provider)) {
		return false;
	}
	if (vinfo.v_baseaddr == 0 || vinfo.v_width == 0 || vinfo.v_height == 0 || vinfo.v_depth != 32) {
		IOLog("MiniIOMobileFramebuffer: no usable boot framebuffer (%ux%u, depth %u)\n", vinfo.v_width, vinfo.v_height,
		    vinfo.v_depth);
		return false;
	}
	if (gBeam != 0 && kernel_thread_start(beamProbeMain, this, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "the panel's scan: looked at");
		thread_deallocate(thread);
	}
	if (gMeasure && kernel_thread_start(measurePanel, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	if (gDpuProbe && kernel_thread_start(dpuProbeMain, this, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "the display controller's pipes: looked at");
		thread_deallocate(thread);
	}
	fLock = IOLockAlloc();
	fSwapLock = IOLockAlloc();
	if (panel_thread_start(&IOMobileFramebuffer::presenterMain, this, &thread) != KERN_SUCCESS) {
		IOLog("MiniIOMobileFramebuffer: no thread to put frames on the panel with\n");
		return false;
	}
	thread_set_thread_name(thread, "frames to the panel");
	thread_deallocate(thread);
	fThreads = gThreads >= 1 && gThreads <= 8 ? gThreads : 1;
	fHelperLock = IOLockAlloc();
	for (unsigned i = 0; i + 1 < fThreads; i++) {
		if (panel_thread_start(&IOMobileFramebuffer::helperMain, this, &thread) != KERN_SUCCESS) {
			fThreads = i + 1;
			break;
		}
		thread_set_thread_name(thread, "frames to the panel: a helper");
		thread_deallocate(thread);
	}
	fBase = (uint8_t *) vinfo.v_baseaddr;
	fPanelWidth = vinfo.v_width;
	fPanelHeight = vinfo.v_height;
	fRowBytes = vinfo.v_rowbytes;
	fWidth = gFBWidth ? gFBWidth : fPanelWidth;
	fHeight = gFBHeight ? gFBHeight : fPanelHeight;
	if (gFBScale != 0 && gFBScale != kFBDefaultScale) {
		static const char * const places[][2] = { { "/chosen", "display-scale" }, { "/product", "artwork-scale-factor" } };
		uint32_t scale = gFBScale;

		if (gFBSubtype == 0) {
			fWidth = kFBPointsWide * scale;
			fHeight = kFBPointsHigh * scale;
		} else {
			IORegistryEntry * product = IORegistryEntry::fromPath("/product", gIODTPlane);
			uint32_t subtype = gFBSubtype;

			if (product != NULL) {
				product->setProperty("artwork-device-subtype", &subtype, sizeof(subtype));
				product->release();
			}
		}
		/* what the loader's device tree says about the scale is where MobileGestalt has it from */
		for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
			IORegistryEntry * node = IORegistryEntry::fromPath(places[i][0], gIODTPlane);

			if (node != NULL) {
				node->setProperty(places[i][1], &scale, sizeof(scale));
				node->release();
			}
		}
	}
	fColumn = IONewZero(uint32_t, fPanelWidth);
	fColumnWeight = IONewZero(uint16_t, fPanelWidth);
	fDiff = gDiff != 0;
	fDiffLeft = fDiffTop = ~0u;
	IOLog("MiniIOMobileFramebuffer: display %ux%u on a panel of %ux%u (%u bytes per row)\n", fWidth, fHeight,
	    fPanelWidth, fPanelHeight, fRowBytes);
	fDraw = fBase;
	fBasePhys = fDrawPhys = vinfo.v_physaddr != 0 ? (uint64_t) vinfo.v_physaddr : kvtophys((vm_offset_t) fBase);
	bzero(fFlipMemory, sizeof(fFlipMemory));
	bzero(fFlipVirt, sizeof(fFlipVirt));
	bzero(fFlipPhys, sizeof(fFlipPhys));
	fFlipCount = 0;
	fFront = 0;
	fPending = FLIP_NONE;
	fFlipBit = 0;
	fFlipChecks = 0;
	fStatFlips = fStatFlushLate = fStatUnderruns = fStatSettleZero = 0;
	fStatSettleWaitUs = 0;
	fPipeRegs = fCtlRegs = fMdpTopRegs = NULL;
	flipStart();
	dsiBlStart();

	if (gRecSeconds != 0) {
		/* one piece of physical memory: the loader will send it over USB as it lies */
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, (mach_vm_size_t) gRecMegabytes << 20, ~0ULL);

		if (memory != NULL) {
			struct rec_header * header = (struct rec_header *) memory->getBytesNoCopy();

			fRecBase = (uint8_t *) header;
			fRecSize = (uint64_t) gRecMegabytes << 20;
			fRecUsed = sizeof(*header);
			bzero(header, sizeof(*header));
			memcpy(header->magic, "RWREC003", 8);
			header->width = fWidth / REC_STEP;
			header->height = fHeight / REC_STEP;
			loader_recording[0] = memory->getPhysicalSegment(0, NULL);
			loader_recording[1] = fRecUsed;
			loader_recording[2] = (uint64_t) (uintptr_t) fRecBase;
			IOLog("MiniIOMobileFramebuffer: recording %u s of the screen at %ux%u from second %u, into %u MB at %#llx%s\n",
			    gRecSeconds, header->width, header->height, gRecStart, gRecMegabytes, loader_recording[0],
			    gRecRing ? ", the last of it kept (rec_ring)" : "");
		} else {
			IOLog("MiniIOMobileFramebuffer: no memory for a recording of %u MB\n", gRecMegabytes);
		}
	}

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	/* for who draws with the GPU (userland/src/eagl.c): a frame need not be waited for before it is handed over */
	setProperty("HakiosWaitsForGPU", kOSBooleanTrue);
	publishModes();
	setName("disp0");
	registerService();
	return true;
}

/*
 * Are the first `rows` rows of a surface, `columns` 32-bit pixels of each, inside the memory it
 * has? Its stride, element height and size come from whoever made it, so they are checked here,
 * before anything reads the rows: in 64 bits, so that nothing wraps.
 */
static bool
surfaceHolds(const MiniIOSurface * s, uint64_t rows, uint64_t columns)
{
	if (rows == 0 || columns == 0) {
		return true;
	}
	return (uint64_t) s->info.offset + (rows - 1) * s->info.bytesPerRow + columns * 4 <= s->info.allocSize;
}

/* Keep a small copy of the frame that is about to be shown (the surface is the whole screen). */
void
IOMobileFramebuffer::record(MiniIOSurface * s)
{
	struct rec_header * header = (struct rec_header *) fRecBase;
	uint64_t now = mach_absolute_time(), since_first, since_start = 0, frame_size;
	struct rec_frame * frame;
	uint8_t * to;

	if (fFirstFrame == 0) {
		fFirstFrame = now;
	}
	if (fRecBase == NULL || fRecDone || s->info.width < fWidth || s->info.height < fHeight) {
		return;
	}
	/* a surface whose rows do not fit in its memory is not read */
	if (!surfaceHolds(s, fHeight, fWidth)) {
		return;
	}
	absolutetime_to_nanoseconds(now - fFirstFrame, &since_first);
	if (since_first < (uint64_t) gRecStart * NSEC_PER_SEC) {
		return;
	}
	if (fRecFirst == 0) {
		uint64_t began;

		fRecFirst = now;
		absolutetime_to_nanoseconds(now, &began);
		header->began = began;
		IOLog("MiniIOMobileFramebuffer: the recording begins at %llu.%03llu s of the kernel's time (mach_absolute_time)\n",
		    began / NSEC_PER_SEC, began / NSEC_PER_MSEC % 1000);
	}
	absolutetime_to_nanoseconds(now - fRecFirst, &since_start);
	frame_size = sizeof(*frame) + (uint64_t) header->width * header->height * 3;
	if (since_start > (uint64_t) gRecSeconds * NSEC_PER_SEC || (fRecUsed + frame_size > fRecSize && !gRecRing)) {
		fRecDone = true;
		IOLog("MiniIOMobileFramebuffer: recording finished: %u frames, %llu MB\n", header->frames, fRecUsed >> 20);
		return;
	}
	if (fRecUsed + frame_size > fRecSize) {
		/* (rec_ring) round again: over the oldest, which is the next one */
		fRecUsed = sizeof(*header);
		fRecWrapped = true;
	}
	frame = (struct rec_frame *) (fRecBase + fRecUsed);
	frame->nanoseconds = since_start;
	to = (uint8_t *) (frame + 1);
	for (uint32_t y = 0; y < header->height; y++) {
		const uint32_t * from = (const uint32_t *) (s->pixels() + (size_t) (y * REC_STEP + 1) * s->info.bytesPerRow);

		for (uint32_t x = 0; x < header->width; x++) {
			uint32_t pixel = from[x * REC_STEP + 1];        /* B G R A in memory */

			*to++ = (uint8_t) (pixel >> 16);
			*to++ = (uint8_t) (pixel >> 8);
			*to++ = (uint8_t) pixel;
		}
	}
	fRecUsed += frame_size;
	/* what the copy cost: it runs in the display's thread, between one frame and the next */
	now = mach_absolute_time() - now;
	fRecCost += now;
	fRecCostMax = now > fRecCostMax ? now : fRecCostMax;
	if (++fRecCosted == 120) {
		IOLog("MiniIOMobileFramebuffer: recording a frame took %llu us on average, %llu at worst (the last 120)\n",
		    micros(fRecCost) / 120, micros(fRecCostMax));
		fRecCost = fRecCostMax = 0;
		fRecCosted = 0;
	}
	if (!fRecWrapped) {
		header->frames++;
		loader_recording[1] = fRecUsed;
	} else {
		/* the memory full of frames: all of them are handed over, from the one after this */
		header->oldest = (uint32_t) ((fRecUsed - sizeof(*header)) / frame_size);
		if (header->oldest >= header->frames) {
			header->oldest = 0;
		}
		loader_recording[1] = sizeof(*header) + (uint64_t) header->frames * frame_size;
	}
}

MiniIOSurface *
IOMobileFramebuffer::defaultSurface(void)
{
	IOLockLock(fLock);
	if (fDefaultSurface == NULL) {
		fDefaultSurface = MiniIOSurfaceCreateSimple(fWidth, fHeight, FOURCC('B', 'G', 'R', 'A'));
	}
	IOLockUnlock(fLock);
	return fDefaultSurface;
}

/*
 * Two pixels mixed: `w` of 256 of the second. Two of the four channels at a time, in one word.
 */
static inline uint32_t
blend(uint32_t a, uint32_t b, uint32_t w)
{
	uint32_t rb = ((a & 0xff00ff) * (256 - w) + (b & 0xff00ff) * w) >> 8 & 0xff00ff;
	uint32_t ga = ((a >> 8 & 0xff00ff) * (256 - w) + (b >> 8 & 0xff00ff) * w) & 0xff00ff00;

	return rb | ga;
}

/*
 * A pixel at `scale` of 256 of its brightness (fb_brightness): the picture is dimmed, the panel's own
 * brightness is left as the boot loader set it. Two of the four channels at a time, as in blend().
 */
static inline uint32_t
dimmed(uint32_t c, uint32_t scale)
{
	if (scale >= 256) {
		return c;
	}
	uint32_t rb = ((c & 0xff00ff) * scale >> 8) & 0xff00ff;
	uint32_t ga = (((c >> 8) & 0xff00ff) * scale >> 8) & 0xff00ff;

	return rb | ga << 8;
}

/*
 * Where the middle of the `i`th of `out` pixels falls among `in` of them, in 256ths of a pixel,
 * kept within the first and the last.
 */
static inline int64_t
sample_at(int64_t i, int64_t in, int64_t out)
{
	int64_t at = ((2 * i + 1) * in - out) * 128 / out;

	return at < 0 ? 0 : at > (in - 1) * 256 ? (in - 1) * 256 : at;
}

/*
 * The rows of one layer, from `y0` to `y1` (panel rows), as drawLayer() has worked them out:
 * scaling a whole frame takes one processor some 9 ms, so with boot-arg fb_threads=N it is shared
 * out between N of them, each with rows of its own and a row of blending of its own.
 */
/* A layer's rectangle on the panel, in pixels, further out than this is not drawn (the panel is a few thousand wide). */
#define DST_LIMIT       (1 << 24)

struct RowJob {
	const uint8_t * pixels;
	uint32_t        stride;
	int32_t         sx, sy, sw, sh, px0, py0, px1, py1, cx0, cx1;
	int32_t         ry0, ry1;       /* the rows of the rectangle that are on the panel: all that is looked at, whatever its size */
	bool            filter, unscaled;
	uint64_t        scan;           /* fb_beam: when the scan that is to show the frame begins (0: write at once) */
};

void
IOMobileFramebuffer::drawRows(const RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow)
{
	const uint8_t * pixels = job->pixels;
	uint32_t stride = job->stride;
	int32_t sx = job->sx, sy = job->sy, sw = job->sw, sh = job->sh;
	int32_t px0 = job->px0, py0 = job->py0, px1 = job->px1, py1 = job->py1, cx0 = job->cx0, cx1 = job->cx1;
	bool filter = job->filter;
	uint32_t scale = (gDsiBlActive || gBrightness >= 100) ? 256 : gBrightness * 256 / 100;

	for (int32_t y = y0; y < y1; y++) {
		const uint32_t * from;
		uint32_t * to;

		if (y < 0 || (uint32_t) y >= fPanelHeight) {
			continue;
		}
		to = (uint32_t *) (fDraw + (size_t) y * fRowBytes);
		if (job->unscaled) {
			/* not scaled at all */
			const uint32_t * fromRow = (const uint32_t *) (pixels + (size_t) (sy + y - py0) * stride + (size_t) sx * 4);

			if (scale >= 256) {
				memcpy(to + px0, fromRow, (size_t) sw * 4);
			} else {
				for (int32_t x = 0; x < sw; x++) {
					to[px0 + x] = dimmed(fromRow[x], scale);
				}
			}
			continue;
		}
		if (filter) {
			int64_t at = sample_at(y - py0, sh, py1 - py0);
			uint32_t row = (uint32_t) (at >> 8), weight = (uint32_t) (at & 255);
			const uint32_t * upper = (const uint32_t *) (pixels + (size_t) (sy + row) * stride) + sx;

			if (weight == 0 || row + 1 >= (uint32_t) sh) {
				from = upper;
			} else {
				const uint32_t * lower = (const uint32_t *) (pixels + (size_t) (sy + row + 1) * stride) + sx;
				uint32_t first = fColumn[cx0], last = fColumn[cx1 - 1] + 1 < (uint32_t) sw ? fColumn[cx1 - 1] + 1 : fColumn[cx1 - 1];

				uint32_t * __restrict mixed = blendRow;

				for (uint32_t c = first; c <= last; c++) {
					uint32_t a = upper[c], b = lower[c];

					mixed[c] = a == b ? a : blend(a, b, weight);           /* (most of a screen is the same as next to it) */
				}
				from = blendRow;
			}
		} else {
			from = (const uint32_t *) (pixels + (size_t) (sy + (int64_t) (y - py0) * sh / (py1 - py0)) * stride);
		}
		if (fDiff) {
			for (int32_t x = cx0; x < cx1; x++) {
				uint32_t value = filter ? blend(from[fColumn[x]], from[fColumn[x] + (fColumnWeight[x] != 0)], fColumnWeight[x]) :
				    from[fColumn[x]];

				if (to[x] != value) {
					fDiffPixels++;
					fDiffLeft = (uint32_t) x < fDiffLeft ? (uint32_t) x : fDiffLeft;
					fDiffRight = (uint32_t) x > fDiffRight ? (uint32_t) x : fDiffRight;
					fDiffTop = (uint32_t) y < fDiffTop ? (uint32_t) y : fDiffTop;
					fDiffBottom = (uint32_t) y > fDiffBottom ? (uint32_t) y : fDiffBottom;
				}
			}
		}
		if (filter) {
			const uint32_t * __restrict column = fColumn + cx0;
			const uint16_t * __restrict weights = fColumnWeight + cx0;
			uint32_t * __restrict out = to + cx0;

			for (uint32_t i = 0, n = (uint32_t) (cx1 - cx0); i < n; i++) {
				uint32_t c = column[i], w = weights[i], a = from[c];

				out[i] = dimmed(w == 0 || a == from[c + 1] ? a : blend(a, from[c + 1], w), scale);
			}
		} else {
			for (int32_t x = cx0; x < cx1; x++) {
				to[x] = dimmed(from[fColumn[x]], scale);
			}
		}
	}
}

/* A helper of the scaling (fb_threads): waits for rows to do, does them, says so. */
void
IOMobileFramebuffer::helperMain(void * self, wait_result_t result __unused)
{
	IOMobileFramebuffer * fb = (IOMobileFramebuffer *) self;
	unsigned index;
	uint64_t done = 0;

	IOLockLock(fb->fHelperLock);
	index = fb->fHelpersStarted++;
	IOLockUnlock(fb->fHelperLock);
	for (;;) {
		const RowJob * job;
		int32_t rows, y0, y1;
		uint32_t * blend;

		IOLockLock(fb->fHelperLock);
		while (fb->fHelperGeneration == done) {
			IOLockSleep(fb->fHelperLock, &fb->fHelperGeneration, THREAD_UNINT);
		}
		done = fb->fHelperGeneration;
		job = fb->fHelperJob;
		IOLockUnlock(fb->fHelperLock);
		/* share index + 1 of fThreads (the presenter takes share 0) */
		rows = job->ry1 - job->ry0;
		y0 = job->ry0 + (int32_t) ((int64_t) rows * (index + 1) / fb->fThreads);
		y1 = job->ry0 + (int32_t) ((int64_t) rows * (index + 2) / fb->fThreads);
		blend = fb->fHelperBlend[index];
		fb->beamWait(job, y1);
		{
			uint64_t began = mach_absolute_time();

			fb->drawRows(job, y0, y1, blend);
			fb->beamShareDone(job, index + 1, y0, y1, began);
		}
		IOLockLock(fb->fHelperLock);
		fb->fHelpersBusy--;
		if (fb->fHelpersBusy == 0) {
			IOLockWakeup(fb->fHelperLock, &fb->fHelpersBusy, true);
		}
		IOLockUnlock(fb->fHelperLock);
	}
}

/* fb_beam: whether the interface's counters count as they should, and how many lines and how long a scan is. */
void
IOMobileFramebuffer::beamProbeMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->beamProbe();
}

void
IOMobileFramebuffer::beamProbe(void)
{
	vm_offset_t intf;
	uint32_t first, frames, line, lines = 0, smallest = ~0u;
	uint64_t began, ended, until;

	IOSleep(1000);          /* (the panel is already scanning the boot framebuffer: the flip needs its lines early) */
	intf = panelInterface();
	if (intf == 0) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: no display interface known for this SoC (fb_intf=): frames stay on their beat\n");
		return;
	}
	if (!(*(volatile uint32_t *)(intf + INTF_TIMING_ENGINE_EN) & 1)) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: the interface's timing engine is off: frames stay on their beat\n");
		return;
	}
	/* a whole number of scans, from one frame's start to another's */
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &until);
	until += mach_absolute_time();
	while (*(volatile uint32_t *)(intf + INTF_FRAME_COUNT) == first && mach_absolute_time() < until) {
	}
	began = mach_absolute_time();
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &until);
	until += began;
	while (mach_absolute_time() < until) {
		line = *(volatile uint32_t *)(intf + INTF_LINE_COUNT);
		lines = line > lines ? line : lines;
		smallest = line < smallest ? line : smallest;
	}
	IOSleep(450);
	frames = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &until);
	until += mach_absolute_time();
	while (*(volatile uint32_t *)(intf + INTF_FRAME_COUNT) == frames && mach_absolute_time() < until) {
	}
	ended = mach_absolute_time();
	frames = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT) - first;
	if (frames == 0 || lines < fPanelHeight || lines > fPanelHeight * 2 || smallest > fPanelHeight / 4) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: the interface's counters do not count as they should (%u frames, lines %u to %u): "
		    "frames stay on their beat\n", frames, smallest, lines);
		return;
	}
	fBeamLines = lines + 1;
	fBeamPeriod = (ended - began) / frames;
	absolutetime_to_nanoseconds(fBeamPeriod, &began);
	IOLog("MiniIOMobileFramebuffer: fb_beam: the panel's scan is %u lines, %llu us: frames are written behind it from now on\n",
	    fBeamLines, began / NSEC_PER_USEC);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	fBeamIntf = intf;
}

/* When the next scan the frame can be whole for begins: the first share has to be written before that scan reaches it. */
uint64_t
IOMobileFramebuffer::beamNextScan(uint64_t now)
{
	uint32_t line = *(volatile uint32_t *)(fBeamIntf + INTF_LINE_COUNT);
	uint64_t scan = now - fBeamPeriod * (line < fBeamLines ? line : fBeamLines - 1) / fBeamLines + fBeamPeriod;
	/*
	 * The first share is written from its top down about as fast as the scan reads it, so it may begin just before the
	 * scan does: by what it takes longer than the scan takes over the same rows, and a little. (Its whole time as a
	 * margin lost a frame in eight: each too late for one scan waits for the next, and all behind it with it.)
	 */
	uint64_t over = fThreads != 0 ? fBeamPeriod / fThreads : 0;
	uint64_t margin = (fBeamShare > over ? fBeamShare - over : 0) + fBeamPeriod / 16;
	bool missed = false;

	if (now + margin > scan) {
		scan += fBeamPeriod;
		missed = true;
	}
	/* (one frame a scan: the last frame's scan has its own) */
	while (fBeamScan != 0 && scan < fBeamScan + fBeamPeriod / 2) {
		scan += fBeamPeriod;
	}
	fStatScans++;
	fStatScansMissed += missed;
	return scan;
}

/* fb_beam: a share of the rows that ends at lastRow waits for the scan before the frame's to have passed it. */
void
IOMobileFramebuffer::beamWait(const struct RowJob * job, int32_t lastRow)
{
	if (job->scan != 0) {
		/* (the lines of the blanking are counted before the first row, as far as one can tell: taken as a margin either way) */
		uint64_t lines = (uint64_t) lastRow + (fBeamLines - fPanelHeight);
		uint64_t passed = job->scan - fBeamPeriod + fBeamPeriod * lines / fBeamLines;

		if (mach_absolute_time() < passed) {
			clock_delay_until(passed);
		}
	}
}

/* fb_beam: what a share of the rows did against the scan it is for (a frame torn at the share's edge is seen here, not in a screenshot). */
void
IOMobileFramebuffer::beamShareDone(const struct RowJob * job, unsigned share, int32_t firstRow, int32_t lastRow, uint64_t began)
{
	uint64_t now = mach_absolute_time();

	__atomic_fetch_add(&fStatShareTime[share], now - began, __ATOMIC_RELAXED);
	__atomic_fetch_add(&fStatShares[share], 1, __ATOMIC_RELAXED);
	if (job->scan != 0) {
		uint64_t blank = fBeamLines - fPanelHeight;
		uint64_t top = job->scan + fBeamPeriod * ((uint64_t) firstRow + blank) / fBeamLines;
		uint64_t bottom = job->scan + fBeamPeriod * ((uint64_t) lastRow + blank) / fBeamLines;

		if (began > top || now > bottom) {
			__atomic_fetch_add(&fStatShareTorn[share], 1, __ATOMIC_RELAXED);
		} else if (now > top) {
			__atomic_fetch_add(&fStatShareClose[share], 1, __ATOMIC_RELAXED);
		}
	}
}

/* fb_dpu: read-only: which pipe scans out, from where, and with what stride (see the comment at fb_dpu). */
void
IOMobileFramebuffer::dpuProbeMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->dpuProbe();
}

void
IOMobileFramebuffer::dpuProbe(void)
{
	IOSleep(5000);
	uint64_t phys = kvtophys((vm_offset_t) fBase);
	vm_offset_t mdss = ml_io_map(MDSS_MDP_PHYSICAL, MDSS_MDP_SIZE);
	struct { const char * name; uint32_t off; } pipes[] = { { "vig", SSPP_VIG_OFF }, { "dma", SSPP_DMA_OFF } };

	if (mdss == 0) {
		hakios_tl("fb_dpu: could not map the display controller\n");
		return;
	}
	hakios_tl("fb_dpu: the panel's memory is at %#llx, %ux%u, %u bytes a row\n", phys, fPanelWidth, fPanelHeight, fRowBytes);
	for (unsigned i = 0; i < sizeof(pipes) / sizeof(pipes[0]); i++) {
		volatile uint32_t * p = (volatile uint32_t *) (mdss + pipes[i].off);

		hakios_tl("fb_dpu: %s: address %#x, stride %#x, size %#x, xy %#x, format %#x, op mode %#x (its memory %s the panel's)\n",
		    pipes[i].name, p[SSPP_SRC0_ADDR / 4], p[SSPP_SRC0_STRIDE / 4], p[SSPP_SRC_SIZE / 4], p[SSPP_SRC_XY / 4],
		    p[SSPP_SRC_FORMAT / 4], p[SSPP_SRC_OP_MODE / 4],
		    (uint64_t) p[SSPP_SRC0_ADDR / 4] == phys ? "is" : "is not");
	}
	hakios_tl("fb_dpu: mixer at mdss+%#x: op mode %#x, out size %#x\n", MIXER_OFF,
	    *(volatile uint32_t *) (mdss + MIXER_OFF + 0x00), *(volatile uint32_t *) (mdss + MIXER_OFF + LM_OUT_SIZE));
}

/*
 * Put a rectangle of a 32-bit surface on the screen. `dst` is in display coordinates; the
 * panel may be of another size, and the layer itself may be scaled: both are done in one
 * step, bilinear (or nearest neighbour: fb_filter=0).
 */
void
IOMobileFramebuffer::drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst)
{
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, py0, px1, py1, cx0, cx1;
	bool filter = gFilter == 1 || (gFilter == 2 && (fSettling || fFilterFrame));
	RowJob job;

	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) s->info.width;
		sh = (int32_t) s->info.height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	if (sx < 0 || sy < 0 || (uint32_t) (sx + sw) > s->info.width || (uint32_t) (sy + sh) > s->info.height) {
		return;
	}
	/* the rows and columns named must be in the surface's memory, whatever stride and size it was made with */
	if (!surfaceHolds(s, (uint32_t) (sy + sh), (uint32_t) (sx + sw))) {
		return;
	}
	/*
	 * the rectangle on the panel, worked out in 64 bits: the request's numbers are the caller's, and a
	 * rectangle of billions of rows is not drawn (nor looked at row by row)
	 */
	int64_t qx0 = (int64_t) dx * fPanelWidth / fWidth;
	int64_t qy0 = (int64_t) dy * fPanelHeight / fHeight;
	int64_t qx1 = ((int64_t) dx + dw) * fPanelWidth / fWidth;
	int64_t qy1 = ((int64_t) dy + dh) * fPanelHeight / fHeight;

	if (qx0 < -DST_LIMIT || qy0 < -DST_LIMIT || qx1 > DST_LIMIT || qy1 > DST_LIMIT) {
		return;
	}
	px0 = (int32_t) qx0;
	py0 = (int32_t) qy0;
	px1 = (int32_t) qx1;
	py1 = (int32_t) qy1;
	if (px1 <= px0 || py1 <= py0) {
		return;
	}
	/* nothing of it on the panel: nothing to draw (and the columns below are only worked out for ones that are) */
	if (px1 <= 0 || px0 >= (int32_t) fPanelWidth || py1 <= 0 || py0 >= (int32_t) fPanelHeight) {
		return;
	}
	/* (blending, a row of the picture mixed from two: room for it, for every one who draws rows) */
	if (filter && fBlendRowSize < (uint32_t) sw) {
		if (fBlendRow != NULL) {
			IODelete(fBlendRow, uint32_t, fBlendRowSize);
		}
		for (unsigned i = 0; i + 1 < fThreads; i++) {
			if (fHelperBlend[i] != NULL) {
				IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
			}
		}
		fBlendRowSize = (uint32_t) sw;
		fBlendRow = IONew(uint32_t, fBlendRowSize);
		bool allocated = fBlendRow != NULL;

		for (unsigned i = 0; i + 1 < fThreads; i++) {
			fHelperBlend[i] = IONew(uint32_t, fBlendRowSize);
			allocated = allocated && fHelperBlend[i] != NULL;
		}
		if (!allocated) {
			/* every array that did get made is given back at the size it was made with, so that no later growth frees one with the wrong size */
			if (fBlendRow != NULL) {
				IODelete(fBlendRow, uint32_t, fBlendRowSize);
				fBlendRow = NULL;
			}
			for (unsigned i = 0; i + 1 < fThreads; i++) {
				if (fHelperBlend[i] != NULL) {
					IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
					fHelperBlend[i] = NULL;
				}
			}
			fBlendRowSize = 0;
		}
	}
	filter = filter && fBlendRow != NULL;
	/* which pixel of a source row each pixel of a panel row takes: worked out once, not 2.6 million times */
	cx0 = px0 < 0 ? 0 : px0;
	cx1 = (uint32_t) px1 > fPanelWidth ? (int32_t) fPanelWidth : px1;
	for (int32_t x = cx0; x < cx1; x++) {
		if (filter) {
			int64_t at = sample_at(x - px0, sw, px1 - px0);

			fColumn[x] = (uint32_t) (at >> 8);              /* (in the blended row: from sx on) */
			fColumnWeight[x] = (uint16_t) (fColumn[x] + 1 < (uint32_t) sw ? at & 255 : 0);
		} else {
			fColumn[x] = (uint32_t) (sx + (int64_t) (x - px0) * sw / (px1 - px0));
		}
	}
	job.pixels = s->pixels();
	job.stride = s->info.bytesPerRow;
	job.sx = sx;
	job.sy = sy;
	job.sw = sw;
	job.sh = sh;
	job.px0 = px0;
	job.py0 = py0;
	job.px1 = px1;
	job.py1 = py1;
	job.cx0 = cx0;
	job.cx1 = cx1;
	job.ry0 = py0 < 0 ? 0 : py0;
	job.ry1 = py1 > (int32_t) fPanelHeight ? (int32_t) fPanelHeight : py1;
	job.filter = filter;
	job.unscaled = px1 - px0 == sw && py1 - py0 == sh && px0 >= 0 && (uint32_t) px1 <= fPanelWidth;
	/* with flipping the rows are written where the panel is not reading: no scan to keep behind */
	job.scan = fFlipCount >= 2 ? 0 : (fSettling ? 0 : fBeamScan);
	if (fThreads <= 1 || fDiff || fHelpersStarted + 1 < fThreads) {
		drawRows(&job, job.ry0, job.ry1, fBlendRow);
		return;
	}
	/* shared out: the helpers take their rows, this thread the first share, then waits for them */
	IOLockLock(fHelperLock);
	fHelperJob = &job;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	{
		int32_t last = job.ry0 + (int32_t) ((int64_t) (job.ry1 - job.ry0) / fThreads);
		uint64_t wrote;

		beamWait(&job, last);
		wrote = mach_absolute_time();
		drawRows(&job, job.ry0, last, fBlendRow);
		beamShareDone(&job, 0, job.ry0, last, wrote);
		wrote = mach_absolute_time() - wrote;
		/* (on the average, lately: one preempted now and then is no reason to give up a scan every time) */
		fBeamShare += (int64_t) (wrote - fBeamShare) / 8;
	}
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
}

/*
 * How evenly the frames of the last seconds came: how many followed the one before within the
 * time of one refresh at 120, 60, 40 and 30 a second, and the times half and 95 in 100 of them
 * stayed under. With the lock held.
 */
void
IOMobileFramebuffer::reportFrameTimes(void)
{
	static const uint32_t limits[] = { 10, 18, 26, 35, FRAME_TIMES + 1 };
	uint32_t within[sizeof(limits) / sizeof(limits[0])] = { 0 }, total = 0, sum = 0, half = 0, most = 0;

	for (uint32_t ms = 0; ms <= FRAME_TIMES; ms++) {
		for (uint32_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
			if (ms < limits[i]) {
				within[i] += fFrameTimes[ms];
				break;
			}
		}
		total += fFrameTimes[ms];
	}
	for (uint32_t ms = 0; ms <= FRAME_TIMES && total != 0; ms++) {
		sum += fFrameTimes[ms];
		if (half == 0 && 2 * sum >= total) {
			half = ms + 1;
		}
		if (most == 0 && 100 * sum >= 95 * total) {
			most = ms + 1;
		}
	}
	if (total != 0) {
		IOLog("MiniIOMobileFramebuffer: from one frame to the next: %u times under 10 ms, %u under 18, %u under 26, %u under 35, "
		    "%u longer (the longest %u ms); half under %u ms, 95 in 100 under %u ms; %u pauses\n", within[0], within[1],
		    within[2], within[3], within[4], fFrameLongest, half, most, fFramePauses);
	}
	bzero(fFrameTimes, sizeof(fFrameTimes));
	fFramePauses = fFrameLongest = 0;
}

/* SwapEnd: the swap is handed to the thread that puts frames on the panel, as soon as that has no other waiting. */
void
IOMobileFramebuffer::present(const uint8_t * swap)
{
	AbsoluteTime deadline;

	uint64_t now = mach_absolute_time(), period, pause;

	/* (a frame that is late on the panel was late here already, or it was not: for telling whose it is) */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz() * 5 / 4, &period);
	nanoseconds_to_absolutetime(FRAME_PAUSE * NSEC_PER_MSEC, &pause);
	clock_interval_to_deadline(SWAP_HELD_MS, kMillisecondScale, &deadline);
	if (gTouchLat) {
		hakios_tl("tl: s %u at %llu\n", swapWord(swap, SWAP_ID), micros(now));
	}
	IOLockLock(fSwapLock);
	fStatSwapsLate += fSwapTime != 0 && now - fSwapTime > period && now - fSwapTime < pause;
	fSwapTime = now;
	fStatHeld += fSwapsWaiting >= swapQueue();
	while (fSwapsWaiting >= swapQueue()) {
		if (IOLockSleepDeadline(fSwapLock, &fSwapsWaiting, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    fSwapsWaiting >= swapQueue()) {
			fStatLost++;                    /* (the GPU has stopped answering: the frame before is waiting for it) */
			IOLockUnlock(fSwapLock);
			return;
		}
	}
	unsigned slot = (fSwapFirst + fSwapsWaiting) % SWAP_QUEUE;

	memcpy(fSwap[slot], swap, SWAP_SIZE);
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));

		fSwapSurfaces[slot][layer] = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
	}
	fSwapsWaiting++;
	IOLockWakeup(fSwapLock, fSwap, true);
	IOLockUnlock(fSwapLock);
}

void
IOMobileFramebuffer::presenterMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->presenter();
}

void
IOMobileFramebuffer::presenter(void)
{
	static uint8_t swap[SWAP_SIZE];         /* (one thread) */
	MiniIOSurface * surfaces[SWAP_LAYERS] = { NULL };
	bool unsettled = false;                 /* the frame on the panel was drawn unfiltered, and its surfaces are held */
	uint64_t lastFrame = 0, settleTime;
	unsigned fastFrames = 0;
	uint32_t shownDrawn[SWAP_LAYERS] = { 0 };       /* what the GPU had last been asked to draw into the surfaces on the panel */

	nanoseconds_to_absolutetime(SETTLE_MS * NSEC_PER_MSEC, &settleTime);

	for (;;) {
		IOLockLock(fSwapLock);
		while (fSwapsWaiting == 0) {
			uint64_t deadline;

			if (!unsettled) {
				if (fFlipCount >= 2 && (fPending != FLIP_NONE || fPendingSurface != NULL)) {
					clock_interval_to_deadline(12, kMillisecondScale, &deadline);
					if (IOLockSleepDeadline(fSwapLock, fSwap, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
					    fSwapsWaiting == 0) {
						IOLockUnlock(fSwapLock);
						IOLockLock(fLock);
						flipSettle();
						IOLockUnlock(fLock);
						IOLockLock(fSwapLock);
					}
					continue;
				}
				IOLockSleep(fSwapLock, fSwap, THREAD_UNINT);
				continue;
			}
			clock_interval_to_deadline(SETTLE_MS, NSEC_PER_MSEC, &deadline);
			if (IOLockSleepDeadline(fSwapLock, fSwap, deadline, THREAD_UNINT) == THREAD_TIMED_OUT && fSwapsWaiting == 0) {
				IOLockUnlock(fSwapLock);
				/* the frame's surfaces again, by their IDs: they were let go of as soon as the frame was on the panel */
				for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
					uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));

					surfaces[layer] = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
				}
				/*
				 * Not from a surface the GPU has been asked to draw into since: CoreAnimation has it back, and the
				 * next frame in it half drawn, tile by tile, is what the panel would get (bands of the picture with
				 * pieces missing, at the start of a gesture; the next frame comes in a moment anyway).
				 */
				{
					bool reused = false;

					for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
						reused = reused || (surfaces[layer] != NULL && surfaces[layer]->drawn != shownDrawn[layer]);
					}
					if (reused) {
						fStatSettleReused++;
					} else {
						settle(swap, surfaces);
					}
				}
				for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
					if (surfaces[layer] != NULL) {
						MiniIOSurfaceDrop(surfaces[layer]);
						surfaces[layer] = NULL;
					}
				}
				unsettled = false;
				IOLockLock(fSwapLock);
			}
		}
		IOLockUnlock(fSwapLock);
		/* the frame before is done with now, settled or not */
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDrop(surfaces[layer]);
				surfaces[layer] = NULL;
			}
		}
		IOLockLock(fSwapLock);
		memcpy(swap, fSwap[fSwapFirst], SWAP_SIZE);
		memcpy(surfaces, fSwapSurfaces[fSwapFirst], sizeof(surfaces));
		IOLockUnlock(fSwapLock);
		{
			uint64_t now = mach_absolute_time();

			fastFrames = lastFrame != 0 && now - lastFrame <= settleTime ? fastFrames + 1 : 0;
			fFilterFrame = fastFrames < FAST_FRAMES;
			for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
				shownDrawn[layer] = surfaces[layer] != NULL ? surfaces[layer]->drawn : 0;
			}
			show(swap, surfaces);
			lastFrame = mach_absolute_time();
		}
		unsettled = gFilter == 2 && !fFilterFrame && !fLastScanned;
		/*
		 * The surfaces are let go of as soon as their pixels are in the panel's memory, not when the next frame comes:
		 * held, they were in use to CoreAnimation, which had no surface to draw the next frame into while that one
		 * waited for its beat (up to a refresh) -- its swaps came 9.6 ms apart at the median, not 8.3 (3 November,
		 * touch_lat=1). The filtered frame once they stop (fb_filter=2) takes them again by their IDs.
		 */
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDrop(surfaces[layer]);
				surfaces[layer] = NULL;
			}
		}
		MiniIOSurfaceClearKept();               /* (the next frame is some milliseconds away) */
	}
}

/*
 * Flipping setup (fb_flip=1): probe VIG0 and DMA0, confirm which pipe fetches the firmware's framebuffer, allocate up to
 * FLIP_BUFFERS physically contiguous write-combined buffers below 4 GB, and prepare DPU 6.9 CTL/underrun registers.
 * Ported from upstream hakios-xnu-kernel common (8aa0667c), adapted for SM6375 / DPU 6.9.
 */
void
IOMobileFramebuffer::flipStart(void)
{
	if (!gFlip) {
		IOLog("MiniIOMobileFramebuffer: flipping off (fb_flip=0): frames drawn where shown\n");
		return;
	}
	vm_offset_t mdss = ml_io_map(MDSS_MDP_PHYSICAL, MDSS_MDP_SIZE);
	if (mdss == 0 || fBasePhys == 0) {
		IOLog("MiniIOMobileFramebuffer: flipping: could not map MDSS or no framebuffer pa (%#llx): off\n",
		    (unsigned long long) fBasePhys);
		return;
	}
	struct {
		const char * name;
		uint32_t off;
		uint32_t flushBit;
	} pipes[] = {
		{ "vig0", SSPP_VIG_OFF, 0u },
		{ "dma0", SSPP_DMA_OFF, 11u },
	};
	const char * matchedName = NULL;
	for (unsigned i = 0; i < sizeof(pipes) / sizeof(pipes[0]); i++) {
		volatile uint32_t * p = (volatile uint32_t *) (mdss + pipes[i].off);
		uint32_t addr = p[SSPP_SRC0_ADDR / 4];

		/*
		 * A run after a run (xl: the loader stays, the next kernel finds the DPU as the last one left it): VIG0 still
		 * fetches one of that run's flip buffers or a scanned-out surface (2026-12-06, veux: addr 0xf880c000 stride
		 * 0x1200), so it matched nothing, frames were drawn into a buffer nobody showed and the screen kept the last
		 * run's picture. VIG0 on, fetching something else: the firmware's set-up put back (what the probe read after a
		 * cold start: the framebuffer, its stride and size, no offset, unscaled), and it matches.
		 */
		if (fPipeRegs == NULL && pipes[i].off == SSPP_VIG_OFF && addr != 0 && addr != (uint32_t) fBasePhys &&
		    (p[SSPP_SRC_OP_MODE / 4] & 0x80000000u) != 0 && fRowBytes != 0) {
			uint32_t size = (uint32_t) fPanelHeight << 16 | (uint32_t) fPanelWidth;

			hakios_tl("fb_flip: vig0 fetches %#x, left over from a run before: the firmware's framebuffer put back\n", addr);
			p[SSPP_SRC_SIZE / 4] = size;
			p[SSPP_SRC_XY / 4] = 0;
			p[SSPP_SRC0_STRIDE / 4] = (uint32_t) fRowBytes;
			for (uint32_t j = 0; j < 9; j++) {
				p[(SSPP_SW_PIX_EXT + 0x10 * (j / 3) + 4 * (j % 3)) / 4] = j % 3 == 2 ? size : 0;
			}
			p[QSEED_OP_MODE / 4] = 0;
			p[SSPP_SRC0_ADDR / 4] = (uint32_t) fBasePhys;
			addr = (uint32_t) fBasePhys;
		}

		hakios_tl("fb_flip: probe %s (mdss+%#x): addr %#x stride %#x size %#x xy %#x fmt %#x op %#x (%s panel %#llx)\n",
		    pipes[i].name, pipes[i].off, addr, p[SSPP_SRC0_STRIDE / 4], p[SSPP_SRC_SIZE / 4], p[SSPP_SRC_XY / 4],
		    p[SSPP_SRC_FORMAT / 4], p[SSPP_SRC_OP_MODE / 4], addr == (uint32_t) fBasePhys ? "MATCHES" : "not",
		    (unsigned long long) fBasePhys);
		if (fPipeRegs == NULL && addr == (uint32_t) fBasePhys) {
			fPipeRegs = p;
			fFlipBit = pipes[i].flushBit;
			matchedName = pipes[i].name;
		}
	}
	if (fPipeRegs == NULL) {
		IOLog("MiniIOMobileFramebuffer: flipping: no pipe fetches %#llx: off\n", (unsigned long long) fBasePhys);
		return;
	}
	fCtlRegs = (volatile uint32_t *) (mdss + CTL_OFF);
	fMdpTopRegs = (volatile uint32_t *) (mdss + MDP_TOP_OFF);
	fFlipPhys[0] = fBasePhys;
	fFlipVirt[0] = fBase;

	size_t frame = ((size_t) fPanelHeight * fRowBytes + 0xfffff) & ~(size_t) 0xfffff;
	/* Find the end of the loader's static gap above fb2_pa (below resident RAMDisk at 0xfc000000) so we can carve
	 * both extra buffers below 4 GB when the kernel VM starts above 4 GB (RAM-boot mode). */
	uint64_t gapEnd = 0;
	if (gSecondPhysical != 0) {
		IORegistryEntry * memmap = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
		OSData * rd0 = memmap != NULL ? OSDynamicCast(OSData, memmap->getProperty("RAMDisk")) : NULL;
		if (rd0 != NULL && rd0->getLength() >= sizeof(uint64_t)) {
			uint64_t rd0Base = *(const uint64_t *) rd0->getBytesNoCopy();
			if (rd0Base > gSecondPhysical && rd0Base <= 0x100000000ULL) {
				gapEnd = rd0Base;
			}
		}
		if (memmap != NULL) {
			memmap->release();
		}
		if (gapEnd == 0 && gSecondPhysical + 0x1000000ULL <= 0x100000000ULL) {
			gapEnd = gSecondPhysical + 0x1000000ULL;
		}
	}
	uint64_t gapNext = gSecondPhysical;
	unsigned count = 1;
	for (unsigned i = 1; i < FLIP_BUFFERS; i++) {
		IOBufferMemoryDescriptor * mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMapWriteCombineCache, frame, 0x00000000fffff000ULL);
		uint64_t phys = mem != NULL ? mem->getPhysicalSegment(0, NULL, kIOMemoryMapperNone) : 0;
		uint8_t * virt = mem != NULL ? (uint8_t *) mem->getBytesNoCopy() : NULL;

		if (virt == NULL || phys == 0 || phys + frame > 0x100000000ULL) {
			OSSafeReleaseNULL(mem);
			if (gapNext != 0 && gapNext + frame <= gapEnd) {
				vm_offset_t v2 = ml_io_map_unmappable((vm_offset_t) gapNext,
				    round_page((vm_size_t) fPanelHeight * fRowBytes), VM_WIMG_WCOMB);
				if (v2 != 0) {
					fFlipVirt[i] = (uint8_t *) v2;
					fFlipPhys[i] = gapNext;
					gapNext += frame;
					count = i + 1;
					continue;
				}
			}
			IOLog("MiniIOMobileFramebuffer: flipping: buffer %u alloc failed (%zu KB <4GB, got %#llx, gap %#llx..%#llx)\n",
			    i, frame >> 10, (unsigned long long) phys, (unsigned long long) gapNext, (unsigned long long) gapEnd);
			break;
		}
		fFlipMemory[i] = mem;
		fFlipVirt[i] = virt;
		fFlipPhys[i] = phys;
		count = i + 1;
	}
	if (count < 2) {
		IOLog("MiniIOMobileFramebuffer: flipping: fewer than 2 buffers: off\n");
		fPipeRegs = fCtlRegs = fMdpTopRegs = NULL;
		return;
	}
	/* copy current panel contents into the extra buffers with aligned 64-bit stores */
	for (unsigned i = 1; i < count; i++) {
		for (uint32_t y = 0; y < fPanelHeight; y++) {
			const volatile uint64_t * from = (const volatile uint64_t *) (fBase + (size_t) y * fRowBytes);
			volatile uint64_t * to = (volatile uint64_t *) (fFlipVirt[i] + (size_t) y * fRowBytes);
			for (uint32_t x = 0; x < fPanelWidth / 2; x++) {
				to[x] = from[x];
			}
		}
	}
	uint32_t intr = fMdpTopRegs[MDP_INTR_STATUS / 4];
	fMdpTopRegs[MDP_INTR_CLEAR / 4] = MDP_INTR_INTF1_UNDERRUN;
	fFlipCount = count;
	fFront = 0;
	fPending = FLIP_NONE;
	fFrontSurface = fPendingSurface = NULL;
	fFlipChecks = 0;
	/* Save the pipe's firmware registers that QSEED3Lite scanout modifies (ported from hakios-xnu-kernel common 8aa0667c). */
	{
		static const uint32_t at[13] = {
			SSPP_SRC_SIZE, SSPP_SRC_XY, SSPP_SRC0_STRIDE,
			0x100, 0x104, 0x108, 0x110, 0x114, 0x118, 0x120, 0x124, 0x128,
			QSEED_OP_MODE
		};
		for (unsigned i = 0; i < 13; i++) {
			fPipeSaved[i] = fPipeRegs[at[i] / 4];
		}
		hakios_tl("fb: flipping: %s saved: size %#x xy %#x stride %u pix_ext %#x %#x %#x qseed_op %#x\n",
		    matchedName, fPipeSaved[0], fPipeSaved[1], fPipeSaved[2], fPipeSaved[3], fPipeSaved[4], fPipeSaved[5],
		    fPipeSaved[12]);
	}
	if (gScanout != 0 && fFlipBit == 0) {
		unsigned scanSlots = MiniIOSurfaceSetScanout(fWidth, fHeight, gapNext, gapEnd);
		fScanoutOK = scanSlots != 0;
	}
	hakios_tl("fb: flipping: %u frames of %zu KB at %#llx %#llx %#llx on %s (flush bit %u, mdp intr %#x, scanout %s)\n",
	    count, frame >> 10, (unsigned long long) fFlipPhys[0], (unsigned long long) fFlipPhys[1],
	    (unsigned long long) (count > 2 ? fFlipPhys[2] : 0), matchedName, fFlipBit, intr,
	    fScanoutOK ? "on" : "off");
}

/*
 * Program VIG0's QSEED3Lite scaler to fetch backboardd's surface directly and scale it to the panel.
 * Ported from upstream oosexgang/hakios-xnu-kernel common (8aa0667c).
 */
void
IOMobileFramebuffer::pipeScaled(MiniIOSurface * s)
{
	const uint32_t w = s->info.width, h = s->info.height, stride = s->info.bytesPerRow;
	const uint32_t stepX = (uint32_t) (((uint64_t) 1 << 21) * w / fPanelWidth);
	const uint32_t stepY = (uint32_t) (((uint64_t) 1 << 21) * h / fPanelHeight);
	/* enable, Y/RGB bilinear (3 << 16), blend (bit 31), non-DX (bit 14), alpha on (bit 10) bilinear (1 << 29) */
	const uint32_t op = 1u | (3u << 16) | (1u << 31) | (1u << 14) | (1u << 10) | (1u << 29);

	if (fPipeScaled && w == fScaledW && h == fScaledH && stride == fScaledStride) {
		return;
	}
	for (uint32_t i = 0; i < 4; i++) {
		fPipeRegs[(QSEED_PHASE_INIT_Y_H + 4 * i) / 4] = 0;
	}
	fPipeRegs[QSEED_PHASE_STEP_Y_H / 4] = stepX;
	fPipeRegs[QSEED_PHASE_STEP_Y_V / 4] = stepY;
	fPipeRegs[QSEED_PHASE_STEP_UV_H / 4] = stepX;
	fPipeRegs[QSEED_PHASE_STEP_UV_V / 4] = stepY;
	fPipeRegs[QSEED_PRELOAD / 4] = 4u | (3u << 8) | (4u << 16) | (3u << 24);
	fPipeRegs[QSEED_SRC_SIZE_Y_RGB_A / 4] = w | (h << 16);
	fPipeRegs[QSEED_SRC_SIZE_UV / 4] = w | (h << 16);
	fPipeRegs[QSEED_DST_SIZE / 4] = fPanelWidth | (fPanelHeight << 16);
	for (uint32_t c = 0; c < 3; c++) {
		fPipeRegs[(SSPP_SW_PIX_EXT + 0x10 * c) / 4] = 0;
		fPipeRegs[(SSPP_SW_PIX_EXT + 0x10 * c + 4) / 4] = 0;
		fPipeRegs[(SSPP_SW_PIX_EXT + 0x10 * c + 8) / 4] = (h << 16) | w;
	}
	fPipeRegs[SSPP_SRC_SIZE / 4] = (h << 16) | w;
	fPipeRegs[SSPP_SRC_XY / 4] = 0;
	fPipeRegs[SSPP_SRC0_STRIDE / 4] = stride;
	fPipeRegs[QSEED_OP_MODE / 4] = op;
	fPipeScaled = true;
	fScaledW = w;
	fScaledH = h;
	fScaledStride = stride;
	if (fStatScanned == 0) {
		hakios_tl("fb: scanout: VIG0 QSEED3Lite scaling %ux%u (stride %u) -> %ux%u, steps %#x %#x\n",
		    w, h, stride, fPanelWidth, fPanelHeight, stepX, stepY);
	}
}

void
IOMobileFramebuffer::pipeUnscaled(void)
{
	if (!fPipeScaled) {
		return;
	}
	fPipeRegs[SSPP_SRC_SIZE / 4] = fPipeSaved[0];
	fPipeRegs[SSPP_SRC_XY / 4] = fPipeSaved[1];
	fPipeRegs[SSPP_SRC0_STRIDE / 4] = fPipeSaved[2];
	for (uint32_t i = 0; i < 9; i++) {
		fPipeRegs[(SSPP_SW_PIX_EXT + 0x10 * (i / 3) + 4 * (i % 3)) / 4] = fPipeSaved[3 + i];
	}
	fPipeRegs[QSEED_OP_MODE / 4] = fPipeSaved[12];
	fPipeScaled = false;
}

static TUNABLE(uint32_t, gSettleAtOnce, "gpu_scanout_gate", 0);

/* Wait for the previous flip to latch (CTL_FLUSH bit clears), and check DPU 6.9 INTF_1 underrun. */
void
IOMobileFramebuffer::flipSettle(void)
{
	if (fFlipCount < 2 || fCtlRegs == NULL) {
		return;
	}
	if (fPending != FLIP_NONE || fPendingSurface != NULL) {
		bool taken = false;
		uint64_t step, t0 = mach_absolute_time();
		uint32_t waited = 0;

		nanoseconds_to_absolutetime(100 * NSEC_PER_USEC, &step);
		for (; waited < 250 && !taken; waited++) {   /* up to 25 ms (~3 refreshes at 120 Hz) */
			taken = (fCtlRegs[CTL_FLUSH / 4] & (1u << fFlipBit)) == 0;
			if (!taken) {
				clock_delay_until(mach_absolute_time() + step);
			}
		}
		if (waited <= 1 && taken) {
			fStatSettleZero++;
		}
		fStatSettleWaitUs += micros(mach_absolute_time() - t0);
		fStatFlushLate += !taken;
		if (fFrontSurface != NULL) {
			OSDecrementAtomic((volatile SInt32 *) &fFrontSurface->shownReading);
			MiniIOSurfaceDrop(fFrontSurface);
		}
		fFront = fPending;
		fFrontSurface = fPendingSurface;
		fPending = FLIP_NONE;
		fPendingSurface = NULL;
	}
	if (fMdpTopRegs != NULL) {
		uint32_t intr = fMdpTopRegs[MDP_INTR_STATUS / 4];

		if ((intr & MDP_INTR_INTF1_UNDERRUN) != 0) {
			fMdpTopRegs[MDP_INTR_CLEAR / 4] = MDP_INTR_INTF1_UNDERRUN;
			fStatUnderruns++;
			if (fFlipChecks < 30) {
				hakios_tl("fb: flipping: AN UNDERRUN after %u flips (intr %#x, %s): undone, firmware buffer restored\n",
				    fFlipChecks, intr, fFrontSurface != NULL ? "scanout surface" : "driver buffer");
				pipeUnscaled();
				__builtin_arm_dsb(0xf);
				fPipeRegs[SSPP_SRC0_ADDR / 4] = (uint32_t) fFlipPhys[0];
				fCtlRegs[CTL_INTF_FLUSH / 4] = 1u << CTL_INTF_INDEX;
				fCtlRegs[CTL_FLUSH / 4] = (1u << fFlipBit) | CTL_FLUSH_INTF;
				__builtin_arm_dsb(0xf);
				fBase = fDraw = fFlipVirt[0];
				fBasePhys = fDrawPhys = fFlipPhys[0];
				fScanoutOK = false;
				fFlipCount = 0;
				return;
			}
		}
	}
	fFlipChecks++;
}

unsigned
IOMobileFramebuffer::flipBack(void)
{
	for (unsigned i = 1; i <= fFlipCount; i++) {
		const unsigned b = (fFront == FLIP_NONE ? 0 : fFront + i) % fFlipCount;

		if (b != fFront) {
			return b;
		}
	}
	return 0;
}

void
IOMobileFramebuffer::flipShow(unsigned buffer)
{
	uint32_t ctlBefore = 0, ctlAfter = 0, addrAfter = 0;
	bool first = (fFlipChecks == 0 && fStatFlips == 0);

	pipeUnscaled();
	if (first) {
		ctlBefore = fCtlRegs[CTL_FLUSH / 4];
	}
	__builtin_arm_dsb(0xf);
	fPipeRegs[SSPP_SRC0_ADDR / 4] = (uint32_t) fFlipPhys[buffer];
	fCtlRegs[CTL_INTF_FLUSH / 4] = 1u << CTL_INTF_INDEX;
	fCtlRegs[CTL_FLUSH / 4] = (1u << fFlipBit) | CTL_FLUSH_INTF;
	__builtin_arm_dsb(0xf);
	if (first) {
		ctlAfter = fCtlRegs[CTL_FLUSH / 4];
		addrAfter = fPipeRegs[SSPP_SRC0_ADDR / 4];
		hakios_tl("fb: flipping: first flip -> buf %u (%#llx): ctl_flush %#x -> %#x, src0_addr %#x, ctl_intf_active %#x\n",
		    buffer, (unsigned long long) fFlipPhys[buffer], ctlBefore, ctlAfter, addrAfter, fCtlRegs[0xf4 / 4]);
	}
	fPending = buffer;
	fPendingSurface = NULL;
	fBase = fFlipVirt[buffer];
	fBasePhys = fFlipPhys[buffer];
	fStatFlips++;
}

void
IOMobileFramebuffer::flipShowSurface(MiniIOSurface * s, uint64_t address)
{
	MiniIOSurface * held = MiniIOSurfaceCopy(s->sid);

	if (held == NULL) {
		return;
	}
	OSIncrementAtomic((volatile SInt32 *) &held->shownReading);
	pipeScaled(held);
	__builtin_arm_dsb(0xf);
	fPipeRegs[SSPP_SRC0_ADDR / 4] = (uint32_t) address;
	fCtlRegs[CTL_INTF_FLUSH / 4] = 1u << CTL_INTF_INDEX;
	fCtlRegs[CTL_FLUSH / 4] = (1u << fFlipBit) | CTL_FLUSH_INTF;
	__builtin_arm_dsb(0xf);
	fPending = FLIP_NONE;
	fPendingSurface = held;
	fStatFlips++;
	fStatScanned++;
}

MiniIOSurface *
IOMobileFramebuffer::scanoutOf(const uint8_t * swap, MiniIOSurface ** surfaces, uint64_t * address)
{
	MiniIOSurface * s = surfaces[0];
	int32_t src[4], dst[4];

	if (!fScanoutOK || (!gDsiBlActive && gBrightness < 100) || gFBSolid || fRecBase != NULL || fDiff || s == NULL ||
	    swapWord(swap, SWAP_SURFACE(0)) == 0) {
		return NULL;
	}
	for (unsigned layer = 1; layer < SWAP_LAYERS; layer++) {
		if (swapWord(swap, SWAP_SURFACE(layer)) != 0) {
			return NULL;
		}
	}
	if (s->info.bytesPerElement != 4 || s->info.planeCount != 0) {
		return NULL;
	}
	memcpy(src, swap + SWAP_SOURCE(0), sizeof(src));
	memcpy(dst, swap + SWAP_DEST(0), sizeof(dst));
	if (!((src[2] <= 0 || src[3] <= 0) ||
	      (src[0] == 0 && src[1] == 0 && src[2] == (int32_t) s->info.width && src[3] == (int32_t) s->info.height)) ||
	    !((dst[2] <= 0 || dst[3] <= 0) ||
	      (dst[0] == 0 && dst[1] == 0 && dst[2] == (int32_t) fWidth && dst[3] == (int32_t) fHeight))) {
		return NULL;
	}
	*address = MiniIOSurfaceScanoutAddress(s);
	return *address != 0 && (*address & 63) == 0 ? s : NULL;
}

/*
 * The frame on the panel once more, filtered (fb_filter=2): the same layers from the same surfaces where show() put
 * them, nothing else (no turn to wait for, no swap to hand on, nothing counted). Its surfaces were held since.
 */
void
IOMobileFramebuffer::settle(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	int32_t src[4], dst[4];
	unsigned flipTo = FLIP_NONE;

	if (!fGraphics) {
		return;
	}
	if (fFlipCount >= 2) {
		flipSettle();
		if (fFlipCount >= 2) {
			flipTo = flipBack();
			fDraw = fFlipVirt[flipTo];
			fDrawPhys = fFlipPhys[flipTo];
		}
	}
	fSettling = true;
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		MiniIOSurface * s = surfaces[layer];

		if (s == NULL || s->info.bytesPerElement != 4 || s->info.planeCount != 0) {
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		drawLayer(s, src, dst);
	}
	fSettling = false;
	if (flipTo != FLIP_NONE) {
		flipShow(flipTo);
	} else if (fFlipCount == 0 && fDraw != fBase) {
		FlushPoC_DcacheRegion((vm_offset_t) fDraw, (size_t) fPanelHeight * fRowBytes);
	}
	fStatSettled++;
}

/* A swap's surfaces onto the panel, once the GPU is done with them. */
void
IOMobileFramebuffer::show(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	uint32_t set = swapWord(swap, SWAP_LAYERS_SET);
	uint64_t began = mach_absolute_time(), nanos, ready, shown, drawn;
	uint32_t layers = 0, drew = 0;
	uint32_t was = *(const volatile uint32_t *)fBase;
	uint64_t fbphys = fBasePhys;
	MiniIOSurface * recorded = NULL;
	bool report;

	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		if (surfaces[layer] != NULL && !MiniIOSurfaceDrawn(surfaces[layer], SWAP_GPU_MS)) {
			IOLog("MiniIOMobileFramebuffer: swap %u: the GPU is not done with surface %u after %u ms; shown as it is\n",
			    swapWord(swap, SWAP_ID), swapWord(swap, SWAP_SURFACE(layer)), SWAP_GPU_MS);
		}
	}
	fStatWaiting += mach_absolute_time() - began;
	began = ready = mach_absolute_time();
	fBeamScan = (fFlipCount < 2 && fBeamIntf != 0) ? beamNextScan(began) : 0;
	if (fFlipCount >= 2 || fBeamIntf != 0) {
		/* (on the panel at the next flip / scan: that is the beat now, kept by the panel) */
		fStatOnBeat++;
	} else if (gOnTheBeat) {
		uint64_t period, aim, next;

		nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
		aim = period * 3 / 8;
		next = fReady;
		fReady = began;
		if (fBeat == 0 || began - next > period * 3 / 2) {
			fBeat = began;
		} else {
			for (next = fBeat + period; next < began; next += period) {
			}
			if (next - began > aim) {
				next -= (next - began - aim) / 8;
			} else {
				next += (aim - (next - began)) / 8;
			}
			clock_delay_until(next);
			fBeat = next;
			fStatOnBeat++;
			fStatBeatWait += mach_absolute_time() - began;
			began = mach_absolute_time();
		}
	}
	shown = began;
	/* its turn has come: the swap after it may be handed over */
	IOLockLock(fSwapLock);
	fSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;
	fSwapsWaiting--;
	IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
	IOLockUnlock(fSwapLock);
	IOLockLock(fLock);
	if (fLastFrame != 0) {
		absolutetime_to_nanoseconds(began - fLastFrame, &nanos);
		nanos /= NSEC_PER_MSEC;
		if (nanos >= FRAME_PAUSE) {
			fFramePauses++;
		} else {
			fFrameTimes[nanos < FRAME_TIMES ? nanos : FRAME_TIMES]++;
			fFrameLongest = nanos > fFrameLongest ? (uint32_t) nanos : fFrameLongest;
		}
	}
	fLastFrame = began;
	report = fSwapsShown < 8;
	if (report) {
		IOLog("MiniIOMobileFramebuffer: swap %u (#%u): surfaces %u %u %u %u, layers set 0x%x cleared 0x%x\n",
		    swapWord(swap, SWAP_ID), fSwapsShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)),
		    swapWord(swap, SWAP_SURFACE(2)), swapWord(swap, SWAP_SURFACE(3)), set, swapWord(swap, SWAP_LAYERS_CLEARED));
	}
	unsigned flipTo = FLIP_NONE;
	MiniIOSurface * scanned = NULL;
	uint64_t scannedAt = 0;
	fLastScanned = false;
	if (fFlipCount >= 2 && fGraphics) {
		flipSettle();
		if (fFlipCount >= 2) {
			scanned = scanoutOf(swap, surfaces, &scannedAt);
			if (scanned == NULL) {
				flipTo = flipBack();
				fDraw = fFlipVirt[flipTo];
				fDrawPhys = fFlipPhys[flipTo];
			}
		}
	}
	if (scanned != NULL) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(0));

		layers = 1;
		for (unsigned i = 0; i < 8; i++) {
			if (fStatSurfaces[i] == 0 || fStatSurfaces[i] == sid) {
				fStatSurfaces[i] = sid;
				break;
			}
		}
		if (report) {
			hakios_tl("fb: swap %u layer 0: surface %u (%ux%u '%c%c%c%c') SCANOUT at %#llx\n",
			    swapWord(swap, SWAP_ID), sid, scanned->info.width, scanned->info.height,
			    (int) (scanned->info.pixelFormat >> 24 & 0xff), (int) (scanned->info.pixelFormat >> 16 & 0xff),
			    (int) (scanned->info.pixelFormat >> 8 & 0xff), (int) (scanned->info.pixelFormat & 0xff),
			    (unsigned long long) scannedAt);
		}
		if (scanned->drawn == 0) {
			FlushPoC_DcacheRegion((vm_offset_t) scanned->kbase + PAGE_SIZE, round_page(scanned->info.allocSize));
		}
		flipShowSurface(scanned, scannedAt);
		if (gSettleAtOnce) {
			flipSettle();           /* the panel has it: the surface before may be drawn into (gpu_scanout_gate=2) */
		}
		gShownSurface = sid;
		fLastScanned = true;
		drew = 1;
	} else {
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));
		int32_t src[4], dst[4];
		MiniIOSurface * s;

		layers |= sid != 0 ? 1u << layer : 0;
		/* the frames' surfaces: is it a few, in turn? */
		for (unsigned i = 0; layer == 0 && sid != 0 && i < 8; i++) {
			if (fStatSurfaces[i] == 0 || fStatSurfaces[i] == sid) {
				fStatSurfaces[i] = sid;
				break;
			}
		}
		if (sid == 0) {
			/* the bottom layer taken away: nothing is shown, the screen is black */
			if (layer == 0 && (set & 1) && fGraphics) {
				for (uint32_t y = 0; y < fPanelHeight; y++) {
					volatile uint64_t * row = (volatile uint64_t *) (fDraw + (size_t) y * fRowBytes);
					for (uint32_t x = 0; x < fPanelWidth / 2; x++) {
						row[x] = 0;
					}
				}
				drew++;
			}
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		s = surfaces[layer];
		if (report) {
			hakios_tl("fb: swap %u layer %u: surface %u%s (%ux%u '%c%c%c%c') "
			    "from %d,%d %dx%d to %d,%d %dx%d, layers set 0x%x\n", swapWord(swap, SWAP_ID), layer, sid,
			    s ? "" : " MISSING", s ? s->info.width : 0, s ? s->info.height : 0,
			    s ? (int) (s->info.pixelFormat >> 24 & 0xff) : '?', s ? (int) (s->info.pixelFormat >> 16 & 0xff) : '?',
			    s ? (int) (s->info.pixelFormat >> 8 & 0xff) : '?', s ? (int) (s->info.pixelFormat & 0xff) : '?',
			    src[0], src[1], src[2], src[3], dst[0], dst[1], dst[2], dst[3], set);
		}
		if (s == NULL) {
			continue;
		}
		if (s->info.bytesPerElement == 4 && s->info.planeCount == 0) {
			if (!fGraphics) {
				/* the first picture: the kernel's text console must stop drawing over it */
				fGraphics = true;
				PE_initialize_console(NULL, kPEGraphicsMode);
			}
			drawLayer(s, src, dst);
			drew++;
			if (layer == 0) {
				recorded = s;   /* (recorded once the frame is in the panel's memory: see below) */
				gShownSurface = sid;
			}
		}
	}
	if (gFBSolid) {
		uint32_t * pixels = (uint32_t *) fDraw;

		for (size_t i = 0; i < (size_t) fPanelHeight * (fRowBytes / sizeof(uint32_t)); i++) {
			pixels[i] = 0xFFFF00FF;
		}
		drew++;
	}
	if (drew != 0) {
		if (flipTo != FLIP_NONE) {
			flipShow(flipTo);
		} else if (fFlipCount == 0) {
			FlushPoC_DcacheRegion((vm_offset_t) fDraw, (size_t) fPanelHeight * fRowBytes);
		}
	}
	}
	drawn = mach_absolute_time();
	if (recorded != NULL) {
		record(recorded);
	}
	fSwapsShown++;
	if (gTouchLat) {
		hakios_tl("tl: v %u ready %llu shown %llu done %llu: %u layer%s drawn, surface %#x, panel %#x (was %#x, phys %#llx, va %p)\n",
		    swapWord(swap, SWAP_ID), micros(ready), micros(shown), micros(drawn), drew, drew == 1 ? "" : "s",
		    recorded != NULL ? *(const uint32_t *)recorded->pixels() : 0, *(const uint32_t *)fBase, was, fbphys, fBase);
	}
	if (layers != fLayersShown) {
		IOLog("MiniIOMobileFramebuffer: swap #%u: surfaces in layers 0x%x now (0x%x before): %u %u %u %u\n", fSwapsShown, layers,
		    fLayersShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)), swapWord(swap, SWAP_SURFACE(2)),
		    swapWord(swap, SWAP_SURFACE(3)));
		fLayersShown = layers;
	}

	/* every five seconds in which something was drawn: how many frames, and what each cost here */
	fStatFrames++;
	fStatDrawing += mach_absolute_time() - began;
	if (fStatSince == 0) {
		fStatSince = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - fStatSince, &nanos);
	if (nanos >= 5 * NSEC_PER_SEC) {
		uint64_t drawing, waiting, beat;
		unsigned different;

		absolutetime_to_nanoseconds(fStatDrawing, &drawing);
		absolutetime_to_nanoseconds(fStatWaiting, &waiting);
		absolutetime_to_nanoseconds(fStatBeatWait, &beat);
		/* hakios_tl: the one line that says whether the compositor still presents (IOLog is muted without -v) */
		hakios_tl("fb: %u frames in %llu ms (%llu a second), %llu us each in the driver, after %llu us "
		    "waiting for the GPU and, %u of them, %llu us for the next refresh; %u swaps waited for the frame before, "
		    "%u gave up; %u swaps came a refresh late themselves; %u frames drawn again filtered; %u of %u too late for the next scan\n", fStatFrames, nanos / NSEC_PER_MSEC,
		    fStatFrames * NSEC_PER_SEC / nanos, drawing / fStatFrames / NSEC_PER_USEC,
		    waiting / fStatFrames / NSEC_PER_USEC, fStatOnBeat, fStatOnBeat ? beat / fStatOnBeat / NSEC_PER_USEC : 0,
		    fStatHeld, fStatLost, fStatSwapsLate, fStatSettled, fStatScansMissed, fStatScans);
		fStatScans = fStatScansMissed = 0;
		if (fFlipCount >= 2 || fStatFlips != 0) {
			hakios_tl("fb: flipping: %u flips (%u scanned, %u bufs), settle avg %llu us (%u immediate), %u late, %u underruns\n",
			    fStatFlips, fStatScanned, fFlipCount, fStatFlips ? fStatSettleWaitUs / fStatFlips : 0ULL,
			    fStatSettleZero, fStatFlushLate, fStatUnderruns);
			fStatFlips = fStatScanned = fStatFlushLate = fStatUnderruns = fStatSettleZero = 0;
			fStatSettleWaitUs = 0;
		}
		if (fBeamIntf != 0) {
			char shares[8 * 24] = "";
			size_t at = 0;

			for (unsigned share = 0; share < fThreads && share < 8; share++) {
				uint64_t took;

				absolutetime_to_nanoseconds(fStatShareTime[share], &took);
				at += (size_t) snprintf(shares + at, sizeof(shares) - at, " %llu/%u/%u", fStatShares[share] != 0 ? took / fStatShares[share] / NSEC_PER_USEC : 0,
				    fStatShareTorn[share], fStatShareClose[share]);
				fStatShareTime[share] = 0;
				fStatShares[share] = fStatShareTorn[share] = fStatShareClose[share] = 0;
			}
			IOLog("MiniIOMobileFramebuffer: shares of the rows, us each/torn/close:%s; %u not drawn again, their surface taken for the next frame\n", shares, fStatSettleReused);
			fStatSettleReused = 0;
		}
		fStatSwapsLate = 0;
		for (different = 0; different < 8 && fStatSurfaces[different] != 0; different++) {
		}
		if (different == 8 && fStatFrames > 8) {
			uint32_t made, freed, again;
			uint64_t making, freeing;

			/* (CoreAnimation has made itself a new surface for every frame: see "the frames' surfaces" above) */
			MiniIOSurfaceCost(&made, &making, &freed, &freeing, &again);
			IOLog("MiniIOMobileFramebuffer: the frames came in surfaces %u, %u, %u, %u, %u and on, none twice; in that time "
			    "%u surfaces of all kinds were made, in %llu us each (%u of them of memory kept from one before), and %u "
			    "freed, in %llu us each\n", fStatSurfaces[0], fStatSurfaces[1], fStatSurfaces[2], fStatSurfaces[3],
			    fStatSurfaces[4], made, making, again, freed, freeing);
		}
		bzero(fStatSurfaces, sizeof(fStatSurfaces));
		fStatHeld = fStatLost = fStatOnBeat = fStatSettled = 0;
		fStatWaiting = fStatBeatWait = 0;
		reportFrameTimes();
		if (fDiff) {
			IOLog("MiniIOMobileFramebuffer: %llu pixels of the panel changed a frame, all within %u,%u to %u,%u\n",
			    fDiffPixels / fStatFrames, fDiffLeft, fDiffTop, fDiffRight, fDiffBottom);
			fDiffPixels = 0;
			fDiffLeft = fDiffTop = ~0u;
			fDiffRight = fDiffBottom = 0;
		}
		fStatFrames = 0;
		fStatDrawing = 0;
		fStatSince = 0;
	}
	IOLockUnlock(fLock);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class IOMobileFramebufferUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

	task_t                  fTask;
	IOMobileFramebuffer *   fOwner;
	IOLock *                fLock;
	mach_port_t             fPorts[kFBNotifyTypes];
	mach_vm_address_t       fCallbacks[kFBNotifyTypes];
	io_user_reference_t     fRefcons[kFBNotifyTypes];
	thread_call_t           fVSyncCall;
	uint64_t                fVSyncCount;
	uint64_t                fVSyncTime;             /* when the refresh being waited for is due */
	bool                    fVSyncRunning;
	bool                    fClosed;

	static void vsyncFired(thread_call_param_t self, thread_call_param_t unused);
	void vsync(void);
	void armVSync(void);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService * provider)
{
	fOwner = OSDynamicCast(IOMobileFramebuffer, provider);
	if (fOwner == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	fVSyncCall = thread_call_allocate(&IOMobileFramebufferUserClient::vsyncFired, this);
	return fLock != NULL && fVSyncCall != NULL;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fLock != NULL) {
		IOLockLock(fLock);
		fClosed = true;
		IOLockUnlock(fLock);
	}
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::free(void)
{
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
		thread_call_free(fVSyncCall);
		fVSyncCall = NULL;
	}
	for (unsigned i = 0; i < kFBNotifyTypes; i++) {
		if (fPorts[i] != NULL) {
			releaseNotificationPort(fPorts[i]);
			fPorts[i] = NULL;
		}
	}
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	mach_port_t old;

	hakios_tl("fb: notification port for type %u\n", (unsigned) type);
	if (type >= kFBNotifyTypes) {
		return kIOReturnBadArgument;
	}
	IOLockLock(fLock);
	old = fPorts[type];
	fPorts[type] = port;
	IOLockUnlock(fLock);
	if (old != NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::vsyncFired(thread_call_param_t self, thread_call_param_t unused)
{
	((IOMobileFramebufferUserClient *) self)->vsync();
}

/* With the lock held. */
void
IOMobileFramebufferUserClient::armVSync(void)
{
	uint64_t period, now = mach_absolute_time();

	/* one refresh after the last, not after whenever we got round to this: the rate does not drift */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
	fVSyncTime += period;
	if (fVSyncTime <= now || fVSyncTime > now + 2 * period) {
		fVSyncTime = now + period;
	}
	thread_call_enter_delayed(fVSyncCall, fVSyncTime);
}

/*
 * One refresh: tell the client, which gets three 64-bit numbers as six 32-bit halves --
 * the time of this refresh, the same again (the time it was presented), and a counter.
 */
void
IOMobileFramebufferUserClient::vsync(void)
{
	OSAsyncReference64 ref;
	io_user_reference_t args[6];
	uint64_t now;

	IOLockLock(fLock);
	now = fVSyncTime;
	if (fClosed || fCallbacks[kFBNotifyVSync] == 0 || fPorts[kFBNotifyVSync] == NULL) {
		fVSyncRunning = false;
	} else {
		fVSyncCount++;
		if (fVSyncCount <= 3 || fVSyncCount % 300 == 0) {
			hakios_tl("tl: b %llu\n", fVSyncCount);
		}
		setAsyncReference64(ref, fPorts[kFBNotifyVSync], fCallbacks[kFBNotifyVSync], fRefcons[kFBNotifyVSync], fTask);
		args[0] = (uint32_t) now;
		args[1] = now >> 32;
		args[2] = (uint32_t) now;
		args[3] = now >> 32;
		args[4] = (uint32_t) fVSyncCount;
		args[5] = fVSyncCount >> 32;
		armVSync();
		/*
		 * sent with the lock held: registerNotificationPort() swaps the port under this lock and
		 * only then lets go of the old one, so the port in `ref` cannot be released while it is sent to
		 * (the send does not wait: a full queue drops the message)
		 */
		IOReturn sent = sendAsyncResult64WithOptions(ref, kIOReturnSuccess, args, 6, kIOUserNotifyOptionCanDrop);
		if (gTouchLat) {
			/* "tl: y COUNT due US at US SENT": the refresh told to the window server, when it was due, when it went, and
			 * whether it went (0) or was dropped on a full queue -- for the window server's idle gaps (tools/frames.py) */
			hakios_tl("tl: y %llu due %llu at %llu %#x\n", fVSyncCount, micros(now), micros(mach_absolute_time()), sent);
		}
	}
	IOLockUnlock(fLock);
}

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	const uint64_t * in = args->scalarInput;
	uint64_t * out = args->scalarOutput;
	MiniIOSurface * s;

	if (selector < 128 && gFBCalls[selector] < gFBTrace) {
		char procname[32] = "?";

		gFBCalls[selector]++;
		proc_selfname(procname, sizeof(procname));
		/* hakios_tl, not IOLog: the kernel console is muted without -v, the loader's log is not */
		hakios_tl("fb: %s[%d] selector %u (scalars %u in [0x%llx 0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", procname, proc_selfpid(), selector, args->scalarInputCount,
		    args->scalarInputCount > 0 ? in[0] : 0, args->scalarInputCount > 1 ? in[1] : 0,
		    args->scalarInputCount > 2 ? in[2] : 0, args->scalarInputCount > 3 ? in[3] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}

	switch (selector) {
	case kFBMethodGetDisplaySize:                   /* out: width, height */
		if (args->scalarOutputCount < 2) {
			return kIOReturnBadArgument;
		}
		out[0] = fOwner->fWidth;
		out[1] = fOwner->fHeight;
		args->scalarOutputCount = 2;
		return kIOReturnSuccess;

	case kFBMethodGetID:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetDotPitch:                      /* out: pixels per inch */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = kFBDotsPerInch * fOwner->fWidth / kFBDefaultWidth;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetLayerDefaultSurface:           /* in: size wanted (or 0, 0); out: a send right for the surface */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		s = fOwner->defaultSurface();
		if (s == NULL) {
			return kIOReturnNoMemory;
		}
		out[0] = MiniIOSurfaceMakeSendRight(fTask, s);
		args->scalarOutputCount = 1;
		return out[0] != 0 ? kIOReturnSuccess : kIOReturnNoMemory;

	case kFBMethodSwapBegin:                        /* out: the number of the new swap */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = OSIncrementAtomic(&fOwner->fSwapID) + 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodSwapEnd:
		if (args->structureInput == NULL || args->structureInputSize < SWAP_SIZE) {
			IOLog("MiniIOMobileFramebuffer: swap request of %u bytes, expected %u\n", args->structureInputSize, SWAP_SIZE);
			return kIOReturnBadArgument;
		}
		fOwner->present((const uint8_t *) args->structureInput);
		return kIOReturnSuccess;

	case kFBMethodSwapWait:                         /* a swap is on the screen as soon as it is made */
		if (gTouchLat) {
			hakios_tl("tl: w %llu %#llx %#llx at %llu\n", args->scalarInputCount > 0 ? in[0] : 0,
			    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, micros(mach_absolute_time()));
		}
		return kIOReturnSuccess;
	case kFBMethodSwapSignal:
	case kFBMethodSwapCancel:
	case kFBMethodSwapCancelAll:
	case kFBMethodRequestPowerChange:
	case kFBMethodChangeFrameInfo:
		return kIOReturnSuccess;

	case kFBMethodNotifications:                    /* in: callback (0 = off), its argument, type, 0 */
		if (args->scalarInputCount < 3 || in[2] >= kFBNotifyTypes) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		fCallbacks[in[2]] = in[0];
		fRefcons[in[2]] = in[1];
		if (in[2] == kFBNotifyVSync) {
			hakios_tl("fb: refresh notifications %s\n", in[0] != 0 ? "asked for" : "turned off");
		}
		if (in[2] == kFBNotifyVSync && in[0] != 0 && !fVSyncRunning && !fClosed) {
			fVSyncRunning = true;
			armVSync();
		}
		IOLockUnlock(fLock);
		return kIOReturnSuccess;

	case kFBMethodSupportedFrameInfo:               /* in: type; out: how many, and their tags: none */
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		if (args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		return kIOReturnSuccess;

	case kFBMethodGetBlock:                         /* in: which block; out: its bytes */
		if (args->structureOutput == NULL) {
			return kIOReturnBadArgument;
		}
		bzero(args->structureOutput, args->structureOutputSize);
		if (args->scalarInputCount >= 1 && in[0] == 0x40 && args->structureOutputSize >= 12) {
			/* the current mode: its colour and timing identifiers */
			uint32_t ids[2] = { kFBColorID, kFBTimingID };

			memcpy((uint8_t *) args->structureOutput + 4, ids, sizeof(ids));
		}
		return kIOReturnSuccess;

	case kFBMethodGetCurrentAbsoluteTime:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = mach_absolute_time();
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 128 && !(gFBLogged[selector / 64] & (1ULL << (selector % 64)))) {
		gFBLogged[selector / 64] |= 1ULL << (selector % 64);
		hakios_tl("fb: selector %u not implemented (scalars %u in [0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", selector, args->scalarInputCount, args->scalarInputCount > 0 ? in[0] : 0,
		    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}
	/* a request that only sets something is accepted; one that wants an answer gets zeros */
	if (args->scalarOutputCount != 0) {
		bzero(out, args->scalarOutputCount * sizeof(out[0]));
	}
	if (args->structureOutput != NULL && args->structureOutputSize != 0) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	return kIOReturnSuccess;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * IOMobileFramebuffer.framework counts the displays it should wait for by looking for
 * children of /arm-io in the device tree whose device_type is "display-subsystem".
 */
static void
publishDisplayNode(void)
{
	IORegistryEntry * armio = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
	IORegistryEntry * node;
	OSDictionary * props;
	OSData * data;

	if (armio == NULL) {
		IOLog("MiniIOMobileFramebuffer: no /arm-io in the device tree\n");
		return;
	}
	node = OSTypeAlloc(IORegistryEntry);
	props = OSDictionary::withCapacity(4);
	if (node != NULL && props != NULL) {
		data = OSData::withBytes("display-subsystem", sizeof("display-subsystem"));
		props->setObject("device_type", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("redwood,framebuffer", sizeof("redwood,framebuffer"));
		props->setObject("compatible", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("disp0", sizeof("disp0"));
		props->setObject("name", data);
		OSSafeReleaseNULL(data);
		if (node->init(props)) {
			node->setName("disp0");
			node->attachToParent(armio, gIODTPlane);
		}
	}
	OSSafeReleaseNULL(props);
	OSSafeReleaseNULL(node);
	armio->release();
}

/*
 * The graphics accelerator. There is none, but CoreAnimation waits half a minute for a
 * service of this class to appear before it looks for a GPU at all (once per process). An
 * accelerator without the properties that name its Metal and OpenGL ES drivers is passed
 * over by both, which leaves CoreAnimation with its software renderer, as before.
 */
class IOAcceleratorES : public IOService
{
	OSDeclareDefaultStructors(IOAcceleratorES);
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

static void
publishAccelerator(IOService * provider)
{
	IOAcceleratorES * accelerator = OSTypeAlloc(IOAcceleratorES);

	if (accelerator != NULL && accelerator->init() && accelerator->attach(provider)) {
		uint32_t metal = 0;

		accelerator->setName("sgx");
		/*
		 * Boot-arg metal=1: say where Metal's device is (docs/metal-plan.md, step 1). Metal reads these two
		 * properties, opens /System/Library/Extensions/<name>.bundle and takes the class (userland/src/HakiosMetal.m).
		 * Never by default: with them a program that asks for Metal gets a device, and CoreAnimation would choose
		 * Metal for the screen; until that device can draw, a screen drawn without it is the working one.
		 */
		if (PE_parse_boot_argn("metal", &metal, sizeof(metal)) && metal != 0) {
			accelerator->setProperty("MetalPluginName", "HakiosMetal");
			accelerator->setProperty("MetalPluginClassName", "HakiosMetalDevice");
			IOLog("MiniIOMobileFramebuffer: metal=1: the accelerator names HakiosMetal as its Metal plug-in\n");
		}
		accelerator->registerService();
	}
	OSSafeReleaseNULL(accelerator);
}

/*
 * A picture from inside the kernel (the GPU driver's first ones): rows of 32-bit pixels, put at
 * the top left corner of the panel as they are and cut to its size.
 */
extern "C" void
MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes)
{
	uint32_t columns = width < vinfo.v_width ? width : (uint32_t) vinfo.v_width;
	uint32_t rows = height < vinfo.v_height ? height : (uint32_t) vinfo.v_height;

	if (vinfo.v_baseaddr == 0 || vinfo.v_depth != 32) {
		return;
	}
	for (uint32_t y = 0; y < rows; y++) {
		memcpy((void *) (vinfo.v_baseaddr + (size_t) y * vinfo.v_rowbytes), pixels + (size_t) y * rowBytes,
		    (size_t) columns * 4);
	}
}

void
MiniIOMobileFramebufferStart(IOService * provider)
{
	IOMobileFramebuffer * fb = OSTypeAlloc(IOMobileFramebuffer);

	if (fb == NULL || !fb->init() || !fb->attach(provider)) {
		OSSafeReleaseNULL(fb);
		return;
	}
	if (fb->start(provider)) {
		publishDisplayNode();
		publishAccelerator(provider);
	} else {
		fb->detach(provider);
	}
	fb->release();
}
