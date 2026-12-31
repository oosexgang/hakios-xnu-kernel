/*
 * Darwin GSI: darwin-sfshow's native side (SfShow.java), libdarwin-sfshow.so: the layer's frames.
 *
 * Its socket to the launcher is fd 3 (SOCK_SEQPACKET; gsi/host/display.c sf_open()), and on it:
 *
 *   to the launcher    struct sfshow_hello: the layer's size, the display's refresh, or why there is no layer
 *   from it            struct sfshow_buffers, with the descriptor of the memory holding them (SCM_RIGHTS): the
 *                      buffers the launcher draws the frames into, RGBA (as the layer's), width x height pixels,
 *                      pitch bytes a row, `count` of them one after the other
 *   from it            a buffer's number: that frame is drawn
 *   to the launcher    the same number back: it is copied into the layer's buffer and posted, and may be drawn again
 *   from it            SFSHOW_GPU_FRAME | an IOSurface's number: a frame the GPU holds (darwin-gpud's OpenGL ES drew it
 *                      into a buffer of Android's, gsi/kernel/gsi_gles.h's SURFACE), shown by giving a layer of
 *                      its own, over the other, that buffer as it is
 *   to the launcher    the same word back, once SurfaceFlinger has shown it (its transaction complete)
 *   from it            struct sfshow_scan, word SFSHOW_SCAN: the display's memory asked for -- one buffer of Android's
 *                      (BGRA, linear: for the GPU, the composer and the processors), made here
 *   to the launcher    the same struct, its rows as made, then the buffer (AHardwareBuffer_sendHandleToUnixSocket)
 *   from it            struct sfshow_scan, word SFSHOW_SCAN | a number: a frame of that memory, shown as a part of the
 *                      buffer (its rectangle the crop) in the GPU's layer, nothing copied
 *   to the launcher    the word back once shown, or with SFSHOW_SCAN_REFUSED (not on the buffer's rows)
 *   from it            SFSHOW_BRIGHTNESS | 0 to 1000: the display's brightness, set through SurfaceFlinger
 *                      (SfShow.brightness(), Java's: SurfaceControl.setDisplayBrightness), 0 off; no answer
 *
 * The GPU's buffers come from gpud on SFSHOW_GPU_FD, each a struct gsi_gpu_gles_buffer and then the buffer itself
 * (AHardwareBuffer_sendHandleToUnixSocket), when gpud makes it -- before the window server draws a frame into it; and
 * after each batch of drawing, a fence of the GPU's (a gsi_gpu_gles_buffer of surface 0, its descriptor with it), which
 * SurfaceFlinger waits for before it shows the buffer of a frame.
 *
 * The launcher gone (its end closed), the layer goes with this process.
 */
#include <android/choreographer.h>
#include <android/hardware_buffer.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include "sfshow.h"
#include "surface.h"
#include "../../kernel/gsi_gles.h"

static void
say(const char *what, int err)
{
	fprintf(stderr, "darwin-sfshow: %s%s%s\n", what, err ? ": " : "", err ? strerror(err) : "");
}

static int
send_hello(const struct sfshow_hello *h)
{
	return send(SFSHOW_FD, h, sizeof(*h), MSG_NOSIGNAL) == (ssize_t)sizeof(*h) ? 0 : -1;
}

static float panel_hz;                  /* the display's refresh, as the layer was made */

/* --- the panel's timing ----------------------------------------------------------------------------------------------- */

static _Atomic uint64_t timing_vsync_ns, timing_period_ns;

static void
timing_frame(int64_t ns, void *data)
{
	*(int64_t *)data = ns;
}

/*
 * A thread's: a refresh of the panel's asked of Choreographer ten times a second, and the period fitted from the time
 * between two of them (a whole number of periods apart).
 */
