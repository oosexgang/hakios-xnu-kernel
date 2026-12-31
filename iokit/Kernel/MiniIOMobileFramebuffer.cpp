/*
 * MiniIOMobileFramebuffer: a stand-in for Apple's display driver family, as seen by
 * IOMobileFramebuffer.framework (and through it by CoreAnimation's window server).
 *
 * The display is the framebuffer the boot loader left us (the one the kernel's text console
 * draws on). There is no hardware behind it that we drive: a "swap" copies the pixels of the
 * surfaces of its layers into that memory, and "vsync" is a timer.
 *
 * The protocol (selectors and the layout of the swap request) was worked out from the
 * user-space side of Darwin 16.5. Everything not implemented is logged once.
 */

#include "MiniIOMobileFramebuffer.h"
#if DARWIN_GSI
#include "../../osfmk/gsi/gsi_gpu.h"
extern "C" uint32_t gsi_display_frame(void);
extern "C" uint32_t gsi_display_hz(void);
extern "C" uint32_t gsi_display_scanout(uint64_t phys, uint32_t width, uint32_t height, uint32_t stride);
extern "C" uint32_t gsi_display_taken(void);
extern "C" int gsi_display_scan_refused(void);
extern "C" bool darwin_gsi_kgsl_scanout(void);
extern "C" uint64_t gsi_display_memory(uint64_t * phys);
extern "C" void darwin_gsi_gpu_init(void);
extern "C" uint32_t gsi_display_gpu(uint32_t surface);
extern "C" int gsi_display_gpu_ok(void);
#endif

/* darwin: once user space owns the console the kernel's IOLog reaches no log we can read: say it in the loader's */
#define IOLog(...) darwin_tl(__VA_ARGS__)


#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

uint64_t gFBLogged[2];
uint8_t  gFBCalls[128];

/*
 * The display user space is told about. The system carries the identity of an iPhone (the loader's
 * identity.h, from the IPSW's device tree), and Darwin knows what screen that phone has: with any other
 * size MobileGestalt reports an unknown screen class and the user interface has no layout for it.
 * So the display is always the iPhone's -- the loader puts its pixels in /chosen/display-size and its
 * scale in /chosen/display-scale -- and a swap scales the picture to the panel that is really there
 * (in QEMU the loader makes the panel exactly this size and nothing is scaled). Without the loader's
 * word it is the iPhone X's. Boot-args fbwidth= and fbheight= change the size reported (0: the panel's).
 * What is drawn is the canvas (gFBCanvas below), the iPhone's width at the panel's shape; a swap's layers
 * are placed in the display's size all the same (CoreAnimation's destination rectangles: 828 x 1792 for a
 * surface of 828 x 1840), and the display's size is what is mapped onto the panel.
 */

/*
 * The pixels an inch of the iPhones' screens, which MobileGestalt holds the size against (24B119's table of screens in
 * libMobileGestalt: a size with any other pitch is a screen of no class, "screen parameters are unexpected").
 */
static const struct { uint16_t width, height, ppi; } kFBPitches[] = {
	{ 640, 1136, 326 }, { 750, 1334, 326 }, { 828, 1792, 326 }, { 1080, 2340, 476 }, { 1125, 2436, 458 },
	{ 1170, 2532, 460 }, { 1179, 2556, 460 }, { 1206, 2622, 460 }, { 1242, 2688, 458 }, { 1260, 2736, 460 },
	{ 1284, 2778, 458 }, { 1290, 2796, 460 }, { 1320, 2868, 460 },
};

uint32_t
dotsPerInch(uint32_t width, uint32_t height)
{
	for (unsigned i = 0; i < sizeof(kFBPitches) / sizeof(kFBPitches[0]); i++) {
		if (kFBPitches[i].width == width && kFBPitches[i].height == height) {
			return kFBPitches[i].ppi;
		}
	}
	return kFBDotsPerInch * width / kFBDefaultWidth;
}

static TUNABLE(uint32_t, gFBWidth, "fbwidth", kFBNotGiven);
static TUNABLE(uint32_t, gFBHeight, "fbheight", kFBNotGiven);
/*
 * Boot-arg fbscale=N: the same points drawn at N pixels a point instead of the iPhone's own scale (fbscale=2 on
 * an iPhone X's 375 x 812 points). Everything that is drawn is drawn by the processor, and this is that many
 * fewer pixels to draw; the picture is then enlarged to the panel and is that much less sharp.
 */
#define kFBDefaultScale         3
static TUNABLE(uint32_t, gFBScale, "fbscale", 0);
/* Boot-arg fbtrace=N: log the first N calls of every selector (default 3). */
TUNABLE(uint32_t, gFBTrace, "fbtrace", 3);
/*
 * The canvas: the size user space draws the screen at, where it is not the display's (IOMobileFramebuffer.framework
 * reads canvas-width and canvas-height off this service's provider, and CoreAnimation, UIKit and the rest lay the
 * screen out at it -- what an iPhone Plus draws 1242 x 2208 with on a display of 1080 x 1920). A panel taller for its
 * width than the iPhone's screen gets a canvas of the iPhone's width and the panel's shape, and the picture fills the
 * panel at the same scale both ways instead of being stretched up and down; the display itself stays the iPhone's,
 * which is what MobileGestalt knows the screen by. Boot-arg fbcanvas=1 asks for it, 0 for
 * the display stretched as before; not given, the GSI has it and a phone that boots this kernel itself does not.
 */
#if DARWIN_GSI
#define kFBCanvas       1
#else
#define kFBCanvas       0
#endif
static TUNABLE(uint32_t, gFBCanvas, "fbcanvas", kFBCanvas);

/*
 * A recording of the screen, for a machine one cannot look at while it runs (the phone is
 * reached only through the boot loader, before and after the kernel).
 * Boot-args rec_secs=N [rec_start=S] [rec_mb=M]: from S seconds after the first frame, for N
 * seconds, every frame that is shown is also kept -- one pixel of every REC_STEP in each
 * direction, three bytes a pixel -- in a piece of memory of M megabytes (default 480, which
 * is 520 frames) that is left in place when the kernel returns to the loader. The loader
 * hands it to the host ("bench recording"), where tools/recording.py makes a video of it.
 *
 *   struct rec_header, then per frame: struct rec_frame, width * height pixels (R, G, B)
 *
 * Boot-arg rec_ring=1: when the memory is full the recording does not stop but goes on over its
 * oldest frames, so that what it holds at the end is the last of the run: for something that
 * happens once in a long session, the run is ended right after it (five fingers) and the frames
 * before it are there. The header ("RWREC003") says where the oldest frame is (frames are all
 * the same size, one after the other) and when the recording began, in the kernel's time, for the
 * frames to be matched with what the window server's per-frame lines (glframes=1,
 * eagl.c) say. rec_step=N (2 to 8, default 3) keeps one pixel of every N instead of 3:
 * N = 4 holds 1.8 times as many frames, 6 four times. The memory is taken from the system's for the
 * whole run: 640 MB of it under a long session of applications had Darwin killing processes for
 * memory, SpringBoard and the window server among them (two respring in one run); 256 did not.
 */
static TUNABLE(uint32_t, gRecSeconds, "rec_secs", 0);
static TUNABLE(uint32_t, gRecStart, "rec_start", 0);
static TUNABLE(uint32_t, gRecMegabytes, "rec_mb", 480);
static TUNABLE(uint32_t, gRecRing, "rec_ring", 0);
static TUNABLE(uint32_t, gRecStep, "rec_step", 3);
/* boot-arg fb_diff=1: which pixels of the panel each frame changed (it costs: the panel's memory is slow to read) */
static TUNABLE(uint32_t, gDiff, "fb_diff", 0);
/*
 * Boot-arg fb_filter=0: the picture is scaled to the panel nearest neighbour, as it once was. The
 * iPhone's 1125 x 2436 on this panel's 1080 x 2400 is 45 columns and 36 rows fewer: nearest
 * neighbour leaves out every 25th column and every 67th row, and where one of them goes through a
 * letter or a slanting line, that is a step in it or a stroke a pixel thinner -- text and lines a
 * little crooked, here and there and never in the same places twice. By default every pixel of the
 * panel is worked out from the four of the picture around where it falls (bilinear).
 */
static TUNABLE(uint32_t, gFilter, "fb_filter", 1);
static TUNABLE(uint32_t, gRefreshHz, "fb_hz", kFBRefreshHz);
/*
 * Boot-arg fb_calm_hz=N (60; 0: no limit): frames a second at most while no finger has been on the screen for CALM_AFTER_MS,
 * when the display refreshes faster. Whatever moves by itself -- a wallpaper, a lock screen -- was drawn 120 times a second
 * for nobody: half a core of the window server's and the GPU with it, all day (redwood). The panel refreshes as it did; a
 * frame is held for every second refresh of it, or third, and the window server with it, whose clock starts again from the
 * frame it waited for (fb_queue).
 */
static TUNABLE(uint32_t, gCalmHz, "fb_calm_hz", 60);
/*
 * Boot-arg fb_pace=1 (the default, where frames are shown by address and the panel's refreshes are known): every frame is meant for a
 * refresh of its own, as far after the one before it as the window server handed it over after it (DisplayPace.h). fb_pace=0: each at
 * the first refresh after the GPU is done with it. Either way the "pace:" line says how many steps on the panel were not the frames'.
 */
#if DARWIN_GSI
#define PACE_BY_DEFAULT 0                               /* (Android's display shows those frames, at a refresh of its choosing) */
#else
#define PACE_BY_DEFAULT 1
#endif
static TUNABLE(uint32_t, gPace, "fb_pace", PACE_BY_DEFAULT);
#define CALM_AFTER_MS   3000                            /* (a list let go of runs on for two seconds) */
/* boot-arg fb_beat=1: frames shown on a beat of the refresh rate, at an even pace; fb_beat=0, the default: as soon as
 * the GPU is done with them (the swap queue in MiniIOMobileFramebuffer.h says more) */
static TUNABLE(uint32_t, gOnTheBeat, "fb_beat", 0);
/*
 * Boot-arg fb_double=1: the frame is scaled into a copy in ordinary memory first and copied to the
 * panel's memory afterwards. Without a tearing-effect signal or a page flip that hides no tear, and on
 * the phone (30 October, rc.jobs.latency-bench, tools/smoothness.py) it cost the window server: the
 * presenter took 5.4 ms a frame instead of 3.1 (median) and twice as many of the window server's own
 * frames took over 16.7 ms, the copy's memory traffic beside the GPU's. Off by default.
 */
static TUNABLE(uint32_t, gDoubleBuffer, "fb_double", 0);
/*
 * Boot-arg fb_threads=N (1 to 8): so many processors scale a frame onto the panel together (see
 * drawRows()). Three by default: a frame is in the panel's memory 3 ms after its turn instead of 9
 * to 10 (the phone, 15 October; fb_threads=1 is how it was).
 */
static TUNABLE(uint32_t, gThreads, "fb_threads", 4);
/*
 * Boot-arg fb_yuv=1: a swap layer of two planes ('420f', '420v': a video's frames, the camera's preview) is drawn as
 * well, under the others, and the four-byte layers drawn after it in that swap are laid over it by their alpha
 * (premultiplied, as CoreAnimation renders them). iOS hands a video to the display as a layer of its own and leaves a
 * transparent hole for it in the layer of everything else; without, the hole is a black one (Camera.app's preview).
 * On by default (fb_yuv=0: such a layer is left out, as before); a swap without one is drawn as before either way.
 */
static TUNABLE(uint32_t, gYUV, "fb_yuv", 1);
/*
 * Boot-arg fb_small=0: the drawers anywhere, as before. By default, on a phone with slower cores
 * (three Cortex-A55 beside four A78 on a Snapdragon 780G), the presenter and its helpers are bound to those, one
 * each, and there are no more of them than there are such cores. Kernel threads run above every
 * thread of the user interface: drawing a frame on four of the fast cores at once took them from
 * SpringBoard, the window server and the application for 5 to 9 ms of every frame, and during a
 * launch interrupted by the home gesture all seven cores were busy (the phone, 30 October). The
 * scaling streams through memory and keeps up on the small cores.
 * That was with the frame written behind the panel's readout, band by band, which paced the copy whichever core
 * did it. Shown by address (flipping) the copy is as fast as its cores: 10-13 ms a frame on the A55s, 2-4 on the
 * A78s, and with the Edge scheduler keeping the interface on the A78s the frames came faster with the copy there --
 * the home screen's pages 63 a second against 55, Settings' list 89 against 73, Notification Center 83 against 62
 * (the display driver's fps lines, 25 November). So 0 by default now; fb_small=1 binds them to the A55s again.
 */
static TUNABLE(uint32_t, gSmallCores, "fb_small", 0);

static void
bindDrawer(unsigned index, const char * who)
{
	int cpu;

	if (!gSmallCores || darwin_slow_cores() < 2) {
		return;
	}
	cpu = darwin_bind_slow_core(index);
	if (cpu >= 0) {
		IOLog("MiniIOMobileFramebuffer: %s on cpu %d, a slower core\n", who, cpu);
	} else {
		IOLog("MiniIOMobileFramebuffer: %s anywhere: no slower core up for it\n", who);
	}
}
/* boot-arg fb_queue=N: frames that may wait for the panel, 1 or 2 (the default, for the reason MiniIOMobileFramebuffer.h gives) */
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
 * touch takes to show (tools/latency.py; the touch's own lines: bsd/dev/board/input/input.c).
 */
TUNABLE(uint32_t, gTouchLat, "touch_lat", 0);
/* boot-arg fb_fps=1, the default: a line a second while something moves, the frames shown in it ("fps:"), the time
 * they moved, the longest of them, how many missed one refresh and how many two; fb_fps=0: none */
static TUNABLE(uint32_t, gFps, "fb_fps", 1);
/*
 * Flipping (boot-arg fb_flip, 1 by default where the board names the pipe the firmware scans its framebuffer out through,
 * soc: [display] scanout_pipe, ctl0; board: [screen] flip_region). Written into the one buffer the panel is read from,
 * each frame had to wait for the readout band by band -- some 9 ms of every frame's 16 in this driver, the window
 * server's frames held behind it (15.8 ms a frame here, 4 of them waiting for the GPU). Instead
 * the frame is drawn into a buffer the panel is not reading, as fast as it can be written, and shown by its address:
 * the pipe's SRC0_ADDR, which takes at the next refresh once the control path's flush has the pipe's bit (Linux's
 * dpu_hw_sspp / dpu_hw_ctl). FLIP_BUFFERS of them in the firmware's reservation (Android's cont_splash_region,
 * outside the loader's window for this kernel): the one on the panel, the one flushed and not yet taken, and the one
 * drawn into.
 */
static TUNABLE(uint32_t, gFlip, "fb_flip", 1);
#define FLIP_NONE               (~0u)
#define SSPP_SRC0_ADDR          0x14
#define CTL_FLUSH               0x18
#define INTF_INTR_STATUS        0x1c4                   /* (DPU 7's interface interrupts, dpu_hw_interrupts.c: bit 0 an underrun) */
/* the pipe's fetch and its scaler (dpu_hw_sspp.c, dpu_hw_util.c: QSEED3, whose layout QSEED3LITE keeps; the device tree's
 * qcom,sde-sspp-qseed-off 0xa00, version 0x3000 as the pipe answers) */
#define SSPP_SRC_SIZE           0x00
#define SSPP_SRC_XY             0x08
#define SSPP_SRC_YSTRIDE0       0x24
#define SSPP_SW_PIX_EXT         0x100                   /* C0, C1C2, C3 at 0x10 apart: LR, TB, REQ_PIXELS */
#define QSEED                   0xa00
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
/*
 * Boot-arg fb_scanout (1 by default, with flipping): a frame that is the window server's one surface over the whole
 * display, made in one piece for it (MiniIOSurfaceSetScanout), is not copied at all -- the pipe fetches the surface
 * itself and its scaler stretches it to the panel, as Android's display driver shows its frames. The copy took the
 * presenter 2-4 ms of a frame on the A78s (its helpers on several of them at once, above the interface's threads) and
 * kept the kernel at a second of processor time in two; the phone ran at 85 C, its cores held at 1.2-1.5 GHz. Under
 * the GSI the surface is made in the display's memory, Android's, and the launcher's plane shows it (flipStart(); darwin-launcher -S:
 * no such memory, every frame copied).
 */
static TUNABLE(uint32_t, gScanout, "fb_scanout", 1);
/*
 * Boot-arg fb_planes=1 (the default, with fb_scanout): a frame of several layers -- a video under the window server's frame, a
 * layer over it -- is not put together by the processor: the display controller fetches each from where it is, by a pipe of its
 * own, and blends them itself at every refresh. The window server's surface over the display is fetched as it is; another layer
 * is drawn into a buffer of its own, at the panel's size, when it has changed. Which pipes there are is known of the
 * controller's version (DisplayPlanes.cpp); on a controller not known, with two mixers for the panel, too few pipes or
 * buffers, or for a frame it cannot show so, frames are put together in RAM as before. fb_planes=2: a square is shown over every
 * frame by a second pipe, to see that it works on a phone whose window server never has two layers. fb_planes=0: off.
 */
static TUNABLE(uint32_t, gPlanes, "fb_planes", 1);
#define PLANE_SQUARE            96
#define INTF_INTR_CLEAR         0x1c8
#define CTL_INTF_FLUSH          0x110
#define CTL_FLUSH_INTF          (1u << 31)              /* (dpu_hw_ctl.c: INTF_IDX, with CTL_INTF_FLUSH's bit for the interface) */
static IOMobileFramebuffer * gFlipping;         /* the one that flips, for darwin_display_quiesce() */

uint64_t
micros(uint64_t absolute)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(absolute, &ns);
	return ns / 1000;
}

uint32_t
refreshHz(void)
{
#if DARWIN_GSI
	static uint32_t panelHz = UINT32_MAX;
	if (panelHz == UINT32_MAX) {
		uint32_t asked = 0;
		const uint32_t hz = gsi_display_hz();

		panelHz = !PE_parse_boot_argn("fb_hz", &asked, sizeof(asked)) && hz >= 30 && hz <= 240 ? hz : 0;
	}
	if (panelHz != 0) {
		return panelHz;
	}
#endif
	return gRefreshHz >= 1 && gRefreshHz <= 240 ? gRefreshHz : kFBRefreshHz;
}
static inline uint32_t
recStep(void)
{
	return gRecStep >= 2 && gRecStep <= 8 ? gRecStep : 3;
}
#define REC_STEP        recStep()

