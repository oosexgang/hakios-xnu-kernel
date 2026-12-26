/*
 * darwin-camerad: the cameras of the phone Darwin runs on as a process of Linux (gsi), through Android
 * (osfmk/gsi/gsi_camera.h).
 *
 * darwin-launcher starts it before the kernel, with its end of their socket on GSI_CAMERA_CAMERAD_FD and the pictures'
 * memfd on GSI_CAMERA_MEM_FD, and it says at once that it runs (GSI_CAMERA_HELLO). Then it asks Android's camera server
 * -- through the camera NDK, so the vendor's camera HAL under it whatever its version -- what cameras there are, and
 * tells the kernel
 * (GSI_CAMERA_CAMERAS): those that can make ordinary pictures (BACKWARD_COMPATIBLE), the first facing back as Darwin's
 * back camera and the first facing the user as its front one, and which of them are mounted the other way round from an
 * iPhone's (an iPhone's back sensor is turned as Android's SENSOR_ORIENTATION 90 says, its front one as 270).
 *
 * A camera is opened when the kernel asks for its frames (GSI_CAMERA_START: Darwin's capture device reads
 * /dev/darwin-camera) and closed when it asks for none (GSI_CAMERA_STOP) or for the other. It runs with the preview
 * template -- Android's own auto exposure, white balance and continuous focus -- at the largest 4:3 size of YUV_420_888
 * no wider than 1920
 * (else the largest no wider), into an AImageReader; each picture goes, as NV12, into the next of the memfd's places,
 * written seqlock-wise, with the exposure and sensitivity the camera said it was taken with, and is announced
 * (GSI_CAMERA_FRAME). Darwin crops, scales and turns it (userland/components/camera/src/camera_isp.c, format 2).
 *
 * A camera Android takes away (an error, another client) is said (GSI_CAMERA_FAILED) and closed; the next
 * GSI_CAMERA_START opens it again. When darwin-launcher's end of the socket goes, the camera is closed and it ends.
 *
 * Closing is done the slow way, and not too soon. Darwin's capture daemon starts the back camera and stops it again at
 * once while it warms up, and a camera closed in the first fraction of a second -- its first requests in flight --
 * never drained in the vendor's HAL: the camera server's disconnect waited, and its watchdog ended it a minute later,
 * the HAL's provider with it. So a camera runs at least MIN_RUN_MS; a stop waits STOP_LATER_MS for the same camera to
 * be asked for again (it is then kept); and a close stops the repeating request and waits for the session to say it is
 * idle (onReady) before the session and the device are closed.
 *
 *   darwin-camerad                     (darwin-launcher's)
 *   darwin-camerad -l                  (by hand, as root: the cameras, and the size each would be taken at)
 *   darwin-camerad -t [N [SECONDS]]    (camera N (0) run for SECONDS (5): its frames counted, the last kept in
 *                                       /data/local/tmp/darwin-camera.nv12)
 */
#include <camera/NdkCameraCaptureSession.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCaptureRequest.h>
#include <dlfcn.h>
#include <errno.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include "gsi_camera.h"

#define say(...)                fprintf(stderr, "darwin-camerad: " __VA_ARGS__)

#define WIDEST                  1920
#define MIN_RUN_MS              1000
#define STOP_LATER_MS           2000
#define IDLE_WAIT_MS            1500

static int sock = GSI_CAMERA_CAMERAD_FD;
static void surfaceflinger_stand_in(void);
static uint8_t *mem;                    /* the memfd's places (or, by hand, one place of our own) */
static ACameraManager *manager;

static struct cam {
	char            id[32];
	int             facing;         /* ACAMERA_LENS_FACING_* */
	int             orientation;
	int32_t         width, height;
} cams[GSI_CAMERA_CAMERAS_MOST];
static int ncams, back = GSI_CAMERA_NONE, front = GSI_CAMERA_NONE;
static uint32_t upside_down;

/* --- what there is ----------------------------------------------------------------------------------------------- */

