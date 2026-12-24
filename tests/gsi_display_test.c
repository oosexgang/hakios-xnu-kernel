/*
 * What darwin-launcher puts on the panel (gsi/host/display.c), compiled as it is, over a DRM device and a darwin-sfshow of the test's
 * own. The device does as Linux's: a page flip changes the buffer and leaves the plane's source as it was, setting the mode
 * shows the buffer whole, a commit gives both. After each frame of the kernel's the test looks at the panel.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <sys/system_properties.h>

#include "gsi_boot.h"
#include "say.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static char said[512];

void
say(const char *format, ...)
{
	va_list ap;

	va_start(ap, format);
	vsnprintf(said, sizeof(said), format, ap);
	va_end(ap);
}

/* ---- the DRM device ---- */

#define WIDTH           64
#define HEIGHT          96
#define MEMORY          (256 * 256)
#define CRTC            41
#define PLANE           51

static _Alignas(16) uint8_t dumb[3][WIDTH * 4 * HEIGHT], memory[MEMORY];
static struct { uint32_t handle, offset, width, height, stride; } fbs[64];
static uint32_t nfbs = 1, ndumb;
static struct { uint32_t fb, width, height; } panel;
static bool event;                      /* a flip's, to be read */
static int refuse, refuse_with;         /* so many flips and commits from now on */
static bool no_stretch;                 /* the plane shows nothing smaller than the panel */

static const char *const properties[] = { "FB_ID", "CRTC_ID", "SRC_X", "SRC_Y", "SRC_W", "SRC_H", "CRTC_X", "CRTC_Y", "CRTC_W",
	"CRTC_H" };

static int
refused(int with)
{
	errno = with;
	return -1;
}

static int
fake_ioctl(int fd, unsigned long what, void *of)
{
	(void)fd;
	switch (what) {
	case DRM_IOCTL_MODE_GETRESOURCES: {
		struct drm_mode_card_res *const r = of;

		if (r->crtc_id_ptr != 0) {
			*(uint32_t *)(uintptr_t)r->crtc_id_ptr = CRTC;
			*(uint32_t *)(uintptr_t)r->connector_id_ptr = 31;
		}
		r->count_crtcs = r->count_connectors = 1;
		return 0;
	}
	case DRM_IOCTL_MODE_GETCONNECTOR: {
		struct drm_mode_get_connector *const c = of;

		if (c->modes_ptr != 0) {
			*(struct drm_mode_modeinfo *)(uintptr_t)c->modes_ptr = (struct drm_mode_modeinfo){ .hdisplay = WIDTH,
				.vdisplay = HEIGHT, .vrefresh = 60, .type = DRM_MODE_TYPE_PREFERRED };
			*(uint32_t *)(uintptr_t)c->encoders_ptr = 21;
		}
		c->count_modes = c->count_encoders = c->connection = 1;
		c->connector_type = DRM_MODE_CONNECTOR_DSI;
		c->encoder_id = 21;
		return 0;
	}
	case DRM_IOCTL_MODE_GETENCODER:
		((struct drm_mode_get_encoder *)of)->crtc_id = CRTC;
		return 0;
	case DRM_IOCTL_MODE_CREATE_DUMB: {
		struct drm_mode_create_dumb *const c = of;

		c->handle = ++ndumb;
		c->pitch = WIDTH * 4;
		c->size = sizeof(dumb[0]);
		return 0;
	}
	case DRM_IOCTL_MODE_MAP_DUMB:
		((struct drm_mode_map_dumb *)of)->offset = ((struct drm_mode_map_dumb *)of)->handle;
		return 0;
	case DRM_IOCTL_MODE_ADDFB: {
		struct drm_mode_fb_cmd *const f = of;

		fbs[nfbs].handle = f->handle;
		fbs[nfbs].width = f->width;
		fbs[nfbs].height = f->height;
		fbs[nfbs].stride = f->pitch;
		f->fb_id = nfbs++;
		return 0;
	}
	case DRM_IOCTL_MODE_ADDFB2: {
		struct drm_mode_fb_cmd2 *const f = of;

		fbs[nfbs].handle = f->handles[0];
		fbs[nfbs].offset = f->offsets[0];
		fbs[nfbs].width = f->width;
		fbs[nfbs].height = f->height;
		fbs[nfbs].stride = f->pitches[0];
		f->fb_id = nfbs++;
		return 0;
	}
	case DRM_IOCTL_PRIME_FD_TO_HANDLE:
		((struct drm_prime_handle *)of)->handle = 9;
		return 0;
	case DRM_IOCTL_MODE_GETPLANERESOURCES:
		*(uint32_t *)(uintptr_t)((struct drm_mode_get_plane_res *)of)->plane_id_ptr = PLANE;
		((struct drm_mode_get_plane_res *)of)->count_planes = 1;
		return 0;
	case DRM_IOCTL_MODE_GETPLANE:
		((struct drm_mode_get_plane *)of)->crtc_id = CRTC;
		((struct drm_mode_get_plane *)of)->fb_id = panel.fb;
		return 0;
	case DRM_IOCTL_MODE_OBJ_GETPROPERTIES: {
		struct drm_mode_obj_get_properties *const p = of;

		for (uint32_t i = 0; p->props_ptr != 0 && i < 10; i++) {
			((uint32_t *)(uintptr_t)p->props_ptr)[i] = 100 + i;
		}
		p->count_props = 10;
		return 0;
	}
	case DRM_IOCTL_MODE_GETPROPERTY: {
		struct drm_mode_get_property *const p = of;

		strcpy(p->name, properties[p->prop_id - 100]);
		return 0;
	}
	case DRM_IOCTL_MODE_SETCRTC:
		panel.fb = ((struct drm_mode_crtc *)of)->fb_id;
		panel.width = fbs[panel.fb].width;
		panel.height = fbs[panel.fb].height;
		return 0;
	case DRM_IOCTL_MODE_PAGE_FLIP:
		if (refuse > 0) {
			refuse--;
			return refused(refuse_with);
		}
		panel.fb = ((struct drm_mode_crtc_page_flip *)of)->fb_id;
		event = true;
		return 0;
	case DRM_IOCTL_MODE_ATOMIC: {
		const struct drm_mode_atomic *const a = of;
		const uint64_t *const v = (const uint64_t *)(uintptr_t)a->prop_values_ptr;

		if (a->flags & DRM_MODE_ATOMIC_TEST_ONLY) {
			return 0;
		}
		if (no_stretch && v[4] >> 16 != WIDTH) {
			return refused(ERANGE);
		}
		if (refuse > 0) {
			refuse--;
			return refused(refuse_with);
		}
		panel.fb = (uint32_t)v[0];
		panel.width = (uint32_t)(v[4] >> 16);
		panel.height = (uint32_t)(v[5] >> 16);
		event = true;
		return 0;
	}
	default:                        /* (the others: taken) */
		return 0;
	}
}