/*
 * The panel's own refresh (boot-arg fb_scan, on by default; bsd/dev/board/video/display_scan.c says where it is
 * read from). A command-mode panel: at each of its refreshes the display controller
 * reads this framebuffer out to it, top to bottom, in about half a refresh, and leaves it alone the
 * rest. Redwood's is a video one, read out all the time but its blanking (8.23 of 8.34 ms): a band then
 * has a refresh's time between its two readouts, the next band a line later. Without this its frames
 * were written whenever they came, and with frames coming faster than 60 a second the panel showed
 * bands of the frame before. Two things follow from knowing when:
 *   - the refresh told to the window server (the "vsync" of the user client, MiniIOMobileFramebufferUserClient.cpp) is the panel's,
 *     not a timer of ours that drifts against it: a frame now and then shown twice and the next not
 *     at all is what such a drift looks like;
 *   - every band of rows of a frame is written only between the readout of it before (already
 *     read, the band may change) and the next (it must be done by then), all bands for the same
 *     next readout, the frame's target: that readout shows all of the new frame, none of it torn.
 * The model: a readout began at `start` (the counter said `frame`), they come every `period`, and a
 * line takes `line_ticks` to read out. It is kept up to date from the counters (scanObserve()).
 */
static TUNABLE(uint32_t, gScan, "fb_scan", 1);
/* fb_scan_lead=US: the first lead from a frame's start to its target, 1000 to 8000 microseconds (default 2000) */
static TUNABLE(uint32_t, gScanLeadUs, "fb_scan_lead", 2000);

struct panel_scan gPanel;               /* (its fields: MiniIOMobileFramebuffer.h) */
#define SCAN_MARGIN_US  250             /* kept between a band's writing and the readout of it */
#define FLIP_EARLY_US   200             /* a flush may be taken so long before the model's refresh ... */
#define FLIP_LATE_US    500             /* ... and so long after it: looked at every 100 us in between */

uint64_t
usToAbs(uint64_t us)
{
	uint64_t t;

	nanoseconds_to_absolutetime(us * NSEC_PER_USEC, &t);
	return t;
}

/* Read the counters once; while a readout is going on, it says exactly when it began. */
void
scanObserve(void)
{
	uint32_t frame, line;
	uint64_t now;

	if (!gPanel.ok || !darwin_display_scan(&frame, &line)) {
		gPanel.ok = false;
		return;
	}
	now = mach_absolute_time();
	if (line < 8 || line > gPanel.lines) {
		return;                         /* between two readouts (the counter stands at 1) */
	}
	gPanel.start = now - (uint64_t) line * gPanel.line_ticks;
	gPanel.frame = frame;
	if (frame - gPanel.ref_frame >= 240) {   /* four seconds and more: the period, to a part in 10^5 */
		gPanel.period = (gPanel.start - gPanel.ref_start) / (frame - gPanel.ref_frame);
	}
}

/* The first readout to begin at `after` or later. */
uint64_t
scanNextStart(uint64_t after)
{
	uint64_t start = gPanel.start, period = gPanel.period;

	if (after <= start) {
		return start;
	}
	return start + (after - start + period - 1) / period * period;
}

/*
 * Before rows [y0, y1) are written for the readout that begins at `target`: wait until the readout
 * before it has read them. Says false if it is too late for them to be in time (the readout of
 * them in `target` begun or about to): written then, the frame is torn there.
 */
static bool
scanWaitRows(int32_t y0, int32_t y1, uint64_t target)
{
	uint64_t open, now = mach_absolute_time(), margin = usToAbs(SCAN_MARGIN_US);

	if (target == 0 || y1 <= y0) {
		return true;
	}
	open = target - gPanel.period + (uint64_t) y1 * gPanel.line_ticks + margin;
	if (now < open && open - now < gPanel.period) {
		clock_delay_until(open);
		now = mach_absolute_time();
	}
	return now + margin < target + (uint64_t) y0 * gPanel.line_ticks;
}

/* ... and after: were they written in time? */
static inline bool
scanInTime(int32_t y0, uint64_t target)
{
	return target == 0 || mach_absolute_time() <= target + (uint64_t) y0 * gPanel.line_ticks;
}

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

/*
 * The panel's light made in software (bsd/dev/board/video/backlight.c, backend soft: a machine whose panel's
 * light cannot be set, QEMU among them): the frame is drawn into a copy in memory (as with fb_double)
 * and darkened on its way to the panel, so that a new level can be shown at once from that copy, also
 * when no new frame comes.
 */

static inline uint32_t
dimPixel(uint32_t pixel, uint32_t dim)
{
	uint32_t rb = ((pixel & 0x00ff00ffu) * dim >> 8) & 0x00ff00ffu;
	uint32_t ga = (((pixel >> 8) & 0x00ff00ffu) * dim) & 0xff00ff00u;

	return rb | ga;
}

/* Rows from the copy in memory to the panel: as they are, or darkened (aligned 32-bit stores only). */
static void
toPanel(uint8_t * to, const uint8_t * from, size_t bytes)
{
	uint32_t dim = darwin_backlight_dim();

	if (dim >= 256) {
		memcpy(to, from, bytes);
		return;
	}
	volatile uint32_t * out = (volatile uint32_t *) to;
	const uint32_t * in = (const uint32_t *) from;

	for (size_t i = 0, n = bytes / 4; i < n; i++) {
		out[i] = dimPixel(in[i], dim);
	}
}