static bool
has_cap(const ACameraMetadata *meta, uint8_t cap)
{
	ACameraMetadata_const_entry e;

	if (ACameraMetadata_getConstEntry(meta, ACAMERA_REQUEST_AVAILABLE_CAPABILITIES, &e) != ACAMERA_OK) {
		return false;
	}
	for (uint32_t i = 0; i < e.count; i++) {
		if (e.data.u8[i] == cap) {
			return true;
		}
	}
	return false;
}

/* the size it is taken at: the largest 4:3 of YUV_420_888 no wider than WIDEST, else the largest no wider */
static bool
pick_size(const ACameraMetadata *meta, int32_t *w, int32_t *h)
{
	ACameraMetadata_const_entry e;
	int64_t best43 = 0, best = 0;
	int32_t w43 = 0, h43 = 0, wa = 0, ha = 0;

	if (ACameraMetadata_getConstEntry(meta, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &e) != ACAMERA_OK) {
		return false;
	}
	for (uint32_t i = 0; i + 3 < e.count; i += 4) {
		const int32_t format = e.data.i32[i], cw = e.data.i32[i + 1], ch = e.data.i32[i + 2];
		const int32_t input = e.data.i32[i + 3];
		const int64_t area = (int64_t)cw * ch;

		if (format != AIMAGE_FORMAT_YUV_420_888 || input != 0 || cw > WIDEST || (cw & 1) || (ch & 1) ||
		    GSI_CAMERA_SLOT_HEAD + (uint64_t)cw * ch * 3 / 2 > GSI_CAMERA_SLOT_BYTES) {
			continue;
		}
		if ((int64_t)cw * 3 == (int64_t)ch * 4 && area > best43) {
			best43 = area, w43 = cw, h43 = ch;
		}
		if (area > best) {
			best = area, wa = cw, ha = ch;
		}
	}
	*w = best43 ? w43 : wa;
	*h = best43 ? h43 : ha;
	return *w > 0;
}

/*
 * (what the camera server answered, said when it is not what it answered the time before -- the list is asked for again
 * every second while there is no camera: how many it lists, or why it gave none, and why a camera listed was passed
 * over, so that a phone's log tells an empty list from cameras the server would not describe)
 */
static int listed_said = -1;                    /* the number of cameras listed last said; -1 none yet */
static camera_status_t list_failure_said;       /* the camera list's error last said; ACAMERA_OK none */

static void
list_cameras(void)
{
	ACameraIdList *ids = NULL;
	camera_status_t r;
	bool telling;

	if ((r = ACameraManager_getCameraIdList(manager, &ids)) != ACAMERA_OK) {
		if (r != list_failure_said) {
			say("the camera list: %d\n", r);
			list_failure_said = r;
		}
		return;
	}
	list_failure_said = ACAMERA_OK;
	telling = ids->numCameras != listed_said;
	if (telling) {
		say("the camera server lists %d cameras\n", ids->numCameras);
		listed_said = ids->numCameras;
	}
	for (int i = 0; i < ids->numCameras && ncams < GSI_CAMERA_CAMERAS_MOST; i++) {
		ACameraMetadata *meta = NULL;
		ACameraMetadata_const_entry e;
		struct cam *c = &cams[ncams];

		if ((r = ACameraManager_getCameraCharacteristics(manager, ids->cameraIds[i], &meta)) != ACAMERA_OK) {
			if (telling) {
				say("camera %s: no characteristics (%d): passed over\n", ids->cameraIds[i], r);
			}
			continue;
		}
		snprintf(c->id, sizeof(c->id), "%s", ids->cameraIds[i]);
		c->facing = ACameraMetadata_getConstEntry(meta, ACAMERA_LENS_FACING, &e) == ACAMERA_OK ? e.data.u8[0] : -1;
		c->orientation = ACameraMetadata_getConstEntry(meta, ACAMERA_SENSOR_ORIENTATION, &e) == ACAMERA_OK ?
		    e.data.i32[0] : 0;
		const bool ordinary = has_cap(meta, ACAMERA_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE);
		const bool sized = pick_size(meta, &c->width, &c->height);
		ACameraMetadata_free(meta);
		say("camera %s: facing %s, turned %d, %s%dx%d\n", c->id, c->facing == ACAMERA_LENS_FACING_BACK ? "back" :
		    c->facing == ACAMERA_LENS_FACING_FRONT ? "front" : "elsewhere", c->orientation,
		    ordinary ? "" : "not for ordinary pictures, ", c->width, c->height);
		if (!ordinary || !sized) {
			continue;
		}
		if (c->facing == ACAMERA_LENS_FACING_BACK && back == GSI_CAMERA_NONE) {
			back = ncams;
			upside_down |= c->orientation == 270 ? 1u << ncams : 0;
		} else if (c->facing == ACAMERA_LENS_FACING_FRONT && front == GSI_CAMERA_NONE) {
			front = ncams;
			upside_down |= c->orientation == 90 ? 1u << ncams : 0;
		}
		ncams++;
	}
	ACameraManager_deleteCameraIdList(ids);
	if (back == GSI_CAMERA_NONE && ncams > 0) {
		back = 0;               /* (a phone with only a front camera, or only external ones: that is Darwin's back one) */
	}
}

