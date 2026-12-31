/*
 * What the files of the display driver share (MiniIOMobileFramebuffer.cpp says what it does): the class, the user client's selectors
 * and the swap request's layout, and the few things of the panel's timing the user client tells user space.
 */
#ifndef _IOKIT_MINIIOMOBILEFRAMEBUFFER_H
#define _IOKIT_MINIIOMOBILEFRAMEBUFFER_H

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
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <kern/thread_call.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/board/display.h>
#include <sys/board/cpu.h>
#include <sys/board/loader.h>
#include <sys/board/drivers.h>

extern "C" {
#include <console/video_console.h>
#include "../../bsd/dev/board/board.h"   /* (the board's table: flipping's pipe, control path and reservation) */
extern struct vc_info vinfo;            /* the boot framebuffer, as the text console knows it */
}

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKernelReporters.h>

#include "MiniDrivers.h"
#include "MiniIOSurface.h"
#include "DisplayPlanes.h"
#include "DisplayPace.h"

/* IOConnectCallMethod selectors of the framebuffer user client (Darwin 16.5) */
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
#define SWAP26_SIZE             0x588                   /* Darwin 26's request ... */
#define SWAP26_SHIFT            0x48                    /* ... with these fields that much further on */
#define SWAP_LAYERS             4

#define kFBNotifyVSync          5
#define kFBNotifyTypes          8
#define kFBRefreshHz            60                      /* matches the 60 Hz hardware scanout left by DisplayDxe; overridable via fb_hz */

#define FRAME_TIMES             64                      /* milliseconds told apart between two frames */
#define FRAME_PAUSE             90                      /* from so many on, nothing was moving: not a slow frame */
#define SWAP_GPU_MS             500                     /* a frame the GPU has not drawn by then is shown as it is */
#define SWAP_GPU_LATEST_MS      10000                   /* the GSI: ... unless it is the latest: then by this (show()) */
#define SWAP_NEW_MS             33                      /* ... and one not yet given to the GPU at all is waited for this long (show()) */
#define SWAP_STALE_MS           250                     /* ... or this long, where nothing newer waits behind it: the frame on the panel is a newer one */
#define SHOWN_SLOTS             8                       /* the surfaces whose last shown submission is kept (fShown) */
#define SWAP_HELD_MS            700                     /* a swap that cannot be taken by then is not shown at all */


#define kFBDefaultWidth         1125
#define kFBDefaultHeight        2436
#define kFBDotsPerInch          458             /* the iPhone X's: a screen not in dotsPerInch()'s table gets it in proportion */
#define kFBNotGiven             0xffffffffu
#define SWAP_QUEUE              2                       /* frames that may wait for the panel at most (fb_queue) */
#define FLIP_BUFFERS            3
#define PLANE_DRAWN             2       /* layers drawn for planes of their own, beside the one the controller fetches (planesOf()) */

/* the display's one mode, as "the current mode" (block 0x40) answers with it */
#define kFBTimingID     1
#define kFBColorID      1

/* Boot-arg fbtrace=N: log the first N calls of every selector; what was logged and how often. */
extern uint32_t gFBTrace;
extern uint64_t gFBLogged[2];           /* selectors already reported */
extern uint8_t  gFBCalls[128];          /* how many calls of each selector were traced */
extern uint32_t gTouchLat;              /* boot-arg touch_lat */

/* When the panel reads its memory out (fb_scan, MiniIOMobileFramebuffer.cpp): kept up to date by scanObserve(). */
struct panel_scan {
	bool            ok;
	uint32_t        lines;          /* lines a readout */
	uint64_t        line_ticks;     /* absolute time a line */
	uint64_t        period;         /* absolute time from one readout to the next */
	uint64_t        start;          /* when the latest readout seen began */
	uint32_t        frame;          /* ... and the frame counter during it */
	uint64_t        ref_start;      /* the first readout seen, for the period */
	uint32_t        ref_frame;
};
extern struct panel_scan gPanel;
uint64_t micros(uint64_t absolute);
uint64_t usToAbs(uint64_t us);
uint32_t refreshHz(void);
uint32_t dotsPerInch(uint32_t width, uint32_t height);
void scanObserve(void);                 /* the panel's counters read once */
uint64_t scanNextStart(uint64_t after); /* the first readout to begin at `after' or later */

struct RowJob;