static uint32_t
swapWord(const uint8_t * swap, unsigned offset)
{
	uint32_t value;

	memcpy(&value, swap + offset, sizeof(value));
	return value;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */



OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

#define kReportSwapsShown       IOREPORT_MAKEID('S', 'w', 'a', 'p', 's', ' ', ' ', ' ')
#define kReportSwapsLate        IOREPORT_MAKEID('S', 'w', 'a', 'p', 'L', 'a', 't', 'e')
#define kReportSwapsLost        IOREPORT_MAKEID('S', 'w', 'a', 'p', 'L', 'o', 's', 't')

void
IOMobileFramebuffer::startReporting(void)
{
	fReporter = IOSimpleReporter::with(this, kIOReportCategoryField, kIOReportUnitEvents);
	if (fReporter == NULL) {
		return;
	}
	fReporter->addChannel(kReportSwapsShown, "Swaps shown");
	fReporter->addChannel(kReportSwapsLate, "Swaps late");
	fReporter->addChannel(kReportSwapsLost, "Swaps given up");
	if (IOReportLegend::addReporterLegend(this, fReporter, "Display", "Swaps") != kIOReturnSuccess) {
		OSSafeReleaseNULL(fReporter);
	}
}

IOReturn
IOMobileFramebuffer::configureReport(IOReportChannelList * channels, IOReportConfigureAction action, void * result,
    void * destination)
{
	IOReturn ret = IOService::configureReport(channels, action, result, destination);

	if (fReporter != NULL) {
		(void) fReporter->configureReport(channels, action, result, destination);
	}
	return ret;
}

IOReturn
IOMobileFramebuffer::updateReport(IOReportChannelList * channels, IOReportUpdateAction action, void * result,
    void * destination)
{
	IOReturn ret = IOService::updateReport(channels, action, result, destination);

	if (fReporter != NULL) {
		fReporter->setValue(kReportSwapsShown, (int64_t) fSwapsShown);
		fReporter->setValue(kReportSwapsLate, (int64_t) fReportLate);
		fReporter->setValue(kReportSwapsLost, (int64_t) fReportLost);
		(void) fReporter->updateReport(channels, action, result, destination);
	}
	return ret;
}

static IOMobileFramebuffer * gLightFramebuffer;      /* (backend soft) whom a new light is shown by */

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
 * refreshHz() (60 Hz, boot-arg fb_hz=N: at N; under the GSI the panel's own), with one colour mode, 8-bit RGB. The identifiers are what "the current mode"
 * (block 0x40) answers with.
 */

void
IOMobileFramebuffer::publishModes(void)
{
	/*
	 * Darwin 26 takes the modes the way a real phone's display driver lays them out (an M1's AppleCLCD2,
	 * read with ioreg, is the model here): besides the attributes, each element carries its binary
	 * description (ElementData), and the timing says it is the preferred one. With only the attributes
	 * Darwin 16.5 was content; Darwin 26 found no preferred mode ("preferred mode (0 x 0)", current mode
	 * 16383 x 16383) and never drew. The porches are made up, the pixel clock follows from them.
	 */
	const uint32_t hz = refreshHz();
	const uint32_t hSync = 32, hBack = 42, hFront = 8, vSync = 8, vBack = 42, vFront = 32;
	const uint32_t hTotal = fDisplayWidth + hSync + hBack + hFront, vTotal = fDisplayHeight + vSync + vBack + vFront;
	const uint64_t pixelClock = (uint64_t) hTotal * vTotal * hz;
	const uint32_t lineRate = (uint32_t) (((pixelClock << 16) / hTotal) / 1000);     /* kHz, 16.16 */
	const uint32_t frameRate = hz << 16;                                            /* Hz, 16.16 */
	uint32_t timingData[20] = {
		0, hTotal, fDisplayWidth, hSync, hBack, hFront, lineRate, 1, 0,
		vTotal, fDisplayHeight, vSync, vBack, vFront, frameRate, 1, 0,
		(uint32_t) pixelClock, 13, 0,
	};
	uint8_t colorData[32] = { 8 };
	OSDictionary * timing = OSDictionary::withCapacity(24);
	OSDictionary * horizontal = OSDictionary::withCapacity(9);
	OSDictionary * vertical = OSDictionary::withCapacity(9);
	OSDictionary * color = OSDictionary::withCapacity(12);
	OSDictionary * refresh = OSDictionary::withCapacity(6);
	OSDictionary * attributes = OSDictionary::withCapacity(1);
	OSDictionary * product = OSDictionary::withCapacity(1);
	OSArray * timings = OSArray::withCapacity(1);
	OSArray * colors = OSArray::withCapacity(1);
	OSArray * none = OSArray::withCapacity(1);
	OSData * data;
	uint64_t frameTicks;

	if (timing == NULL || horizontal == NULL || vertical == NULL || color == NULL || refresh == NULL ||
	    attributes == NULL || product == NULL || timings == NULL || colors == NULL || none == NULL) {
		goto out;                       /* (what was made is let go again) */
	}
	colorData[12] = 16;                                     /* colorimetry */
	setNumber(color, "ID", kFBColorID);
	setNumber(color, "ElementType", 1);
	setNumber(color, "StandardType", 0);
	setNumber(color, "PixelEncoding", 0);                   /* RGB 4:4:4 */
	setNumber(color, "Depth", 8);
	setNumber(color, "Colorimetry", 16);
	setNumber(color, "EOTF", 0);
	setNumber(color, "DynamicRange", 0);
	setNumber(color, "SupportsDSC", 0);
	setNumber(color, "Score", 240999);
	color->setObject("IsVirtual", kOSBooleanFalse);
	if ((data = OSData::withBytes(colorData, sizeof(colorData))) != NULL) {
		color->setObject("ElementData", data);
		data->release();
	}
	colors->setObject(color);

	setNumber(horizontal, "Active", fDisplayWidth);
	setNumber(horizontal, "Total", hTotal);
	setNumber(horizontal, "SyncWidth", hSync);
	setNumber(horizontal, "BackPorch", hBack);
	setNumber(horizontal, "FrontPorch", hFront);
	setNumber(horizontal, "SyncPolarity", 1);
	setNumber(horizontal, "PixelRepetition", 0);
	setNumber(horizontal, "SyncRate", lineRate);
	setNumber(horizontal, "PreciseSyncRate", lineRate);
	setNumber(vertical, "Active", fDisplayHeight);
	setNumber(vertical, "Total", vTotal);
	setNumber(vertical, "SyncWidth", vSync);
	setNumber(vertical, "BackPorch", vBack);
	setNumber(vertical, "FrontPorch", vFront);
	setNumber(vertical, "SyncPolarity", 1);
	setNumber(vertical, "PixelRepetition", 0);
	setNumber(vertical, "SyncRate", frameRate);
	setNumber(vertical, "PreciseSyncRate", frameRate);
	setNumber(timing, "ID", kFBTimingID);
	setNumber(timing, "ElementType", 0);
	setNumber(timing, "StandardType", 0);
	setNumber(timing, "TimingType", 3);
	setNumber(timing, "ScanInformation", 0);
	setNumber(timing, "Score", 16346);
	setNumber(timing, "AspectRatio", 13);
	setNumber(timing, "PreciseAspectRatio", (uint64_t) fDisplayWidth * 65536 / fDisplayHeight);
	setNumber(timing, "ValidPixelEncodings", 1);
	setNumber(timing, "MinimumVariableRefreshRate", 0);
	setNumber(timing, "MaximumVariableRefreshRate", 0);
	timing->setObject("IsPreferred", kOSBooleanTrue);
	timing->setObject("IsVirtual", kOSBooleanFalse);
	timing->setObject("IsOverscanned", kOSBooleanFalse);
	timing->setObject("IsInterlaced", kOSBooleanFalse);
	timing->setObject("IsSplit", kOSBooleanFalse);
	timing->setObject("IsPromoted", kOSBooleanFalse);
	timing->setObject("HorizontalAttributes", horizontal);
	timing->setObject("VerticalAttributes", vertical);
	timing->setObject("ColorModes", colors);
	timing->setObject("DiscreteMediaRefreshRates", none);
	timing->setObject("UnsafeColorElementIDs", none);
	timing->setObject("DSCRequiredColorElementIDs", none);
	if ((data = OSData::withBytes(timingData, sizeof(timingData))) != NULL) {
		timing->setObject("ElementData", data);
		data->release();
	}
	timings->setObject(timing);

	setProperty("TimingElements", timings);
	setProperty("ColorElements", colors);
	setProperty("DPTimingModeId", kFBTimingID, 32);
	setProperty("DisplayWidth", fDisplayWidth, 32);
	setProperty("DisplayHeight", fDisplayHeight, 32);
	setProperty("PixelClock", pixelClock, 64);
	attributes->setObject("ProductAttributes", product);
	setProperty("DisplayAttributes", attributes);
	nanoseconds_to_absolutetime(NSEC_PER_SEC / hz, &frameTicks);
	setNumber(refresh, "displayMinRefreshInterval", (1ULL << 32) / hz);
	setNumber(refresh, "displayMaxRefreshInterval", (1ULL << 32) / hz);
	setNumber(refresh, "displayMinRefreshIntervalMachTime", frameTicks);
	setNumber(refresh, "displayMaxRefreshIntervalMachTime", frameTicks);
	setNumber(refresh, "displayRefreshStep", 0);
	setNumber(refresh, "displayRefreshStepMachTime", 0);
	setProperty("IOMFBDisplayRefresh", refresh);
out:
	OSSafeReleaseNULL(timings);
	OSSafeReleaseNULL(colors);
	OSSafeReleaseNULL(none);
	OSSafeReleaseNULL(timing);
	OSSafeReleaseNULL(horizontal);
	OSSafeReleaseNULL(vertical);
	OSSafeReleaseNULL(color);
	OSSafeReleaseNULL(refresh);
	OSSafeReleaseNULL(attributes);
	OSSafeReleaseNULL(product);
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
	fLock = IOLockAlloc();
	fFlipLock = IOLockAlloc();
	fSwapLock = IOLockAlloc();
	bzero(fLayers, sizeof(fLayers));        /* no layer yet */
	if (kernel_thread_start(&IOMobileFramebuffer::presenterMain, this, &thread) != KERN_SUCCESS) {
		IOLog("MiniIOMobileFramebuffer: no thread to put frames on the panel with\n");
		return false;
	}
	thread_set_thread_name(thread, "frames to the panel");
	thread_deallocate(thread);
	fThreads = gThreads >= 1 && gThreads <= 8 ? gThreads : 1;
	if (gSmallCores && darwin_slow_cores() >= 2 && fThreads > darwin_slow_cores()) {
		fThreads = darwin_slow_cores();
	}
	fHelperLock = IOLockAlloc();
	for (unsigned i = 0; i + 1 < fThreads; i++) {
		if (kernel_thread_start(&IOMobileFramebuffer::helperMain, this, &thread) != KERN_SUCCESS) {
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
	uint32_t width = kFBDefaultWidth, height = kFBDefaultHeight, ownScale = kFBDefaultScale;
	{
		IORegistryEntry * chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
		OSData * size = chosen ? OSDynamicCast(OSData, chosen->getProperty("display-size")) : NULL;
		OSData * scale = chosen ? OSDynamicCast(OSData, chosen->getProperty("display-scale")) : NULL;

		if (size != NULL && size->getLength() == 2 * sizeof(uint32_t)) {
			const uint32_t * pixels = (const uint32_t *) size->getBytesNoCopy();
			width = pixels[0];
			height = pixels[1];
		}
		if (scale != NULL && scale->getLength() == sizeof(uint32_t) && *(const uint32_t *) scale->getBytesNoCopy() != 0) {
			ownScale = *(const uint32_t *) scale->getBytesNoCopy();
		}
		OSSafeReleaseNULL(chosen);
	}
	if (gFBWidth != kFBNotGiven) {
		width = gFBWidth;
	}
	if (gFBHeight != kFBNotGiven) {
		height = gFBHeight;
	}
	fWidth = width ? width : fPanelWidth;
	fHeight = height ? height : fPanelHeight;
	const uint32_t pointScale = gFBScale != 0 ? gFBScale : ownScale;
	if (gFBScale != 0 && gFBScale != ownScale) {
		static const char * const places[][2] = { { "/chosen", "display-scale" }, { "/product", "artwork-scale-factor" } };
		uint32_t scale = gFBScale;

		fWidth = fWidth / ownScale * scale;
		fHeight = fHeight / ownScale * scale;
		/* what the loader's device tree says about the scale is where MobileGestalt has it from */
		for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
			IORegistryEntry * node = IORegistryEntry::fromPath(places[i][0], gIODTPlane);

			if (node != NULL) {
				node->setProperty(places[i][1], &scale, sizeof(scale));
				node->release();
			}
		}
	}
	fDisplayWidth = fWidth;
	fDisplayHeight = fHeight;
	if (gFBCanvas != 0 && fPanelWidth != 0 && fPanelHeight > fPanelWidth && fWidth != 0 && pointScale != 0) {
		/* the panel's shape at the display's width, in whole points */
		uint64_t tall = ((uint64_t) fWidth * fPanelHeight + fPanelWidth / 2) / fPanelWidth;

		tall = (tall + pointScale / 2) / pointScale * pointScale;
		if (tall > fHeight && tall < 2 * (uint64_t) fHeight) {
			const uint32_t w = fWidth, h = (uint32_t) tall;

			fHeight = h;
			provider->setProperty("canvas-width", (void *) &w, sizeof(w));
			provider->setProperty("canvas-height", (void *) &h, sizeof(h));
		}
	}
	{
		/* the panel, for what user space places in its pixels (inject_island.c) */
		IORegistryEntry * chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
		const uint32_t panel[2] = { fPanelWidth, fPanelHeight };

		if (chosen != NULL) {
			chosen->setProperty("darwin-panel-size", (void *) panel, sizeof(panel));
			chosen->release();
		}
	}
	fColumn = IONewZero(uint32_t, fPanelWidth);
	fColumnWeight = IONewZero(uint16_t, fPanelWidth);
	fDiff = gDiff != 0;
	fDiffLeft = fDiffTop = ~0u;
	printf("MiniIOMobileFramebuffer: display %ux%u, drawn at %ux%u, on a panel of %ux%u (%u bytes per row)\n",
	    fDisplayWidth, fDisplayHeight, fWidth, fHeight, fPanelWidth, fPanelHeight, fRowBytes);
	flipStart();
	if (fFlipCount != 0) {
		gFlipping = this;
	}
	/* (the frame: rows of 4 bytes a pixel, padded to 64 bytes as IOSurface pads them, and a little to spare) */
	fScanLead = usToAbs(gScanLeadUs >= 1000 && gScanLeadUs <= 8000 ? gScanLeadUs : 2000);
	if (gScan) {
		scanCalibrate();
	}
	if (gDoubleBuffer || darwin_backlight_soft()) {
		vm_size_t backBufferSize = (vm_size_t) fPanelHeight * fRowBytes;
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut, backBufferSize, 64);
		if (memory != NULL) {
			fBackBufferDescriptor = memory;
			fBackBuffer = (uint8_t *) memory->getBytesNoCopy();
			bzero(fBackBuffer, backBufferSize);
			IOLog("MiniIOMobileFramebuffer: backbuffer allocated (%u KB) for double buffering\n",
			    (unsigned) (backBufferSize >> 10));
		} else {
			IOLog("MiniIOMobileFramebuffer: backbuffer allocation failed, using direct framebuffer\n");
			fBackBuffer = NULL;
			fBackBufferDescriptor = NULL;
		}
	} else {
		fBackBuffer = NULL;
		fBackBufferDescriptor = NULL;
	}
	if (fBackBuffer != NULL && darwin_backlight_soft()) {
		fLightCall = thread_call_allocate(&IOMobileFramebuffer::lightCall, this);
		gLightFramebuffer = this;
		darwin_backlight_set_redraw(&IOMobileFramebuffer::lightChanged);
		IOLog("MiniIOMobileFramebuffer: the panel's light is made here (hw.backlight, backend soft)\n");
	}

	if (gRecSeconds != 0) {
		/* one piece of physical memory: the loader will send it over USB as it lies */
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, (mach_vm_size_t) gRecMegabytes << 20, ~0ULL);

		if (memory != NULL) {
			struct rec_header * header = (struct rec_header *) memory->getBytesNoCopy();

			fRecMemory = memory;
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
	/* for who draws with the GPU (eagl.c): a frame need not be waited for before it is handed over */
	setProperty("DarwinWaitsForGPU", kOSBooleanTrue);
	publishModes();
	setName("disp0");
	startReporting();
	registerService();
	return true;
}

/* Keep a small copy of the frame that is about to be shown (the surface is the whole screen). */

/* physical memory outside the kernel's (registers, the firmware's reservation) mapped for good, its address or NULL */
static void *
mapPhysical(uint64_t phys, uint64_t length, IOOptionBits cache)
{
	IOMemoryDescriptor * md = IOMemoryDescriptor::withAddressRange(phys, length, kIODirectionInOut | kIOMemoryMapperNone, NULL);
	IOMemoryMap * map = md != NULL ? md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | cache) : NULL;

	OSSafeReleaseNULL(md);
	return map != NULL ? (void *) map->getVirtualAddress() : NULL;     /* (the map is kept: never released) */
}

/*
 * Flipping's buffers and registers (gFlip), once the panel's geometry is known. Off -- frames written into the one buffer
 * as before -- unless the board names the pipe, the control path and the reservation, and the pipe is seen fetching the
 * firmware's framebuffer (so that what is written there is what this driver takes it for).
 */
void
IOMobileFramebuffer::flipStart(void)
{
	const struct darwin_board * board = darwin_board();
	size_t frame;
	unsigned count;

	fFront = 0;
	fPending = FLIP_NONE;
	for (unsigned i = 0; i < PLANE_DRAWN; i++) {
		fFrontDrawn[i].buffer = fPendingDrawn[i].buffer = FLIP_NONE;
	}
#if DARWIN_GSI
	/*
	 * the GSI: the display controller is Android's, the launcher's to tell (osfmk/gsi/gsi_boot.h's struct gsi_display): a
	 * frame drawn here is the framebuffer's, which the launcher copies to the panel as before; the window server's one
	 * surface over the display, made in the display's memory, it shows as it is, stretched by the panel's plane
	 * (fb_scanout) -- the drawing and the copy (some 4 and 2 ms of a frame) are not done at all. That memory must be the
	 * GPU's as well (darwin-gpud gave it kgsl): the window server's GPU draws the frames there.
	 */
	if (gScanout && !darwin_gsi_kgsl_scanout() && gsi_display_gpu_ok()) {
		/*
		 * The GPU is the phone's OpenGL ES (darwin-gpud) and the panel a layer of SurfaceFlinger's: the window server's
		 * frames are drawn into buffers of Android's the GPU holds (gsi_gles.h's SURFACE), and one that is the whole of a
		 * frame is shown as it is, that buffer given to the layer -- neither drawn here nor read back by the GPU. Any
		 * other frame is drawn into the framebuffer as before.
		 */
		fFlipVirt[0] = fBase;
		fFlipPhys[0] = vinfo.v_physaddr;
		fFlipCount = 1;
		fScanoutOK = true;
		fGpuShow = true;
		IOLog("MiniIOMobileFramebuffer: scanout: the window server's frames the GPU holds shown as they are, by the layer "
		    "on SurfaceFlinger\n");
		return;
	}
	/*
	 * ... or reims-vgpu's (darwin-gpud's device over the phone's Vulkan): its bundle copies each frame the GPU drew back
	 * from the frame's block into the frame's own pages, which are then the display's memory -- neither drawn here nor
	 * copied on by the launcher and the layer. GPU driver over the phone's Vulkan does the same (gpu/vulkan/).
	 */
	uint64_t displayBase = 0;
	bool copied = false;

	if (gScanout && !darwin_gsi_kgsl_scanout()) {
		darwin_gsi_gpu_init();  /* (the device tree's /gsi-gpu read, where the accelerator has not yet) */
		copied = gsi_gpu_region_size() != 0 && gsi_display_memory(&displayBase) != 0 &&
		    (gsi_gpu_kind() == GSI_GPU_KIND_REIMS || gsi_gpu_kind() == GSI_GPU_KIND_VULKAN);
	}
	if (!gScanout || !(darwin_gsi_kgsl_scanout() || copied)) {
		IOLog("MiniIOMobileFramebuffer: scanout: %s: the frames are drawn into the framebuffer\n",
		    !gScanout ? "fb_scanout=0" : "no display's memory the GPU's frames can be made in (darwin-launcher -S, or no GPU)");
		return;
	}
	if (MiniIOSurfaceSetScanout(fWidth, fHeight) == 0) {
		return;
	}
	fFlipVirt[0] = fBase;
	fFlipPhys[0] = vinfo.v_physaddr;
	fFlipCount = 1;
	fScanoutOK = true;
	IOLog("MiniIOMobileFramebuffer: scanout: the window server's %ux%u frames shown from the display's memory by the "
	    "launcher's plane%s\n", fWidth, fHeight, copied ? ", written there by Metal's plug-in" : "");
	return;
#endif
	if (!gFlip || board == NULL || board->display.scanout_pipe == 0 || board->display.ctl0 == 0 || board->display.flip_region == 0 ||
	    vinfo.v_physaddr == 0) {
		return;
	}
	/* the display block's registers have a clock only once it is turned on (the firmware takes it away: a read of the
	 * pipe without it was an SError): the panel scan's own start turns it on, as display_probe does */
	if (!darwin_display_scan_start()) {
		IOLog("MiniIOMobileFramebuffer: flipping: the display block's registers have no clock: off\n");
		return;
	}
	frame = ((size_t) fPanelHeight * fRowBytes + 0xfffff) & ~(size_t) 0xfffff;
	count = (unsigned) (board->display.flip_region / frame);
	count = count > FLIP_BUFFERS ? FLIP_BUFFERS : count;
	if (count < 2) {
		IOLog("MiniIOMobileFramebuffer: flipping: the reservation of %#x bytes holds %u frames of %zu: off\n", board->display.flip_region,
		    count, frame);
		return;
	}
	fPipeRegs = (volatile uint32_t *) mapPhysical(board->display.scanout_pipe, 0x1000, kIOMapInhibitCache);
	fCtlRegs = (volatile uint32_t *) mapPhysical(board->display.ctl0, 0x1000, kIOMapInhibitCache);
	fPipePhys = board->display.scanout_pipe;
	fCtlPhys = board->display.ctl0;
	fIntfPhys = board->display.intf;
	/* (the interface's number in CTL_INTF_FLUSH: DPU 7's interfaces 0x1000 apart from 0x34000 in the display block) */
	fIntfIndex = (board->display.intf & 0xfffff) >= 0x34000 ? ((board->display.intf & 0xfffff) - 0x34000) >> 12 : 1;
	if (fPipeRegs == NULL || fCtlRegs == NULL) {
		IOLog("MiniIOMobileFramebuffer: flipping: the pipe's or the control path's registers not mapped: off\n");
		return;
	}
	{
		darwin_mmio_watch("the scanout pipe's SRC0_ADDR", fPipePhys + SSPP_SRC0_ADDR);
		const uint32_t fetched = fPipeRegs[SSPP_SRC0_ADDR / 4];
		darwin_mmio_watch(NULL, 0);

		if (fetched != (uint32_t) vinfo.v_physaddr) {
			IOLog("MiniIOMobileFramebuffer: flipping: the pipe at %#x fetches %#x, not the framebuffer at %#llx: off\n",
			    board->display.scanout_pipe, fetched, (unsigned long long) vinfo.v_physaddr);
			return;
		}
	}
	fIntfRegs = board->display.intf != 0 ? (volatile uint32_t *) mapPhysical(board->display.intf, 0x1000, kIOMapInhibitCache) : NULL;
	fFlipPhys[0] = vinfo.v_physaddr;
	fFlipVirt[0] = fBase;
	/*
	 * The window server's frames first (scanout): the kernel's memory below 4 GB in one piece is some 25 MB by now, at the top
	 * of it -- the two buffers below took 21 MB of it, and then no piece of 5.8 MB was left for a frame of the window server's
	 * (scan3's run). Those frames are shown as they are; the buffers are for the frames drawn here, and with none of them a
	 * frame drawn here goes into the firmware's buffer: while one of the window server's is on the panel, at once, or else
	 * behind the panel's readout, as before flipping.
	 */
	unsigned scanSlots = gScanout ? MiniIOSurfaceSetScanout(fWidth, fHeight) : 0;
	/*
	 * (The rest of the firmware's reservation is not this kernel's: the first write into its second frame was an SError:
	 * the hypervisor maps the framebuffer alone. The other buffers are this kernel's memory, in one piece
	 * each and below 4 GB, for the pipe's 32-bit address; whether the display controller may fetch from it is seen at the
	 * first flips: an underrun at the interface, and flipping is undone, the firmware's buffer shown again.)
	 */
	for (unsigned i = 1; i < count; i++) {
		/* (what the loader kept below 4 GB first: a window all above it has no other) */
		void * kernel = NULL;

		fFlipPhys[i] = 0;
		fFlipMemory[i] = MiniIOLowMemory(frame, kIOMapWriteCombineCache, &fFlipPhys[i], &kernel);
		if (fFlipMemory[i] == NULL) {
			IOBufferMemoryDescriptor * own = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
			    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMapWriteCombineCache, frame, 0x00000000fffff000ULL);

			fFlipMemory[i] = own;
			fFlipPhys[i] = own != NULL ? own->getPhysicalSegment(0, NULL, kIOMemoryMapperNone) : 0;
			kernel = own != NULL ? own->getBytesNoCopy() : NULL;
		}
		fFlipVirt[i] = (uint8_t *) kernel;
		if (fFlipVirt[i] == NULL || fFlipPhys[i] == 0 || fFlipPhys[i] + frame > 0x100000000ULL) {
			IOLog("MiniIOMobileFramebuffer: flipping: no %zu KB in one piece below 4 GB for buffer %u (%#llx)%s\n", frame >> 10, i,
			    (unsigned long long) fFlipPhys[i], scanSlots != 0 ? ": the window server's frames shown as they are, and the firmware's "
			    "buffer" : ": off");
			OSSafeReleaseNULL(fFlipMemory[i]);
			fFlipVirt[i] = NULL;
			fFlipPhys[i] = 0;
			if (scanSlots == 0) {
				return;
			}
			count = i;
			break;
		}
		/* (what the panel shows now, in every buffer: what a frame does not cover stays the same whichever is shown;
		 * aligned 8-byte loads and stores alone, as the panel's memory under the hypervisor wants them) */
		for (uint32_t y = 0; y < fPanelHeight; y++) {
			const volatile uint64_t * from = (const volatile uint64_t *) (fBase + (size_t) y * fRowBytes);
			volatile uint64_t * to = (volatile uint64_t *) (fFlipVirt[i] + (size_t) y * fRowBytes);

			for (uint32_t x = 0; x < fPanelWidth / 2; x++) {
				to[x] = from[x];
			}
		}
	}
	fFlipBytes = frame;
	fFlipBit = board->display.scanout_flush_bit;
	fFlipCount = count;
	fFront = 0;
	fPending = FLIP_NONE;
	/* the pipe's registers scanout changes, as the firmware left them (the pipe's own, which answer while it fetches; of
	 * its scaler only the switch, the one register of it that answers while it is off) */
	{
		static const uint32_t at[13] = { SSPP_SRC_SIZE, SSPP_SRC_XY, SSPP_SRC_YSTRIDE0, 0x100, 0x104, 0x108, 0x110, 0x114, 0x118,
						 0x120, 0x124, 0x128, QSEED_OP_MODE };

		for (unsigned i = 0; i < 13; i++) {
			darwin_mmio_watch("the scanout pipe (saved)", fPipePhys + at[i]);
			fPipeSaved[i] = fPipeRegs[at[i] / 4];
			darwin_mmio_watch(NULL, 0);
		}
		IOLog("MiniIOMobileFramebuffer: flipping: the pipe as the firmware left it: size %#x xy %#x stride %u, pixel extension %#x %#x "
		    "%#x, scaler %#x\n", fPipeSaved[0], fPipeSaved[1], fPipeSaved[2], fPipeSaved[3], fPipeSaved[4], fPipeSaved[5], fPipeSaved[12]);
	}
	fScanoutOK = scanSlots != 0;
	IOLog("MiniIOMobileFramebuffer: flipping: %u frames of %zu KB at %#llx %#llx %#llx, shown through the pipe at %#x (its flush bit "
	    "%u in the control path at %#x)\n", count, frame >> 10, (unsigned long long) fFlipPhys[0], (unsigned long long) fFlipPhys[1],
	    (unsigned long long) (count > 2 ? fFlipPhys[2] : 0), board->display.scanout_pipe, fFlipBit, board->display.ctl0);
	if (fIntfRegs != NULL) {
		IOLog("MiniIOMobileFramebuffer: flipping: the interface's interrupt status %#x before the first flip\n", fIntfRegs[INTF_INTR_STATUS / 4]);
		fIntfRegs[INTF_INTR_CLEAR / 4] = 1;
	}
	fFlushMask = 1u << fFlipBit;
	if (gPlanes != 0 && fScanoutOK) {
		planesStart();
	}
}

/*
 * Whether several layers can be shown at once, and by what: the controller's version, the one mixer the firmware's pipe is on and
 * nothing beside it, pipes nobody uses. What is changed of the firmware's registers later is read first (fPlaneBack).
 */
void
IOMobileFramebuffer::planesStart(void)
{
	/* (the MDP's first register is its version; its pipes, mixers and control paths are at the same distances from it in every
	 * controller of DisplayPlanes.cpp's) */
	const uint32_t mdp = (fPipePhys & ~0xfffffu) + 0x1000;
	uint32_t layers[PLANE_LAYERS], version, taken;
	unsigned mixers = 0;

	fPlaneRegs[PLANE_TOP] = (volatile uint32_t *) mapPhysical(mdp, 0x1000, kIOMapInhibitCache);
	fPlanePhys[PLANE_TOP] = mdp;
	fPlaneRegs[PLANE_CTL] = fCtlRegs;
	fPlanePhys[PLANE_CTL] = fCtlPhys;
	if (fPlaneRegs[PLANE_TOP] == NULL) {
		return;
	}
	darwin_mmio_watch("the display controller's version", mdp);
	version = fPlaneRegs[PLANE_TOP][0];
	darwin_mmio_watch(NULL, 0);
	fPlaneFirst = planePipeOf(fPipePhys - mdp);
	if (!planeChip(version, &fPlaneChip) || !(fPlaneChip.pipes & 1u << fPlaneFirst)) {
		IOLog("MiniIOMobileFramebuffer: planes: a display controller of version %#x is not known: one layer at a time\n", version);
		return;
	}
	for (unsigned mixer = 0; mixer < PLANE_MIXERS; mixer++) {
		uint32_t here[PLANE_LAYERS] = {};

		for (unsigned i = 0; i < (fPlaneChip.major >= 9 ? PLANE_LAYERS : PLANE_LAYERS - 1); i++) {
			const uint32_t at = planeLayerAt(mixer, i);

			darwin_mmio_watch("the control path's layers", fCtlPhys + at);
			here[i] = fCtlRegs[at / 4];
			darwin_mmio_watch(NULL, 0);
		}
		taken = planeStaged(here);
		if (taken != 0) {
			mixers++;
			fPlaneMixer = mixer;
			memcpy(layers, here, sizeof(layers));
		}
	}
	taken = mixers == 1 ? planeStaged(layers) : 0;
	if (taken != 1u << fPlaneFirst) {
		IOLog("MiniIOMobileFramebuffer: planes: the firmware shows its picture by %u mixers, pipes %#x: one layer at a time\n", mixers, taken);
		return;
	}
	fPlaneRegs[PLANE_MIXER] = (volatile uint32_t *) mapPhysical(mdp + planeMixerAt(fPlaneMixer), 0x1000, kIOMapInhibitCache);
	fPlanePhys[PLANE_MIXER] = mdp + planeMixerAt(fPlaneMixer);
	fPlaneRegs[PLANE_PIPE + fPlaneFirst] = fPipeRegs;
	fPlanePhys[PLANE_PIPE + fPlaneFirst] = fPipePhys;
	for (fPlanePipes = 0; fPlanePipes < PLANE_DRAWN && fPlaneRegs[PLANE_MIXER] != NULL; fPlanePipes++) {
		const unsigned pipe = planeFree(&fPlaneChip, taken);

		if (pipe == PIPE_NONE) {
			break;
		}
		fPlanePhys[PLANE_PIPE + pipe] = mdp + planePipeAt(pipe);
		fPlaneRegs[PLANE_PIPE + pipe] = (volatile uint32_t *) mapPhysical(mdp + planePipeAt(pipe), 0x1000, kIOMapInhibitCache);
		if (fPlaneRegs[PLANE_PIPE + pipe] == NULL) {
			break;
		}
		fPlanePipe[fPlanePipes] = pipe;
		taken |= 1u << pipe;
	}
	if (fPlanePipes == 0) {
		IOLog("MiniIOMobileFramebuffer: planes: the controller has no pipe free: one layer at a time\n");
		return;
	}
	/* what the frames of several layers change, as it is now: the registers they write, read, but for the added pipes' own */
	{
		unsigned all[1 + PLANE_DRAWN];

		all[0] = fPlaneFirst;
		for (unsigned i = 0; i < fPlanePipes; i++) {
			all[1 + i] = fPlanePipe[i];
		}
		planeAlpha(&fPlaneBack, fPlaneFirst);
		planeStack(&fPlaneBack, &fPlaneChip, fPlaneMixer, all, 1 + fPlanePipes);
		for (unsigned i = 0; i < fPlaneBack.count; i++) {
			struct plane_write * w = &fPlaneBack.list[i];

			darwin_mmio_watch(w->name, fPlanePhys[w->block] + w->at);
			w->value = fPlaneRegs[w->block][w->at / 4];
			darwin_mmio_watch(NULL, 0);
		}
	}
	{
		uint32_t * const urgency[5] = { &fPlaneUrgency.danger, &fPlaneUrgency.safe, &fPlaneUrgency.creq[0], &fPlaneUrgency.creq[1],
						&fPlaneUrgency.control };
		static const uint32_t at[5] = { 0x60, 0x64, 0x74, 0x78, 0x6c };

		for (unsigned i = 0; i < 5; i++) {
			darwin_mmio_watch("the scanout pipe's urgency", fPipePhys + at[i]);
			*urgency[i] = fPipeRegs[at[i] / 4];
			darwin_mmio_watch(NULL, 0);
		}
	}
	/* (a pipe that does not fetch has no clock, and an access to it hangs the bus: held on from here) */
	for (unsigned i = 0; i < fPlanePipes; i++) {
		uint32_t block, at, bit;

		planeClock(&fPlaneChip, fPlanePipe[i], &block, &at, &bit);
		darwin_mmio_watch("a plane's clock", fPlanePhys[block] + at);
		fPlaneRegs[block][at / 4] |= 1u << bit;
		darwin_mmio_watch(NULL, 0);
	}
	IODelay(50);
	fPlanesOK = true;
	IOLog("MiniIOMobileFramebuffer: planes: a controller of version %u.%u: %u layers beside the window server's frame, by pipes %u and %u, on "
	    "mixer %u (its layers %#x %#x %#x); urgency %#x %#x %#x %#x %#x\n", fPlaneChip.major, fPlaneChip.minor, fPlanePipes, fPlanePipe[0],
	    fPlanePipes > 1 ? fPlanePipe[1] : PIPE_NONE, fPlaneMixer, layers[0], layers[1], layers[2], fPlaneUrgency.danger, fPlaneUrgency.safe,
	    fPlaneUrgency.creq[0], fPlaneUrgency.creq[1], fPlaneUrgency.control);
}

void
IOMobileFramebuffer::planeWrites(const struct plane_writes * writes)
{
	for (unsigned i = 0; i < writes->count; i++) {
		const struct plane_write * w = &writes->list[i];

		darwin_mmio_watch(w->name, fPlanePhys[w->block] + w->at);
		fPlaneRegs[w->block][w->at / 4] = w->value;
		darwin_mmio_watch(NULL, 0);
	}
}

/* a register of the scanout pipe written, watched for a bus that does not answer (bsd/dev/board/core/bus_watch.c) */
void
IOMobileFramebuffer::pipeWrite(uint32_t offset, uint32_t value, const char * name)
{
	darwin_mmio_watch(name, fPipePhys + offset);
	fPipeRegs[offset / 4] = value;
	darwin_mmio_watch(NULL, 0);
}

/*
 * The pipe set to fetch S, the window server's surface (its own size and stride), and to stretch it to the panel with its
 * scaler: what Linux's dpu_plane writes for an RGB plane scaled up (_dpu_plane_setup_scaler3, dpu_hw_setup_scaler3) --
 * bilinear, the phase steps the source's size over the panel's in 21 fractional bits, the default preload, the pixel
 * extension asking for the whole source -- the scaler's switch last, as there. The registers are double-buffered: they
 * take with the address at the flush's refresh.
 */
void
IOMobileFramebuffer::pipeScaled(MiniIOSurface * s)
{
	const uint32_t w = s->info.width, h = s->info.height, stride = s->info.bytesPerRow;
	const uint32_t stepX = (uint32_t) (((uint64_t) 1 << 21) * w / fPanelWidth), stepY = (uint32_t) (((uint64_t) 1 << 21) * h / fPanelHeight);
	/* enable, Y/RGB filter bilinear (3 << 16), blend (bit 31), not a DX format (bit 14), alpha on (bit 10) filtered bilinear (1 << 29) */
	const uint32_t op = 1u | 3u << 16 | 1u << 31 | 1u << 14 | 1u << 10 | 1u << 29;

	if (fPipeScaled && w == fScaledW && h == fScaledH && stride == fScaledStride) {
		return;
	}
	for (uint32_t i = 0; i < 4; i++) {
		pipeWrite(QSEED_PHASE_INIT_Y_H + 4 * i, 0, "qseed phase init");
	}
	pipeWrite(QSEED_PHASE_STEP_Y_H, stepX, "qseed phase step y h");
	pipeWrite(QSEED_PHASE_STEP_Y_V, stepY, "qseed phase step y v");
	pipeWrite(QSEED_PHASE_STEP_UV_H, stepX, "qseed phase step uv h");
	pipeWrite(QSEED_PHASE_STEP_UV_V, stepY, "qseed phase step uv v");
	pipeWrite(QSEED_PRELOAD, 4u | 3u << 8 | 4u << 16 | 3u << 24, "qseed preload");
	pipeWrite(QSEED_SRC_SIZE_Y_RGB_A, w | h << 16, "qseed source size");
	pipeWrite(QSEED_SRC_SIZE_UV, w | h << 16, "qseed source size uv");
	pipeWrite(QSEED_DST_SIZE, fPanelWidth | fPanelHeight << 16, "qseed destination size");
	for (uint32_t c = 0; c < 3; c++) {
		pipeWrite(SSPP_SW_PIX_EXT + 0x10 * c, 0, "pixel extension lr");
		pipeWrite(SSPP_SW_PIX_EXT + 0x10 * c + 4, 0, "pixel extension tb");
		pipeWrite(SSPP_SW_PIX_EXT + 0x10 * c + 8, h << 16 | w, "pixel extension request");
	}
	pipeWrite(SSPP_SRC_SIZE, h << 16 | w, "source size");
	pipeWrite(SSPP_SRC_XY, 0, "source xy");
	pipeWrite(SSPP_SRC_YSTRIDE0, stride, "source stride");
	pipeWrite(QSEED_OP_MODE, op, "qseed op mode");
	fPipeScaled = true;
	fScaledW = w;
	fScaledH = h;
	fScaledStride = stride;
	if (fStatScanned == 0) {
		IOLog("MiniIOMobileFramebuffer: scanout: the window server's %ux%u surfaces (stride %u) stretched to the panel by the pipe's "
		    "scaler, phase steps %#x %#x\n", w, h, stride, stepX, stepY);
	}
}

/* ...and back as the firmware left it, for a frame of this driver's own buffers: the panel's size, unscaled */
void
IOMobileFramebuffer::pipeUnscaled(void)
{
	if (!fPipeScaled) {
		return;
	}
	pipeWrite(SSPP_SRC_SIZE, fPipeSaved[0], "source size");
	pipeWrite(SSPP_SRC_XY, fPipeSaved[1], "source xy");
	pipeWrite(SSPP_SRC_YSTRIDE0, fPipeSaved[2], "source stride");
	for (uint32_t i = 0; i < 9; i++) {
		pipeWrite(SSPP_SW_PIX_EXT + 0x10 * (i / 3) + 4 * (i % 3), fPipeSaved[3 + i], "pixel extension");
	}
	pipeWrite(QSEED_OP_MODE, fPipeSaved[12], "qseed op mode");
	fPipeScaled = false;
}

/* whether the frame flushed last is on the panel: the flush's bit clear (the new address taken, at a refresh); the GSI, the
 * launcher's flip to it done */
bool
IOMobileFramebuffer::flipTaken(void)
{
#if DARWIN_GSI
	return (int32_t) (gsi_display_taken() - fUmPendingSeq) >= 0;
#else
	darwin_mmio_watch("ctl0 CTL_FLUSH (flipTaken)", fCtlPhys + CTL_FLUSH);
	const bool taken = (fCtlRegs[CTL_FLUSH / 4] & fFlushMask) == 0;
	darwin_mmio_watch(NULL, 0);
	return taken;
#endif
}

/*
 * The frame flushed last taken by the panel: waited for until the flush's bit clears (the hardware clears it as the new
 * address takes, at a refresh), then what was on the panel before it leaves it -- a surface of the window server's let
 * go (its shownReading down: the GPU may draw into it again). One flip is outstanding at most, so the next frame can go
 * into any buffer but the one on the panel. With the lock held.
 */
bool
IOMobileFramebuffer::pollFlipSettle(void)
{
	MiniIOSurface * drop = NULL;

#if DARWIN_GSI
	if (fFlipQuiescing || fFlipLock == NULL || !fGraphics || fFlipCount == 0) {
		return false;
	}
#else
	if (fFlipQuiescing || fFlipLock == NULL || !fGraphics || fFlipCount == 0 || fCtlRegs == NULL) {
		return false;
	}
#endif
	IOLockLock(fFlipLock);
	if (fPending != FLIP_NONE || fPendingSurface != NULL) {
		if (flipTaken()) {
			if (fFrontSurface != NULL) {
				OSDecrementAtomic((volatile SInt32 *) &fFrontSurface->shownReading);
				drop = fFrontSurface;
			}
			fFront = fPending;
			fFrontSurface = fPendingSurface;
			fPending = FLIP_NONE;
			fPendingSurface = NULL;
			planesTaken();
		}
	}
	IOLockUnlock(fFlipLock);
	if (drop != NULL) {
		MiniIOSurfaceDrop(drop);
		return true;
	}
	return false;
}

/*
 * How long until the frame flushed last can be on the panel, and SURFACE (NULL: any) off it for that: the panel takes a
 * flush at a refresh, and when the next one is the model knows (gPanel). 0 close before a refresh and just after one,
 * when the flush's bit may clear at any moment, and where nothing is known of either: then the bit is looked at.
 */
uint32_t
IOMobileFramebuffer::flipDueUs(const void * surface)
{
#if DARWIN_GSI
	(void) surface;
	return 0;
#else
	bool waits;

	if (fFlipQuiescing || fFlipLock == NULL || !fGraphics || fFlipCount == 0) {
		return 0;
	}
	IOLockLock(fFlipLock);
	waits = (fPending != FLIP_NONE || fPendingSurface != NULL) &&
	    (surface == NULL || surface == fFrontSurface || surface == fPendingSurface);
	IOLockUnlock(fFlipLock);
	if (!waits || !gPanel.ok || gPanel.period == 0) {
		return 0;
	}
	const uint64_t now = mach_absolute_time(), left = micros(scanNextStart(now) - now), period = micros(gPanel.period);

	return left > FLIP_EARLY_US && left + FLIP_LATE_US < period ? (uint32_t) (left - FLIP_EARLY_US) : 0;
#endif
}

void
IOMobileFramebuffer::flipSettle(void)
{
	bool pending = false;

	if (!fFlipQuiescing && fFlipLock != NULL) {
		IOLockLock(fFlipLock);
		pending = fPending != FLIP_NONE || fPendingSurface != NULL;
		IOLockUnlock(fFlipLock);
	} else {
		pending = fPending != FLIP_NONE || fPendingSurface != NULL;
	}
	if (pending) {
		/* (gsi: a frame drawn into the framebuffer, no surface on the panel or on its way there -- nothing hangs on
		 * the launcher's flip, which copies the framebuffer as it is: not waited for, as before scanout) */
#if DARWIN_GSI
		bool taken = fPendingSurface == NULL && fFrontSurface == NULL;
#else
		bool taken = false;
#endif

		const uint64_t until = mach_absolute_time() + usToAbs(25000);           /* (three refreshes) */
		while (!taken && !(taken = flipTaken()) && mach_absolute_time() < until) {
			const uint32_t due = flipDueUs(NULL);

			delay_for_interval(MAX(due, 100u), NSEC_PER_USEC);
		}
		fStatFlushLate += !taken;
		MiniIOSurface * drop = NULL;
		if (!fFlipQuiescing && fFlipLock != NULL) {
			IOLockLock(fFlipLock);
		}
		if (fPending != FLIP_NONE || fPendingSurface != NULL) {
			if (fFrontSurface != NULL) {
				OSDecrementAtomic((volatile SInt32 *) &fFrontSurface->shownReading);
				drop = fFrontSurface;
			}
			fFront = fPending;
			fFrontSurface = fPendingSurface;
			fPending = FLIP_NONE;
			fPendingSurface = NULL;
			planesTaken();
		}
		if (!fFlipQuiescing && fFlipLock != NULL) {
			IOLockUnlock(fFlipLock);
		}
		if (drop != NULL) {
			MiniIOSurfaceDrop(drop);
		}
	}
	/* the interface starved since the last look (its underrun): counted, and in the first frames after the first flips the
	 * sign that the controller cannot fetch this kernel's memory -- flipping undone */
	if (fIntfRegs == NULL) {
		fFlipChecks++;
		return;
	}
	darwin_mmio_watch("intf INTR_STATUS (flipSettle)", fIntfPhys + INTF_INTR_STATUS);
	const uint32_t intr = fIntfRegs != NULL ? fIntfRegs[INTF_INTR_STATUS / 4] : 0;
	darwin_mmio_watch(NULL, 0);
	if (fIntfRegs != NULL && (intr & 1) != 0) {
		fIntfRegs[INTF_INTR_CLEAR / 4] = 1;
		fStatUnderruns++;
		if (fPlanesUp || fPlaneGrace != 0) {
			/* (more than the memory gives the controller in time, or a pipe that cannot fetch from here) */
			if (fPlanesOK && fPlaneChecks < 30) {
				fPlanesOK = false;
				IOLog("MiniIOMobileFramebuffer: planes: AN UNDERRUN after %u frames of several layers: one layer at a time from here on\n",
				    fPlaneChecks);
			}
		} else if (fFlipChecks < 30) {
			IOLog("MiniIOMobileFramebuffer: flipping: AN UNDERRUN after %u flips (%s on the panel): undone, the firmware's buffer shown "
			    "again\n", fFlipChecks, fFrontSurface != NULL ? "the window server's surface" : "a buffer of this driver's");
			pipeUnscaled();
			fPipeRegs[SSPP_SRC0_ADDR / 4] = (uint32_t) fFlipPhys[0];
			fCtlRegs[CTL_INTF_FLUSH / 4] = 1u << fIntfIndex;
			fCtlRegs[CTL_FLUSH / 4] = (1u << fFlipBit) | CTL_FLUSH_INTF;
			fBase = fFlipVirt[0];
			fFlipCount = 0;
			loader_screen_shown(0);
			return;
		}
	}
	fFlipChecks++;
	fPlaneChecks += fPlanesUp;
	fPlaneGrace -= fPlaneGrace != 0;
}

/* The buffer the next frame is drawn into: not the one on the panel (flipSettle first). With the lock held. */
unsigned
IOMobileFramebuffer::flipBack(void)
{
	for (unsigned i = 1; i <= fFlipCount; i++) {
		const unsigned b = (fFront == FLIP_NONE ? i - 1 : fFront + i) % fFlipCount;

		if (b != fFront && b != fFrontDrawn[0].buffer && b != fFrontDrawn[1].buffer) {
			return b;
		}
	}
	return 0;
}

/* the new address into the pipe and its flush: the pipe's bit and the interface's (a video interface takes the flush at
 * its frame start: dpu_encoder_phys_vid flushes its interface with every frame, CTL_INTF_FLUSH first, then CTL_FLUSH) */
static inline void
flushAddress(volatile uint32_t * pipe, volatile uint32_t * ctl, uint32_t pipePhys, uint32_t ctlPhys, uint64_t address, uint32_t bits,
    uint32_t intf)
{
	__builtin_arm_dsb(0xf); /* (the frame in memory before the pipe is told to fetch it) */
	darwin_mmio_watch("the scanout pipe's SRC0_ADDR", pipePhys + SSPP_SRC0_ADDR);
	pipe[SSPP_SRC0_ADDR / 4] = (uint32_t) address;
	darwin_mmio_watch("ctl0 CTL_INTF_FLUSH", ctlPhys + CTL_INTF_FLUSH);
	ctl[CTL_INTF_FLUSH / 4] = 1u << intf;
	darwin_mmio_watch("ctl0 CTL_FLUSH", ctlPhys + CTL_FLUSH);
	ctl[CTL_FLUSH / 4] = bits | CTL_FLUSH_INTF;
	__builtin_arm_dsb(0xf);
	darwin_mmio_watch(NULL, 0);
}

/* BUFFER, drawn, to the panel at the next refresh */
void
IOMobileFramebuffer::flipShow(unsigned buffer)
{
#if DARWIN_GSI
	/* (the framebuffer, which the launcher copies to the panel) */
	const uint32_t seq = gsi_display_frame();

	IOLockLock(fFlipLock);
	fPending = seq != 0 ? buffer : FLIP_NONE;
	fPendingSurface = NULL;
	fUmPendingSeq = seq;
	IOLockUnlock(fFlipLock);
	fStatFlips++;
	return;
#endif
	planesDown();
	pipeUnscaled();
	fFlushMask = 1u << fFlipBit | (fFlushExtra & planeFlush(~0u));
	flushAddress(fPipeRegs, fCtlRegs, fPipePhys, fCtlPhys, fFlipPhys[buffer], 1u << fFlipBit | fFlushExtra, fIntfIndex);
	fFlushExtra = 0;
	if (!fFlipQuiescing && fFlipLock != NULL) {
		IOLockLock(fFlipLock);
	}
	fPending = buffer;
	fPendingSurface = NULL;
	if (!fFlipQuiescing && fFlipLock != NULL) {
		IOLockUnlock(fFlipLock);
	}
	fStatFlips++;
	loader_screen_shown(fFlipPhys[buffer]);
}

/* the window server's surface S itself (at ADDRESS) to the panel at the next refresh, stretched by the pipe: held, and its
 * shownReading up, until another frame has taken its place on the panel (flipSettle) */
void
IOMobileFramebuffer::flipShowSurface(MiniIOSurface * s, uint64_t address)
{
	MiniIOSurface * held = MiniIOSurfaceCopy(s->sid);

	if (held == NULL) {
		return;
	}
	OSIncrementAtomic((volatile SInt32 *) &held->shownReading);
#if DARWIN_GSI
	/* (the launcher has the panel's plane fetch it, stretched -- or the layer on SurfaceFlinger show the GPU's buffer of
	 * it: osfmk/gsi/gsi_console.c) */
	const uint32_t seq = fGpuShow ? gsi_display_gpu(s->sid) :
	    gsi_display_scanout(address, s->info.width, s->info.height, s->info.bytesPerRow);

	if (seq == 0) {
		OSDecrementAtomic((volatile SInt32 *) &held->shownReading);
		MiniIOSurfaceDrop(held);
		return;
	}
	IOLockLock(fFlipLock);
	fPending = FLIP_NONE;
	fPendingSurface = held;
	fUmPendingSeq = seq;
	IOLockUnlock(fFlipLock);
	fStatFlips++;
	fStatScanned++;
	return;
#endif
	pipeScaled(held);
	fFlushMask = 1u << fFlipBit | (fFlushExtra & planeFlush(~0u));
	flushAddress(fPipeRegs, fCtlRegs, fPipePhys, fCtlPhys, address, 1u << fFlipBit | fFlushExtra, fIntfIndex);
	fFlushExtra = 0;
	if (!fFlipQuiescing && fFlipLock != NULL) {
		IOLockLock(fFlipLock);
	}
	fPending = FLIP_NONE;
	fPendingSurface = held;
	if (!fFlipQuiescing && fFlipLock != NULL) {
		IOLockUnlock(fFlipLock);
	}
	fStatFlips++;
	fStatScanned++;
	/* (the loader's screenshot is of this surface then, at its own size: "oem screenshot") */
	loader_screen_shown_frame(address, s->info.width, s->info.height, s->info.bytesPerRow);
}

/*
 * Whether this swap's frame can be shown as it is: the one layer, at the bottom, a surface of the window server's made in
 * one piece for the controller (BGRA, its whole picture over the whole display), and nothing that reads the frame as
 * drawn here (a recording, fb_diff; a video's layer of two planes is one more layer). Its address, or NULL.
 */
MiniIOSurface *
IOMobileFramebuffer::scanoutOf(const uint8_t * swap, MiniIOSurface ** surfaces, uint64_t * address)
{
	MiniIOSurface * s = surfaces[0];

	if (!fScanoutOK || fRecBase != NULL || fDiff || s == NULL || swapWord(swap, SWAP_SURFACE(0)) == 0) {
		return NULL;
	}
#if DARWIN_GSI
	if (gsi_display_scan_refused()) {
		return NULL;            /* (the launcher's plane would not show one: every frame is drawn again) */
	}
#endif
	for (unsigned layer = 1; layer < SWAP_LAYERS; layer++) {
		if (swapWord(swap, SWAP_SURFACE(layer)) != 0) {
			return NULL;
		}
	}
	return scannable(swap, 0, s, address) ? s : NULL;
}

/* ... S, a swap's LAYER, whatever is beside it */
bool
IOMobileFramebuffer::scannable(const uint8_t * swap, unsigned layer, MiniIOSurface * s, uint64_t * address)
{
	int32_t src[4], dst[4];

	if (s->info.bytesPerElement != 4 || s->info.planeCount != 0) {
		return false;
	}
	memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
	memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
	if (!((src[2] <= 0 || src[3] <= 0) || (src[0] == 0 && src[1] == 0 && src[2] == (int32_t) s->info.width && src[3] == (int32_t) s->info.height)) ||
	    !((dst[2] <= 0 || dst[3] <= 0) ||
	    (dst[0] == 0 && dst[1] == 0 && dst[2] == (int32_t) fDisplayWidth && dst[3] == (int32_t) fDisplayHeight))) {
		return false;
	}
#if DARWIN_GSI
	if (fGpuShow) {
		/* (the buffer the GPU holds, which has no address here: flipShowSurface() tells the launcher the surface's number) */
		*address = 0;
		return s->gpuHeld;
	}
#endif
	*address = MiniIOSurfaceScanoutAddress(s);
	return *address != 0 && (*address & 63) == 0;
}

/* Before the kernel gives the phone back to the loader: the frame on the panel put into the firmware's buffer, which is
 * shown again -- the loader and the UEFI draw into that one (loader_return.c) */
void
IOMobileFramebuffer::flipQuiesce(void)
{
	MiniIOSurface * surface;
	unsigned shown;

	if (fFlipCount == 0) {
		return;
	}
	fFlipQuiescing = true;
	surface = fPendingSurface != NULL ? fPendingSurface : fPending == FLIP_NONE ? fFrontSurface : NULL;
	shown = fPending != FLIP_NONE ? fPending : fFront;
	if (surface != NULL) {
		/* (the window server's surface on the panel: drawn into the firmware's buffer, scaled, as a frame was before) */
		int32_t whole[4] = { 0, 0, 0, 0 };

		fBase = fFlipVirt[0];
		/*
		 * by this thread alone: the other processors are stopped by now and nothing may wait here (preemption is off) --
		 * handed out to the helpers, the rows waited on a lock, and the end of every run that the clock ended
		 * (loader_return_after, two hours) was a panic, "Attempt to take mutex with preemption disabled", and a hung phone
		 */
		fThreads = 1;
		drawLayer(surface, whole, whole);
	} else if (shown != 0 && shown != FLIP_NONE) {
		for (uint32_t y = 0; y < fPanelHeight; y++) {
			const volatile uint64_t * from = (const volatile uint64_t *) (fFlipVirt[shown] + (size_t) y * fRowBytes);
			volatile uint64_t * to = (volatile uint64_t *) (fFlipVirt[0] + (size_t) y * fRowBytes);

			for (uint32_t x = 0; x < fPanelWidth / 2; x++) {
				to[x] = from[x];
			}
		}
	}
	flipShow(0);
	fBase = fFlipVirt[0];
	fFlipCount = 0;
	loader_screen_shown(0);
}

extern "C" void
darwin_display_poll_settle(void)
{
	if (gFlipping != NULL) {
		gFlipping->pollFlipSettle();
	}
}

extern "C" uint32_t
darwin_display_settle_us(const void * surface)
{
	return gFlipping != NULL ? gFlipping->flipDueUs(surface) : 0;
}

extern "C" void
darwin_display_quiesce(void)
{
	if (gFlipping != NULL) {
		gFlipping->flipQuiesce();
	}
}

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
	/*
	 * The surface it came from and the low bits of its last GPU submission ride in the time's top bits -- a run is far
	 * shorter than 2^40 ns -- for telling which buffer a frame that flickers was: tools/recording.py writes them to tags.txt
	 */
	frame->nanoseconds = (since_start & ((1ull << 40) - 1)) | (uint64_t) (s->sid & 0xffff) << 40 | (uint64_t) (s->drawn & 0xff) << 56;
	to = (uint8_t *) (frame + 1);
	/* (a frame of another surface than the first, smaller, or one whose rows are not in its memory: not recorded) */
	if (header->width == 0 || header->height == 0 ||
	    !s->holds((uint64_t) ((header->height - 1) * REC_STEP + 1) * s->info.bytesPerRow,
	    (uint64_t) ((header->width - 1) * REC_STEP + 2) * 4)) {
		return;
	}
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

/* A premultiplied pixel `s` over `d` (fb_yuv). */
static inline uint32_t
over(uint32_t s, uint32_t d)
{
	uint32_t a = s >> 24, k = 255 - a;

	if (a == 255) {
		return s;
	}
	if (a == 0 && (s & 0xffffff) == 0) {
		return d;
	}
	uint32_t rb = (s & 0xff00ff) + (((d & 0xff00ff) * k + 0x800080) >> 8 & 0xff00ff);
	uint32_t ga = (s >> 8 & 0xff00ff) + (((d >> 8 & 0xff00ff) * k + 0x800080) >> 8 & 0xff00ff);

	/* (premultiplied: a channel is at most the alpha, so each sum stays within its byte) */
	return (rb & 0xff00ff) | (ga & 0xff00ff) << 8;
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
struct RowJob {
	const uint8_t * pixels;
	uint32_t        stride;
	int32_t         sx, sy, sw, sh, px0, py0, px1, py1, cx0, cx1;
	int32_t         cy0, cy1;               /* the rows of [py0, py1) that are on the panel (as cx0, cx1 its columns) */
	bool            filter, unscaled, over;
	uint64_t        target;                 /* the panel's readout it is for (scanWaitRows()) */
};

void
IOMobileFramebuffer::drawRows(const RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow)
{
	const uint8_t * pixels = job->pixels;
	uint32_t stride = job->stride;
	int32_t sx = job->sx, sy = job->sy, sw = job->sw, sh = job->sh;
	int32_t px0 = job->px0, py0 = job->py0, py1 = job->py1, cx0 = job->cx0, cx1 = job->cx1;
	bool filter = job->filter;
	bool timely = scanWaitRows(y0 > 0 ? y0 : 0, y1, job->target);

	for (int32_t y = y0; y < y1; y++) {
		const uint32_t * from;
		uint32_t * to;

		if (y < 0 || (uint32_t) y >= fPanelHeight) {
			continue;
		}
		to = (uint32_t *) ((fBackBuffer ? fBackBuffer : fBase) + (size_t) y * fRowBytes);
		if (job->unscaled) {
			/* not scaled at all */
			if (job->over) {
				const uint32_t * row = (const uint32_t *) (pixels + (size_t) (sy + y - py0) * stride) + sx;

				for (int32_t x = 0; x < sw; x++) {
					to[px0 + x] = over(row[x], to[px0 + x]);
				}
				continue;
			}
			memcpy(to + px0, pixels + (size_t) (sy + y - py0) * stride + (size_t) sx * 4, (size_t) sw * 4);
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
				uint32_t value = w == 0 || a == from[c + 1] ? a : blend(a, from[c + 1], w);

				out[i] = job->over ? over(value, out[i]) : value;
			}
		} else if (job->over) {
			for (int32_t x = cx0; x < cx1; x++) {
				to[x] = over(from[fColumn[x]], to[x]);
			}
		} else {
			for (int32_t x = cx0; x < cx1; x++) {
				to[x] = from[fColumn[x]];
			}
		}
	}
	if (!timely || !scanInTime(y0 > 0 ? y0 : 0, job->target)) {
		__atomic_fetch_add(&fScanLate, 1, __ATOMIC_RELAXED);
	}
}

/*
 * Share `share` of fThreads of a layer's rows. Written for a readout of the panel (job->target), the
 * shares are stripes taken in turn, so that all the drawers go down the frame together, top first,
 * ahead of the readout that comes down after them: the top of the frame is done almost at once and
 * the frame needs to be begun only a little before its readout. Without, each share is one block.
 */
#define SCAN_STRIPE     16

void
IOMobileFramebuffer::drawShare(const RowJob * job, unsigned share, uint32_t * blendRow)
{
	int32_t rows = job->cy1 - job->cy0;

	if (job->target == 0) {
		drawRows(job, job->cy0 + (int32_t) ((int64_t) rows * share / fThreads),
		    job->cy0 + (int32_t) ((int64_t) rows * (share + 1) / fThreads), blendRow);
		return;
	}
	for (int32_t y = job->cy0 + (int32_t) share * SCAN_STRIPE; y < job->cy1; y += (int32_t) fThreads * SCAN_STRIPE) {
		drawRows(job, y, y + SCAN_STRIPE < job->cy1 ? y + SCAN_STRIPE : job->cy1, blendRow);
	}
}

/* A helper of the scaling (fb_threads): waits for rows to do, does them, says so. */
void
IOMobileFramebuffer::helperMain(void * self, wait_result_t result __unused)
{
	IOMobileFramebuffer * fb = (IOMobileFramebuffer *) self;
	unsigned index;
	uint64_t done = 0;
	bool bound = false;

	IOLockLock(fb->fHelperLock);
	index = fb->fHelpersStarted++;
	IOLockUnlock(fb->fHelperLock);
	for (;;) {
		const RowJob * job;
		uint32_t * blend;

		IOLockLock(fb->fHelperLock);
		while (fb->fHelperGeneration == done) {
			IOLockSleep(fb->fHelperLock, &fb->fHelperGeneration, THREAD_UNINT);
		}
		done = fb->fHelperGeneration;
		job = fb->fHelperJob;
		IOLockUnlock(fb->fHelperLock);
		if (!bound) {
			bound = true;           /* (at the first frame: every core is up by then) */
			bindDrawer(index + 1, "a helper");
		}
		if (job->pixels == NULL) {
			int32_t y0 = (int32_t) ((int64_t) fb->fPanelHeight * (index + 1) / fb->fThreads);
			int32_t y1 = (int32_t) ((int64_t) fb->fPanelHeight * (index + 2) / fb->fThreads);
			if (y1 > y0 && fb->fBackBuffer != NULL && fb->fBase != NULL) {
				bool timely = scanWaitRows(y0, y1, job->target);

				toPanel(fb->fBase + (size_t) y0 * fb->fRowBytes, fb->fBackBuffer + (size_t) y0 * fb->fRowBytes, (size_t) (y1 - y0) * fb->fRowBytes);
				if (!timely || !scanInTime(y0, job->target)) {
					__atomic_fetch_add(&fb->fScanLate, 1, __ATOMIC_RELAXED);
				}
			}
		} else {
			blend = fb->fHelperBlend[index];
			fb->drawShare(job, index + 1, blend);
		}
		IOLockLock(fb->fHelperLock);
		fb->fHelpersBusy--;
		if (fb->fHelpersBusy == 0) {
			IOLockWakeup(fb->fHelperLock, &fb->fHelpersBusy, true);
		}
		IOLockUnlock(fb->fHelperLock);
	}
}

/*
 * The model of the panel's readouts (gPanel), from its counters, watched for up to a tenth of a second:
 * two lines of one readout give the time a line takes, the beginnings of two readouts the period.
 * Anything that does not look like a command-mode panel's readout leaves the model off, and this
 * driver as it was without one.
 */
void
IOMobileFramebuffer::scanCalibrate(void)
{
	uint64_t deadline = mach_absolute_time() + usToAbs(100000), at[2] = { 0, 0 }, start = 0, now;
	uint32_t frame, line, frames[2] = { 0, 0 }, lines[2] = { 0, 0 }, firstFrame = 0;
	bool counting = false;

	if (!darwin_display_scan_start()) {
		printf("MiniIOMobileFramebuffer: panel scan: no readout counters on this board: frames written at once\n");
		return;
	}
	gPanel.lines = fPanelHeight;
	while ((now = mach_absolute_time()) < deadline) {
		if (!darwin_display_scan(&frame, &line)) {
			return;
		}
		now = mach_absolute_time();
		if (line >= 100 && line + 100 < fPanelHeight) {
			if (!counting || frame != frames[0] || line < lines[0]) {
				/* (a readout of its own) */
				at[0] = now;
				lines[0] = line;
				frames[0] = frame;
				counting = true;
			} else if (line >= lines[0] + 400) {
				at[1] = now;
				lines[1] = line;
				frames[1] = frame;
				gPanel.line_ticks = (at[1] - at[0]) / (lines[1] - lines[0]);
				start = at[1] - (uint64_t) lines[1] * gPanel.line_ticks;
				firstFrame = frame;
				break;
			}
		}
		IODelay(40);
	}
	if (start == 0) {
		printf("MiniIOMobileFramebuffer: panel scan: no readout seen in 100 ms: frames written at once\n");
		return;
	}
	/* the beginning of a later readout, for the period */
	while ((now = mach_absolute_time()) < deadline) {
		if (!darwin_display_scan(&frame, &line)) {
			return;
		}
		now = mach_absolute_time();
		if (frame != firstFrame && line >= 100 && line + 100 < fPanelHeight) {
			uint64_t later = now - (uint64_t) line * gPanel.line_ticks, period = (later - start) / (frame - firstFrame);
			uint64_t ns;

			absolutetime_to_nanoseconds(period, &ns);
			/* (a command-mode panel's readout takes half a refresh or so; a video panel's is the refresh but its blanking) */
			if (ns < NSEC_PER_SEC / 130 || ns > NSEC_PER_SEC / 45 ||
			    gPanel.line_ticks * fPanelHeight >= (darwin_display_scan_video() ? period : period * 9 / 10)) {
				printf("MiniIOMobileFramebuffer: panel scan: implausible (%llu us a refresh, %llu us a readout): "
				    "frames written at once\n", ns / 1000, micros(gPanel.line_ticks * fPanelHeight));
				return;
			}
			gPanel.period = period;
			gPanel.start = gPanel.ref_start = later;
			gPanel.frame = gPanel.ref_frame = frame;
			gPanel.ok = true;
			printf("MiniIOMobileFramebuffer: panel scan: a refresh every %llu us, read out in %llu us (%llu ns a line): "
			    "frames go to the panel between its readouts, the window server's refresh is the panel's\n", ns / 1000,
			    micros(gPanel.line_ticks * fPanelHeight), micros(gPanel.line_ticks * 1000));
			return;
		}
		IODelay(40);
	}
	printf("MiniIOMobileFramebuffer: panel scan: no second readout in 100 ms: frames written at once\n");
}
/*
 * (backend soft) The light has changed: the frame in memory shown again, darkened as it now is, at
 * once and not only with the next frame (a still screen may not get one for minutes). Under the lock
 * show() draws under, one processor: the helpers belong to show().
 */
void
IOMobileFramebuffer::lightChanged(void)
{
	if (gLightFramebuffer != NULL && gLightFramebuffer->fLightCall != NULL) {
		thread_call_enter(gLightFramebuffer->fLightCall);
	}
}

void
IOMobileFramebuffer::lightCall(thread_call_param_t self, thread_call_param_t unused __unused)
{
	((IOMobileFramebuffer *) self)->redrawForLight();
}

void
IOMobileFramebuffer::redrawForLight(void)
{
	IOLockLock(fLock);
	if (fBackBuffer != NULL && fGraphics) {
		toPanel(fBase, fBackBuffer, (size_t) fPanelHeight * fRowBytes);
	}
	IOLockUnlock(fLock);
}

void
IOMobileFramebuffer::copyBackBuffer(void)
{
	if (fBackBuffer == NULL || !fGraphics) {
		return;
	}
	if (fThreads <= 1 || fHelpersStarted + 1 < fThreads) {
		bool timely = scanWaitRows(0, (int32_t) fPanelHeight, fScanTarget);

		toPanel(fBase, fBackBuffer, (size_t) fPanelHeight * fRowBytes);
		if (!timely || !scanInTime(0, fScanTarget)) {
			__atomic_fetch_add(&fScanLate, 1, __ATOMIC_RELAXED);
		}
		return;
	}
	RowJob copyJob;
	bzero(&copyJob, sizeof(copyJob));
	copyJob.pixels = NULL;
	copyJob.target = fScanTarget;

	IOLockLock(fHelperLock);
	fHelperJob = &copyJob;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);

	/* Thread 0 takes partition 0 */
	int32_t y0 = 0;
	int32_t y1 = (int32_t) ((int64_t) fPanelHeight / fThreads);
	bool timely = scanWaitRows(y0, y1, fScanTarget);

	toPanel(fBase, fBackBuffer, (size_t) (y1 - y0) * fRowBytes);
	if (!timely || !scanInTime(y0, fScanTarget)) {
		__atomic_fetch_add(&fScanLate, 1, __ATOMIC_RELAXED);
	}

	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
}