/*
 * (no camera of Android's: the state of each of init's services whose name speaks of a camera -- the camera server, the
 * vendor's provider, what the provider waits for -- so that a phone's log says which of them did not come up)
 */
static void
said_service(void *cookie, const char *name, const char *value, uint32_t serial)
{
	(void)serial;
	if (strncmp(name, "init.svc.", 9) == 0 && strcasestr(name + 9, "camera") != NULL) {
		say("  %s: %s\n", name + 9, value);
		(*(int *)cookie)++;
	}
}

static void
read_service(const prop_info *pi, void *cookie)
{
	__system_property_read_callback(pi, said_service, cookie);
}

static void
say_camera_services(void)
{
	int n = 0;

	say("no camera of Android's; init's services of the cameras:\n");
	__system_property_foreach(read_service, &n);
	if (n == 0) {
		say("  none\n");
	}
}

/* --- one camera running ------------------------------------------------------------------------------------------ */

static ACameraDevice *device;
static AImageReader *reader;
static ANativeWindow *window;
static ACaptureSessionOutputContainer *outputs;
static ACaptureSessionOutput *output;
static ACameraOutputTarget *target;
static ACaptureRequest *request;
static ACameraCaptureSession *session;
static int running = -1;
static _Atomic int lost;                        /* Android's error for the camera, or 0 */
static _Atomic uint64_t frames, exposure_ns, frame_ns;
/* (the places' sequence numbers: one count for the process's life, not the camera's -- the kernel gives only a picture
 * newer than the last it gave, and with a count begun again at each camera's start it gave none after a camera was
 * changed: the preview stayed black after the first switch) */
static _Atomic uint64_t sequence;
static _Atomic uint32_t iso;
static unsigned place;
static bool by_hand;
static _Atomic bool session_idle;
static uint64_t started_ms, stop_at_ms;          /* when the running camera started; when a stop asked for takes place */

static uint64_t
now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static void
session_ready(void *context, ACameraCaptureSession *s)
{
	(void)context;
	(void)s;
	atomic_store(&session_idle, true);
}

static void
dev_disconnected(void *context, ACameraDevice *d)
{
	(void)context;
	(void)d;
	atomic_store(&lost, -1);
}

static void
dev_error(void *context, ACameraDevice *d, int error)
{
	(void)context;
	(void)d;
	atomic_store(&lost, error ? error : -2);
}

static void
session_nothing(void *context, ACameraCaptureSession *s)
{
	(void)context;
	(void)s;
}