static void *
timing_main(void *arg)
{
	double period = 1e12 / (double)(uintptr_t)arg;  /* ns, from the refresh in millihertz */
	int64_t last = 0;

	ALooper_prepare(0);
	AChoreographer *c = AChoreographer_getInstance();
	if (c == NULL) {
		say("no Choreographer: the panel's timing is not known", 0);
		return NULL;
	}
	for (;;) {
		int64_t at = 0;

		AChoreographer_postFrameCallback64(c, timing_frame, &at);
		while (at == 0) {
			if (ALooper_pollOnce(1000, NULL, NULL, NULL) == ALOOPER_POLL_ERROR) {
				return NULL;
			}
		}
		if (last != 0 && at > last) {
			const int64_t n = (int64_t)((double)(at - last) / period + 0.5);

			if (n >= 1 && n < 1000) {
				const double one = (double)(at - last) / (double)n;

				if (one > period * 0.98 && one < period * 1.02) {
					period += (one - period) / 8;
				}
			}
		}
		last = at;
		timing_period_ns = (uint64_t)(period + 0.5);
		timing_vsync_ns = (uint64_t)at;
		usleep(100000);
	}
}

/* a word to the launcher, with the panel's timing where it is known: 0, or -1 */
static int
tell(uint32_t word)
{
	const struct sfshow_reply r = {
		.word = word, .magic = SFSHOW_TIMING, .vsync_ns = timing_vsync_ns, .period_ns = timing_period_ns,
	};
	const size_t n = r.vsync_ns != 0 ? sizeof(r) : sizeof(r.word);

	return send(SFSHOW_FD, &r, n, MSG_NOSIGNAL) == (ssize_t)n ? 0 : -1;
}

/*
 * The layer's own vote for the panel's full rate (Android 11 on): without it SurfaceFlinger guesses the rate from the
 * frames it has seen, and a picture that was still a moment starts to move at half of it.
 */
/* With `setprop debug.darwin.pace 1` (then iOS started again): SurfaceFlinger keeps a frame until the one before has
 * been on the panel. Without, of two frames ready for one refresh the first is never seen and the next refresh has none.
 * Off unless asked for: not yet compared on a phone. */
static void
keep_each(ASurfaceTransaction *t, ASurfaceControl *layer)
{
	void (*set)(ASurfaceTransaction *, ASurfaceControl *, bool) =
	    (void (*)(ASurfaceTransaction *, ASurfaceControl *, bool))dlsym(RTLD_DEFAULT,
	    "ASurfaceTransaction_setEnableBackPressure");
	char pace[PROP_VALUE_MAX] = "";

	if (set != NULL && __system_property_get("debug.darwin.pace", pace) > 0 && pace[0] == '1') {
		set(t, layer, true);
		fprintf(stderr, "darwin-sfshow: every frame kept for a refresh of its own\n");
	}
}

static void
full_rate(ASurfaceTransaction *t, ASurfaceControl *layer, float hz)
{
	void (*set)(ASurfaceTransaction *, ASurfaceControl *, float, int8_t) =
	    (void (*)(ASurfaceTransaction *, ASurfaceControl *, float, int8_t))dlsym(RTLD_DEFAULT,
	    "ASurfaceTransaction_setFrameRate");

	if (set != NULL && hz > 0) {
		set(t, layer, hz, 1 /* ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE */);
	}
}

JNIEXPORT jint JNICALL
Java_darwin_SfShow_nativeFail(JNIEnv *env, jclass cls, jstring error)
{
	struct sfshow_hello h = { .magic = SFSHOW_MAGIC };
	const char *s = (*env)->GetStringUTFChars(env, error, NULL);

	(void)cls;
	snprintf(h.error, sizeof(h.error), "%s", s != NULL ? s : "?");
	if (s != NULL) {
		(*env)->ReleaseStringUTFChars(env, error, s);
	}
	return send_hello(&h);
}

static uint64_t
now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

/* (the time a frame's steps took, summed: waiting for a buffer of the layer's, copying into it, posting it) */
static uint64_t waited_us, copied_us, posted_us;

/* one frame of the launcher's into the layer's next buffer, posted: 0, or the error */
static int
show(ANativeWindow *win, const uint8_t *from, const struct sfshow_buffers *b)
{
	ANativeWindow_Buffer buf;
	const uint64_t t0 = now_us();
	const int r = ANativeWindow_lock(win, &buf, NULL);
	const uint64_t t1 = now_us();

	waited_us += t1 - t0;
	if (r != 0) {
		return r;
	}
	const uint32_t rows = (uint32_t)buf.height < b->height ? (uint32_t)buf.height : b->height;
	const uint32_t cols = (uint32_t)buf.width < b->width ? (uint32_t)buf.width : b->width;
	for (uint32_t y = 0; y < rows; y++) {
		memcpy((uint8_t *)buf.bits + (size_t)y * (size_t)buf.stride * 4, from + (size_t)y * b->pitch, (size_t)cols * 4);
	}
	const uint64_t t2 = now_us();
	const int p = ANativeWindow_unlockAndPost(win);
	copied_us += t2 - t1;
	posted_us += now_us() - t2;
	return p;
}