/* A layer whose rows would be read past its surface's memory (MiniIOSurface::holds()): said, a few times, and not drawn. */
static void
outside(MiniIOSurface * s, const char * what)
{
	static unsigned told;

	if (told++ < 8) {
		IOLog("MiniIOMobileFramebuffer: %s of surface %u (%ux%u, %u bytes a row, at %u of %u bytes) would be read past its "
		    "memory: not drawn\n", what, s->sid, s->info.width, s->info.height, s->info.bytesPerRow, s->info.offset,
		    s->info.allocSize);
	}
}

/*
 * Whether a span of a layer's source, `at` and `length` long, is one of the `size` pixels its surface says it is. Added up in
 * 64 bits, and no further than 2^24 pixels, so that what is worked out from it stays within 32 bits, and within 64 where it is
 * multiplied by a panelSpan() (sample_at()). (No surface is that large: MiniIOSurface.cpp's MINISURF_MAX_DIMENSION. In 32 bits
 * the rows read hung on that alone: one of 2^31 rows had a negative last row here, which holds() can take for one inside.)
 */
static bool
layerSpan(int32_t at, int32_t length, uint32_t size)
{
	const uint64_t end = (uint64_t) (uint32_t) at + (uint32_t) length;

	return at >= 0 && length > 0 && end <= size && end <= 1u << 24;
}