class IOMobileFramebuffer : public IOService
{
	OSDeclareDefaultStructors(IOMobileFramebuffer);

public:
	IOLock *        fLock;
	IOLock *        fFlipLock;
	bool            fFlipQuiescing;
	uint8_t *       fBase;                  /* the boot framebuffer: the panel */
	uint8_t *       fBackBuffer;            /* RAM backbuffer for tear-free double buffering */
	IOBufferMemoryDescriptor * fBackBufferDescriptor;
	/*
	 * A frame of more than one layer is put together here, in RAM, and copied to the panel once (copyBackBuffer()):
	 * a layer over another reads what is under it, and read from the panel's memory -- device memory -- the frame of
	 * Maps' map under the window server's took 100-115 ms. Made the first time such a frame comes; fBackBuffer is this
	 * for that frame alone (fComposing), unless there is a back buffer anyway (fb_double, the soft backlight).
	 */
	uint8_t *       fComposeBuffer;
	IOBufferMemoryDescriptor * fComposeDescriptor;
	bool            fComposing;
	uint32_t        fPanelWidth, fPanelHeight, fRowBytes;
	uint32_t        fWidth, fHeight;        /* the screen as user space draws it, its surfaces' size: the canvas */
	/* the display as user space is told it is, the iPhone's: a layer's place on it (a swap's destination) is in these */
	uint32_t        fDisplayWidth, fDisplayHeight;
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
	uint64_t        fSwapAt[SWAP_QUEUE];            /* ... and when each was handed over */
	uint32_t        fSwapFresh[SWAP_QUEUE];         /* ... and the layers each one gave anew (its own SWAP_LAYERS_SET) */
	/*
	 * The layers as they stand. A swap gives the layers it sets and takes away those it clears; the others stay as the
	 * swap before left them -- the window server hands an app's Metal layer (Maps: VectorKit's drawable) to the display
	 * as layer 0 under its own frame, layer 1, then swaps layer 1 alone while the app's picture stands still. Each swap
	 * queued here is made whole from this: every layer's surface and rectangles, SWAP_LAYERS_SET all of them.
	 */
	uint8_t         fLayers[SWAP_SIZE];
	MiniIOSurface * fLayerSurfaces[SWAP_LAYERS];    /* ... their surfaces, each held while its layer stands */
	const void *    fLayerFrom[SWAP_LAYERS];        /* ... and the connection whose swap gave it */
	uint32_t        fShowFresh;                     /* show(): the layers the swap being shown gave anew */
	uint64_t        fShowAt;                        /* ... and when that was handed over */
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
	uint64_t        fReady;                 /* when the last frame was ready to be shown */
	struct display_pace fPace;              /* which refresh each frame is for (fb_pace) */
	uint64_t        fPaceReady;             /* when the GPU was done with the frame before */
	uint32_t        fStatPaced;
	uint64_t        fStatPaceWait;
	uint64_t        fCalmShown;             /* when the last frame was let through with no finger on the screen (fb_calm_hz) */
	uint32_t        fStatOnBeat;            /* frames that waited for a refresh, and for how long together */
	uint64_t        fStatBeatWait;
	uint32_t        fStatSurfaces[8];       /* the first different surfaces the bottom layer was given */
	uint32_t        fStatHeld, fStatLost;   /* swaps that waited for the one before; that gave up waiting */
	uint64_t        fSwapTime;              /* when the last swap was handed over */
	uint32_t        fStatSwapsLate;         /* swaps that came more than a refresh and a quarter after the one before (and no pause) */
	/*
	 * The same three for IOReport (MiniIOReport.cpp), as a phone's display driver has them: a channel group
	 * "Display", subgroup "Swaps", in the Field category (counts worth keeping in the device's analytics). These are
	 * never set back to zero; the ones above are, at every line of statistics.
	 */
	IOSimpleReporter * fReporter;
	uint64_t        fReportLate, fReportLost;
	uint64_t        fStatWaiting;           /* how long frames waited for the GPU here */
	struct {
		uint32_t sid, drawn;
	}               fShown[SHOWN_SLOTS];    /* show(): the GPU submission each surface was last shown after */
	unsigned        fShownNext;
	uint32_t        fStatStaleLeft;         /* ... and left out, a newer one behind them */
	uint32_t        fStatStale, fStatStaleShown; /* swaps of a surface not drawn again since shown; still not after SWAP_NEW_MS */
	/* how the display is doing: frames and time spent drawing them here since fStatSince */
	uint32_t        fStatFrames;
	uint64_t        fStatSince, fStatDrawing;
	/* ... and how evenly: the time from each frame to the next, counted by the millisecond (the last count: longer) */
	uint64_t        fLastFrame;
	uint32_t        fFrameTimes[FRAME_TIMES + 1], fFramePauses, fFrameLongest;
	/* ... and second by second ("fps:" lines, fb_fps=1, the default): the frames shown in it, the time they moved
	 * (the frame-to-frame times under FRAME_PAUSE), the longest of those, how many were over 20 ms (a refresh
	 * missed at 60 a second) and over 34 (two missed) */
	uint64_t        fSecStart, fSecMoving;
	uint32_t        fSecFrames, fSecMovingFrames, fSecLongest, fSecLate, fSecLate2;
	/* flipping (gFlip): the buffers, the pipe's and the control path's registers, which buffer is on the panel and which
	 * is flushed and not yet taken; how many flips, how many of them flushed over one not yet taken */
	uint8_t *       fFlipVirt[FLIP_BUFFERS];
	uint64_t        fFlipPhys[FLIP_BUFFERS];
	size_t          fFlipBytes;
	unsigned        fFlipCount, fFront, fPending;
	volatile uint32_t * fPipeRegs;
	volatile uint32_t * fCtlRegs;
	volatile uint32_t * fIntfRegs;
	uint32_t        fPipePhys, fCtlPhys, fIntfPhys, fIntfIndex;
	IOMemoryDescriptor * fFlipMemory[FLIP_BUFFERS];
	uint32_t        fFlipBit;
	uint32_t        fStatFlips, fStatFlipsOver, fStatUnderruns, fFlipChecks, fStatFlushPending;
	/* scanout (gScanout): the window server's surface on the panel, or flushed and not yet taken (each held, and its
	 * shownReading up, so that no GPU work draws into it while the controller may fetch it); the pipe as the firmware left it,
	 * and whether it is set for a scaled surface now (of what size and stride) */
	MiniIOSurface * fFrontSurface;
	MiniIOSurface * fPendingSurface;
	uint32_t        fPipeSaved[13];
	bool            fPipeScaled, fScanoutOK;
#if DARWIN_GSI
	uint32_t        fUmPendingSeq;          /* the launcher's number for the frame flushed last (gsi_display_frame()) */
	bool            fGpuShow;               /* scanout of the frames the GPU holds (gsi_display_gpu()), not of memory */
#endif
	uint32_t        fScaledW, fScaledH, fScaledStride;
	uint32_t        fStatScanned, fStatFlushLate;
	/*
	 * Several layers at once (gPlanes): the window server's surface over the display is fetched as with scanout, and each
	 * layer beside it, drawn alone into a buffer of flipping's at the panel's size, by a pipe of its own; the controller
	 * blends them at every refresh. A layer that has not changed is not drawn again, however often the others do.
	 */
	struct plane_drawn {
		unsigned        buffer;                 /* FLIP_NONE: none */
		uint32_t        sid, drawn;             /* of which surface, and after which of its GPU submissions */
		int32_t         source[4], dest[4];
	};
	struct plane_plan {
		unsigned        count, scanned;         /* the pictures, from the bottom up; which of them is fetched itself, at ADDRESS */
		uint64_t        address;
		struct {
			unsigned        layer;          /* the swap's; SWAP_LAYERS: the square of fb_planes=2 */
			struct plane_picture at;
			struct plane_drawn drawn;
		}               pictures[1 + PLANE_DRAWN];
	};
	bool            fPlanesOK, fPlanesUp;           /* they can be used; the controller has more than the one pipe now */
	struct plane_chip fPlaneChip;
	unsigned        fPlaneMixer, fPlaneFirst;       /* the mixer, and the pipe the firmware left running */
	unsigned        fPlanePipe[PLANE_DRAWN];
	unsigned        fPlanePipes;
	volatile uint32_t * fPlaneRegs[PLANE_PIPE + PIPES];
	uint32_t        fPlanePhys[PLANE_PIPE + PIPES];
	struct plane_urgency fPlaneUrgency;
	struct plane_writes fPlaneWrites, fPlaneBack;   /* the frame's; and what brings the firmware's registers back */
	struct plane_drawn fFrontDrawn[PLANE_DRAWN], fPendingDrawn[PLANE_DRAWN];        /* on the panel, and on their way there */
	uint32_t        fFlushExtra, fFlushMask;        /* CTL_FLUSH's bits beside the first pipe's; those the last flush waits for */
	uint32_t        fPlaneChecks, fPlaneGrace;      /* refreshes looked at with several layers, and still to come after them */
	uint32_t        fStatPlanes, fStatPlanesDrawn;  /* frames of several layers, and the layers drawn for them */
	/* boot-arg fb_diff=1: which pixels of the panel each frame changed (it costs: the panel's memory is slow to read) */
	bool            fDiff;
	uint64_t        fDiffPixels;
	uint32_t        fDiffLeft, fDiffTop, fDiffRight, fDiffBottom;
	/* the screen recording, if one was asked for */
	bool            fOver;                  /* fb_yuv: the layer drawn now goes over what is there, by its alpha */
	uint32_t *      fColumn;                /* drawLayer(): source column for every panel column */
	uint16_t *      fColumnWeight;          /* ... with fb_filter: how much of the column after it, of 256 */
	uint32_t *      fBlendRow;              /* ... and a row of the picture blended from two (fBlendRowSize pixels) */
	uint32_t        fBlendRowSize;
	uint8_t *       fRecBase;
	IOBufferMemoryDescriptor * fRecMemory;  /* (whose bytes those are: kept for as long as the kernel runs, the loader reads them after) */
	uint64_t        fRecSize, fRecUsed;
	uint64_t        fFirstFrame, fRecFirst; /* when the first frame was shown, and the first recorded */
	bool            fRecDone;
	bool            fRecWrapped;            /* (rec_ring) the memory has been full once: frames go over the oldest */

	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	void publishModes(void);
	MiniIOSurface * defaultSurface(void);
	void present(const uint8_t * swap, const void * from);
	void takeLayers(const uint8_t * swap, const void * from, MiniIOSurface ** before);
	static void dropLayers(MiniIOSurface ** before);
	void layersOver(const void * from);
	void show(const uint8_t * swap, MiniIOSurface ** surfaces);
	bool newerWaits(void);
	void leaveOut(void);
	bool workGiven(MiniIOSurface * s, unsigned slot);
	bool paceWait(uint32_t spacing, bool waited, uint64_t ready);
	void presenter(void);
	static void presenterMain(void * self, wait_result_t result);
	void reportFrameTimes(void);
	bool wholeDisplay(const int32_t * dst) const;
	bool blendRows(uint32_t width);
	bool drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst);
	bool drawYUV(MiniIOSurface * s, const int32_t * src, const int32_t * dst);
	void drawRows(const struct RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow);
	void drawShare(const struct RowJob * job, unsigned share, uint32_t * blendRow);
	static void helperMain(void * self, wait_result_t result);
	void copyBackBuffer(void);
	void redrawForLight(void);
	static void lightChanged(void);
	static void lightCall(thread_call_param_t self, thread_call_param_t unused);
	thread_call_t   fLightCall;             /* (backend soft) the copy shown again at a new light */
	/* the scaling shared out (fb_threads): fThreads drawers, the presenter and fThreads - 1 helpers */
	unsigned        fThreads;
	IOLock *        fHelperLock;
	const struct RowJob * fHelperJob;
	uint64_t        fHelperGeneration;
	unsigned        fHelpersBusy, fHelpersStarted;
	uint32_t *      fHelperBlend[7];
	/* the panel's readout this frame is written for (0: no model, write at once), and how far ahead */
	uint64_t        fScanTarget, fScanLastTarget;
	uint64_t        fScanLead;
	volatile uint32_t fScanLate;            /* bands of the frame written too late for their readout */
	uint32_t        fScanCleanFrames, fStatScanLate, fStatScanFrames;
	void scanCalibrate(void);
	void record(MiniIOSurface * s);
	void flipStart(void);
	unsigned flipBack(void);
	bool pollFlipSettle(void);
	uint32_t flipDueUs(const void * surface);
	void flipSettle(void);
	void flipShow(unsigned buffer);
	void flipShowSurface(MiniIOSurface * s, uint64_t address);
	bool flipTaken(void);
	void pipeWrite(uint32_t offset, uint32_t value, const char * name);
	void pipeScaled(MiniIOSurface * s);
	void pipeUnscaled(void);
	MiniIOSurface * scanoutOf(const uint8_t * swap, MiniIOSurface ** surfaces, uint64_t * address);
	bool scannable(const uint8_t * swap, unsigned layer, MiniIOSurface * s, uint64_t * address);
	void planesStart(void);
	bool planesOf(const uint8_t * swap, MiniIOSurface ** surfaces, struct plane_plan * plan);
	bool planesDraw(struct plane_plan * plan, MiniIOSurface ** surfaces);
	void planesShow(struct plane_plan * plan, MiniIOSurface * scanned);
	void planesDown(void);
	void planeWrites(const struct plane_writes * writes);
	void planesTaken(void);
	unsigned planeBuffer(const struct plane_plan * plan) const;
public:
	void flipQuiesce(void);
	virtual IOReturn configureReport(IOReportChannelList * channels, IOReportConfigureAction action, void * result,
	    void * destination) APPLE_KEXT_OVERRIDE;
	virtual IOReturn updateReport(IOReportChannelList * channels, IOReportUpdateAction action, void * result,
	    void * destination) APPLE_KEXT_OVERRIDE;
private:
	void startReporting(void);
};

#endif /* _IOKIT_MINIIOMOBILEFRAMEBUFFER_H */