static void
captured(void *context, ACameraCaptureSession *s, ACaptureRequest *r, const ACameraMetadata *result)
{
	ACameraMetadata_const_entry e;

	(void)context;
	(void)s;
	(void)r;
	if (ACameraMetadata_getConstEntry(result, ACAMERA_SENSOR_EXPOSURE_TIME, &e) == ACAMERA_OK && e.count) {
		atomic_store(&exposure_ns, (uint64_t)e.data.i64[0]);
	}
	if (ACameraMetadata_getConstEntry(result, ACAMERA_SENSOR_SENSITIVITY, &e) == ACAMERA_OK && e.count) {
		atomic_store(&iso, (uint32_t)e.data.i32[0]);
	}
	if (ACameraMetadata_getConstEntry(result, ACAMERA_SENSOR_FRAME_DURATION, &e) == ACAMERA_OK && e.count) {
		atomic_store(&frame_ns, (uint64_t)e.data.i64[0]);
	}
}

/* a picture, as NV12, into the next place, and said */
static void
image(void *context, AImageReader *r)
{
	AImage *img = NULL;
	(void)context;

	if (AImageReader_acquireLatestImage(r, &img) != AMEDIA_OK || img == NULL) {
		return;
	}
	int32_t w = 0, h = 0, ys = 0, us = 0, vs = 0, ups = 0, vps = 0;
	uint8_t *y = NULL, *u = NULL, *v = NULL;
	int len;
	AImage_getWidth(img, &w);
	AImage_getHeight(img, &h);
	AImage_getPlaneData(img, 0, &y, &len);
	AImage_getPlaneData(img, 1, &u, &len);
	AImage_getPlaneData(img, 2, &v, &len);
	AImage_getPlaneRowStride(img, 0, &ys);
	AImage_getPlaneRowStride(img, 1, &us);
	AImage_getPlaneRowStride(img, 2, &vs);
	AImage_getPlanePixelStride(img, 1, &ups);
	AImage_getPlanePixelStride(img, 2, &vps);
	if (y == NULL || u == NULL || v == NULL || w <= 0 || h <= 0 ||
	    GSI_CAMERA_SLOT_HEAD + (uint64_t)w * h * 3 / 2 > GSI_CAMERA_SLOT_BYTES) {
		AImage_delete(img);
		return;
	}
	const uint64_t seq = atomic_fetch_add(&sequence, 1) + 1;

	atomic_fetch_add(&frames, 1);
	const unsigned p = by_hand ? 0 : place++ % GSI_CAMERA_SLOTS;
	uint8_t *at = mem + (uint64_t)p * GSI_CAMERA_SLOT_BYTES;
	struct gsi_camera_slot *slot = (struct gsi_camera_slot *)at;
	uint8_t *dy = at + GSI_CAMERA_SLOT_HEAD, *duv = dy + (size_t)w * h;

	slot->seq_begin = seq;
	atomic_thread_fence(memory_order_release);
	for (int32_t row = 0; row < h; row++) {
		memcpy(dy + (size_t)row * w, y + (size_t)row * ys, (size_t)w);
	}
	for (int32_t row = 0; row < h / 2; row++) {
		uint8_t *d = duv + (size_t)row * w;
		const uint8_t *cb = u + (size_t)row * us, *cr = v + (size_t)row * vs;

		if (ups == 2 && vps == 2 && cr == cb + 1) {
			memcpy(d, cb, (size_t)w);               /* (it is NV12 already) */
		} else {
			for (int32_t x = 0; x < w / 2; x++) {
				d[2 * x] = cb[x * ups];
				d[2 * x + 1] = cr[x * vps];
			}
		}
	}
	slot->camera = (uint32_t)running;
	slot->width = (uint32_t)w;
	slot->height = (uint32_t)h;
	slot->stride = (uint32_t)w;
	slot->exposure_ns = atomic_load(&exposure_ns);
	slot->iso = atomic_load(&iso);
	slot->frame_ns = (uint32_t)atomic_load(&frame_ns);
	atomic_thread_fence(memory_order_release);
	slot->seq_end = seq;
	AImage_delete(img);
	if (!by_hand) {
		struct gsi_camera_msg m = { .magic = GSI_CAMERA_MAGIC, .op = GSI_CAMERA_FRAME, .a = { p, (uint32_t)seq, 0, 0 } };

		(void)send(sock, &m, sizeof(m), MSG_DONTWAIT | MSG_NOSIGNAL);
	}
}