/*
 * A span of a layer's destination on the display, `at` and `length` long, as a span of the panel, [*p0, *p1). Worked out in
 * 64 bits, and a span more than 2^30 pixels off is not drawn: what is worked out from it (x - px0, px1 - px0) stays within
 * 32 bits, where a span of the client's numbers wrapped round onto the panel in 32 bits would read past the layer's rows
 * (fb_filter=0) when the panel is larger than the display (fbscale=). Whether there is a span at all.
 */
static bool
panelSpan(int32_t at, int32_t length, uint32_t display, uint32_t panel, int32_t * p0, int32_t * p1)
{
	int64_t from = (int64_t) at * panel / display, to = ((int64_t) at + length) * panel / display;

	if (to <= from || from < -(1LL << 30) || to > (1LL << 30)) {
		return false;
	}
	*p0 = (int32_t) from;
	*p1 = (int32_t) to;
	return true;
}

/*
 * fb_yuv: a rectangle of a two-plane YCbCr surface ('420f' full range, '420v' video range: luma, then interleaved
 * Cb Cr at half size each way) on the screen, by nearest neighbour, on this thread, BT.601 as CoreVideo's camera
 * buffers say. Where the layer's numbers do not make sense nothing is drawn. Whether it drew anything.
 */
bool
IOMobileFramebuffer::drawYUV(MiniIOSurface * s, const int32_t * src, const int32_t * dst)
{
	const struct minisurf_plane * luma = &s->planes[0], * chroma = &s->planes[1];
	const uint8_t * base = s->pixels();
	const bool video = s->info.pixelFormat == FOURCC('4', '2', '0', 'v');
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, py0, px1, py1;

	if (base == NULL || s->info.planeCount != 2 || luma->width == 0 || luma->height == 0 || chroma->width == 0 ||
	    chroma->height == 0) {
		return false;
	}
	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) luma->width;
		sh = (int32_t) luma->height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fDisplayWidth;
		dh = (int32_t) fDisplayHeight;
	}
	{
		static unsigned told;

		if (told < 3) {
			told++;
			IOLog("MiniIOMobileFramebuffer: fb_yuv: surface %u '%c%c%c%c' %ux%u row %u, planes: %ux%u row %u at %u, %ux%u row %u at "
			    "%u (%u bytes an element); from %d,%d %dx%d to %d,%d %dx%d\n", s->sid, (int) (s->info.pixelFormat >> 24 & 0xff),
			    (int) (s->info.pixelFormat >> 16 & 0xff), (int) (s->info.pixelFormat >> 8 & 0xff), (int) (s->info.pixelFormat & 0xff),
			    s->info.width, s->info.height, s->info.bytesPerRow, luma->width, luma->height, luma->bytesPerRow, luma->offset,
			    chroma->width, chroma->height, chroma->bytesPerRow, chroma->offset, chroma->bytesPerElement, sx, sy, sw, sh, dx, dy,
			    dw, dh);
		}
	}
	if (!layerSpan(sx, sw, luma->width) || !layerSpan(sy, sh, luma->height)) {
		return false;
	}
	/* (the luma rows read, and the chroma rows -- half as many, the last one again past its height -- in the surface's memory) */
	{
		uint64_t chroma_row = MIN((uint32_t) (sy + sh - 1) / 2, chroma->height - 1);
		uint64_t chroma_bytes = (uint64_t) MIN((uint32_t) (sx + sw - 1) / 2, chroma->width - 1) * 2 + 2;

		if (!s->holds(luma->offset + (uint64_t) (sy + sh - 1) * luma->bytesPerRow, (uint64_t) (sx + sw)) ||
		    !s->holds(chroma->offset + chroma_row * chroma->bytesPerRow, chroma_bytes)) {
			outside(s, "a YCbCr layer");
			return false;
		}
	}
	if (!panelSpan(dx, dw, fDisplayWidth, fPanelWidth, &px0, &px1) ||
	    !panelSpan(dy, dh, fDisplayHeight, fPanelHeight, &py0, &py1)) {
		return false;
	}
	for (int32_t y = py0 > 0 ? py0 : 0; y < py1 && (uint32_t) y < fPanelHeight; y++) {
		const int32_t row = sy + (int32_t) ((int64_t) (y - py0) * sh / (py1 - py0));
		const uint8_t * yl = base + luma->offset + (size_t) row * luma->bytesPerRow;
		const uint8_t * cl = base + chroma->offset + (size_t) (row / 2 < (int32_t) chroma->height ? row / 2 :
		    (int32_t) chroma->height - 1) * chroma->bytesPerRow;
		uint32_t * to = (uint32_t *) ((fBackBuffer ? fBackBuffer : fBase) + (size_t) y * fRowBytes);

		for (int32_t x = px0 > 0 ? px0 : 0; x < px1 && (uint32_t) x < fPanelWidth; x++) {
			const int32_t column = sx + (int32_t) ((int64_t) (x - px0) * sw / (px1 - px0));
			const int32_t c2 = (column / 2 < (int32_t) chroma->width ? column / 2 : (int32_t) chroma->width - 1) * 2;
			int32_t yv = yl[column], cb = cl[c2] - 128, cr = cl[c2 + 1] - 128;
			int32_t r, g, b;

			if (video) {
				yv = (yv - 16) * 298 >> 8;
				cb = cb * 255 / 224;
				cr = cr * 255 / 224;
			}
			r = yv + (359 * cr >> 8);
			g = yv - ((88 * cb + 183 * cr) >> 8);
			b = yv + (454 * cb >> 8);
			r = r < 0 ? 0 : r > 255 ? 255 : r;
			g = g < 0 ? 0 : g > 255 ? 255 : g;
			b = b < 0 ? 0 : b > 255 ? 255 : b;
			to[x] = 0xff000000u | (uint32_t) r << 16 | (uint32_t) g << 8 | (uint32_t) b;
		}
	}
	return true;
}