/* ION's two, whose structs are display.c's own */
static int ion_query(void *of);

static int
any_ioctl(int fd, unsigned long what, void *of)
{
	return (what & 0xff00) == ('I' << 8) ? ion_query(of) : fake_ioctl(fd, what, of);
}

static void *
fake_mmap(size_t size, off_t offset)
{
	return size == MEMORY ? memory : dumb[offset];
}

/* ---- darwin-sfshow ---- */

static bool sf;
static uint32_t answers[16], late[16];
static unsigned nanswers, nlate, waits;
static bool withhold;                   /* its answers come late, after two waits */
static uint32_t sf_shows;               /* the last word it was sent */

static ssize_t
fake_send(const void *of, size_t size)
{
	memcpy(&sf_shows, of, sizeof(sf_shows));
	if (withhold) {
		late[nlate++] = sf_shows;
	} else {
		answers[nanswers++] = sf_shows;
	}
	waits = 0;
	return (ssize_t)size;
}

static int
fake_poll(struct pollfd *p, int ms)
{
	(void)ms;
	p->revents = POLLIN;
	if (!sf) {
		return event;
	}
	if (nanswers == 0 && ++waits > 2) {
		memcpy(answers, late, sizeof(late));
		nanswers = nlate;
		nlate = 0;
	}
	return nanswers != 0;
}

static ssize_t
fake_recv(void *to, size_t size)
{
	(void)size;
	memcpy(to, &answers[0], sizeof(answers[0]));
	memmove(&answers[0], &answers[1], --nanswers * sizeof(answers[0]));
	return sizeof(answers[0]);
}

static ssize_t
fake_read(int fd, void *to, size_t size)
{
	const struct drm_event e = { DRM_EVENT_FLIP_COMPLETE, sizeof(e) };

	(void)fd, (void)size;
	event = false;
	memcpy(to, &e, sizeof(e));
	return sizeof(e);
}

/* ---- the rest of Linux and Android: nothing holds the panel, no backlight ---- */

int
__system_property_get(const char *name, char *value)
{
	(void)name;
	value[0] = 0;
	return 0;
}

int
__system_property_set(const char *name, const char *value)
{
	(void)name, (void)value;
	return 0;
}