/* --- the GPU's buffers (darwin-gpud's OpenGL ES) ------------------------------------------------------------------- */

#define GPU_BUFFERS     16

static struct gpu_buffer {
	uint32_t surface, width, height;
	AHardwareBuffer *buffer;
} gpu_buffers[GPU_BUFFERS];
static int gpu_fd = -1;                 /* SFSHOW_GPU_FD, where the launcher gave one */
static ASurfaceControl *gpu_layer;      /* a child of the layer's, over its buffer, the GPU's buffers shown in it */
static int gpu_visible;
static unsigned gpu_frames, gpu_missing;
static int gpu_fence = -1;              /* the GPU's last fence: what is drawn is done once it signals */
static unsigned gpu_coming;             /* fences gpud has said are coming, not yet here */

/* one of gpud's buffers, waiting for one at most ms: 0, or -1 if none came */
static int
gpu_receive(int ms)
{
	struct pollfd p = { .fd = gpu_fd, .events = POLLIN };
	struct gsi_gpu_gles_buffer b;
	AHardwareBuffer *buffer = NULL;

	if (gpu_fd < 0 || poll(&p, 1, ms) != 1) {
		return -1;
	}
	union {
		struct cmsghdr h;
		char room[CMSG_SPACE(sizeof(int))];
	} control;
	struct iovec io = { &b, sizeof(b) };
	struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = control.room,
		.msg_controllen = sizeof(control.room) };
	const ssize_t n = recvmsg(gpu_fd, &m, MSG_CMSG_CLOEXEC);
	int fence = -1;
	for (struct cmsghdr *h = n > 0 ? CMSG_FIRSTHDR(&m) : NULL; h != NULL; h = CMSG_NXTHDR(&m, h)) {
		if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS && h->cmsg_len >= CMSG_LEN(sizeof(int))) {
			memcpy(&fence, CMSG_DATA(h), sizeof(int));
		}
	}
	if (n == (ssize_t)sizeof(b) && b.magic == GSI_GPU_GLES_CLIENT && b.surface == 0) {
		if (b.width == GSI_GPU_GLES_FENCE_COMING) {
			gpu_coming++;
			return 0;
		}
		/* (a fence: the last, in place of the one before; none if gpud waited for the batch instead) */
		gpu_coming -= gpu_coming != 0;
		if (fence >= 0) {
			if (gpu_fence >= 0) {
				close(gpu_fence);
			}
			gpu_fence = fence;
		}
		return 0;
	}
	if (fence >= 0) {
		close(fence);
	}
	if (n <= 0) {
		/* (gpud gone: no more buffers) */
		close(gpu_fd);
		gpu_fd = -1;
		return -1;
	}
	if (n != (ssize_t)sizeof(b) || b.magic != GSI_GPU_GLES_CLIENT) {
		say("a buffer of gpud's: its word is not as it should be", 0);
		return -1;
	}
	const int r = AHardwareBuffer_recvHandleFromUnixSocket(gpu_fd, &buffer);
	if (r != 0 || buffer == NULL) {
		say("a buffer of gpud's (AHardwareBuffer_recvHandleFromUnixSocket)", r < 0 ? -r : 0);
		return -1;
	}
	/* (in place of an earlier one of the same surface; else in a free place, else the first's) */
	struct gpu_buffer *slot = &gpu_buffers[0];
	for (unsigned i = 0; i < GPU_BUFFERS; i++) {
		if (gpu_buffers[i].buffer != NULL && gpu_buffers[i].surface == b.surface) {
			slot = &gpu_buffers[i];
			break;
		}
		if (gpu_buffers[i].buffer == NULL && slot->buffer != NULL) {
			slot = &gpu_buffers[i];
		}
	}
	if (slot->buffer != NULL) {
		AHardwareBuffer_release(slot->buffer);
	}
	*slot = (struct gpu_buffer){ b.surface, b.width, b.height, buffer };
	fprintf(stderr, "darwin-sfshow: the GPU's buffer of surface %u, %ux%u\n", b.surface, b.width, b.height);
	return 0;
}