/*
 * Blending, a row of the picture is mixed from two: room for rows of WIDTH pixels, one for everybody who draws them. False: there
 * is none, and the layer is drawn by nearest neighbour.
 */
bool
IOMobileFramebuffer::blendRows(uint32_t width)
{
	const unsigned helpers = sizeof(fHelperBlend) / sizeof(fHelperBlend[0]);
	bool all;

	if (fBlendRowSize >= width) {
		return true;
	}
	if (fFlipQuiescing) {
		return false;           /* (the way back to the loader: memory may be waited for, and nothing may wait there) */
	}
	/* (all of them of fBlendRowSize pixels, or none there: they are freed by that size) */
	if (fBlendRow != NULL) {
		IODelete(fBlendRow, uint32_t, fBlendRowSize);
		fBlendRow = NULL;
	}
	for (unsigned i = 0; i < helpers; i++) {
		if (fHelperBlend[i] != NULL) {
			IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
			fHelperBlend[i] = NULL;
		}
	}
	fBlendRow = IONew(uint32_t, width);
	all = fBlendRow != NULL;
	for (unsigned i = 0; i + 1 < fThreads; i++) {
		fHelperBlend[i] = IONew(uint32_t, width);
		all = all && fHelperBlend[i] != NULL;
	}
	if (!all) {
		if (fBlendRow != NULL) {
			IODelete(fBlendRow, uint32_t, width);
			fBlendRow = NULL;
		}
		for (unsigned i = 0; i < helpers; i++) {
			if (fHelperBlend[i] != NULL) {
				IODelete(fHelperBlend[i], uint32_t, width);
				fHelperBlend[i] = NULL;
			}
		}
	}
	fBlendRowSize = all ? width : 0;
	return all;
}

/*
 * Put a rectangle of a 32-bit surface on the screen. `dst` is in display coordinates; the
 * panel may be of another size, and the layer itself may be scaled: both are done in one
 * step, bilinear (or nearest neighbour: fb_filter=0). Whether any of it is on the screen.
 */
bool
IOMobileFramebuffer::drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst)
{
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, py0, px1, py1, cx0, cx1, cy0, cy1;
	bool filter = gFilter != 0;
	RowJob job;

	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) s->info.width;
		sh = (int32_t) s->info.height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fDisplayWidth;
		dh = (int32_t) fDisplayHeight;
	}
	if (!layerSpan(sx, sw, s->info.width) || !layerSpan(sy, sh, s->info.height)) {
		return false;
	}
	/* (the rows read are in the surface's memory: its last row's last pixel, four bytes a pixel, is) */
	if (!s->holds((uint64_t) (sy + sh - 1) * s->info.bytesPerRow, (uint64_t) (sx + sw) * 4)) {
		outside(s, "a layer");
		return false;
	}
	/* the rectangle on the panel, and the part of it that is on the panel: none, nothing is drawn */
	if (!panelSpan(dx, dw, fDisplayWidth, fPanelWidth, &px0, &px1) ||
	    !panelSpan(dy, dh, fDisplayHeight, fPanelHeight, &py0, &py1)) {
		return false;
	}
	/*
	 * (a layer wholly left or right of the panel has no columns, cx1 <= cx0: drawRows() would blend its rows from
	 * fColumn[cx0] to fColumn[cx1 - 1], read outside fColumn or left there by another layer -- past the surface's rows
	 * and blendRow both. One above or below the panel has no rows; of a tall one only those on the panel are gone through.)
	 */
	cx0 = px0 < 0 ? 0 : px0;
	cx1 = px1 > (int32_t) fPanelWidth ? (int32_t) fPanelWidth : px1;
	cy0 = py0 < 0 ? 0 : py0;
	cy1 = py1 > (int32_t) fPanelHeight ? (int32_t) fPanelHeight : py1;
	if (cx1 <= cx0 || cy1 <= cy0) {
		return false;
	}
	filter = filter && blendRows((uint32_t) sw);
	/* which pixel of a source row each pixel of a panel row takes: worked out once, not 2.6 million times */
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
	job.cy0 = cy0;
	job.cy1 = cy1;
	job.filter = filter;
	job.unscaled = px1 - px0 == sw && py1 - py0 == sh && px0 >= 0 && (uint32_t) px1 <= fPanelWidth;
	job.target = fComposing ? 0 : fScanTarget;      /* (into RAM: no readout to keep pace with until the copy) */
	job.over = fOver;
	if (fThreads <= 1 || fDiff || fHelpersStarted + 1 < fThreads) {
		drawRows(&job, cy0, cy1, fBlendRow);
		return true;
	}
	/* shared out: the helpers take their rows, this thread the first share, then waits for them */
	IOLockLock(fHelperLock);
	fHelperJob = &job;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	drawShare(&job, 0, fBlendRow);
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
	return true;
}

/*
 * How a swap's frame of several layers is shown by the controller (gPlanes), from the bottom up as they are drawn otherwise (show()):
 * the videos, then the others in their order. One of them is fetched itself; for each of the rest there is a pipe. False: it
 * is put together in RAM.
 */
bool
IOMobileFramebuffer::planesOf(const uint8_t * swap, MiniIOSurface ** surfaces, struct plane_plan * plan)
{
	const bool square = gPlanes == 2;

	/* (one layer by its address first, for a while: that the controller can fetch from here at all) */
	if (!fPlanesOK || fFlipChecks < 30 || fBackBuffer != NULL || fRecBase != NULL || fDiff) {
		return false;
	}
	plan->count = 0;
	plan->scanned = FLIP_NONE;
	for (unsigned at = 0; at < 2 * SWAP_LAYERS + square; at++) {
		const unsigned layer = at < 2 * SWAP_LAYERS ? at % SWAP_LAYERS : SWAP_LAYERS;
		MiniIOSurface * s = layer < SWAP_LAYERS ? surfaces[layer] : NULL;
		auto * picture = &plan->pictures[plan->count];
		int32_t x0, y0, x1, y1;
		uint64_t address;

		if (layer < SWAP_LAYERS) {
			if (s == NULL || !(at < SWAP_LAYERS ? gYUV != 0 && s->info.planeCount == 2 :
			    s->info.bytesPerElement == 4 && s->info.planeCount == 0)) {
				continue;
			}
		}
		if (plan->count == 1 + PLANE_DRAWN) {
			return false;
		}
		bzero(picture, sizeof(*picture));
		picture->layer = layer;
		if (s != NULL) {
			int32_t * dst = picture->drawn.dest;

			memcpy(picture->drawn.source, swap + SWAP_SOURCE(layer), sizeof(picture->drawn.source));
			memcpy(dst, swap + SWAP_DEST(layer), sizeof(picture->drawn.dest));
			picture->drawn.sid = s->sid;
			picture->drawn.drawn = s->drawn;
			if (scannable(swap, layer, s, &address)) {
				/* (the topmost, of several: the window server's own is over an app's) */
				plan->scanned = plan->count;
				plan->address = address;
			}
			if (dst[2] <= 0 || dst[3] <= 0) {
				x0 = y0 = 0;
				x1 = (int32_t) fPanelWidth;
				y1 = (int32_t) fPanelHeight;
			} else if (!panelSpan(dst[0], dst[2], fDisplayWidth, fPanelWidth, &x0, &x1) ||
			    !panelSpan(dst[1], dst[3], fDisplayHeight, fPanelHeight, &y0, &y1)) {
				continue;
			}
		} else {
			x0 = (int32_t) (fPanelWidth - PLANE_SQUARE) / 2;
			y0 = (int32_t) fPanelHeight / 8;
			x1 = x0 + PLANE_SQUARE;
			y1 = y0 + PLANE_SQUARE;
		}
		x0 = MAX(x0, 0);
		y0 = MAX(y0, 0);
		x1 = MIN(x1, (int32_t) fPanelWidth);
		y1 = MIN(y1, (int32_t) fPanelHeight);
		if (x1 <= x0 || y1 <= y0) {
			continue;               /* (none of it is on the panel) */
		}
		picture->drawn.buffer = FLIP_NONE;
		picture->at = { 0, fRowBytes, (uint32_t) x0, (uint32_t) y0, (uint32_t) (x1 - x0), (uint32_t) (y1 - y0) };
		plan->count++;
	}
	return plan->scanned != FLIP_NONE && plan->count > 1 && plan->count - 1 <= fPlanePipes;
}

/* A buffer of flipping's that is neither on the panel nor in the plan already (FLIP_NONE: there is none) */
unsigned
IOMobileFramebuffer::planeBuffer(const struct plane_plan * plan) const
{
	/* (the firmware's last: it is device memory on some phones, and slow to write) */
	for (unsigned b = fFlipCount; b-- > 0;) {
		bool used = b == fFront;

		for (unsigned i = 0; i < PLANE_DRAWN; i++) {
			used = used || fFrontDrawn[i].buffer == b;
		}
		for (unsigned i = 0; i < plan->count; i++) {
			used = used || (i != plan->scanned && plan->pictures[i].drawn.buffer == b);
		}
		if (!used) {
			return b;
		}
	}
	return FLIP_NONE;
}

/*
 * The plan's layers but the one fetched itself, each in a buffer: the one it is in on the panel, where nothing of it changed, or
 * drawn into a free one. False: too few of those, or a layer that cannot be drawn.
 */
bool
IOMobileFramebuffer::planesDraw(struct plane_plan * plan, MiniIOSurface ** surfaces)
{
	uint8_t * const base = fBase;
	bool draw[1 + PLANE_DRAWN] = {}, fine = true;

	for (unsigned i = 0; i < plan->count; i++) {
		struct plane_drawn * want = &plan->pictures[i].drawn;
		const unsigned layer = plan->pictures[i].layer;

		if (i == plan->scanned || (layer < SWAP_LAYERS && (fShowFresh & 1u << layer) != 0)) {
			continue;
		}
		for (unsigned d = 0; d < PLANE_DRAWN; d++) {
			const struct plane_drawn * has = &fFrontDrawn[d];

			if (has->buffer != FLIP_NONE && has->sid == want->sid && has->drawn == want->drawn &&
			    memcmp(has->source, want->source, sizeof(want->source)) == 0 && memcmp(has->dest, want->dest, sizeof(want->dest)) == 0) {
				want->buffer = has->buffer;
			}
		}
	}
	for (unsigned i = 0; i < plan->count; i++) {
		if (i != plan->scanned && plan->pictures[i].drawn.buffer == FLIP_NONE) {
			plan->pictures[i].drawn.buffer = planeBuffer(plan);
			if (plan->pictures[i].drawn.buffer == FLIP_NONE) {
				return false;
			}
			draw[i] = true;
		}
	}
	for (unsigned i = 0; i < plan->count && fine; i++) {
		const struct plane_drawn * want = &plan->pictures[i].drawn;
		const struct plane_picture * at = &plan->pictures[i].at;

		if (!draw[i]) {
			continue;
		}
		fBase = fFlipVirt[want->buffer];
		fStatPlanesDrawn++;
		if (plan->pictures[i].layer == SWAP_LAYERS) {
			for (uint32_t y = at->y; y < at->y + at->height; y++) {
				volatile uint32_t * row = (volatile uint32_t *) (fBase + (size_t) y * fRowBytes);

				for (uint32_t x = at->x; x < at->x + at->width; x++) {
					row[x] = 0x80008000u;           /* (green, half of what is below through it) */
				}
			}
			continue;
		}
		MiniIOSurface * s = surfaces[plan->pictures[i].layer];

		fOver = false;                  /* (as it is, its alpha with it: the controller blends) */
		OSIncrementAtomic((volatile SInt32 *) &s->shownReading);
		fine = s->info.planeCount == 2 ? drawYUV(s, want->source, want->dest) : drawLayer(s, want->source, want->dest);
		OSDecrementAtomic((volatile SInt32 *) &s->shownReading);
	}
	fBase = base;
	return fine;
}