int
__system_property_foreach(void (*each)(const prop_info *pi, void *cookie), void *cookie)
{
	(void)each, (void)cookie;
	return 0;
}

void
__system_property_read_callback(const prop_info *pi, void (*callback)(void *cookie, const char *name, const char *value,
    uint32_t serial), void *cookie)
{
	(void)pi, (void)callback, (void)cookie;
}

int
__system_property_wait(const prop_info *pi, uint32_t old, uint32_t *serial, const struct timespec *within)
{
	(void)pi, (void)old, (void)serial, (void)within;
	return 0;
}

static long next_frame(void);

static long
fake_syscall(long n, ...)
{
	return n == 98 ? next_frame() : -1;             /* (SYS_futex) */
}

#ifndef __linux__
#undef SOCK_SEQPACKET
#define SOCK_SEQPACKET          SOCK_DGRAM
#define SOCK_CLOEXEC            0
#define MSG_CMSG_CLOEXEC        0
#undef SYS_futex
#undef SYS_memfd_create
#define SYS_futex               98
#define SYS_memfd_create        279
#define MFD_CLOEXEC             1
#define setresgid(r, e, s)      setregid(r, e)
#define setresuid(r, e, s)      setreuid(r, e)
#endif
#define syscall(n, ...)         fake_syscall(n, __VA_ARGS__)
#define open(path, flags)       ((void)(path), open("/dev/null", O_RDWR))
#define opendir(path)           ((void)(path), (DIR *)NULL)
#define ioctl(fd, what, of)     any_ioctl(fd, what, (void *)(uintptr_t)(of))
#define mmap(at, size, prot, flags, fd, offset) fake_mmap(size, offset)
#define munmap(at, size)        ((void)(at), 0)
#define poll(p, n, ms)          fake_poll(p, ms)
#define recv(fd, to, size, flags) fake_recv(to, size)
#define send(fd, of, size, flags) fake_send(of, size)
#define read(fd, to, size)      fake_read(fd, to, size)
#include "../gsi/host/display.c"

static int
ion_query(void *of)
{
	struct ion_heap_query *const q = of;

	if (q->cnt == 32 && q->heaps != 0) {
		struct ion_heap_data *const h = (struct ion_heap_data *)(uintptr_t)q->heaps;

		strcpy(h[0].name, "system");
		h[0].heap_id = 25;
		q->cnt = 1;
	} else {
		((struct ion_allocation_data *)of)->fd = (uint32_t)dup(0);
	}
	return 0;
}

/* ---- the kernel, and the test ---- */

static struct gsi_display ctl;
static struct display d;
static uint32_t framebuffer[WIDTH * HEIGHT];
static jmp_buf done;

struct step {
	bool scan;                      /* a frame of the display's memory, not the framebuffer's */
	int refuse, with;               /* how the device takes it */
	int shows;                      /* the step whose frame is on the panel after it */
};
static const struct step *steps;
static int nsteps, step, failed_before;

#define SCAN_W          48              /* the window server's frames, smaller than the panel */
#define SCAN_H          72
#define SCAN_STRIDE     256
#define COLOUR(n)       (0xff000000u | (uint32_t)((n) + 1) * 0x050301u)

/* what the panel shows is the frame of step n, all of it and nothing else */
static void
look(int n)
{
	const uint8_t *const from = fbs[panel.fb].handle == 9 ? memory + fbs[panel.fb].offset : dumb[fbs[panel.fb].handle];
	unsigned wrong = 0;

	for (uint32_t y = 0; y < panel.height; y++) {
		for (uint32_t x = 0; x < panel.width; x++) {
			wrong += ((const uint32_t *)(const void *)(from + y * (size_t)fbs[panel.fb].stride))[x] != COLOUR(n);
		}
	}
	CHECK(wrong == 0, "step %d: %u pixels are not step %d's", step, wrong, n);
	CHECK(panel.width == fbs[panel.fb].width && panel.height == fbs[panel.fb].height,
	    "step %d: %ux%u of a %ux%u buffer stretched over the panel", step, panel.width, panel.height, fbs[panel.fb].width,
	    fbs[panel.fb].height);
}