static struct gpu_buffer *
gpu_find(uint32_t surface)
{
	for (unsigned i = 0; i < GPU_BUFFERS; i++) {
		if (gpu_buffers[i].buffer != NULL && gpu_buffers[i].surface == surface) {
			return &gpu_buffers[i];
		}
	}
	return NULL;
}

/*
 * A frame of the GPU's is said shown -- and the launcher's kernel lets the window server draw into the frame before it
 * -- once SurfaceFlinger has shown the frame before it: then that one's buffer is off the panel, and the one before
 * that, which the window server draws into next (its frames go round three buffers), long since. Not once this one is
 * shown: two refreshes after it is given (latched at one, on the panel at the next), the window server's next frame
 * would wait for that, a frame drawn and a frame shown one after the other (12 to 19 frames a second, 2026-12-13).
 */
static pthread_mutex_t gpu_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned gpu_in_flight;          /* frames given SurfaceFlinger, not yet shown */
static uint32_t gpu_owed;               /* a frame's word not yet said to the launcher (0: none) */

/* (SurfaceFlinger's thread) a frame of the GPU's shown: the one after it, if given meanwhile, said to the launcher */
static void
gpu_complete(void *context, ASurfaceTransactionStats *stats)
{
	(void)context;
	(void)stats;
	pthread_mutex_lock(&gpu_mu);
	gpu_in_flight -= gpu_in_flight != 0;
	const uint32_t m = gpu_owed;
	gpu_owed = 0;
	pthread_mutex_unlock(&gpu_mu);
	if (m != 0) {
		(void)tell(m);
	}
}