/* The plan's pictures onto the panel at the next refresh, all of them at that one */
void
IOMobileFramebuffer::planesShow(struct plane_plan * plan, MiniIOSurface * scanned)
{
	unsigned pipes[1 + PLANE_DRAWN], drawn = 0;
	uint32_t added = 0;

	fPlaneWrites.count = 0;
	for (unsigned i = 0; i < plan->count; i++) {
		pipes[i] = fPlaneFirst;
		if (i != plan->scanned) {
			pipes[i] = fPlanePipe[drawn];
			added |= 1u << pipes[i];
			plan->pictures[i].at.address = (uint32_t) fFlipPhys[plan->pictures[i].drawn.buffer];
			planeShow(&fPlaneWrites, pipes[i], &plan->pictures[i].at, &fPlaneUrgency);
			fPendingDrawn[drawn++] = plan->pictures[i].drawn;
		}
	}
	planeAlpha(&fPlaneWrites, fPlaneFirst);
	planeStack(&fPlaneWrites, &fPlaneChip, fPlaneMixer, pipes, plan->count);
	planeWrites(&fPlaneWrites);
	fFlushExtra = planeFlush(added) | planeMixerFlush(fPlaneMixer);
	if (!fPlanesUp && fStatPlanes == 0 && fPlaneChecks == 0) {
		IOLog("MiniIOMobileFramebuffer: planes: the first frame of %u layers, the window server's the %u. from below, blended by the display "
		    "controller\n", plan->count, plan->scanned + 1);
	}
	fPlanesUp = true;
	fStatPlanes++;
	flipShowSurface(scanned, plan->address);
}

/* The registers as the firmware had them, for a frame of one picture: taken with that frame */
void
IOMobileFramebuffer::planesDown(void)
{
	if (!fPlanesUp) {
		return;
	}
	planeWrites(&fPlaneBack);
	fFlushExtra = planeMixerFlush(fPlaneMixer);
	fPlanesUp = false;
	fPlaneGrace = 2;
}

/* What was flushed last is on the panel: the buffers of the layers drawn before it are free */
void
IOMobileFramebuffer::planesTaken(void)
{
	for (unsigned i = 0; i < PLANE_DRAWN; i++) {
		fFrontDrawn[i] = fPendingDrawn[i];
		fPendingDrawn[i].buffer = FLIP_NONE;
	}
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

/*
 * The layers as SWAP leaves them: those it sets as it has them, those it clears empty, the others as they stand. The surface
 * of a layer that stands is held for as long as it does: a program that let go of it leaves its picture on the display, and
 * its number -- the next surfaces take the free ones in turn, a minute's worth of the window server's frames -- would be
 * another program's picture by then. BEFORE: the surfaces that were there, for dropLayers() once the lock is given back.
 * With the swaps' lock held.
 */
void
IOMobileFramebuffer::takeLayers(const uint8_t * swap, const void * from, MiniIOSurface ** before)
{
	static const struct { uint32_t at, size; } words[] = {
		{ SWAP_SURFACE(0), 4 }, { SWAP_SOURCE(0), 16 }, { SWAP_ENABLED(0), 4 }, { SWAP_DEST(0), 16 },
	};
	const uint32_t set = swapWord(swap, SWAP_LAYERS_SET), cleared = swapWord(swap, SWAP_LAYERS_CLEARED);

	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		const bool empty = (cleared & (1u << layer)) != 0;

		before[layer] = NULL;
		if (!empty && (set & (1u << layer)) == 0) {
			continue;
		}
		for (unsigned w = 0; w < sizeof(words) / sizeof(words[0]); w++) {
			const uint32_t at = words[w].at + words[w].size * layer;

			if (empty) {
				bzero(fLayers + at, words[w].size);
			} else {
				memcpy(fLayers + at, swap + at, words[w].size);
			}
		}
		const uint32_t sid = swapWord(fLayers, SWAP_SURFACE(layer));

		before[layer] = fLayerSurfaces[layer];
		fLayerSurfaces[layer] = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
		fLayerFrom[layer] = sid != 0 ? from : NULL;
	}
}

void
IOMobileFramebuffer::dropLayers(MiniIOSurface ** before)
{
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		if (before[layer] != NULL) {
			MiniIOSurfaceDrop(before[layer]);
		}
	}
}

/*
 * A connection is closed, and the layers its swaps gave go with it: the window server that comes after one that died starts from
 * an empty display and does not know of layers to clear. (What is on the panel stays until its first frame.)
 */
void
IOMobileFramebuffer::layersOver(const void * from)
{
	MiniIOSurface * before[SWAP_LAYERS] = { NULL };

	IOLockLock(fSwapLock);
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		if (fLayerFrom[layer] == from) {
			bzero(fLayers + SWAP_SURFACE(layer), 4);
			before[layer] = fLayerSurfaces[layer];
			fLayerSurfaces[layer] = NULL;
			fLayerFrom[layer] = NULL;
		}
	}
	IOLockUnlock(fSwapLock);
	dropLayers(before);
}

/* SwapEnd of the connection FROM: the swap is handed to the thread that puts frames on the panel, as soon as that has no other waiting. */
void
IOMobileFramebuffer::present(const uint8_t * swap, const void * from)
{
	AbsoluteTime deadline;
	MiniIOSurface * before[SWAP_LAYERS];

	uint64_t now = mach_absolute_time(), period, pause;

	/* (a frame that is late on the panel was late here already, or it was not: for telling whose it is) */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz() * 5 / 4, &period);
	nanoseconds_to_absolutetime(FRAME_PAUSE * NSEC_PER_MSEC, &pause);
	clock_interval_to_deadline(SWAP_HELD_MS, kMillisecondScale, &deadline);
	if (gTouchLat) {
		darwin_tl("tl: s %u at %llu\n", swapWord(swap, SWAP_ID), micros(now));
	}
	IOLockLock(fSwapLock);
	fStatSwapsLate += fSwapTime != 0 && now - fSwapTime > period && now - fSwapTime < pause;
	fReportLate += fSwapTime != 0 && now - fSwapTime > period && now - fSwapTime < pause;
	fSwapTime = now;
	fStatHeld += fSwapsWaiting >= swapQueue();
	while (fSwapsWaiting >= swapQueue()) {
		if (IOLockSleepDeadline(fSwapLock, &fSwapsWaiting, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    fSwapsWaiting >= swapQueue()) {
			fStatLost++;                    /* (the GPU has stopped answering: the frame before is waiting for it) */
			fReportLost++;
			/* (its picture is not shown, but what it said of the layers holds for the swaps after it, which will not say it again) */
			takeLayers(swap, from, before);
			IOLockUnlock(fSwapLock);
			dropLayers(before);
			return;
		}
	}
	unsigned slot = (fSwapFirst + fSwapsWaiting) % SWAP_QUEUE;

	/* the layers as this swap leaves them (fLayers), and the swap queued as all of them */
	takeLayers(swap, from, before);
	memcpy(fSwap[slot], swap, SWAP_SIZE);
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		memcpy(fSwap[slot] + SWAP_SURFACE(layer), fLayers + SWAP_SURFACE(layer), 4);
		memcpy(fSwap[slot] + SWAP_SOURCE(layer), fLayers + SWAP_SOURCE(layer), 16);
		memcpy(fSwap[slot] + SWAP_ENABLED(layer), fLayers + SWAP_ENABLED(layer), 4);
		memcpy(fSwap[slot] + SWAP_DEST(layer), fLayers + SWAP_DEST(layer), 16);
	}
	{
		uint32_t all = (1u << SWAP_LAYERS) - 1;

		memcpy(fSwap[slot] + SWAP_LAYERS_SET, &all, 4);
	}
	fSwapAt[slot] = now;
	fSwapFresh[slot] = swapWord(swap, SWAP_LAYERS_SET) & ~swapWord(swap, SWAP_LAYERS_CLEARED);
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		/* (once more, for the presenter to let go of: what is held is found under its number) */
		fSwapSurfaces[slot][layer] = fLayerSurfaces[layer] != NULL ? MiniIOSurfaceCopy(fLayerSurfaces[layer]->sid) : NULL;
	}
	fSwapsWaiting++;
	IOLockWakeup(fSwapLock, fSwap, true);
	IOLockUnlock(fSwapLock);
	dropLayers(before);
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
	MiniIOSurface * surfaces[SWAP_LAYERS];
	bool bound = false;

	for (;;) {
		IOLockLock(fSwapLock);
		while (fSwapsWaiting == 0) {
			IOLockSleep(fSwapLock, fSwap, THREAD_UNINT);
		}
		memcpy(swap, fSwap[fSwapFirst], SWAP_SIZE);
		memcpy(surfaces, fSwapSurfaces[fSwapFirst], sizeof(surfaces));
		fShowFresh = fSwapFresh[fSwapFirst];
		fShowAt = fSwapAt[fSwapFirst];
		IOLockUnlock(fSwapLock);
		if (!bound) {
			bound = true;           /* (at the first frame: every core is up by then) */
			bindDrawer(0, "the presenter");
		}
		show(swap, surfaces);
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDrop(surfaces[layer]);
			}
		}
		MiniIOSurfaceClearKept();               /* (the next frame is some milliseconds away) */
	}
}

/* Whether a layer's destination DST, x, y, width, height, is all of the display (as none given is: drawLayer()). */
bool
IOMobileFramebuffer::wholeDisplay(const int32_t * dst) const
{
	return dst[2] <= 0 || dst[3] <= 0 || (dst[0] <= 0 && dst[1] <= 0 && (int64_t) dst[0] + dst[2] >= fDisplayWidth &&
	       (int64_t) dst[1] + dst[3] >= fDisplayHeight);
}

/* Whether another swap waits behind the one being shown */
bool
IOMobileFramebuffer::newerWaits(void)
{
	return __atomic_load_n(&fSwapsWaiting, __ATOMIC_RELAXED) > 1;
}

/*
 * The swap being shown is not shown after all: nothing of it is read, only its place in the queue is given back (the presenter
 * drops its surfaces). The layers it gave are the next one's too, and are as new to the panel then as they were now.
 */
void
IOMobileFramebuffer::leaveOut(void)
{
	IOLockLock(fSwapLock);
	fSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;
	fSwapsWaiting--;
	if (fSwapsWaiting != 0) {
		fSwapFresh[fSwapFirst] |= fShowFresh;
	}
	IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
	IOLockUnlock(fSwapLock);
}

/*
 * The GPU work that draws S for this swap has reached the kernel, or none is to come. SLOT: S's in fShown (SHOWN_SLOTS: it has not
 * been shown). False: it is on its way still and a newer frame waits, so this one is left out.
 *
 * Work that is late -- the frame waits for another program's event, say, a map's or a video's -- used to be waited for 33 ms, and
 * then S went on the panel as it was: the picture of two or three frames ago, or, a surface nothing was ever drawn into, a black
 * one. What is on the panel is newer than either, and stays there until the work has come or a newer frame has.
 */
bool
IOMobileFramebuffer::workGiven(MiniIOSurface * s, unsigned slot)
{
	const uint64_t began = mach_absolute_time(), much = usToAbs(SWAP_NEW_MS * 1000), most = usToAbs(SWAP_STALE_MS * 1000);
	bool counted = false;

	while (!MiniIOSurfaceGiven(s, SWAP_NEW_MS)) {
		if (newerWaits()) {
			return false;
		}
		if (mach_absolute_time() - began >= most) {
			break;
		}
	}
	for (;;) {
		const bool same = slot < SHOWN_SLOTS && s->drawn != 0 && fShown[slot].drawn == s->drawn;
		const bool empty = s->displayFrame && s->drawn == 0 && slot == SHOWN_SLOTS && s->shared()->seed <= 1;
		const uint64_t waited = mach_absolute_time() - began;

		if (!same && !empty) {
			return true;
		}
		if (!counted) {
			counted = true;
			fStatStale++;
		}
		/* (the one that is on the panel anyway changes nothing there) */
		if (waited >= most || (waited >= much && s == fFrontSurface && fPendingSurface == NULL)) {
			fStatStaleShown++;
			return true;
		}
		if (waited >= much && newerWaits()) {
			return false;
		}
		delay_for_interval(200, NSEC_PER_USEC);
	}
}

/*
 * The frame's refresh waited for (fb_pace): until the one before it has begun, when a flush is taken at the next. WAITED: the GPU
 * was not done with the frame when this thread came to it, so what it cost is known. False: the panel's refreshes are not.
 */
bool
IOMobileFramebuffer::paceWait(uint32_t spacing, bool waited, uint64_t ready)
{
	const uint64_t guard = usToAbs(2 * FLIP_EARLY_US);

	if (fFlipCount == 0 || !fGraphics || !gPanel.ok || gPanel.period == 0) {
		return false;
	}
	scanObserve();
	if (!gPanel.ok) {
		return false;
	}
	const struct refreshes r = { gPanel.start, gPanel.period, (int64_t) gPanel.frame };
	const uint64_t from = MAX(fShowAt, fPaceReady);
	uint64_t cost = ready > from ? ready - from : 0;

	fPaceReady = ready;
	if (!gPace) {
		paceWatch(&fPace, &r, fShowAt, ready, guard);
		return false;
	}
	if (!waited) {
		cost = MIN(cost, gPanel.period / 2);    /* (done before it was looked at: when, nobody saw) */
	}
	const int64_t target = paceFrame(&fPace, &r, fShowAt, ready, cost, spacing, guard, gPanel.period < usToAbs(12000));
	const uint64_t due = paceTime(&r, target - 1) + usToAbs(FLIP_LATE_US), now = mach_absolute_time();

	fStatPaced++;
	if (now < due && due - now < 8 * gPanel.period) {
		clock_delay_until(due);
		fStatPaceWait += mach_absolute_time() - now;
	}
	return true;
}

