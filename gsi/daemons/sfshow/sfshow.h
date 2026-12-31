/*
 * Darwin GSI: the launcher and darwin-sfshow, which shows its frames as a layer of SurfaceFlinger's (sfshow.c says
 * what goes on their socket; gsi/host/display.c is the launcher's side).
 */
#ifndef _GSI_SFSHOW_H_
#define _GSI_SFSHOW_H_

#include <stdint.h>

#define SFSHOW_FD               3               /* darwin-sfshow's end of the socket */
#define SFSHOW_GPU_FD           4               /* ... and of the one darwin-gpud gives it buffers on (gsi_gles.h) */
#define SFSHOW_GPU_FRAME        0x80000000u     /* a frame's word with it: the GPU's buffer of that surface, shown */
#define SFSHOW_SCAN             0x40000000u     /* a struct sfshow_scan's word: the display's memory, or a frame of it */
#define SFSHOW_SCAN_REFUSED     0x20000000u     /* (back, with a frame's word) it could not be shown */
#define SFSHOW_BRIGHTNESS       0x10000000u     /* a word with it | 0 to 1000: the display's brightness (0: off), no
                                                 * answer */
#define SFSHOW_MAGIC            0x48534653u     /* "SFSH" */
#define SFSHOW_MAX_BUFFERS      4

/* darwin-sfshow's first word: the layer's size and the display's refresh -- or width 0, and why not */
struct sfshow_hello {
	uint32_t magic;
	uint32_t width, height;
	uint32_t millihertz;            /* the display's refresh, 0 if not known */
	char error[240];
};

/* the launcher's answer, with the memory's descriptor: the buffers the frames are drawn into (RGBA) */
struct sfshow_buffers {
	uint32_t magic;
	uint32_t width, height, pitch;
	uint32_t count;
};
/*
 * The display's memory (osfmk/gsi/gsi_boot.h's struct gsi_display), where the window server's frames are drawn by the
 * GPU as they are on a panel darwin-launcher drives itself: one buffer of Android's, made by darwin-sfshow, so that a
 * frame is shown as a part of it with no copy at all. The launcher asks (word SFSHOW_SCAN, width: its rows' pixels at
 * least, height: its rows); darwin-sfshow answers with the same struct -- width its rows' pixels as made, height its
 * rows, 0 for none -- and then the buffer itself (AHardwareBuffer_sendHandleToUnixSocket: the launcher takes its first
 * descriptor, the memory). A frame of it: SFSHOW_SCAN | a number, and where it is (offset, width x height, stride bytes
 * a row); the word comes back once it is shown, or with SFSHOW_SCAN_REFUSED where it cannot be (not on the buffer's
 * rows).
 */
struct sfshow_scan {
	uint32_t word;
	uint32_t width, height;
	uint32_t offset, stride;
};

/*
 * A word to the launcher (a buffer's or a frame's) with the panel's timing behind it: one of its refreshes
 * (CLOCK_MONOTONIC, ns) and their period, as Choreographer has them. Just the word while they are not known.
 */
#define SFSHOW_TIMING           0x53465654u
struct sfshow_reply {
	uint32_t word;
	uint32_t magic;                 /* SFSHOW_TIMING */
	uint64_t vsync_ns;
	uint64_t period_ns;
};

#endif /* _GSI_SFSHOW_H_ */