static void
camera_stop(const char *why)
{
	if (running < 0) {
		return;
	}
	stop_at_ms = 0;
	if (session != NULL) {
		const uint64_t age = now_ms() - started_ms;
		bool idle;

		if (age < MIN_RUN_MS && !atomic_load(&lost)) {
			usleep((useconds_t)(MIN_RUN_MS - age) * 1000);
		}
		atomic_store(&session_idle, false);
		ACameraCaptureSession_stopRepeating(session);
		for (int i = 0; i < IDLE_WAIT_MS / 10 && !(idle = atomic_load(&session_idle)) && !atomic_load(&lost); i++) {
			usleep(10000);
		}
		if (!atomic_load(&session_idle)) {
			say("camera %s: its session did not go idle in %d ms: closed anyway\n", cams[running].id, IDLE_WAIT_MS);
		}
		ACameraCaptureSession_close(session);
	}
	if (device != NULL) {
		ACameraDevice_close(device);
	}
	if (request != NULL) {
		ACaptureRequest_free(request);
	}
	if (target != NULL) {
		ACameraOutputTarget_free(target);
	}
	if (outputs != NULL) {
		ACaptureSessionOutputContainer_free(outputs);
	}
	if (output != NULL) {
		ACaptureSessionOutput_free(output);
	}
	if (reader != NULL) {
		AImageReader_delete(reader);
	}
	say("camera %s stopped (%s): %llu frames\n", cams[running].id, why, (unsigned long long)atomic_load(&frames));
	session = NULL, device = NULL, request = NULL, target = NULL, outputs = NULL, output = NULL, reader = NULL;
	window = NULL;
	running = -1;
}

static camera_status_t
camera_start(int n)
{
	static ACameraDevice_StateCallbacks dev_cb = { .onDisconnected = dev_disconnected, .onError = dev_error };
	static ACameraCaptureSession_stateCallbacks ses_cb = {
		.onClosed = session_nothing, .onReady = session_ready, .onActive = session_nothing };
	static ACameraCaptureSession_captureCallbacks cap_cb = { .onCaptureCompleted = captured };
	static AImageReader_ImageListener listener = { .onImageAvailable = image };
	const struct cam *c = &cams[n];
	camera_status_t r;
	media_status_t m;

	camera_stop("another asked for");
	surfaceflinger_stand_in();
	atomic_store(&lost, 0);
	atomic_store(&frames, 0);
	running = n;
	started_ms = now_ms();
	if ((r = ACameraManager_openCamera(manager, c->id, &dev_cb, &device)) != ACAMERA_OK) {
		say("camera %s: open: %d\n", c->id, r);
		device = NULL;
		camera_stop("not opened");
		return r;
	}
	if ((m = AImageReader_new(c->width, c->height, AIMAGE_FORMAT_YUV_420_888, 4, &reader)) != AMEDIA_OK ||
	    AImageReader_setImageListener(reader, &listener) != AMEDIA_OK ||
	    AImageReader_getWindow(reader, &window) != AMEDIA_OK) {
		say("camera %s: an image reader of %dx%d: %d\n", c->id, c->width, c->height, m);
		camera_stop("no image reader");
		return ACAMERA_ERROR_UNKNOWN;
	}
	if ((r = ACaptureSessionOutputContainer_create(&outputs)) != ACAMERA_OK ||
	    (r = ACaptureSessionOutput_create(window, &output)) != ACAMERA_OK ||
	    (r = ACaptureSessionOutputContainer_add(outputs, output)) != ACAMERA_OK ||
	    (r = ACameraOutputTarget_create(window, &target)) != ACAMERA_OK ||
	    (r = ACameraDevice_createCaptureRequest(device, TEMPLATE_PREVIEW, &request)) != ACAMERA_OK ||
	    (r = ACaptureRequest_addTarget(request, target)) != ACAMERA_OK ||
	    (r = ACameraDevice_createCaptureSession(device, outputs, &ses_cb, &session)) != ACAMERA_OK ||
	    (r = ACameraCaptureSession_setRepeatingRequest(session, &cap_cb, 1, &request, NULL)) != ACAMERA_OK) {
		say("camera %s: its session: %d\n", c->id, r);
		camera_stop("no session");
		return r;
	}
	say("camera %s runs: %dx%d\n", c->id, c->width, c->height);
	return ACAMERA_OK;
}