/* the GPU's buffer of `surface` shown in the layer of its own (the layer's width x height), over the other */
static void
gpu_show(ANativeWindow *win, uint32_t surface, int32_t width, int32_t height)
{
	const uint32_t word = SFSHOW_GPU_FRAME | surface;
	struct gpu_buffer *b = gpu_find(surface);

	/* (its buffer was sent before the window server drew into it: it may still be on its way) */
	for (int tries = 0; b == NULL && tries < 10 && gpu_receive(100) == 0;) {
		b = gpu_find(surface);
	}
	if (gpu_layer == NULL && b != NULL) {
		gpu_layer = ASurfaceControl_createFromWindow(win, "darwin-gpu");
		if (gpu_layer == NULL) {
			say("no layer for the GPU's buffers (ASurfaceControl_createFromWindow)", 0);
		}
	}
	if (b == NULL || gpu_layer == NULL) {
		if (gpu_missing++ < 4) {
			fprintf(stderr, "darwin-sfshow: the GPU's frame of surface %u: %s\n", surface,
			    b == NULL ? "gpud gave no buffer of it" : "no layer to show it in");
		}
		(void)tell(word);
		return;
	}
	ASurfaceTransaction *t = ASurfaceTransaction_create();
	const ARect src = { 0, 0, (int32_t)b->width, (int32_t)b->height }, dst = { 0, 0, width, height };

	/* (what the GPU has drawn so far done before it is shown: the last fence's, which the transaction is given -- and
	 * one gpud has said is coming waited for: it makes it after its answer, and the frame may be here first) */
	while (gpu_receive(0) == 0) {
	}
	for (int tries = 0; gpu_coming != 0 && tries < 20 && gpu_receive(50) == 0; tries++) {
	}
	ASurfaceTransaction_setBuffer(t, gpu_layer, b->buffer, gpu_fence >= 0 ? fcntl(gpu_fence, F_DUPFD_CLOEXEC, 0) : -1);
	ASurfaceTransaction_setGeometry(t, gpu_layer, &src, &dst, ANATIVEWINDOW_TRANSFORM_IDENTITY);
	if (!gpu_visible) {
		ASurfaceTransaction_setZOrder(t, gpu_layer, 1);
		ASurfaceTransaction_setBufferTransparency(t, gpu_layer, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
		ASurfaceTransaction_setVisibility(t, gpu_layer, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
		full_rate(t, gpu_layer, panel_hz);
		keep_each(t, gpu_layer);
		gpu_visible = 1;
	}
	ASurfaceTransaction_setOnComplete(t, (void *)(uintptr_t)word, gpu_complete);
	pthread_mutex_lock(&gpu_mu);
	const bool now = gpu_in_flight == 0;
	if (!now) {
		/* (a frame owed still -- the one before was not shown in time: said now, the launcher waited long since) */
		if (gpu_owed != 0) {
			(void)tell(gpu_owed);
		}
		gpu_owed = word;
	}
	gpu_in_flight++;
	pthread_mutex_unlock(&gpu_mu);
	ASurfaceTransaction_apply(t);
	ASurfaceTransaction_delete(t);
	if (now) {
		(void)tell(word);
	}
	if (gpu_frames++ == 0) {
		fprintf(stderr, "darwin-sfshow: the first frame the GPU holds (surface %u, %ux%u) shown as it is\n", surface,
		    b->width, b->height);
	}
}

/* --- the display's memory (osfmk/gsi/gsi_boot.h's struct gsi_display, a layer of SurfaceFlinger's) --------------------- */

static AHardwareBuffer *scan_buffer;
static uint32_t scan_px, scan_rows;     /* its rows' pixels, as made, and its rows */
static unsigned scan_frames, scan_refused;

#define FORMAT_BGRA_8888        5u      /* (HAL_PIXEL_FORMAT_BGRA_8888: the window server's frames as they are) */

/* the buffer asked for, made and sent: its rows' pixels and its rows, then the buffer; or a height of 0 for none */
static void
scan_make(const struct sfshow_scan *ask)
{
	struct sfshow_scan back = { .word = SFSHOW_SCAN };
	AHardwareBuffer_Desc d = {
		.width = ask->width, .height = ask->height, .layers = 1, .format = FORMAT_BGRA_8888,
		.usage = AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
		    AHARDWAREBUFFER_USAGE_CPU_READ_RARELY | AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY,
	};
	int r = scan_buffer == NULL ? AHardwareBuffer_allocate(&d, &scan_buffer) : 0;

	if (r != 0 || scan_buffer == NULL) {
		fprintf(stderr, "darwin-sfshow: the display's memory, a %ux%u BGRA buffer: %s\n", ask->width, ask->height,
		    strerror(r < 0 ? -r : EINVAL));
		scan_buffer = NULL;
		(void)send(SFSHOW_FD, &back, sizeof(back), MSG_NOSIGNAL);
		return;
	}
	AHardwareBuffer_describe(scan_buffer, &d);
	scan_px = d.stride;
	scan_rows = d.height;
	back.width = scan_px;
	back.height = scan_rows;
	if (send(SFSHOW_FD, &back, sizeof(back), MSG_NOSIGNAL) != (ssize_t)sizeof(back) ||
	    (r = AHardwareBuffer_sendHandleToUnixSocket(scan_buffer, SFSHOW_FD)) != 0) {
		say("the display's memory to the launcher", r < 0 ? -r : errno);
		return;
	}
	fprintf(stderr, "darwin-sfshow: the display's memory: a buffer of %u rows of %u pixels (asked %ux%u), BGRA\n",
	    scan_rows, scan_px, ask->width, ask->height);
}

static pthread_mutex_t scan_mu = PTHREAD_MUTEX_INITIALIZER;
static int scan_pipe = -1;
static unsigned scan_in_flight;
static uint32_t scan_owed;

/*
 * Pipelined display-memory presents (setprop debug.darwin.scan_pipe 1): reply immediately for the first frame so the
 * window server does not stall waiting 11-16 ms on SurfaceFlinger's present fence before queueing the next frame. With
 * one frame ahead in SurfaceFlinger, the fence of frame N still gates releasing frame N's surface (shownReading) after
 * frame N+1 replaces it. Off by default until measured.
 */
static int
scan_pipe_on(void)
{
	int v = __atomic_load_n(&scan_pipe, __ATOMIC_ACQUIRE);

	if (v < 0) {
		char prop[PROP_VALUE_MAX] = "";

		v = __system_property_get("debug.darwin.scan_pipe", prop) > 0 && prop[0] == '1';
		__atomic_store_n(&scan_pipe, v, __ATOMIC_RELEASE);
		if (v) {
			fprintf(stderr, "darwin-sfshow: display memory pipelined (debug.darwin.scan_pipe=1)\n");
		}
	}
	return v;
}

/*
 * (SurfaceFlinger's thread) a frame of the display's memory on the panel: said to the launcher once its present fence
 * has signalled -- the kernel then lets the window server draw again into the surface shown before it, which until
 * then SurfaceFlinger's composition may still read. Said as soon as the frame was handed over, elements of redwood's
 * lock screen flickered while it stood still; not since. From the transaction to the fence 15-16 ms on redwood, 21 at
 * the most (120 Hz).
 */
static void
shown_complete(void *context, ASurfaceTransactionStats *stats)
{
	const uint32_t word = (uint32_t)(uintptr_t)context;
	const int fence = ASurfaceTransactionStats_getPresentFenceFd(stats);

	if (fence >= 0) {
		struct pollfd p = { .fd = fence, .events = POLLIN };

		(void)poll(&p, 1, 100);
		close(fence);
	}
	if (__atomic_load_n(&scan_pipe, __ATOMIC_ACQUIRE) <= 0) {
		(void)tell(word);
		return;
	}
	pthread_mutex_lock(&scan_mu);
	scan_in_flight -= scan_in_flight != 0;
	const uint32_t m = scan_owed;
	scan_owed = 0;
	pthread_mutex_unlock(&scan_mu);
	if (m != 0) {
		(void)tell(m);
	}
}

/* a frame of the display's memory shown as a part of its buffer, in the GPU's layer (the layer's width x height) */
static void
scan_show(ANativeWindow *win, const struct sfshow_scan *f, int32_t width, int32_t height)
{
	const uint32_t x0 = f->stride != 0 ? f->offset % f->stride / 4 : 0, y0 = f->stride != 0 ? f->offset / f->stride : 0;

	if (scan_buffer == NULL || f->stride != scan_px * 4 || f->offset % 4 != 0 || f->width == 0 || f->height == 0 ||
	    x0 + f->width > scan_px || y0 + f->height > scan_rows) {
		const uint32_t no = f->word | SFSHOW_SCAN_REFUSED;

		if (scan_refused++ < 4) {
			fprintf(stderr, "darwin-sfshow: a %ux%u frame at %u, %u bytes a row, is not on the display's memory's rows "
			    "(%u pixels): not shown\n", f->width, f->height, f->offset, f->stride, scan_px);
		}
		(void)tell(no);
		return;
	}
	if (gpu_layer == NULL) {
		gpu_layer = ASurfaceControl_createFromWindow(win, "darwin-gpu");
		if (gpu_layer == NULL) {
			const uint32_t no = f->word | SFSHOW_SCAN_REFUSED;

			say("no layer for the display's memory (ASurfaceControl_createFromWindow)", 0);
			(void)tell(no);
			return;
		}
	}
	ASurfaceTransaction *t = ASurfaceTransaction_create();
	const ARect src = { (int32_t)x0, (int32_t)y0, (int32_t)(x0 + f->width), (int32_t)(y0 + f->height) };
	const ARect dst = { 0, 0, width, height };

	/* (drawn and waited for by the kernel before it is said: no fence) */
	ASurfaceTransaction_setBuffer(t, gpu_layer, scan_buffer, -1);
	ASurfaceTransaction_setGeometry(t, gpu_layer, &src, &dst, ANATIVEWINDOW_TRANSFORM_IDENTITY);
	if (!gpu_visible) {
		ASurfaceTransaction_setZOrder(t, gpu_layer, 1);
		ASurfaceTransaction_setBufferTransparency(t, gpu_layer, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
		ASurfaceTransaction_setVisibility(t, gpu_layer, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
		full_rate(t, gpu_layer, panel_hz);
		keep_each(t, gpu_layer);
		gpu_visible = 1;
	}
	ASurfaceTransaction_setOnComplete(t, (void *)(uintptr_t)f->word, shown_complete);
	int now = 0;
	uint32_t drop = 0;
	if (scan_pipe_on()) {
		pthread_mutex_lock(&scan_mu);
		now = scan_in_flight == 0;
		if (!now) {
			drop = scan_owed;
			scan_owed = f->word;
		}
		scan_in_flight++;
		pthread_mutex_unlock(&scan_mu);
	}
	if (drop != 0) {
		(void)tell(drop);
	}
	ASurfaceTransaction_apply(t);
	ASurfaceTransaction_delete(t);
	if (now) {
		(void)tell(f->word);
	}
	if (scan_frames++ == 0) {
		fprintf(stderr, "darwin-sfshow: the first frame of the display's memory (%ux%u at row %u) shown as a part of its "
		    "buffer\n", f->width, f->height, y0);
	}
}

/* (a frame of the launcher's again: the GPU's layer out of the way) */
static void
gpu_hide(void)
{
	if (!gpu_visible || gpu_layer == NULL) {
		return;
	}
	ASurfaceTransaction *t = ASurfaceTransaction_create();
	ASurfaceTransaction_setVisibility(t, gpu_layer, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
	ASurfaceTransaction_apply(t);
	ASurfaceTransaction_delete(t);
	gpu_visible = 0;
}

/*
 * The display's memory composed by SurfaceFlinger's GPU, not handed to the composer (SfShow.gpuComposition()): a buffer
 * of a few frames' rows is taller than a display controller's framebuffer may be -- redwood's composer took the layer
 * (DEVICE) and then could not make it a framebuffer ("CreateFbId failed ... height 11204 ... error 22"), every frame:
 * the panel lit and black
 */
static void
gpu_composition(JNIEnv *env, jclass cls)
{
	const jmethodID m = (*env)->GetStaticMethodID(env, cls, "gpuComposition", "()V");

	if (m == NULL) {
		(*env)->ExceptionClear(env);
		say("no SfShow.gpuComposition()", 0);
		return;
	}
	(*env)->CallStaticVoidMethod(env, cls, m);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
	}
}

/* the display's brightness, 0 to 1000 (0: off), through SfShow.brightness(float) */
static void
brightness(JNIEnv *env, jclass cls, uint32_t permille)
{
	static jmethodID m;

	if (m == NULL) {
		m = (*env)->GetStaticMethodID(env, cls, "brightness", "(F)V");
		if (m == NULL) {
			(*env)->ExceptionClear(env);
			say("no SfShow.brightness(float)", 0);
			return;
		}
	}
	(*env)->CallStaticVoidMethod(env, cls, m, permille == 0 ? -1.0f : (float)(permille > 1000 ? 1000 : permille) / 1000.0f);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
	}
}

JNIEXPORT jint JNICALL
Java_darwin_SfShow_nativeRun(JNIEnv *env, jclass cls, jobject surface, jint width, jint height, jint millihertz)
{
	(void)setpriority(PRIO_PROCESS, 0, -10);
	if (millihertz > 0) {
		pthread_t timing;

		panel_hz = (float)millihertz / 1000.0f;
		if (pthread_create(&timing, NULL, timing_main, (void *)(uintptr_t)millihertz) == 0) {
			(void)pthread_detach(timing);
		}
	}
	ANativeWindow *win = ANativeWindow_fromSurface(env, surface);
	if (win == NULL) {
		struct sfshow_hello h = { .magic = SFSHOW_MAGIC };
		snprintf(h.error, sizeof(h.error), "the layer's Surface is no window (ANativeWindow_fromSurface)");
		send_hello(&h);
		return 1;
	}
	int r = ANativeWindow_setBuffersGeometry(win, width, height, WINDOW_FORMAT_RGBA_8888);
	if (r != 0) {
		struct sfshow_hello h = { .magic = SFSHOW_MAGIC };
		snprintf(h.error, sizeof(h.error), "the layer's buffers %dx%d RGBA: %s", width, height, strerror(-r));
		send_hello(&h);
		return 1;
	}
	struct sfshow_hello h = {
		.magic = SFSHOW_MAGIC, .width = (uint32_t)width, .height = (uint32_t)height, .millihertz = (uint32_t)millihertz,
	};
	if (send_hello(&h) != 0) {
		say("the launcher's socket", errno);
		return 1;
	}

	/* the launcher's buffers */
	struct sfshow_buffers b;
	char cbuf[CMSG_SPACE(sizeof(int))];
	struct iovec iov = { .iov_base = &b, .iov_len = sizeof(b) };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
	const ssize_t n = recvmsg(SFSHOW_FD, &m, MSG_CMSG_CLOEXEC);
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	if (n != (ssize_t)sizeof(b) || c == NULL || c->cmsg_type != SCM_RIGHTS || b.magic != SFSHOW_MAGIC ||
	    b.count == 0 || b.count > SFSHOW_MAX_BUFFERS) {
		say(n == 0 ? "the launcher went before its buffers" : "the launcher's buffers: not as asked", n < 0 ? errno : 0);
		return 1;
	}
	int mfd;
	memcpy(&mfd, CMSG_DATA(c), sizeof(mfd));
	const size_t one = (size_t)b.pitch * b.height, all = one * b.count;
	uint8_t *map = mmap(NULL, all, PROT_READ, MAP_SHARED, mfd, 0);
	close(mfd);
	if (map == MAP_FAILED) {
		say("mapping the launcher's buffers", errno);
		return 1;
	}

	/* (the GPU's buffers, where the launcher gave a socket for them) */
	if (fcntl(SFSHOW_GPU_FD, F_GETFD) >= 0) {
		gpu_fd = SFSHOW_GPU_FD;
		(void)fcntl(gpu_fd, F_SETFD, FD_CLOEXEC);
	}

	/* frames until the launcher is gone (and meanwhile the GPU's buffers, as they come) */
	unsigned frames = 0, failed = 0;
	for (;;) {
		struct pollfd p[2] = { { .fd = SFSHOW_FD, .events = POLLIN }, { .fd = gpu_fd, .events = POLLIN } };
		if (poll(p, gpu_fd >= 0 ? 2 : 1, -1) < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}
		if (gpu_fd >= 0 && (p[1].revents & (POLLIN | POLLHUP)) != 0) {
			(void)gpu_receive(0);
		}
		if ((p[0].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
			continue;
		}
		union {
			uint32_t i;
			struct sfshow_scan scan;
		} in;
		const ssize_t got = recv(SFSHOW_FD, &in, sizeof(in), 0);
		const uint32_t i = in.i;
		if (got <= 0) {
			if (got < 0 && errno == EINTR) {
				continue;
			}
			break;
		}
		if (got == (ssize_t)sizeof(in.scan) && in.scan.word == SFSHOW_SCAN) {
			scan_make(&in.scan);
			if (scan_buffer != NULL) {
				gpu_composition(env, cls);
			}
			continue;
		}
		if (got == (ssize_t)sizeof(in.scan) && (in.scan.word & SFSHOW_SCAN) != 0) {
			scan_show(win, &in.scan, width, height);
			continue;
		}
		if (got == (ssize_t)sizeof(i) && (i & 0xf0000000u) == SFSHOW_BRIGHTNESS) {
			brightness(env, cls, i & 0x0fffffffu);
			continue;
		}
		if (got == (ssize_t)sizeof(i) && (i & SFSHOW_GPU_FRAME) != 0) {
			gpu_show(win, i & ~SFSHOW_GPU_FRAME, width, height);
			continue;
		}
		if (got != (ssize_t)sizeof(i) || i >= b.count) {
			continue;
		}
		r = show(win, map + (size_t)i * one, &b);
		gpu_hide();
		if (r != 0 && failed++ < 4) {
			say("a frame into the layer", -r);
		}
		frames++;
		if (frames == 1 || frames % 1000 == 0) {
			fprintf(stderr, "darwin-sfshow: %u frames into the layer; each %llu us waiting for its buffer, %llu copying, "
			    "%llu posting\n", frames, (unsigned long long)(waited_us / frames),
			    (unsigned long long)(copied_us / frames), (unsigned long long)(posted_us / frames));
		}
		if (tell(i) != 0) {
			break;
		}
	}
	munmap(map, all);
	ANativeWindow_release(win);
	return 0;
}