static long
next_frame(void)
{
	if (step >= 0) {
		CHECK(ctl.taken == ctl.seq, "step %d: not taken", step);
		if (sf) {
			CHECK(!d.sf_gone, "step %d: the layer is given up: %s", step, said);
		} else {
			look(steps[step].shows);
		}
	}
	if (++step == nsteps || failures != failed_before) {
		longjmp(done, 1);
	}
	const struct step *const s = &steps[step];

	if (s->scan) {
		const uint32_t offset = (uint32_t)(step % 3) * SCAN_STRIDE * SCAN_H;

		for (uint32_t i = 0; i < SCAN_H * SCAN_STRIDE / 4; i++) {
			((uint32_t *)(void *)(memory + offset))[i] = COLOUR(step);
		}
		ctl.scan_offset = offset;
		ctl.scan_width = SCAN_W;
		ctl.scan_height = SCAN_H;
		ctl.scan_stride = SCAN_STRIDE;
	} else {
		for (uint32_t i = 0; i < WIDTH * HEIGHT; i++) {
			framebuffer[i] = COLOUR(step);
		}
		ctl.scan_stride = 0;
	}
	refuse = sf ? 0 : s->refuse;
	refuse_with = s->with;
	withhold = sf && s->refuse != 0;
	ctl.seq++;
	return 0;
}

static void
run(const struct step *of, int n)
{
	steps = of;
	nsteps = n;
	step = -1;
	failed_before = failures;
	ctl = (struct gsi_display){ .width = WIDTH, .height = HEIGHT, .stride = WIDTH * 4 };
	d.ctl = &ctl;
	d.pixels = (const uint8_t *)framebuffer;
	if (setjmp(done) == 0) {
		display_main(&d);
	}
}

static void
opens(void)
{
	memset(&d, 0, sizeof(d));
	nfbs = 1;
	ndumb = 0;
	event = false;
	refuse = 0;
	no_stretch = false;
	CHECK(drm_open(&d, "/dev/dri/card0") == 0 && d.width == WIDTH && d.height == HEIGHT && d.nbuf == 2, "%s", said);
	CHECK(display_memory(&d, MEMORY) >= 0 && d.plane == PLANE, "%s", said);
}

int
main(void)
{
	static const struct step usual[] = { { false, 0, 0, 0 }, { false, 0, 0, 1 }, { true, 0, 0, 2 }, { true, 0, 0, 3 },
		{ false, 0, 0, 4 }, { false, 0, 0, 5 }, { true, 0, 0, 6 }, { true, 1, EBUSY, 7 }, { false, 1, EBUSY, 8 } };
	/* a frame not taken for a moment: the one before stays as it was, and the next is whole */
	static const struct step busy[] = { { true, 0, 0, 0 }, { false, 2, EBUSY, 0 }, { false, 0, 0, 2 }, { true, 0, 0, 3 },
		{ false, 1, EACCES, 3 }, { false, 1, EPERM, 3 }, { false, 0, 0, 6 }, { false, 0, 0, 7 } };
	/* flips that never work: the buffer drawn into is the one shown */
	static const struct step never[] = { { false, 0, 0, 0 }, { true, 0, 0, 1 }, { false, 1, EINVAL, 2 }, { false, 0, 0, 3 } };
	static const struct step stretched[] = { { false, 0, 0, 0 }, { true, 0, 0, 1 }, { false, 0, 0, 2 } };
	/* (darwin-sfshow's answers held back where `refuse` is not 0) */
	static const struct step layer[] = { { false, 0, 0, 0 }, { true, 0, 0, 1 }, { false, 0, 0, 2 }, { true, 1, 0, 3 },
		{ false, 1, 0, 4 }, { false, 1, 0, 5 }, { false, 0, 0, 6 }, { true, 0, 0, 7 }, { false, 0, 0, 8 } };

	opens();
	run(usual, sizeof(usual) / sizeof(usual[0]));
	opens();
	run(busy, sizeof(busy) / sizeof(busy[0]));
	opens();
	run(never, sizeof(never) / sizeof(never[0]));
	opens();
	no_stretch = true;
	run(stretched, sizeof(stretched) / sizeof(stretched[0]));
	CHECK(ctl.scan_refused == 1, "the kernel is not told that the plane does not stretch");

	sf = true;
	memset(&d, 0, sizeof(d));
	d.sf = 1;
	d.sf_scan = 1;
	d.width = WIDTH;
	d.height = HEIGHT;
	d.pitch = WIDTH * 4;
	d.maps[0] = dumb[0];
	d.maps[1] = dumb[1];
	d.map = dumb[0];
	d.nbuf = 2;
	run(layer, sizeof(layer) / sizeof(layer[0]));
	CHECK(ctl.scan_refused == 0 && ctl.shown == sizeof(layer) / sizeof(layer[0]), "%u frames shown", ctl.shown);
	fprintf(stderr, "gsi_display_test: %s\n", failures ? "FAILED" : "ok");
	return failures != 0;
}