/* --- by hand ----------------------------------------------------------------------------------------------------- */

static int
test(int n, int seconds)
{
	if (n < 0 || n >= ncams) {
		say("no camera %d (%d of use)\n", n, ncams);
		return 1;
	}
	if ((mem = malloc(GSI_CAMERA_SLOT_BYTES)) == NULL) {
		return 1;
	}
	by_hand = true;
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	if (camera_start(n) != ACAMERA_OK) {
		return 1;
	}
	uint64_t first = 0;
	for (int i = 0; i < seconds * 10 && !atomic_load(&lost); i++) {
		usleep(100000);
		if (first == 0 && atomic_load(&frames) > 0) {
			clock_gettime(CLOCK_MONOTONIC, &t1);
			first = (uint64_t)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000);
		}
	}
	const uint64_t got = atomic_load(&frames);
	const int err = atomic_load(&lost);
	camera_stop("the test's end");
	const struct gsi_camera_slot *slot = (const struct gsi_camera_slot *)mem;
	say("%llu frames in %d s (the first %llu ms after the open), %s; the last %ux%u, exposure %.2f ms, ISO %u, frame "
	    "%.1f ms\n", (unsigned long long)got, seconds, (unsigned long long)first, err ? "the camera was lost" : "none lost",
	    slot->width, slot->height, slot->exposure_ns / 1e6, slot->iso, slot->frame_ns / 1e6);
	if (got > 0) {
		FILE *f = fopen("/data/local/tmp/darwin-camera.nv12", "wb");

		if (f != NULL) {
			fwrite(mem + GSI_CAMERA_SLOT_HEAD, 1, (size_t)slot->width * slot->height * 3 / 2, f);
			fclose(f);
			say("the last frame: /data/local/tmp/darwin-camera.nv12 (%ux%u NV12)\n", slot->width, slot->height);
		}
	}
	return got > 0 && !err ? 0 : 1;
}

/*
 * Binder threads of its own: the camera server calls back into the client (the device's state, each capture's result,
 * and through the image reader's queue each picture), and with no thread to take those calls none of them arrived --
 * the session ran and not one frame came (an app has the pool from its runtime; a native process must start it)
 */
static void *binder_ndk;

static void
binder_threads(void)
{
	void *lib = binder_ndk = dlopen("libbinder_ndk.so", RTLD_NOW);
	bool (*max)(uint32_t) = lib != NULL ? (bool (*)(uint32_t))dlsym(lib, "ABinderProcess_setThreadPoolMaxThreadCount") : NULL;
	void (*start)(void) = lib != NULL ? (void (*)(void))dlsym(lib, "ABinderProcess_startThreadPool") : NULL;

	if (max == NULL || start == NULL) {
		say("no binder threads (libbinder_ndk: %s): the camera's frames will not come\n", lib == NULL ? dlerror() : "?");
		return;
	}
	max(4);
	start();
}

/*
 * SurfaceFlinger, where it does not run (a phone whose panel darwin-launcher drives through DRM): every output stream
 * the camera server makes has a DisplayEventReceiver (Camera3OutputStream's member, for pacing a preview by the
 * display's vsync), whose making waits for "SurfaceFlingerAIDL" for ever -- the session's first stream never came. A
 * stand-in answers it: no display event connection (createDisplayEventConnection, the second method of
 * ISurfaceComposer.aidl, gives a null
 * one: the stream runs unpaced, as with no display), every other call nothing. Registered by this process, and only at
 * a camera's first start, not by darwin-standin at boot: on a phone without DRM darwin-launcher starts the real
 * SurfaceFlinger for its layer, and that name must be free for it then.
 */
typedef struct AIBinder AIBinder;
typedef struct AParcel AParcel;
#define SF_CREATE_DISPLAY_EVENT_CONNECTION      2u      /* (FIRST_CALL_TRANSACTION + 1) */
static int32_t (*sf_write_i32)(AParcel *, int32_t);
static int32_t (*sf_write_binder)(AParcel *, AIBinder *);