/* A swap's surfaces onto the panel, once the GPU is done with them. */
void
IOMobileFramebuffer::show(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	darwin_cpufreq_frame();                 /* (a frame shown -- bsd/dev/board/cpufreq/cpufreq.c GOV_FRAME_MS) */
	uint32_t set = swapWord(swap, SWAP_LAYERS_SET);
	uint64_t began = mach_absolute_time(), nanos, ready, shown, composed, drawn;
	uint32_t layers = 0;
	MiniIOSurface * recorded = NULL;
	bool report;

	/*
	 * A swap can come before the GPU work that draws its surface has reached the kernel (the render server swaps once its
	 * command buffer is scheduled, and the runtime or Turnip may hand it over later): the surface's last submission is then the one
	 * of its frame two or three swaps ago, long done, and that old picture went on the panel -- the flicker of everything that moves
	 * (still frames are the same picture). A surface whose last submission has not changed since it was last shown is waited for to
	 * be named by a newer one (workGiven()); then for the GPU, as before. One whose submission has been promised
	 * (kDarwinPromise: the window server's own frames, its thread gone on to the next) is waited for by that first.
	 */
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		MiniIOSurface * s = surfaces[layer];
		unsigned slot;

		/* (a layer this swap did not give anew is the picture that stands: nothing newer is coming for it) */
		if (s == NULL || !(fShowFresh & (1u << layer))) {
			continue;
		}
		s->everShown = true;
		for (slot = 0; slot < SHOWN_SLOTS && fShown[slot].sid != s->sid; slot++) {
		}
		if (!workGiven(s, slot)) {
			fStatStaleLeft++;
			fStatWaiting += mach_absolute_time() - began;
			leaveOut();
			return;
		}
		if (slot == SHOWN_SLOTS) {
			slot = fShownNext++ % SHOWN_SLOTS;
			fShown[slot].sid = s->sid;
		}
		fShown[slot].drawn = s->drawn;
	}
	if (fFlipCount != 0 && fGraphics) {
		pollFlipSettle();
	}
	const uint64_t given = mach_absolute_time();
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		if (surfaces[layer] != NULL && !MiniIOSurfaceDrawn(surfaces[layer], SWAP_GPU_MS)) {
			static unsigned unfinishedReports;
#if DARWIN_GSI
			/*
			 * darwin-gpud's GPU (GsiGpu.cpp): a frame that makes its first pipelines -- the lock screen's first, say -- takes
			 * seconds, and so does any on a phone busy with something else. Dropped, it left the panel black for good where
			 * nothing was drawn after it. The latest frame is waited for, up to SWAP_GPU_LATEST_MS: one is dropped only for
			 * a newer one waiting behind it.
			 */
			bool drawn = false;

			for (unsigned waited = SWAP_GPU_MS; !drawn && waited < SWAP_GPU_LATEST_MS &&
			    __atomic_load_n(&fSwapsWaiting, __ATOMIC_RELAXED) <= 1; waited += SWAP_GPU_MS) {
				drawn = MiniIOSurfaceDrawn(surfaces[layer], SWAP_GPU_MS);
			}
			if (drawn) {
				continue;
			}
#endif

			if (unfinishedReports < 4) {
				unfinishedReports++;
				/* (printf, as the swap lines below: a serial console shows them) */
				printf("MiniIOMobileFramebuffer: swap %u: the GPU is not done with surface %u after %u ms; dropped, the "
				    "frame on the panel stays\n", swapWord(swap, SWAP_ID), swapWord(swap, SWAP_SURFACE(layer)), SWAP_GPU_MS);
			}
			fStatWaiting += mach_absolute_time() - began;
			fStatLost++;
			fReportLost++;
			leaveOut();
			return;
		}
	}
	fStatWaiting += mach_absolute_time() - began;
	began = ready = mach_absolute_time();
	if (gOnTheBeat) {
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
	uint32_t every = 1;
	const uint64_t period = gPanel.ok && gPanel.period != 0 ? gPanel.period : usToAbs(1000000 / refreshHz());
	if (gCalmHz != 0 && fGraphics) {
		/* (nobody's finger on the screen: see fb_calm_hz) */
		const uint64_t touched = darwin_touched_at();

		if (touched == 0 || (began > touched && began - touched > usToAbs(CALM_AFTER_MS * 1000ull))) {
			every = MAX(1u, (uint32_t) ((usToAbs(1000000 / gCalmHz) + period / 4) / period));
		}
	}
	if (paceWait(every, ready - given > usToAbs(50), ready)) {
		began = mach_absolute_time();
	} else if (every > 1) {
		const uint64_t due = fCalmShown + every * period;

		if (began < due && due - began <= every * period) {
			clock_delay_until(due);
			fCalmShown = due;
			began = mach_absolute_time();
		} else {
			fCalmShown = began;
		}
	}
	shown = began;
	/*
	 * The panel's readout this frame is for: the first that begins a lead after now. The lead grows
	 * by half a millisecond after a frame with a stripe written too late for it, and shrinks by a
	 * tenth of one after 60 frames in a row in time (a video panel: after 10): as little delay as
	 * there is room for. (A video panel's next readout begins as this one ends; a lead grown to 4.9 ms
	 * by 4 late frames in 1591 had every other frame miss the readout after it: the home screen's pages
	 * at 56 frames a second.)
	 */
	fScanTarget = 0;
	fScanLate = 0;
	/* (with flipping, a frame drawn here goes into a buffer the panel is not reading -- but for the firmware's buffer alone,
	 * no other made, and that one on the panel: then, as without flipping, behind the readout) */
	uint64_t unusedAddress;
	const bool intoShown = fFlipCount == 1 && fFrontSurface == NULL && fPendingSurface == NULL &&
	    (fPending == FLIP_NONE || fPending == 0) && scanoutOf(swap, surfaces, &unusedAddress) == NULL;
	if (gPanel.ok && fGraphics && (fFlipCount == 0 || intoShown)) {
		scanObserve();
		if (gPanel.ok) {
			uint64_t target = scanNextStart(began + fScanLead);

			/*
			 * Never the readout the frame before is for: that one would never be seen, written over
			 * before its readout. The one after it, then -- its stripes wait for that readout to
			 * pass, and the window server, its swap held meanwhile, keeps to the panel's pace.
			 */
			if (fScanLastTarget != 0 && target < fScanLastTarget + gPanel.period / 2) {
				target = fScanLastTarget + gPanel.period;
			}
			fScanTarget = fScanLastTarget = target;
		}
	}
	IOLockLock(fLock);
	if (gFps && (fSecStart == 0 || began - fSecStart >= usToAbs(1000000))) {
		/* a second over: said when anything moved in it (a still screen draws nothing, which is no frame rate) */
		if (fSecMovingFrames >= 2) {
			uint64_t moving_us = micros(fSecMoving), start_ms;

			absolutetime_to_nanoseconds(fSecStart, &start_ms);
			start_ms /= NSEC_PER_MSEC;
			IOLog("fps: %llu.%03llu: %u frames, %u.%u a second while moving (%u in %llu ms), longest %u ms, %u over 20 ms, %u over 34\n",
			    start_ms / 1000, start_ms % 1000, fSecFrames, moving_us ? (uint32_t) (fSecMovingFrames * 1000000ull / moving_us) : 0,
			    moving_us ? (uint32_t) (fSecMovingFrames * 10000000ull / moving_us % 10) : 0, fSecMovingFrames, moving_us / 1000,
			    fSecLongest, fSecLate, fSecLate2);
		}
		fSecStart = began;
		fSecMoving = 0;
		fSecFrames = fSecMovingFrames = fSecLongest = fSecLate = fSecLate2 = 0;
	}
	fSecFrames++;
	if (fLastFrame != 0) {
		absolutetime_to_nanoseconds(began - fLastFrame, &nanos);
		nanos /= NSEC_PER_MSEC;
		if (nanos >= FRAME_PAUSE) {
			fFramePauses++;
		} else {
			fFrameTimes[nanos < FRAME_TIMES ? nanos : FRAME_TIMES]++;
			fFrameLongest = nanos > fFrameLongest ? (uint32_t) nanos : fFrameLongest;
			fSecMoving += began - fLastFrame;
			fSecMovingFrames++;
			fSecLongest = nanos > fSecLongest ? (uint32_t) nanos : fSecLongest;
			fSecLate += nanos > 20;
			fSecLate2 += nanos > 34;
		}
	}
	fLastFrame = began;
	report = fSwapsShown < 8;
	if (report) {
		printf("MiniIOMobileFramebuffer: swap %u (#%u): surfaces %u %u %u %u, layers set 0x%x cleared 0x%x\n",
		    swapWord(swap, SWAP_ID), fSwapsShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)),
		    swapWord(swap, SWAP_SURFACE(2)), swapWord(swap, SWAP_SURFACE(3)), set, swapWord(swap, SWAP_LAYERS_CLEARED));
	}
	fOver = false;
	/* flipping: the frame goes into a buffer the panel is not reading (flipBack), whole and at once -- or, the window server's
	 * one surface over the display, is not drawn here at all: the pipe shows the surface itself (scanoutOf) */
	unsigned flipTo = FLIP_NONE;
	MiniIOSurface * scanned = NULL;
	uint64_t scannedAt = 0;
	struct plane_plan plan;
	bool planes = false;            /* (or several layers, each by a pipe of its own: planesOf()) */
	if (fFlipCount != 0 && fGraphics) {
		flipSettle();
		if (fFlipCount != 0) {
			scanned = scanoutOf(swap, surfaces, &scannedAt);
			if (scanned == NULL || gPlanes == 2) {
				planes = planesOf(swap, surfaces, &plan) && planesDraw(&plan, surfaces);
			}
			if (scanned == NULL && !planes) {
				flipTo = flipBack();
				fBase = fFlipVirt[flipTo];
			}
		}
	}
	/* more than one layer of pixels: the frame is put together in RAM first (fComposeBuffer) */
	fComposing = false;
	if (planes) {
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			layers |= surfaces[layer] != NULL ? 1u << layer : 0;
		}
	} else if (scanned != NULL) {
		layers = 1;
	} else {
	/*
	 * The first layer drawn (the video ones are, then the others from the bottom up: below) is put down as it is, the ones
	 * after it over it by their alpha. So where that one does not reach, what was there before would show through them, or
	 * stay for all to see: it is made black first. (Any layer over the whole display was taken to do, and the frame before
	 * was seen through the window server's own, layer 1, beside a layer 0 smaller than the display.)
	 */
	unsigned layersDrawn = 0;
	bool whole = false;

	for (unsigned layer = 0; layer < 2 * SWAP_LAYERS; layer++) {
		MiniIOSurface * s = surfaces[layer % SWAP_LAYERS];

		if (s != NULL && (layer < SWAP_LAYERS ? gYUV != 0 && s->info.planeCount == 2 :
		    s->info.bytesPerElement == 4 && s->info.planeCount == 0) && layersDrawn++ == 0) {
			int32_t dst[4];

			memcpy(dst, swap + SWAP_DEST(layer % SWAP_LAYERS), sizeof(dst));
			whole = wholeDisplay(dst);
		}
	}
	if (fBackBuffer == NULL) {
		const bool together = layersDrawn > 1 || (layersDrawn == 1 && !whole);

		if (together && fComposeBuffer == NULL) {
			IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut,
			    (vm_size_t) fPanelHeight * fRowBytes, 64);

			if (memory != NULL) {
				fComposeDescriptor = memory;
				fComposeBuffer = (uint8_t *) memory->getBytesNoCopy();
				bzero(fComposeBuffer, (size_t) fPanelHeight * fRowBytes);
				IOLog("MiniIOMobileFramebuffer: frames of more than one layer, or of one with a border, are put together in RAM (%u KB)\n",
				    (unsigned) (((size_t) fPanelHeight * fRowBytes) >> 10));
			}
		}
		if (together && fComposeBuffer != NULL) {
			fComposing = true;
			fBackBuffer = fComposeBuffer;
		}
	}
	const bool blackened = fBackBuffer != NULL && layersDrawn != 0 && !whole;

	if (blackened) {
		bzero(fBackBuffer, (size_t) fPanelHeight * fRowBytes);
	}
	/* fb_yuv: the video layers first, under the rest (see gYUV) */
	for (unsigned layer = 0; gYUV != 0 && layer < SWAP_LAYERS; layer++) {
		MiniIOSurface * s = surfaces[layer];
		int32_t src[4], dst[4];

		if (s == NULL || s->info.planeCount != 2) {
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		OSIncrementAtomic((volatile SInt32 *) &s->shownReading);
		if (drawYUV(s, src, dst)) {
			fOver = true;
		}
		OSDecrementAtomic((volatile SInt32 *) &s->shownReading);
	}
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
			/*
			 * the bottom layer taken away: nothing is shown, the screen is black -- but where another layer will cover all
			 * of it, or the video drawn is there already (fb_yuv), or it was made so above
			 */
			if (layer == 0 && (set & 1) && fGraphics && !fOver && !whole && !blackened) {
				/*
				 * Plain aligned stores, not bzero: the panel's memory is device memory under the phone's
				 * hypervisor, and bzero's DC ZVA and unaligned stores fault there ("Unaligned kernel data
				 * abort" in IOMobileFramebuffer::show, the first time SpringBoard dropped the bottom layer).
				 */
				for (uint32_t y = 0; y < fPanelHeight; y++) {
					if (fBackBuffer != NULL) {
						bzero(fBackBuffer + (size_t) y * fRowBytes, (size_t) fPanelWidth * 4);
					} else {
						volatile uint64_t *row = (volatile uint64_t *) (fBase + (size_t) y * fRowBytes);
						for (uint32_t x = 0; x < fPanelWidth / 2; x++) {
							row[x] = 0;
						}
					}
				}
			}
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		s = surfaces[layer];
		if (report) {
			printf("MiniIOMobileFramebuffer: swap %u layer %u: surface %u%s (%ux%u '%c%c%c%c') "
			    "from %d,%d %dx%d to %d,%d %dx%d, layers set 0x%x\n", swapWord(swap, SWAP_ID), layer, sid,
			    s ? "" : " MISSING", s ? s->info.width : 0, s ? s->info.height : 0,
			    s ? (int) (s->info.pixelFormat >> 24 & 0xff) : '?', s ? (int) (s->info.pixelFormat >> 16 & 0xff) : '?',
			    s ? (int) (s->info.pixelFormat >> 8 & 0xff) : '?', s ? (int) (s->info.pixelFormat & 0xff) : '?',
			    src[0], src[1], src[2], src[3], dst[0], dst[1], dst[2], dst[3], set);
		}
		if (s == NULL) {
			continue;
		}
		if (s->info.bytesPerElement == 4 && s->info.planeCount == 0 && fOver) {
			/* fb_yuv: how much of this layer lets the video through, row by row, for the first swaps with one */
			static unsigned profiled;

			if (profiled < 3 && s->info.height != 0 &&
			    s->holds((uint64_t) (s->info.height - 1) * s->info.bytesPerRow, (uint64_t) s->info.width * 4)) {
				char line[512];
				size_t n = 0;
				const uint8_t * px = s->pixels();

				profiled++;
				for (uint32_t y = 0; px != NULL && y < s->info.height && n + 16 < sizeof(line); y += s->info.height >= 24 ? s->info.height / 24 : 1) {
					const uint32_t * row = (const uint32_t *) (px + (size_t) y * s->info.bytesPerRow);
					uint32_t clear = 0, solid = 0;

					for (uint32_t x = 0; x < s->info.width; x += 8) {
						uint32_t a = row[x] >> 24;
						clear += a == 0;
						solid += a == 255;
					}
					n += (size_t) snprintf(line + n, sizeof(line) - n, " %u:%u/%u", y, clear, solid);
				}
				IOLog("MiniIOMobileFramebuffer: fb_yuv: layer %u over the video (%ux%u), row: clear/opaque of every 8th pixel:%s\n",
				    layer, s->info.width, s->info.height, line);
			}
		}
		if (s->info.bytesPerElement == 4 && s->info.planeCount == 0) {
			if (!fGraphics) {
				/* the first picture: the kernel's text console must stop drawing over it */
				fGraphics = true;
				PE_initialize_console(NULL, kPEGraphicsMode);
				PE_initialize_console(NULL, kPEReleaseScreen);
			}
			OSIncrementAtomic((volatile SInt32 *) &s->shownReading);
			drawLayer(s, src, dst);
			OSDecrementAtomic((volatile SInt32 *) &s->shownReading);
			/*
			 * Every layer above goes over this one by its alpha (premultiplied), as the display's planes do: the window
			 * server leaves a hole in its frame where the layer below shows through. Copied as it was, the frame put
			 * black where Maps' map was.
			 */
			fOver = true;
			if (layer == 0) {
				recorded = s;   /* (recorded once the frame is in the panel's memory: see below) */
			}
		}
	}
	}       /* (drawn here) */
	composed = mach_absolute_time();
	if (scanned == NULL && !planes) {
		copyBackBuffer();
	}
	if (fComposing) {
		fBackBuffer = NULL;
		fComposing = false;
	}
	if (planes) {
		planesShow(&plan, surfaces[plan.pictures[plan.scanned].layer]);
	} else if (scanned != NULL) {
		planesDown();
		flipShowSurface(scanned, scannedAt);
	} else if (flipTo != FLIP_NONE) {
		flipShow(flipTo);
	}
#if DARWIN_GSI
	/* (gsi: the frame is in the framebuffer, which the launcher puts on the panel when told: osfmk/gsi/gsi_console.c;
	 * with scanout, flipShow() and flipShowSurface() have told it) */
	if (scanned == NULL && flipTo == FLIP_NONE) {
		gsi_display_frame();
	}
#endif
	if (fScanTarget != 0) {
		uint64_t up = usToAbs(500), down = usToAbs(100), floor = usToAbs(1000), ceiling = usToAbs(8000);

		fStatScanFrames++;
		if (fScanLate != 0) {
			fStatScanLate++;
			fScanCleanFrames = 0;
			fScanLead = fScanLead + up < ceiling ? fScanLead + up : ceiling;
		} else if (++fScanCleanFrames >= (darwin_display_scan_video() ? 10u : 60u)) {
			fScanCleanFrames = 0;
			fScanLead = fScanLead > floor + down ? fScanLead - down : floor;
		}
		scanObserve();
	}
	/*
	 * Only now is the frame in the panel's memory: the swap after it may be handed over. Given back any
	 * earlier, the window server would draw a frame more ahead of the panel than fb_queue says.
	 */
	IOLockLock(fSwapLock);
	fSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;
	fSwapsWaiting--;
	IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
	IOLockUnlock(fSwapLock);
	drawn = mach_absolute_time();
	if (recorded != NULL) {
		record(recorded);
	}
	fSwapsShown++;
	if (gTouchLat) {
		darwin_tl("tl: v %u ready %llu shown %llu done %llu composed %llu target %llu late %u lead %llu\n",
		    swapWord(swap, SWAP_ID), micros(ready), micros(shown), micros(drawn), micros(composed),
		    fScanTarget != 0 ? micros(fScanTarget) : 0, fScanLate, micros(fScanLead));
	}
	if (layers != fLayersShown) {
		printf("MiniIOMobileFramebuffer: swap #%u: surfaces in layers 0x%x now (0x%x before): %u %u %u %u\n", fSwapsShown, layers,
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
		IOLog("MiniIOMobileFramebuffer: %u frames in %llu ms (%llu a second), %llu us each in the driver, after %llu us "
		    "waiting for the GPU and, %u of them, %llu us for the next refresh; %u swaps waited for the frame before, "
		    "%u gave up; %u swaps came a refresh late themselves\n", fStatFrames, nanos / NSEC_PER_MSEC,
		    fStatFrames * NSEC_PER_SEC / nanos, drawing / fStatFrames / NSEC_PER_USEC,
		    waiting / fStatFrames / NSEC_PER_USEC, fStatOnBeat, fStatOnBeat ? beat / fStatOnBeat / NSEC_PER_USEC : 0,
		    fStatHeld, fStatLost, fStatSwapsLate);
		IOLog("MiniIOMobileFramebuffer: %u swaps came before the GPU work of their surface, %u of them shown without it, %u left out "
		    "for a newer one\n", fStatStale, fStatStaleShown, fStatStaleLeft);
		if (fPace.going) {
			IOLog("MiniIOMobileFramebuffer: pace: %u of %u frames a step on the panel that was not theirs; %u missed their refresh, "
			    "%u delays taken back, %llu us waited a frame; %llu us of GPU a frame, shown at every %srefresh\n", fPace.statUneven,
			    fStatFrames, fPace.statLate, fPace.statTaken, fStatPaced != 0 ? micros(fStatPaceWait) / fStatPaced : 0,
			    micros(fPace.cost), fPace.halved ? "second " : "");
		}
		fPace.statUneven = fPace.statLate = fPace.statTaken = fStatPaced = fStatStaleLeft = 0;
		fStatPaceWait = 0;
		if (fFlipCount != 0) {
			IOLog("MiniIOMobileFramebuffer: flipping: %u frames shown by address, %u of them the window server's surfaces as they are "
			    "(scanout); %u flushes not taken in 25 ms; %u underruns\n", fStatFlips, fStatScanned, fStatFlushLate, fStatUnderruns);
			if (fStatPlanes != 0) {
				IOLog("MiniIOMobileFramebuffer: planes: %u of them of several layers the display controller blended, %u layers drawn "
				    "for them\n", fStatPlanes, fStatPlanesDrawn);
			}
			fStatPlanes = fStatPlanesDrawn = 0;
			fStatFlips = fStatFlipsOver = fStatUnderruns = fStatScanned = fStatFlushLate = 0;
		}
		if (surfaces[0] != NULL) {
			IOLog("MiniIOMobileFramebuffer: the last swap's surface %u: its last GPU submission %u (0: none ever named it)\n",
			    surfaces[0]->sid, surfaces[0]->drawn);
		}
		fStatSwapsLate = fStatStale = fStatStaleShown = 0;
		/*
		 * The last swap as it came, every five seconds rather than for the first eight: the
		 * first ones are lost from a long run's log, and with CoreAnimation's GPU renderer the
		 * panel stayed on the loader's picture through hundreds of swaps that each cost 0 us
		 * here -- swaps with no surface in them, or with one not found. The words of the header
		 * that are not zero, offset:value, for what the window server put where.
		 */
		{
			char words[400];
			unsigned at = 0;

			for (unsigned off = 0; off < 0x110 && at < sizeof(words) - 24; off += 4) {
				uint32_t w = swapWord(swap, off);

				if (w != 0) {
					at += (unsigned) snprintf(words + at, sizeof(words) - at, " %x:%x", off, w);
				}
			}
			words[at] = '\0';
			IOLog("MiniIOMobileFramebuffer: the last swap: surfaces %u %u %u %u (found %d %d %d %d); words%s\n",
			    swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)), swapWord(swap, SWAP_SURFACE(2)),
			    swapWord(swap, SWAP_SURFACE(3)), surfaces[0] != NULL, surfaces[1] != NULL, surfaces[2] != NULL,
			    surfaces[3] != NULL, words);
		}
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
		fStatHeld = fStatLost = fStatOnBeat = 0;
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
		data = OSData::withBytes("darwin,framebuffer", sizeof("darwin,framebuffer"));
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
 * A picture from inside the kernel (the GPU driver's first ones): rows of 32-bit pixels, put at
 * the top left corner of the panel as they are and cut to its size.
 */
extern "C" void
MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes)
{
	static bool graphics = false;
	uint32_t columns = width < vinfo.v_width ? width : (uint32_t) vinfo.v_width;
	uint32_t rows = height < vinfo.v_height ? height : (uint32_t) vinfo.v_height;

	if (vinfo.v_baseaddr == 0 || vinfo.v_depth != 32) {
		return;
	}
	if (!graphics) {
		/* Direct GPU presentation bypasses drawLayer's console handover. */
		graphics = true;
		PE_initialize_console(NULL, kPEGraphicsMode);
		PE_initialize_console(NULL, kPEReleaseScreen);
	}
	for (uint32_t y = 0; y < rows; y++) {
		memcpy((void *) (vinfo.v_baseaddr + (size_t) y * vinfo.v_rowbytes), pixels + (size_t) y * rowBytes,
		    (size_t) columns * 4);
	}
}

/* The panel's size in pixels, as MiniIOMobileFramebufferShow() cuts to it (0 x 0: there is no framebuffer to show on). */
extern "C" void
MiniIOMobileFramebufferPanel(uint32_t * width, uint32_t * height)
{
	bool usable = vinfo.v_baseaddr != 0 && vinfo.v_depth == 32;

	*width = usable ? (uint32_t) vinfo.v_width : 0;
	*height = usable ? (uint32_t) vinfo.v_height : 0;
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
		MiniIOAcceleratorStart(provider);
	} else {
		fb->detach(provider);
	}
	fb->release();
}