static void *
sf_created(void *args)
{
	return args;
}

static void
sf_destroyed(void *data)
{
	(void)data;
}

static int32_t
sf_transact(AIBinder *b, uint32_t code, const AParcel *in, AParcel *out)
{
	(void)b;
	(void)in;
	sf_write_i32(out, 0);   /* (no exception) */
	return code == SF_CREATE_DISPLAY_EVENT_CONNECTION ? sf_write_binder(out, NULL) : sf_write_i32(out, 0);
}

static void
surfaceflinger_stand_in(void)
{
	static bool done;
	void *lib = binder_ndk;

	if (done || lib == NULL) {
		return;
	}
	done = true;
	AIBinder *(*check)(const char *) = (AIBinder *(*)(const char *))dlsym(lib, "AServiceManager_checkService");
	void (*decref)(AIBinder *) = (void (*)(AIBinder *))dlsym(lib, "AIBinder_decStrong");
	void *(*define)(const char *, void *(*)(void *), void (*)(void *),
	    int32_t (*)(AIBinder *, uint32_t, const AParcel *, AParcel *)) =
	    (void *(*)(const char *, void *(*)(void *), void (*)(void *), int32_t (*)(AIBinder *, uint32_t, const AParcel *,
	    AParcel *)))dlsym(lib, "AIBinder_Class_define");
	AIBinder *(*make)(const void *, void *) = (AIBinder *(*)(const void *, void *))dlsym(lib, "AIBinder_new");
	int32_t (*add)(AIBinder *, const char *) = (int32_t (*)(AIBinder *, const char *))dlsym(lib, "AServiceManager_addService");
	*(void **)&sf_write_i32 = dlsym(lib, "AParcel_writeInt32");
	*(void **)&sf_write_binder = dlsym(lib, "AParcel_writeStrongBinder");
	if (check == NULL || decref == NULL || define == NULL || make == NULL || add == NULL || sf_write_i32 == NULL ||
	    sf_write_binder == NULL) {
		return;
	}
	AIBinder *there = check("SurfaceFlingerAIDL");
	if (there != NULL) {
		decref(there);
		return;
	}
	void *c = define("android.gui.ISurfaceComposer", sf_created, sf_destroyed, sf_transact);
	AIBinder *b = c != NULL ? make(c, NULL) : NULL;
	const int32_t r = b != NULL ? add(b, "SurfaceFlingerAIDL") : -1;
	say("no SurfaceFlinger: %s\n", r == 0 ? "a stand-in registered, for the camera server's streams" :
	    "and no stand-in could be registered: the camera's streams will wait for one");
}

int
main(int argc, char **argv)
{
	signal(SIGPIPE, SIG_IGN);
	binder_threads();
	const bool listing = argc >= 2 && strcmp(argv[1], "-l") == 0, testing = argc >= 2 && strcmp(argv[1], "-t") == 0;
	if (argc != 1 && !listing && !testing) {
		fprintf(stderr, "usage: darwin-camerad (darwin-launcher's) | darwin-camerad -l | darwin-camerad -t [N [SECONDS]]\n");
		return 2;
	}
	if (!listing && !testing) {
		struct gsi_camera_msg hello = { .magic = GSI_CAMERA_MAGIC, .op = GSI_CAMERA_HELLO, .a = { 1, 0, 0, 0 } };

		mem = mmap(NULL, GSI_CAMERA_MEM_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, GSI_CAMERA_MEM_FD, 0);
		if (mem == MAP_FAILED || send(sock, &hello, sizeof(hello), MSG_NOSIGNAL) != (ssize_t)sizeof(hello)) {
			say("no darwin-launcher (%s)\n", strerror(errno));
			return 1;
		}
	}
	manager = ACameraManager_create();
	list_cameras();
	/*
	 * (none yet: the camera server may be up before the vendor's camera provider is -- it came back after the provider
	 * had died, with no camera at all, and they came a moment later -- so in darwin-launcher's run it is asked again, every second
	 * for two minutes, then every five seconds for as long as there are none (the main loop); the kernel meanwhile
	 * answers Darwin's reads with EAGAIN, which it takes for "not yet")
	 */
	for (int i = 0; ncams == 0 && !listing && !testing && i < 120; i++) {
		sleep(1);
		list_cameras();
	}
	say("%d cameras of use: Darwin's back one %d, its front one %d, upside down 0x%x\n", ncams, back == GSI_CAMERA_NONE ? -1 : back,
	    front == GSI_CAMERA_NONE ? -1 : front, upside_down);
	if (ncams == 0) {
		say_camera_services();
	}
	if (listing) {
		return ncams > 0 ? 0 : 1;
	}
	if (testing) {
		return test(argc > 2 ? atoi(argv[2]) : 0, argc > 3 && atoi(argv[3]) > 0 ? atoi(argv[3]) : 5);
	}
	struct gsi_camera_msg cameras = { .magic = GSI_CAMERA_MAGIC, .op = GSI_CAMERA_CAMERAS,
		.a = { (uint32_t)ncams, (uint32_t)back, (uint32_t)front, upside_down } };
	(void)send(sock, &cameras, sizeof(cameras), MSG_NOSIGNAL);
	for (;;) {
		struct pollfd pfd = { .fd = sock, .events = POLLIN };
		struct gsi_camera_msg m;
		const int ready = poll(&pfd, 1, running >= 0 ? 250 : ncams == 0 ? 5000 : -1);

		if (ncams == 0) {
			list_cameras();
			if (ncams > 0) {
				struct gsi_camera_msg now = { .magic = GSI_CAMERA_MAGIC, .op = GSI_CAMERA_CAMERAS,
					.a = { (uint32_t)ncams, (uint32_t)back, (uint32_t)front, upside_down } };

				say("%d cameras of use now: Darwin's back one %d, its front one %d\n", ncams, back,
				    front == GSI_CAMERA_NONE ? -1 : front);
				(void)send(sock, &now, sizeof(now), MSG_NOSIGNAL);
			}
		}

		if (running >= 0 && stop_at_ms != 0 && now_ms() >= stop_at_ms) {
			camera_stop("Darwin stopped reading");
		}

		if (running >= 0 && atomic_load(&lost)) {
			struct gsi_camera_msg failed = { .magic = GSI_CAMERA_MAGIC, .op = GSI_CAMERA_FAILED,
				.a = { (uint32_t)running, (uint32_t)atomic_load(&lost), 0, 0 } };

			(void)send(sock, &failed, sizeof(failed), MSG_DONTWAIT | MSG_NOSIGNAL);
			camera_stop("Android took it away");
		}
		if (ready <= 0) {
			continue;
		}
		const ssize_t got = recv(sock, &m, sizeof(m), 0);
		if (got <= 0) {
			break;
		}
		if (got != (ssize_t)sizeof(m) || m.magic != GSI_CAMERA_MAGIC) {
			continue;
		}
		if (m.op == GSI_CAMERA_START && (int)m.a[0] == running) {
			stop_at_ms = 0;         /* (asked for again before its stop: kept) */
		} else if (m.op == GSI_CAMERA_START && m.a[0] < (uint32_t)ncams) {
			if (camera_start((int)m.a[0]) != ACAMERA_OK) {
				struct gsi_camera_msg failed = { .magic = GSI_CAMERA_MAGIC, .op = GSI_CAMERA_FAILED, .a = { m.a[0], 0, 0, 0 } };

				(void)send(sock, &failed, sizeof(failed), MSG_DONTWAIT | MSG_NOSIGNAL);
			}
		} else if (m.op == GSI_CAMERA_STOP && running >= 0 && stop_at_ms == 0) {
			stop_at_ms = now_ms() + STOP_LATER_MS;
		}
	}
	camera_stop("darwin-launcher is gone");
	ACameraManager_delete(manager);
	say("darwin-launcher is gone: the end\n");
	return 0;
}
