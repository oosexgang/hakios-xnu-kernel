/*
 * Darwin GSI: the display, as Android's recovery has one (minui's DRM backend): the first connected connector of
 * the DRM device and its preferred mode, on a CRTC its encoder can drive, showing a buffer of the device's own (a
 * "dumb" one). The kernel draws into its framebuffer -- memory of the memory file past the machine's, a phone's boot
 * framebuffer to it -- and says when a frame is done (struct gsi_display in gsi_boot.h); a thread of the launcher's
 * then copies it into the buffer the panel shows. Nothing else may hold the device: SurfaceFlinger, the boot animation
 * and the vendor's composer (whose names have "composer" or "hwc" in them) are stopped first, through init (ctl.stop),
 * and the backlight is turned on if it is off. One that init starts again later (a vendor's service asking
 * servicemanager for the composer starts the composer) is stopped again, and what it did to the panel undone: the mode
 * is set again.
 *
 * A frame is shown as minui shows one: drawn into a buffer the panel does not show, then a page flip to it, waited for.
 * The flip is a commit: without one a command-mode panel is sent nothing, and MediaTek's driver, idle a moment after
 * the last, shows the frame it had (DIRTYFB, which would tell it, is not had there, nor on Qualcomm's). Where flips fail,
 * the buffer shown is drawn into, as a panel in video mode shows it.
 *
 * Where there is no DRM device, the picture goes the way Android's own does: a layer of SurfaceFlinger's above all
 * others (darwin-sfshow, gsi/daemons/sfshow: app_process's, as the graphics user), which the vendor's composer puts on the
 * panel -- the one way that is the same on every phone, whatever drives its panel. SurfaceFlinger and the composer keep
 * running then (only the boot animation is stopped); the launcher draws each frame into one of two buffers of memory it
 * shares with darwin-sfshow, which copies it into the layer's. Only where that cannot be (no SurfaceFlinger) is the
 * fbdev framebuffer driven itself, as a phone without DRM's recovery does -- not an Exynos's DECON's: its composer
 * gives it windows of its own buffers, which it fetches until told otherwise, and once the composer has gone (and freed
 * them) a frame of fbdev's has the System MMU fault and the phone panic.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/system_properties.h>
#include <ctype.h>
#include <dirent.h>
#include <time.h>
#include <unistd.h>
#include <poll.h>
#include <grp.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <linux/fb.h>

#include "gsi_boot.h"
#include "display.h"
#include "say.h"
#include "../daemons/sfshow/sfshow.h"

#define CONNECTED       1       /* drm_mode_get_connector.connection */

static int
drm_ioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do {
		r = ioctl(fd, req, arg);
	} while (r == -1 && (errno == EINTR || errno == EAGAIN));
	return r;
}

/* a connector, its modes and its encoders, read whole (the counts first, then the arrays) */
static int
get_connector(int fd, uint32_t id, struct drm_mode_get_connector *c, struct drm_mode_modeinfo **modes, uint32_t **encoders)
{
	for (int tries = 0; tries < 4; tries++) {
		memset(c, 0, sizeof(*c));
		c->connector_id = id;
		if (drm_ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, c) != 0) {
			return -1;
		}
		uint32_t nm = c->count_modes, ne = c->count_encoders;
		*modes = calloc(nm ? nm : 1, sizeof(**modes));
		*encoders = calloc(ne ? ne : 1, sizeof(**encoders));
		memset(c, 0, sizeof(*c));
		c->connector_id = id;
		c->count_modes = nm;
		c->modes_ptr = (uint64_t)(uintptr_t)*modes;
		c->count_encoders = ne;
		c->encoders_ptr = (uint64_t)(uintptr_t)*encoders;
		if (drm_ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, c) != 0) {
			free(*modes);
			free(*encoders);
			return -1;
		}
		if (c->count_modes <= nm && c->count_encoders <= ne) {
			return 0;
		}
		/* (it changed between the two: again) */
		free(*modes);
		free(*encoders);
	}
	return -1;
}

/* --- what holds the panel on Android ------------------------------------------------------------ */

struct holders {
	char name[8][96];       /* (a service's name: longer than PROP_NAME_MAX, as property names may be now) */
	int count;
};

static int
holds_panel(const char *svc)
{
	const char *hwc = strstr(svc, "hwc");

	/* ("hwc" a word of its own: not hwcrypto's) */
	return strstr(svc, "composer") != NULL || (hwc != NULL && !isalpha((unsigned char)hwc[3])) ||
	       strcmp(svc, "surfaceflinger") == 0 || strcmp(svc, "bootanim") == 0;
}

static void
holder_seen(void *cookie, const char *name, const char *value, uint32_t serial)
{
	struct holders *h = cookie;
	(void)serial;

	if (strncmp(name, "init.svc.", 9) == 0 && strcmp(value, "running") == 0 && holds_panel(name + 9) && h->count < 8) {
		snprintf(h->name[h->count++], sizeof(h->name[0]), "%s", name + 9);
	}
}

static void
holder_each(const prop_info *pi, void *cookie)
{
	__system_property_read_callback(pi, holder_seen, cookie);
}

/* the services that draw on the panel, stopped (and waited for, at most 5 s each); how many there were */
static int
release_panel(int quiet)
{
	struct holders h = { .count = 0 };

	__system_property_foreach(holder_each, &h);
	for (int i = 0; i < h.count; i++) {
		char prop[128], state[PROP_VALUE_MAX] = "";

		if (!quiet) {
			say("darwin-launcher: display: stopping %s, which has the panel\n", h.name[i]);
		}
		__system_property_set("ctl.stop", h.name[i]);
		snprintf(prop, sizeof(prop), "init.svc.%s", h.name[i]);
		for (int t = 0; t < 100; t++) {
			__system_property_get(prop, state);
			if (strcmp(state, "running") != 0 && strcmp(state, "stopping") != 0) {
				break;
			}
			usleep(50000);
		}
	}
	return h.count;
}

static uint32_t
read_u32(const char *path)
{
	char buf[32] = "";
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0) {
		return 0;
	}
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	return n > 0 ? (uint32_t)strtoul(buf, NULL, 10) : 0;
}

static void
write_u32(const char *path, uint32_t v)
{
	char buf[16];
	int fd = open(path, O_WRONLY | O_CLOEXEC);

	if (fd >= 0) {
		int n = snprintf(buf, sizeof(buf), "%u", v);
		(void)!write(fd, buf, (size_t)n);
		close(fd);
	}
}

/* every backlight on (not blanked), at half its brightness if it was off: Android's lights HAL is not there to */
static void
backlight_on(int quiet)
{
	static const char *const classes[] = { "/sys/class/backlight", "/sys/class/leds" };

	for (unsigned c = 0; c < 2; c++) {
		DIR *dir = opendir(classes[c]);
		struct dirent *de;

		if (dir == NULL) {
			continue;
		}
		while ((de = readdir(dir)) != NULL) {
			char path[256];

			if (de->d_name[0] == '.' || (c == 1 && strstr(de->d_name, "backlight") == NULL)) {
				continue;
			}
			snprintf(path, sizeof(path), "%s/%s/max_brightness", classes[c], de->d_name);
			const uint32_t max = read_u32(path);
			snprintf(path, sizeof(path), "%s/%s/bl_power", classes[c], de->d_name);
			write_u32(path, 0);
			snprintf(path, sizeof(path), "%s/%s/brightness", classes[c], de->d_name);
			const uint32_t now = read_u32(path);
			if (now == 0 && max != 0) {
				write_u32(path, max / 2 ? max / 2 : 1);
			}
			if (!quiet) {
				say("darwin-launcher: display: backlight %s: %u of %u\n", de->d_name, read_u32(path), max);
			}
		}
		closedir(dir);
	}
}

static pthread_mutex_t flip_lock = PTHREAD_MUTEX_INITIALIZER;

/* the panel's mode, showing the buffer d->fb: 0, or the error */
static int
set_mode(struct display *d)
{
	struct drm_mode_crtc set = {
		.set_connectors_ptr = (uint64_t)(uintptr_t)&d->conn, .count_connectors = 1, .crtc_id = d->crtc,
		.fb_id = d->fb, .mode_valid = 1, .mode = d->mode,
	};

	if (drm_ioctl(d->fd, DRM_IOCTL_MODE_SETCRTC, &set) != 0) {
		return errno;
	}
	d->scan_on = 0;         /* (the plane shows the buffer, whole, again) */
	return 0;
}

/* a descriptor out of the way of those the kernel is given by number (gsi_boot.h GSI_FD_*: the launcher puts the
 * machine's memory and log there after the panel is opened, over whatever was): -1 if none */
static int
out_of_the_way(int fd)
{
	if (fd < 0) {
		return -1;
	}
	const int to = fcntl(fd, F_DUPFD_CLOEXEC, 64);
	close(fd);
	return to;
}

/* a buffer of the panel's size (d->fbs[i]), black: 0, or -1 (said why) */
static int
make_buffer(struct display *d, int i)
{
	struct drm_mode_create_dumb cd = { .width = d->width, .height = d->height, .bpp = 32 };

	if (drm_ioctl(d->fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd) != 0) {
		say("darwin-launcher: display: a %ux%u buffer: %s\n", d->width, d->height, strerror(errno));
		return -1;
	}
	d->handles[i] = cd.handle;
	d->pitch = cd.pitch;
	d->size = cd.size;
	struct drm_mode_map_dumb md = { .handle = cd.handle };
	if (drm_ioctl(d->fd, DRM_IOCTL_MODE_MAP_DUMB, &md) != 0) {
		say("darwin-launcher: display: mapping a buffer: %s\n", strerror(errno));
		return -1;
	}
	void *m = mmap(NULL, d->size, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd, (off_t)md.offset);
	if (m == MAP_FAILED) {
		say("darwin-launcher: display: mapping a buffer: %s\n", strerror(errno));
		return -1;
	}
	d->maps[i] = m;
	memset(m, 0, d->size);
	struct drm_mode_fb_cmd fb = {
		.width = d->width, .height = d->height, .pitch = d->pitch, .bpp = 32, .depth = 24, .handle = cd.handle,
	};
	if (drm_ioctl(d->fd, DRM_IOCTL_MODE_ADDFB, &fb) != 0) {
		say("darwin-launcher: display: a buffer as a framebuffer: %s\n", strerror(errno));
		return -1;
	}
	d->fbs[i] = fb.fb_id;
	return 0;
}

static int
drm_open(struct display *d, const char *path)
{
	struct drm_mode_card_res res;
	uint32_t *crtcs = NULL, *conns = NULL;

	memset(d, 0, sizeof(*d));
	(void)release_panel(0);
	for (int tries = 0;; tries++) {
		d->fd = out_of_the_way(open(path, O_RDWR | O_CLOEXEC));
		if (d->fd < 0) {
			say("darwin-launcher: display: %s: %s\n", path, strerror(errno));
			d->fd = -1;
			return -1;
		}
		if (drm_ioctl(d->fd, DRM_IOCTL_SET_MASTER, NULL) == 0) {
			break;
		}
		const int err = errno;
		close(d->fd);
		d->fd = -1;
		if (err == ENOTTY) {
			return -1;      /* (not a DRM device) */
		}
		/* (a holder that was starting a moment ago, or one whose master goes with its last descriptor) */
		if (tries == 10) {
			say("darwin-launcher: display: %s: not its master (%s): something else holds the panel\n", path,
			    strerror(err));
			return -1;
		}
		(void)release_panel(0);
		usleep(300000);
	}
	memset(&res, 0, sizeof(res));
	if (drm_ioctl(d->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0 || res.count_connectors == 0 || res.count_crtcs == 0) {
		say("darwin-launcher: display: %s: no connectors or CRTCs (%s)\n", path, strerror(errno));
		goto fail;
	}
	uint32_t ncrtc = res.count_crtcs, nconn = res.count_connectors;
	crtcs = calloc(ncrtc, sizeof(*crtcs));
	conns = calloc(nconn, sizeof(*conns));
	memset(&res, 0, sizeof(res));
	res.count_crtcs = ncrtc;
	res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
	res.count_connectors = nconn;
	res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
	if (drm_ioctl(d->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0) {
		say("darwin-launcher: display: %s: resources: %s\n", path, strerror(errno));
		goto fail;
	}
	ncrtc = res.count_crtcs < ncrtc ? res.count_crtcs : ncrtc;
	nconn = res.count_connectors < nconn ? res.count_connectors : nconn;

	/* the first connected connector with a mode (a phone's panel: DSI; a built-in one before an external one) */
	for (int pass = 0; pass < 2 && d->conn == 0; pass++) {
		for (uint32_t i = 0; i < nconn && d->conn == 0; i++) {
			struct drm_mode_get_connector c;
			struct drm_mode_modeinfo *modes;
			uint32_t *encs;

			if (get_connector(d->fd, conns[i], &c, &modes, &encs) != 0) {
				continue;
			}
			const int builtin = c.connector_type == DRM_MODE_CONNECTOR_DSI || c.connector_type == DRM_MODE_CONNECTOR_eDP ||
			    c.connector_type == DRM_MODE_CONNECTOR_LVDS || c.connector_type == DRM_MODE_CONNECTOR_DPI;
			if (c.connection == CONNECTED && c.count_modes != 0 && (builtin || pass == 1)) {
				/* Prefer the highest refresh mode at the connector's native/preferred resolution for 120 Hz DRM scanout. (hacki-oss-distributions) */
				uint32_t m = 0;
				uint16_t pref_w = modes[0].hdisplay, pref_h = modes[0].vdisplay;
				for (uint32_t k = 0; k < c.count_modes; k++) {
					if (modes[k].type & DRM_MODE_TYPE_PREFERRED) {
						m = k;
						pref_w = modes[k].hdisplay;
						pref_h = modes[k].vdisplay;
						break;
					}
				}
				for (uint32_t k = 0; k < c.count_modes; k++) {
					if (modes[k].hdisplay == pref_w && modes[k].vdisplay == pref_h &&
					    modes[k].vrefresh > modes[m].vrefresh) {
						m = k;
					}
				}
				d->mode = modes[m];
				d->conn = c.connector_id;
				d->conn_type = c.connector_type;
				/* its CRTC: the one its encoder drives now, else the first one an encoder of its can */
				struct drm_mode_get_encoder e;
				if (c.encoder_id != 0) {
					memset(&e, 0, sizeof(e));
					e.encoder_id = c.encoder_id;
					if (drm_ioctl(d->fd, DRM_IOCTL_MODE_GETENCODER, &e) == 0) {
						d->crtc = e.crtc_id;
					}
				}
				for (uint32_t k = 0; k < c.count_encoders && d->crtc == 0; k++) {
					memset(&e, 0, sizeof(e));
					e.encoder_id = encs[k];
					if (drm_ioctl(d->fd, DRM_IOCTL_MODE_GETENCODER, &e) != 0) {
						continue;
					}
					for (uint32_t j = 0; j < ncrtc && j < 32; j++) {
						if (e.possible_crtcs & (1u << j)) {
							d->crtc = crtcs[j];
							break;
						}
					}
				}
			}
			free(modes);
			free(encs);
		}
	}
	if (d->conn == 0 || d->crtc == 0) {
		say("darwin-launcher: display: %s: no connected panel with a CRTC\n", path);
		goto fail;
	}
	d->width = d->mode.hdisplay;
	d->height = d->mode.vdisplay;

	/* the panel's buffers: the first shown, black, the second drawn into */
	for (int i = 0; i < 2; i++) {
		if (make_buffer(d, i) != 0) {
			if (i == 0) {
				goto fail;
			}
			break;
		}
		d->nbuf = i + 1;
	}
	d->fb = d->fbs[0];
	d->back = d->nbuf - 1;
	d->map = d->maps[d->back];
	const int err = set_mode(d);
	if (err != 0) {
		say("darwin-launcher: display: setting the mode %ux%u on CRTC %u: %s\n", d->width, d->height, d->crtc, strerror(err));
		goto fail;
	}
	say("darwin-launcher: display: %s: connector %u (type %u), CRTC %u, %ux%u at %u Hz, buffer pitch %u\n", path, d->conn,
	    d->conn_type, d->crtc, d->width, d->height, d->mode.vrefresh, d->pitch);
	backlight_on(0);
	free(crtcs);
	free(conns);
	return 0;

fail:
	free(crtcs);
	free(conns);
	for (int i = 0; i < 2; i++) {
		if (d->maps[i] != NULL) {
			munmap(d->maps[i], d->size);
		}
	}
	close(d->fd);
	memset(d, 0, sizeof(*d));
	d->fd = -1;
	return -1;
}

/*
 * Whether the fbdev framebuffer path is one only the vendor's composer may drive: Samsung's Exynos DECON (exynos-decon,
 * and s3c-fb before it). Its composer gives it windows of the composer's own buffers (its private ioctls), which it
 * goes on fetching from until told otherwise; fbdev's ioctls do not tell it, and once the composer has gone and freed
 * them, the System MMU's fault on the next fetch panics the phone ("Unrecoverable System MMU Fault"). 1 if so, else 0;
 * driver: the driver's name.
 */
static int
fbdev_composer_only(const char *path, char *driver, size_t n)
{
	char link[256], to[256];
	const char *dev = strrchr(path, '/');

	snprintf(driver, n, "?");
	snprintf(link, sizeof(link), "/sys/class/graphics/%s/device/driver", dev != NULL ? dev + 1 : path);
	const ssize_t len = readlink(link, to, sizeof(to) - 1);
	if (len <= 0) {
		return 0;
	}
	to[len] = 0;
	const char *name = strrchr(to, '/');
	snprintf(driver, n, "%s", name != NULL ? name + 1 : to);
	return strstr(driver, "decon") != NULL || strstr(driver, "s3c-fb") != NULL || strstr(driver, "s3c_fb") != NULL;
}

/* a phone without DRM: its fbdev framebuffer, 32 bits a pixel, unblanked, at its first page (what draws on the panel
 * stopped first) */
static int
fbdev_open(struct display *d, const char *path)
{
	struct fb_var_screeninfo var;
	struct fb_fix_screeninfo fix;
	char driver[64];

	memset(d, 0, sizeof(*d));
	d->fd = -1;
	if (fbdev_composer_only(path, driver, sizeof(driver))) {
		say("darwin-launcher: display: %s: fbdev of %s, which only the vendor's composer may drive (its windows fetch from the "
		    "composer's buffers: freed, the System MMU's fault panics the phone) -- not used\n", path, driver);
		return -1;
	}
	(void)release_panel(0);
	d->fd = out_of_the_way(open(path, O_RDWR | O_CLOEXEC));
	if (d->fd < 0) {
		return -1;
	}
	if (ioctl(d->fd, FBIOGET_VSCREENINFO, &var) != 0 || ioctl(d->fd, FBIOGET_FSCREENINFO, &fix) != 0) {
		say("darwin-launcher: display: %s: not a framebuffer (%s)\n", path, strerror(errno));
		goto fail;
	}
	const uint32_t off[4] = { var.red.offset, var.green.offset, var.blue.offset, var.transp.offset };
	const uint32_t len[4] = { var.red.length, var.green.length, var.blue.length, var.transp.length };
	const int way = var.xres != 0 && var.yres != 0 ? fbpixel_of(&d->px, var.bits_per_pixel, off, len) : -1;
	if (way < 0) {
		say("darwin-launcher: display: %s: %ux%u at %u bits a pixel (red %u+%u, green %u+%u, blue %u+%u): not a format shown "
		    "(16, 24 or 32 bits)\n", path, var.xres, var.yres, var.bits_per_pixel, off[0], len[0], off[1], len[1],
		    off[2], len[2]);
		goto fail;
	}
	d->px_way = way;
	d->fbdev = 1;
	d->width = var.xres;
	d->height = var.yres;
	d->pitch = fix.line_length;
	d->size = fix.smem_len;
	d->map = mmap(NULL, d->size, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd, 0);
	if (d->map == MAP_FAILED) {
		d->map = NULL;
		say("darwin-launcher: display: %s: mapping it: %s\n", path, strerror(errno));
		goto fail;
	}
	(void)ioctl(d->fd, FBIOBLANK, FB_BLANK_UNBLANK);
	var.xoffset = 0;
	var.yoffset = 0;
	var.activate = FB_ACTIVATE_NOW | FB_ACTIVATE_FORCE;
	(void)ioctl(d->fd, FBIOPUT_VSCREENINFO, &var);
	_Static_assert(sizeof(d->var) >= sizeof(var), "struct display's var holds a struct fb_var_screeninfo");
	memcpy(d->var, &var, sizeof(var));
	memset(d->map, 0, (size_t)d->pitch * d->height);
	say("darwin-launcher: display: %s: fbdev %ux%u, %u bits a pixel (red %u+%u, green %u+%u, blue %u+%u: %s), %u bytes a row\n",
	    path, d->width, d->height, var.bits_per_pixel, off[0], len[0], off[1], len[1], off[2], len[2],
	    way == FBPIXEL_COPY ? "the kernel's" : way == FBPIXEL_SWAP_RB ? "red and blue swapped" : "a pixel at a time",
	    d->pitch);
	backlight_on(0);
	return 0;

fail:
	if (d->map != NULL) {
		munmap(d->map, d->size);
	}
	close(d->fd);
	memset(d, 0, sizeof(*d));
	d->fd = -1;
	return -1;
}

/* a service of init's in state `want` (running, stopped) within ms: 1, or 0 */
static int
service_wait(const char *name, const char *want, int ms)
{
	char prop[128], state[PROP_VALUE_MAX] = "";

	snprintf(prop, sizeof(prop), "init.svc.%s", name);
	for (int t = 0;; t += 50) {
		__system_property_get(prop, state);
		if (strcmp(state, want) == 0) {
			return 1;
		}
		if (t >= ms) {
			return 0;
		}
		usleep(50000);
	}
}

/* Shared CLOCK_MONOTONIC vsync timestamp -> CNTVCT converter for both SurfaceFlinger Choreographer and DRM vblanks. (hacki-oss-distributions) */
static void
set_vsync_timing(struct gsi_display *ctl, uint64_t vsync_ns, uint32_t period_ns)
{
	struct timespec ts;
	uint64_t now, hz;

	if (ctl == NULL || vsync_ns == 0 || period_ns == 0 || period_ns > 100000000u) {
		return;
	}
	__asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(now) :: "memory");
	__asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(hz));
	clock_gettime(CLOCK_MONOTONIC, &ts);
	const uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
	const int64_t ago = (int64_t)(now_ns - vsync_ns);

	if (ago > 1000000000 || ago < -1000000000) {
		return;
	}
	const int64_t delta_ticks = ago * (int64_t)hz / 1000000000LL;
	ctl->vsync_ticks = (uint32_t)(((uint64_t)period_ns * hz + 500000000ULL) / 1000000000ULL);
	__atomic_store_n(&ctl->vsync_at, (uint64_t)((int64_t)now - delta_ticks), __ATOMIC_RELEASE);
}

/* the panel's timing, for the kernel's vsync: in the counter's ticks (struct gsi_display's vsync_at) */
static void
sf_timing(struct display *d, const struct sfshow_reply *r)
{
	set_vsync_timing(d->ctl, r->vsync_ns, r->period_ns);
}

/* (sf) the next message of darwin-sfshow's within ms: its length, 0 if it has ended, -1 if none came (errno) */
static ssize_t
sf_recv(struct display *d, void *buf, size_t n, int ms)
{
	struct pollfd p = { .fd = d->fd, .events = POLLIN };

	for (;;) {
		const int r = poll(&p, 1, ms);
		if (r < 0 && errno == EINTR) {
			continue;
		}
		if (r == 0) {
			errno = ETIMEDOUT;
			return -1;
		}
		if (r < 0) {
			return -1;
		}
		/* (a word may come with the panel's timing behind it, sfshow.h) */
		struct sfshow_reply told;
		const ssize_t got = n == sizeof(told.word) ? recv(d->fd, &told, sizeof(told), 0) : recv(d->fd, buf, n, 0);
		if (got < 0 && errno == EINTR) {
			continue;
		}
		if (n == sizeof(told.word) && got >= (ssize_t)sizeof(told.word)) {
			memcpy(buf, &told.word, sizeof(told.word));
			if (got == (ssize_t)sizeof(told) && told.magic == SFSHOW_TIMING) {
				sf_timing(d, &told);
			}
			return sizeof(told.word);
		}
		return got;
	}
}

/* (sf) darwin-sfshow ended or not answering: gone, waited for */
static void
sf_end(struct display *d)
{
	if (d->sf_pid > 0) {
		kill(d->sf_pid, SIGKILL);
		(void)waitpid(d->sf_pid, NULL, 0);
		d->sf_pid = 0;
	}
	d->sf_gone = 1;
}

/*
 * A layer of SurfaceFlinger's (darwin-sfshow beside the launcher, started as the graphics user, whose layers
 * SurfaceFlinger puts at the top and lets switch the display on), the size of the display's mode: 0, or -1 (said why).
 * SurfaceFlinger started if it is not running.
 */
static int
sf_open(struct display *d)
{
	char exe[PATH_MAX], dex[PATH_MAX + 32], lib[PATH_MAX + 32];
	char state[PROP_VALUE_MAX] = "";
	int sv[2];

	memset(d, 0, sizeof(*d));
	d->fd = -1;
	const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (n <= 0) {
		return -1;
	}
	exe[n] = 0;
	char *slash = strrchr(exe, '/');
	if (slash != NULL) {
		*slash = 0;
	}
	/* (beside the launcher; the GSI's in /system/framework/ and /system/lib64/, where the linker lets app_process's
	 * class loader load a library) */
	snprintf(dex, sizeof(dex), "%s/darwin-sfshow.dex", exe);
	snprintf(lib, sizeof(lib), "%s/libdarwin-sfshow.so", exe);
	if (access(dex, R_OK) != 0) {
		snprintf(dex, sizeof(dex), "/system/framework/darwin-sfshow.dex");
	}
	if (access(lib, R_OK) != 0) {
		snprintf(lib, sizeof(lib), "/system/lib64/libdarwin-sfshow.so");
	}
	if (access(dex, R_OK) != 0 || access(lib, R_OK) != 0 || access("/system/bin/app_process", X_OK) != 0) {
		say("darwin-launcher: display: no layer of SurfaceFlinger's: darwin-sfshow.dex, libdarwin-sfshow.so (beside darwin-launcher, or in "
		    "/system/framework/ and /system/lib64/) or app_process is not there\n");
		return -1;
	}
	/* (the GSI's SurfaceFlinger is disabled, started only for this: init has said nothing of it yet) */
	__system_property_get("init.svc.surfaceflinger", state);
	if (strcmp(state, "running") != 0) {
		say("darwin-launcher: display: starting SurfaceFlinger (%s)\n", state[0] != 0 ? state : "not started yet");
		__system_property_set("ctl.start", "surfaceflinger");
		if (!service_wait("surfaceflinger", "running", 10000)) {
			say("darwin-launcher: display: no layer of SurfaceFlinger's: init did not start it (has it one?)\n");
			return -1;
		}
	}
	/* (the environment init gives every service, CLASSPATH added: app_process's runtime wants BOOTCLASSPATH and the
	 * like -- made before the fork, as the launcher has threads by now) */
	extern char **environ;
	size_t nenv = 0;
	while (environ[nenv] != NULL) {
		nenv++;
	}
	char **envp = calloc(nenv + 2, sizeof(*envp));
	char *cp = malloc(strlen(dex) + 16);
	if (envp == NULL || cp == NULL) {
		free(envp);
		free(cp);
		return -1;
	}
	snprintf(cp, strlen(dex) + 16, "CLASSPATH=%s", dex);
	size_t k = 0;
	for (size_t i = 0; i < nenv; i++) {
		if (strncmp(environ[i], "CLASSPATH=", 10) != 0) {
			envp[k++] = environ[i];
		}
	}
	envp[k++] = cp;
	envp[k] = NULL;
	char *const argv[] = { "app_process", "/system/bin", "darwin.SfShow", lib, NULL };
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		free(envp);
		free(cp);
		return -1;
	}
	/* (and the one darwin-gpud gives it its buffers on, should the GPU be OpenGL ES: its end for gpud_start()) */
	int gsv[2] = { -1, -1 };
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, gsv) != 0) {
		gsv[0] = gsv[1] = -1;
	}
	const pid_t parent = getpid();
	const pid_t pid = fork();
	if (pid < 0) {
		close(sv[0]);
		close(sv[1]);
		if (gsv[0] >= 0) {
			close(gsv[0]);
			close(gsv[1]);
		}
		free(envp);
		free(cp);
		return -1;
	}
	if (pid == 0) {
		/* (its socket on SFSHOW_FD, the GPU's on SFSHOW_GPU_FD, not closed at exec -- out of the way first, so that
		 * neither lands on the other's place; gone with the launcher) */
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		const int hi = fcntl(sv[1], F_DUPFD, 400), hi_gpu = gsv[1] >= 0 ? fcntl(gsv[1], F_DUPFD, 400) : -1;
		if (hi < 0 || dup2(hi, SFSHOW_FD) != SFSHOW_FD) {
			_exit(127);
		}
		if (hi_gpu >= 0 && dup2(hi_gpu, SFSHOW_GPU_FD) != SFSHOW_GPU_FD) {
			_exit(127);
		}
		const gid_t graphics = 1003;    /* AID_GRAPHICS */
		if (setgroups(1, &graphics) != 0 || setresgid(graphics, graphics, graphics) != 0 ||
		    setresuid(graphics, graphics, graphics) != 0) {
			_exit(126);
		}
		/* (after the user changes: a change of credentials clears it; and the launcher may have gone meanwhile) */
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (getppid() != parent) {
			_exit(125);
		}
		execve("/system/bin/app_process", argv, envp);
		_exit(127);
	}
	free(envp);
	free(cp);
	close(sv[1]);
	d->fd = out_of_the_way(sv[0]);
	d->sf = 1;
	d->sf_pid = pid;
	if (gsv[1] >= 0) {
		close(gsv[1]);
	}
	d->sf_gpu = gsv[0] >= 0 ? out_of_the_way(gsv[0]) : -1;

	/* its word: the layer's size (app_process starts in a second or two; a slow phone's first time, in more) */
	struct sfshow_hello h;
	const ssize_t got = sf_recv(d, &h, sizeof(h), 30000);
	if (got != (ssize_t)sizeof(h) || h.magic != SFSHOW_MAGIC || h.width == 0 || h.height == 0) {
		if (got == (ssize_t)sizeof(h) && h.magic == SFSHOW_MAGIC) {
			h.error[sizeof(h.error) - 1] = 0;
			say("darwin-launcher: display: no layer of SurfaceFlinger's: %s\n", h.error);
		} else if (got == 0) {
			int status = 0;
			(void)waitpid(pid, &status, 0);
			d->sf_pid = 0;
			say("darwin-launcher: display: no layer of SurfaceFlinger's: darwin-sfshow ended without a word (%s %d)\n",
			    WIFEXITED(status) ? "exit" : "signal", WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
		} else {
			say("darwin-launcher: display: no layer of SurfaceFlinger's: darwin-sfshow %s\n",
			    got < 0 ? strerror(errno) : "said what it should not");
		}
		goto fail;
	}
	d->width = h.width;
	d->height = h.height;
	d->mode.vrefresh = (h.millihertz + 500) / 1000;
	d->pitch = h.width * 4;
	d->size = (uint64_t)d->pitch * h.height;
	d->px_way = FBPIXEL_SWAP_RB;    /* (the layer's RGBA) */

	/* the two buffers, given it */
	const int mfd = (int)syscall(SYS_memfd_create, "darwin-sfshow", MFD_CLOEXEC);
	if (mfd < 0 || ftruncate(mfd, (off_t)(2 * d->size)) != 0) {
		say("darwin-launcher: display: the layer's buffers: %s\n", strerror(errno));
		if (mfd >= 0) {
			close(mfd);
		}
		goto fail;
	}
	uint8_t *m = mmap(NULL, 2 * d->size, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	if (m == MAP_FAILED) {
		say("darwin-launcher: display: the layer's buffers: %s\n", strerror(errno));
		close(mfd);
		goto fail;
	}
	d->maps[0] = m;
	d->maps[1] = m + d->size;
	d->nbuf = 2;
	d->back = 0;
	d->map = d->maps[0];
	struct sfshow_buffers b = {
		.magic = SFSHOW_MAGIC, .width = d->width, .height = d->height, .pitch = d->pitch, .count = 2,
	};
	char cbuf[CMSG_SPACE(sizeof(int))];
	memset(cbuf, 0, sizeof(cbuf));
	struct iovec iov = { .iov_base = &b, .iov_len = sizeof(b) };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
	struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &mfd, sizeof(int));
	const ssize_t sent = sendmsg(d->fd, &msg, MSG_NOSIGNAL);
	close(mfd);
	if (sent != (ssize_t)sizeof(b)) {
		say("darwin-launcher: display: the layer's buffers to darwin-sfshow: %s\n", strerror(errno));
		goto fail;
	}
	/* the boot animation, which would draw under the layer for nothing, stopped; the composer and SurfaceFlinger not */
	__system_property_get("init.svc.bootanim", state);
	if (strcmp(state, "running") == 0) {
		__system_property_set("ctl.stop", "bootanim");
	}
	say("darwin-launcher: display: a layer of SurfaceFlinger's, %ux%u at %u.%03u Hz (darwin-sfshow, pid %d)\n", d->width,
	    d->height, h.millihertz / 1000, h.millihertz % 1000, pid);
	/*
	 * (darwin-sfshow has lit the panel through SurfaceFlinger, at the light the kernel's backlight starts with, which
	 * then follows -- one change, not three. Android 9 and before have no brightness of SurfaceFlinger's to set: there
	 * the backlight's sysfs, as with DRM's panel)
	 */
	char sdk[PROP_VALUE_MAX] = "";
	__system_property_get("ro.build.version.sdk", sdk);
	if (atoi(sdk) < 29) {
		backlight_on(0);
	}
	return 0;

fail:
	display_close(d);
	return -1;
}

int
display_memory_sf(struct display *d, uint64_t bytes)
{
	const uint32_t px = ((d->width * 4 + 63) & ~63u) / 4;
	struct sfshow_scan ask = { .word = SFSHOW_SCAN, .width = px, .height = (uint32_t)((bytes + px * 4 - 1) / (px * 4)) };
	struct sfshow_scan back;
	int fd = -1;

	if (!d->sf || d->sf_gone || send(d->fd, &ask, sizeof(ask), MSG_NOSIGNAL) != (ssize_t)sizeof(ask) ||
	    sf_recv(d, &back, sizeof(back), 5000) != (ssize_t)sizeof(back) || back.word != SFSHOW_SCAN || back.height == 0) {
		say("darwin-launcher: display: darwin-sfshow made no buffer for the display's memory: the frames are copied\n");
		return -1;
	}
	/* (the buffer itself: AHardwareBuffer_sendHandleToUnixSocket's message, whose first descriptor is its memory) */
	{
		char data[4096], cbuf[CMSG_SPACE(16 * sizeof(int))];
		struct iovec iov = { .iov_base = data, .iov_len = sizeof(data) };
		struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
		struct pollfd p = { .fd = d->fd, .events = POLLIN };

		if (poll(&p, 1, 5000) == 1 && recvmsg(d->fd, &m, MSG_CMSG_CLOEXEC) > 0) {
			for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c != NULL; c = CMSG_NXTHDR(&m, c)) {
				if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
					continue;
				}
				const int n = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
				for (int i = 0; i < n; i++) {
					int got;

					memcpy(&got, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
					if (fd < 0) {
						fd = got;
					} else {
						close(got);
					}
				}
			}
		}
	}
	const uint64_t size = (uint64_t)back.width * 4 * back.height;
	fd = fd >= 0 ? out_of_the_way(fd) : -1;
	uint8_t *map = fd >= 0 ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
	if (map == MAP_FAILED) {
		say("darwin-launcher: display: darwin-sfshow's buffer for the display's memory not had (%s): the frames are copied\n",
		    fd < 0 ? "no descriptor came" : strerror(errno));
		if (fd >= 0) {
			close(fd);
		}
		return -1;
	}
	memset(map, 0, size);
	d->scan_map = map;
	d->scan_bytes = size;
	d->scan_row = back.width * 4;
	d->sf_scan = 1;
	say("darwin-launcher: display: its memory darwin-sfshow's buffer, %u rows of %u bytes (%llu KB): the GPU's frames shown as parts "
	    "of it, not copied\n", back.height, d->scan_row, (unsigned long long)(size >> 10));
	return fd;
}

/*
 * (sf) A frame of the display's memory: darwin-sfshow shows it as a part of its buffer, and this waits until it says
 * it is shown (as sf_gpu_show()): 0, or -1 where it could not be (not on the buffer's rows: the kernel is told to
 * draw them all again).
 */
static int
sf_scan_show(struct display *d, uint32_t offset, uint32_t width, uint32_t height, uint32_t stride)
{
	if (d->sf_gone) {
		return 0;
	}
	d->scan_n = (d->scan_n + 1) & (SFSHOW_SCAN_REFUSED - 1);
	d->scan_n += d->scan_n == 0;
	const struct sfshow_scan f = { .word = SFSHOW_SCAN | d->scan_n, .width = width, .height = height, .offset = offset,
		.stride = stride };

	if (send(d->fd, &f, sizeof(f), MSG_NOSIGNAL) != (ssize_t)sizeof(f)) {
		say("darwin-launcher: display: darwin-sfshow: %s: nothing is shown any more\n", strerror(errno));
		sf_end(d);
		return 0;
	}
	for (;;) {
		uint32_t back;
		const ssize_t got = sf_recv(d, &back, sizeof(back), 500);

		if (got == (ssize_t)sizeof(back) && back == f.word) {
			break;
		}
		if (got == (ssize_t)sizeof(back) && back == (f.word | SFSHOW_SCAN_REFUSED)) {
			return -1;
		}
		if (got == (ssize_t)sizeof(back) && back < 2) {
			d->sf_out[back] = 0;
			continue;
		}
		if (got == (ssize_t)sizeof(back)) {
			continue;               /* (an earlier frame's, said late) */
		}
		if (got < 0 && errno == ETIMEDOUT) {
			if (d->gpu_late++ < 4) {
				say("darwin-launcher: display: darwin-sfshow has not said a frame of the display's memory shown in 500 ms\n");
			}
			break;
		}
		say("darwin-launcher: display: darwin-sfshow %s: nothing is shown any more\n", got == 0 ? "ended" : strerror(errno));
		sf_end(d);
		return 0;
	}
	if (d->gpu_frames++ == 0) {
		say("darwin-launcher: display: the first frame of the display's memory shown as a part of darwin-sfshow's buffer\n");
	}
	return 0;
}

/* (sf) the buffer drawn into to darwin-sfshow; the other one drawn into next, once it has given that back */
static void
sf_flush(struct display *d)
{
	static int slow_said;
	uint32_t i = (uint32_t)d->back;

	if (d->sf_gone) {
		return;
	}
	if (send(d->fd, &i, sizeof(i), MSG_NOSIGNAL) != (ssize_t)sizeof(i)) {
		say("darwin-launcher: display: darwin-sfshow: %s: nothing is shown any more\n", strerror(errno));
		sf_end(d);
		return;
	}
	d->sf_out[i] = 1;
	d->back = (d->back + 1) % d->nbuf;
	d->map = d->maps[d->back];
	while (d->sf_out[d->back]) {
		uint32_t back;
		const ssize_t got = sf_recv(d, &back, sizeof(back), 2000);
		if (got == (ssize_t)sizeof(back)) {
			/* (or a frame of the GPU's, or of the display's memory, said shown after its wait was given up) */
			if (back < 2) {
				d->sf_out[back] = 0;
			}
			continue;
		}
		if (got < 0 && errno == ETIMEDOUT && !slow_said) {
			/* (SurfaceFlinger's buffers all held a while: the composer busy, or the display off) */
			slow_said = 1;
			say("darwin-launcher: display: darwin-sfshow has not given a buffer back in 2 s\n");
			continue;
		}
		if (got < 0 && errno == ETIMEDOUT) {
			continue;
		}
		say("darwin-launcher: display: darwin-sfshow %s: nothing is shown any more\n", got == 0 ? "ended" : strerror(errno));
		sf_end(d);
		return;
	}
}

int
display_open(struct display *d, const char *path, int ways)
{
	static const char *const fbdevs[] = { "/dev/graphics/fb0", "/dev/fb0" };

	/*
	 * (-F auto: SurfaceFlinger's layer first, and the vendor's composer kept -- the camera's HAL waits for the composer's
	 * services (doc/gsi/gsi-internals.md, "The cameras"), and Arcturus Engine's frames are shown from Android's buffer as fast
	 * as from DRM's plane; DRM only where there is no layer)
	 */
	if ((ways & DISPLAY_SF_FIRST) && (ways & DISPLAY_SF) && sf_open(d) == 0) {
		return 0;
	}
	/* (no DRM device: nothing stopped for it) */
	if ((ways & DISPLAY_DRM) && access(path, F_OK) == 0 && drm_open(d, path) == 0) {
		return 0;
	}
	if ((ways & DISPLAY_SF) && !(ways & DISPLAY_SF_FIRST) && sf_open(d) == 0) {
		return 0;
	}
	for (unsigned i = 0; (ways & DISPLAY_FBDEV) && i < sizeof(fbdevs) / sizeof(fbdevs[0]); i++) {
		if (access(fbdevs[i], F_OK) == 0 && fbdev_open(d, fbdevs[i]) == 0) {
			return 0;
		}
	}
	say("darwin-launcher: display: no panel: %s%s%s\n", (ways & DISPLAY_DRM) ? "no DRM device's, " : "",
	    (ways & DISPLAY_SF) ? "no layer of SurfaceFlinger's, " : "", (ways & DISPLAY_FBDEV) ? "no fbdev's" : "");
	return -1;
}

/* the framebuffer's picture to the panel's buffer, and the panel told (a command-mode panel is sent it then) */
static void
present(struct display *d)
{
	const struct gsi_display *ctl = d->ctl;
	const uint32_t rows = ctl->height < d->height ? ctl->height : d->height;
	const uint32_t cols = ctl->width < d->width ? ctl->width : d->width;

	for (uint32_t y = 0; y < rows; y++) {
		display_row(d, y, 0, (const uint32_t *)(d->pixels + (size_t)y * ctl->stride), cols);
	}
	display_flush(d);
}

void
display_row(struct display *d, uint32_t y, uint32_t x, const uint32_t *from, uint32_t n)
{
	uint8_t *to = d->map + (size_t)y * d->pitch + (size_t)x * display_bytes(d);

	switch (d->px_way) {
	case FBPIXEL_COPY:
		memcpy(to, from, (size_t)n * 4);
		break;
	case FBPIXEL_SWAP_RB:
		for (uint32_t i = 0; i < n; i++) {
			const uint32_t p = from[i];
			((uint32_t *)to)[i] = (p & 0xff00ff00u) | ((p >> 16) & 0xffu) | ((p & 0xffu) << 16);
		}
		break;
	default:
		fbpixel_row(&d->px, to, from, n);
		break;
	}
}

/* the flip asked for done, its event read: 1, or 0 if not within ms */
static int
flip_wait(struct display *d, int ms)
{
	while (d->flip_pending) {
		struct pollfd p = { .fd = d->fd, .events = POLLIN };
		const int r = poll(&p, 1, ms);

		if (r < 0 && errno == EINTR) {
			continue;
		}
		if (r <= 0) {
			return 0;
		}
		uint8_t buf[1024];
		const ssize_t got = read(d->fd, buf, sizeof(buf));
		for (ssize_t at = 0; got > 0 && at + (ssize_t)sizeof(struct drm_event) <= got;) {
			struct drm_event e;

			memcpy(&e, buf + at, sizeof(e));
			if (e.length < sizeof(e)) {
				break;
			}
			if (e.type == DRM_EVENT_FLIP_COMPLETE) {
				d->flip_pending = 0;
				struct gsi_drm_event_vblank {
					struct drm_event base;
					uint64_t user_data;
					uint32_t tv_sec, tv_usec, sequence, crtc_id;
				} vb;
				_Static_assert(sizeof(vb) == 32, "drm_event_vblank ABI size");
				if (!d->sf && d->ctl != NULL && d->mode.vrefresh > 0 &&
				    at + (ssize_t)sizeof(vb) <= got) {
					memcpy(&vb, buf + at, sizeof(vb));
					const uint64_t vns = (uint64_t)vb.tv_sec * 1000000000ULL + (uint64_t)vb.tv_usec * 1000ULL;
					set_vsync_timing(d->ctl, vns, (uint32_t)(1000000000ULL / d->mode.vrefresh));
				}
			}
			at += e.length;
		}
	}
	return 1;
}

/* --- the display's memory (gsi_boot.h's struct gsi_display) ---------------------------------------------------------- */

/* ION's requests (Linux 4.12's on: the heaps asked for, a dma-buf's descriptor given) */
struct ion_allocation_data {
	uint64_t len;
	uint32_t heap_id_mask, flags, fd, unused;
};
struct ion_heap_data {
	char name[32];
	uint32_t type, heap_id, reserved0, reserved1, reserved2;
};
struct ion_heap_query {
	uint32_t cnt, reserved0;
	uint64_t heaps;
	uint32_t reserved1, reserved2;
};
#define ION_IOC_ALLOC           _IOWR('I', 0, struct ion_allocation_data)
#define ION_IOC_HEAP_QUERY      _IOWR('I', 8, struct ion_heap_query)
#define FORMAT_XRGB8888         0x34325258u     /* DRM's 'XR24': the kernel's BGRA, its alpha not looked at */

/* the plane showing fb_id, its source's top left sw x sh pixels stretched over the panel: 0, or the error */
static int
plane_commit(struct display *d, uint32_t fb_id, uint32_t sw, uint32_t sh, uint32_t flags)
{
	uint32_t obj = d->plane, count = 10;
	uint32_t props[10] = { d->p_fb, d->p_crtc, d->p_sx, d->p_sy, d->p_sw, d->p_sh, d->p_cx, d->p_cy, d->p_cw, d->p_ch };
	uint64_t values[10] = { fb_id, d->crtc, 0, 0, (uint64_t)sw << 16, (uint64_t)sh << 16, 0, 0, d->width, d->height };
	struct drm_mode_atomic a = {
		.flags = flags, .count_objs = 1, .objs_ptr = (uint64_t)(uintptr_t)&obj,
		.count_props_ptr = (uint64_t)(uintptr_t)&count, .props_ptr = (uint64_t)(uintptr_t)props,
		.prop_values_ptr = (uint64_t)(uintptr_t)values,
	};
	int r;

	if (d->plane == 0) {
		return ENODEV;
	}
	do {
		r = ioctl(d->fd, DRM_IOCTL_MODE_ATOMIC, &a);
	} while (r == -1 && errno == EINTR);
	return r == 0 ? 0 : errno;
}

/* an object's property by name: its number, 0 if it has none */
static uint32_t
property(struct display *d, uint32_t obj, uint32_t type, const char *name)
{
	struct drm_mode_obj_get_properties p = { .obj_id = obj, .obj_type = type };
	uint32_t found = 0;

	if (drm_ioctl(d->fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &p) != 0 || p.count_props == 0) {
		return 0;
	}
	uint32_t *ids = calloc(p.count_props, sizeof(*ids));
	uint64_t *values = calloc(p.count_props, sizeof(*values));
	p.props_ptr = (uint64_t)(uintptr_t)ids;
	p.prop_values_ptr = (uint64_t)(uintptr_t)values;
	if (ids != NULL && values != NULL && drm_ioctl(d->fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &p) == 0) {
		for (uint32_t i = 0; i < p.count_props && found == 0; i++) {
			struct drm_mode_get_property g = { .prop_id = ids[i] };

			if (drm_ioctl(d->fd, DRM_IOCTL_MODE_GETPROPERTY, &g) == 0 && strcmp(g.name, name) == 0) {
				found = ids[i];
			}
		}
	}
	free(ids);
	free(values);
	return found;
}

/* a framebuffer of the display's memory: width x height at offset, stride bytes a row; 0 if the device makes none */
static uint32_t
scan_fb(struct display *d, uint32_t offset, uint32_t width, uint32_t height, uint32_t stride)
{
	int lru = 0;

	for (int i = 0; i < SCAN_FBS; i++) {
		if (d->scan_fbs[i].fb != 0 && d->scan_fbs[i].offset == offset && d->scan_fbs[i].width == width &&
		    d->scan_fbs[i].height == height && d->scan_fbs[i].stride == stride) {
			d->scan_fbs[i].used = ++d->scan_uses;
			return d->scan_fbs[i].fb;
		}
		if (d->scan_fbs[i].used < d->scan_fbs[lru].used) {
			lru = i;
		}
	}
	if ((uint64_t)offset + (uint64_t)stride * height > d->scan_bytes || stride < width * 4 || width == 0 || height == 0) {
		return 0;
	}
	struct drm_mode_fb_cmd2 f = { .width = width, .height = height, .pixel_format = FORMAT_XRGB8888 };
	f.handles[0] = d->scan_handle;
	f.pitches[0] = stride;
	f.offsets[0] = offset;
	if (drm_ioctl(d->fd, DRM_IOCTL_MODE_ADDFB2, &f) != 0) {
		say("darwin-launcher: display: a %ux%u frame at %u of the display's memory as a framebuffer: %s\n", width, height, offset,
		    strerror(errno));
		return 0;
	}
	if (d->scan_fbs[lru].fb != 0 && !(d->scan_on && d->scan_fbs[lru].offset == d->scan_offset)) {
		uint32_t old = d->scan_fbs[lru].fb;

		(void)drm_ioctl(d->fd, DRM_IOCTL_MODE_RMFB, &old);
	}
	d->scan_fbs[lru].fb = f.fb_id;
	d->scan_fbs[lru].offset = offset;
	d->scan_fbs[lru].width = width;
	d->scan_fbs[lru].height = height;
	d->scan_fbs[lru].stride = stride;
	d->scan_fbs[lru].used = ++d->scan_uses;
	return f.fb_id;
}

int
display_memory(struct display *d, uint64_t bytes)
{
	struct ion_heap_data heaps[32];
	struct ion_heap_query q = { .cnt = 32, .heaps = (uint64_t)(uintptr_t)heaps };
	int ion = -1, fd = -1;
	uint32_t heap = UINT32_MAX;

	if (d->fbdev || d->fd < 0) {
		return -1;
	}
	ion = open("/dev/ion", O_RDWR | O_CLOEXEC);
	if (ion < 0 || drm_ioctl(ion, ION_IOC_HEAP_QUERY, &q) != 0) {
		say("darwin-launcher: display: no memory of its own (/dev/ion: %s): the frames are copied\n", strerror(errno));
		goto fail;
	}
	for (uint32_t i = 0; i < q.cnt && i < 32; i++) {
		if (strcmp(heaps[i].name, "system") == 0) {
			heap = heaps[i].heap_id;
		}
	}
	if (heap == UINT32_MAX) {
		say("darwin-launcher: display: no memory of its own (ION has no system heap): the frames are copied\n");
		goto fail;
	}
	struct ion_allocation_data a = { .len = bytes, .heap_id_mask = 1u << heap, .flags = 0 };
	if (drm_ioctl(ion, ION_IOC_ALLOC, &a) != 0) {
		say("darwin-launcher: display: no memory of its own (%llu KB of ION's: %s): the frames are copied\n",
		    (unsigned long long)(bytes >> 10), strerror(errno));
		goto fail;
	}
	close(ion);
	ion = -1;
	fd = out_of_the_way((int)a.fd);
	d->scan_bytes = bytes;
	d->scan_map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (d->scan_map == MAP_FAILED) {
		d->scan_map = NULL;
		say("darwin-launcher: display: its memory not mapped: %s: the frames are copied\n", strerror(errno));
		goto fail;
	}
	memset(d->scan_map, 0, bytes);
	struct drm_set_client_cap cap = { .capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES, .value = 1 };
	struct drm_prime_handle h = { .fd = fd };
	if (drm_ioctl(d->fd, DRM_IOCTL_SET_CLIENT_CAP, &cap) != 0 ||
	    (cap.capability = DRM_CLIENT_CAP_ATOMIC, drm_ioctl(d->fd, DRM_IOCTL_SET_CLIENT_CAP, &cap)) != 0) {
		say("darwin-launcher: display: no atomic commits (%s): the frames are copied\n", strerror(errno));
		goto fail;
	}
	if (drm_ioctl(d->fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &h) != 0) {
		say("darwin-launcher: display: its memory not taken by the device (PRIME: %s): the frames are copied\n", strerror(errno));
		goto fail;
	}
	d->scan_handle = h.handle;
	/* the plane the CRTC shows the buffer with */
	uint32_t planes[64];
	struct drm_mode_get_plane_res pr = { .plane_id_ptr = (uint64_t)(uintptr_t)planes, .count_planes = 64 };
	if (drm_ioctl(d->fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr) == 0) {
		for (uint32_t i = 0; i < pr.count_planes && i < 64 && d->plane == 0; i++) {
			struct drm_mode_get_plane p = { .plane_id = planes[i] };

			if (drm_ioctl(d->fd, DRM_IOCTL_MODE_GETPLANE, &p) == 0 && p.crtc_id == d->crtc && p.fb_id != 0) {
				d->plane = planes[i];
			}
		}
	}
	if (d->plane != 0) {
		const uint32_t P = DRM_MODE_OBJECT_PLANE;

		d->p_fb = property(d, d->plane, P, "FB_ID");
		d->p_crtc = property(d, d->plane, P, "CRTC_ID");
		d->p_sx = property(d, d->plane, P, "SRC_X");
		d->p_sy = property(d, d->plane, P, "SRC_Y");
		d->p_sw = property(d, d->plane, P, "SRC_W");
		d->p_sh = property(d, d->plane, P, "SRC_H");
		d->p_cx = property(d, d->plane, P, "CRTC_X");
		d->p_cy = property(d, d->plane, P, "CRTC_Y");
		d->p_cw = property(d, d->plane, P, "CRTC_W");
		d->p_ch = property(d, d->plane, P, "CRTC_H");
	}
	if (d->plane == 0 || !d->p_fb || !d->p_crtc || !d->p_sx || !d->p_sy || !d->p_sw || !d->p_sh || !d->p_cx || !d->p_cy ||
	    !d->p_cw || !d->p_ch) {
		say("darwin-launcher: display: no plane of CRTC %u with the properties to show its memory: the frames are copied\n", d->crtc);
		d->plane = 0;
		goto fail;
	}
	/* (the window server's frames are smaller than the panel: a stretch of that kind tried -- three quarters, 256-byte rows) */
	const uint32_t tw = d->width * 3 / 4, th = d->height * 3 / 4, ts = (tw * 4 + 255) & ~255u;
	const uint32_t test = scan_fb(d, 0, tw, th, ts);
	const int err = test != 0 ? plane_commit(d, test, tw, th, DRM_MODE_ATOMIC_TEST_ONLY) : EINVAL;
	if (err != 0) {
		say("darwin-launcher: display: plane %u does not stretch a %ux%u frame to %ux%u (%s): the frames are copied\n", d->plane, tw,
		    th, d->width, d->height, strerror(err));
		d->plane = 0;
		goto fail;
	}
	say("darwin-launcher: display: %llu KB of memory of its own (ION's heap %u), the window server's frames shown from it by plane %u, "
	    "stretched to the panel\n", (unsigned long long)(bytes >> 10), heap, d->plane);
	return fd;

fail:
	if (ion >= 0) {
		close(ion);
	}
	if (fd >= 0) {
		close(fd);
	}
	display_memory_drop(d);
	return -1;
}

void
display_memory_drop(struct display *d)
{
	if (d->sf) {
		/* (darwin-sfshow's buffer: the launcher's mapping of it let go; the buffer stays the layer's, unused) */
		if (d->scan_map != NULL) {
			munmap(d->scan_map, d->scan_bytes);
			d->scan_map = NULL;
		}
		d->scan_bytes = 0;
		d->sf_scan = 0;
		d->scan_row = 0;
		return;
	}
	pthread_mutex_lock(&flip_lock);
	if (d->scan_on) {
		(void)flip_wait(d, 100);
		(void)set_mode(d);
	}
	for (int i = 0; i < SCAN_FBS; i++) {
		if (d->scan_fbs[i].fb != 0) {
			(void)drm_ioctl(d->fd, DRM_IOCTL_MODE_RMFB, &d->scan_fbs[i].fb);
		}
	}
	memset(d->scan_fbs, 0, sizeof(d->scan_fbs));
	if (d->scan_handle != 0) {
		struct drm_gem_close c = { .handle = d->scan_handle };

		(void)drm_ioctl(d->fd, DRM_IOCTL_GEM_CLOSE, &c);
		d->scan_handle = 0;
	}
	if (d->scan_map != NULL) {
		munmap(d->scan_map, d->scan_bytes);
		d->scan_map = NULL;
	}
	d->scan_bytes = 0;
	d->plane = 0;
	pthread_mutex_unlock(&flip_lock);
}

/* the frame of the display's memory stretched into the buffer drawn into, by the processor (the plane would not) */
static void
scan_copy(struct display *d, uint32_t offset, uint32_t width, uint32_t height, uint32_t stride)
{
	if ((uint64_t)offset + (uint64_t)stride * height > d->scan_bytes || width == 0 || height == 0) {
		return;
	}
	for (uint32_t y = 0; y < d->height; y++) {
		const uint32_t *from = (const uint32_t *)(d->scan_map + offset + (size_t)(y * (uint64_t)height / d->height) * stride);
		uint32_t *to = (uint32_t *)(d->map + (size_t)y * d->pitch);

		for (uint32_t x = 0; x < d->width; x++) {
			to[x] = from[x * (uint64_t)width / d->width];
		}
	}
}

/* a frame of the display's memory to the panel, stretched by the plane, waited for: 0, or the error */
static int
scan_show(struct display *d, uint32_t offset, uint32_t width, uint32_t height, uint32_t stride)
{
	const uint32_t fb = scan_fb(d, offset, width, height, stride);
	int err = EINVAL;

	if (fb == 0) {
		return err;
	}
	pthread_mutex_lock(&flip_lock);
	for (int tries = 0;; tries++) {
		(void)flip_wait(d, 100);
		err = plane_commit(d, fb, width, height, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT);
		if (err != EBUSY || tries == 1) {
			break;
		}
	}
	if (err == 0) {
		d->flip_pending = 1;
		const int done = flip_wait(d, 100);
		d->flips_late += !done;
		d->scan_on = 1;         /* (d->fb stays the buffer last shown: the one set_mode() shows again) */
		d->scan_offset = offset;
		d->scan_width = width;
		d->scan_height = height;
		d->scan_stride = stride;
		if (++d->scanned == 1 || d->scanned == 1000) {
			say("darwin-launcher: display: %u frames of the window server's shown from the display's memory (%ux%u, stretched)\n",
			    d->scanned, width, height);
		}
		if (!d->sf && getenv("DARWIN_DRM_STATS") != NULL) {
			static uint64_t win_ns, last_ns, b_8, b_16, b_33, b_over, win_n;
			struct timespec ts;
			clock_gettime(CLOCK_MONOTONIC, &ts);
			const uint64_t cur = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
			if (win_ns == 0) {
				win_ns = last_ns = cur;
			} else {
				const uint64_t dt = cur - last_ns;
				last_ns = cur;
				if (dt < 12000000ULL) b_8++;
				else if (dt < 21000000ULL) b_16++;
				else if (dt < 34000000ULL) b_33++;
				else b_over++;
				win_n++;
				if (cur - win_ns >= 2000000000ULL && win_n >= 10) {
					const double sec = (double)(cur - win_ns) / 1e9;
					say("darwin-launcher: drm-stats: %.1f fps (%llu frames in %.2fs: 8ms %llu%%, 16ms %llu%%, 25-33ms %llu%%, >34ms %llu%%)\n",
					    (double)win_n / sec, (unsigned long long)win_n, sec,
					    (unsigned long long)(b_8 * 100 / win_n), (unsigned long long)(b_16 * 100 / win_n),
					    (unsigned long long)(b_33 * 100 / win_n), (unsigned long long)(b_over * 100 / win_n));
					win_ns = cur;
					b_8 = b_16 = b_33 = b_over = win_n = 0;
				}
			}
		}
	}
	pthread_mutex_unlock(&flip_lock);
	return err;
}

void
display_picture(struct display *d, uint8_t *out)
{
	const struct gsi_display *ctl = d->ctl;

	if (d->scan_on && d->scan_map != NULL &&
	    (uint64_t)d->scan_offset + (uint64_t)d->scan_stride * d->scan_height <= d->scan_bytes && d->scan_width != 0) {
		for (uint32_t y = 0; y < ctl->height; y++) {
			const uint32_t *from = (const uint32_t *)(d->scan_map + d->scan_offset +
			    (size_t)(y * (uint64_t)d->scan_height / ctl->height) * d->scan_stride);
			uint32_t *to = (uint32_t *)(out + (size_t)y * ctl->stride);

			for (uint32_t x = 0; x < ctl->width; x++) {
				to[x] = from[x * (uint64_t)d->scan_width / ctl->width];
			}
		}
		return;
	}
	memcpy(out, d->pixels, (size_t)ctl->stride * ctl->height);
}

/* the buffer drawn into to the panel, by a page flip, waited for: 0, or the error */
static int
flip(struct display *d)
{
	struct drm_mode_crtc_page_flip f = {
		.crtc_id = d->crtc, .fb_id = d->fbs[d->back], .flags = DRM_MODE_PAGE_FLIP_EVENT,
	};
	struct timespec t0, t1;
	int err = 0;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (int tries = 0;; tries++) {
		/* (one not done yet, if the last was late) */
		(void)flip_wait(d, 100);
		/* (after a frame of the display's memory the plane is still stretching what it shows: a page flip would keep
		 * that, the buffer's top left corner stretched over the panel) */
		err = d->scan_on ? plane_commit(d, f.fb_id, d->width, d->height, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT) :
		    drm_ioctl(d->fd, DRM_IOCTL_MODE_PAGE_FLIP, &f) == 0 ? 0 : errno;
		if (err != EBUSY || tries == 1) {
			break;
		}
	}
	if (err != 0) {
		return err;             /* (the plane shows what it did, stretched as it was: scan_on as it was) */
	}
	d->scan_on = 0;
	d->flip_pending = 1;
	d->fb = f.fb_id;
	const int done = flip_wait(d, 100);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	if (d->nbuf == 2) {
		d->back ^= 1;
		d->map = d->maps[d->back];
	}
	d->flipped++;
	d->flips_late += !done;
	if (d->flips == 0 || d->flipped == 100 || d->flipped == 1000 || (!done && d->flips_late == 1)) {
		say("darwin-launcher: display: %u frames shown by page flips (%d buffers), %u not done in 100 ms; the last %s in %ld us\n",
		    d->flipped, d->nbuf, d->flips_late, done ? "done" : "still not done",
		    (long)((t1.tv_sec - t0.tv_sec) * 1000000 + (t1.tv_nsec - t0.tv_nsec) / 1000));
	}
	d->flips = 1;
	return 0;
}

void
display_flush(struct display *d)
{
	if (d->sf) {
		sf_flush(d);
		return;
	}
	if (d->fbdev) {
		(void)ioctl(d->fd, FBIOPAN_DISPLAY, d->var);
		return;
	}
	pthread_mutex_lock(&flip_lock);
	if (d->flips >= 0) {
		const int err = flip(d);
		/* (busy, or not the master a moment: the next frame's flip) */
		if (err == 0 || err == EBUSY || err == EACCES || err == EPERM) {
			pthread_mutex_unlock(&flip_lock);
			return;
		}
		d->flips = -1;
		say("darwin-launcher: display: page flips: %s; the buffer shown is drawn into\n", strerror(err));
		if (d->nbuf == 2 || d->scan_on) {
			d->fb = d->fbs[d->back];
			const int e = set_mode(d);
			if (e != 0) {
				say("darwin-launcher: display: showing the buffer drawn into: %s\n", strerror(e));
			}
		}
	}
	struct drm_mode_fb_dirty_cmd dirty = { .fb_id = d->fb };
	if (drm_ioctl(d->fd, DRM_IOCTL_MODE_DIRTYFB, &dirty) != 0 && !d->dirty_said) {
		/* (a panel in video mode shows the buffer as it is written; one in command mode, not without this) */
		d->dirty_said = 1;
		say("darwin-launcher: display: telling the panel of a frame (DIRTYFB): %s\n", strerror(errno));
	}
	pthread_mutex_unlock(&flip_lock);
}

void
display_close(struct display *d)
{
	if (d->sf) {
		/* (darwin-sfshow ended, and its layer goes with it) */
		if (d->fd >= 0) {
			close(d->fd);
			d->fd = -1;
		}
		sf_end(d);
	}
	for (int i = 0; i < 2; i++) {
		if (d->maps[i] != NULL) {
			munmap(d->maps[i], d->size);
		}
	}
	if (d->fbdev && d->map != NULL) {
		munmap(d->map, d->size);
	}
	if (d->fd >= 0) {
		close(d->fd);
	}
	memset(d, 0, sizeof(*d));
	d->fd = -1;
}

/*
 * What holds the panel, started again by init after it was stopped: stopped again, and the panel's mode set again (what
 * that did to the panel undone). Woken by any property's change: init.svc.NAME is one.
 */
static void *
holders_main(void *arg)
{
	struct display *d = arg;
	uint32_t serial = 0;
	unsigned times = 0;

	for (;;) {
		(void)__system_property_wait(NULL, serial, &serial, NULL);
		struct holders h = { .count = 0 };
		__system_property_foreach(holder_each, &h);
		if (h.count == 0) {
			continue;
		}
		const int quiet = ++times > 10;
		if (!quiet) {
			say("darwin-launcher: display: %s started again (%u. time)%s\n", h.name[0], times,
			    times == 10 ? "; not said any more" : "");
		}
		(void)release_panel(quiet);
		pthread_mutex_lock(&flip_lock);
		(void)flip_wait(d, 100);
		const int err = set_mode(d);
		pthread_mutex_unlock(&flip_lock);
		if (!quiet) {
			say("darwin-launcher: display: the mode set again: %s\n", err == 0 ? "done" : strerror(err));
		}
		backlight_on(quiet);
	}
	return NULL;
}

/*
 * The display thread: a frame each time the kernel says one is drawn; until its first, the text console's picture ten
 * times a second (the console draws without saying so).
 */
static void sf_gpu_show(struct display *d, uint32_t surface);

/*
 * The panel's light, as the kernel's backlight driver asks (struct gsi_display's backlight: 1 to 1000 of the panel's
 * range, linear; 0 dark): where the picture is a layer of SurfaceFlinger's, SurfaceFlinger's brightness through
 * darwin-sfshow (the composer then sets the panel, as it does for Android's own slider); else every backlight's sysfs,
 * as backlight_on() found them.
 */
static void
display_backlight(struct display *d, uint32_t permille)
{
	static const char *const classes[] = { "/sys/class/backlight", "/sys/class/leds" };
	static uint32_t said = ~0u;

	permille = permille > 1000 ? 1000 : permille;
	/* (said when it has moved by a twentieth since last said, or gone dark: not each of a fade's steps) */
	if (said == ~0u || permille == 0 || (permille > said ? permille - said : said - permille) >= 50) {
		said = permille;
		say("darwin-launcher: display: the panel's light %u of 1000 (%s)\n", permille, d->sf ? "SurfaceFlinger" : "sysfs");
	}
	if (d->sf) {
		const uint32_t w = SFSHOW_BRIGHTNESS | permille;

		if (!d->sf_gone) {
			(void)send(d->fd, &w, sizeof(w), MSG_NOSIGNAL);
		}
		return;
	}
	for (unsigned c = 0; c < 2; c++) {
		DIR *dir = opendir(classes[c]);
		struct dirent *de;

		if (dir == NULL) {
			continue;
		}
		while ((de = readdir(dir)) != NULL) {
			char path[256];

			if (de->d_name[0] == '.' || (c == 1 && strstr(de->d_name, "backlight") == NULL)) {
				continue;
			}
			snprintf(path, sizeof(path), "%s/%s/max_brightness", classes[c], de->d_name);
			const uint32_t max = read_u32(path);
			if (max == 0) {
				continue;
			}
			uint32_t value = (uint32_t)(((uint64_t)max * permille + 500) / 1000);
			value = permille != 0 && value == 0 ? 1 : value;
			snprintf(path, sizeof(path), "%s/%s/brightness", classes[c], de->d_name);
			write_u32(path, value);
		}
		closedir(dir);
	}
}

static void *
display_main(void *arg)
{
	struct display *d = arg;
	struct gsi_display *ctl = d->ctl;
	uint32_t seen = 0;

	(void)setpriority(PRIO_PROCESS, 0, -10);

	for (;;) {
		/* (a new light of the panel: the kernel wakes the futex for it too, frames or none) */
		const uint32_t bl = __atomic_load_n(&ctl->backlight_seq, __ATOMIC_ACQUIRE);
		if (bl != d->bl_seen) {
			d->bl_seen = bl;
			display_backlight(d, ctl->backlight);
		}
		uint32_t s = __atomic_load_n(&ctl->seq, __ATOMIC_ACQUIRE);
		if (s == seen) {
			struct timespec ts = { .tv_sec = s == 0 ? 0 : 1, .tv_nsec = s == 0 ? 100000000 : 0 };

			syscall(SYS_futex, &ctl->seq, FUTEX_WAIT, s, &ts, NULL, 0);
			s = __atomic_load_n(&ctl->seq, __ATOMIC_ACQUIRE);
			if (s == seen && s != 0) {
				continue;
			}
		}
		/*
		 * Which frame: the framebuffer, or one of the display's memory. (The kernel writes the next's only once this one
		 * is taken, as a rule -- past 25 ms without, it goes on: what was read is read again if seq moved meanwhile.)
		 */
		uint32_t offset = 0, width = 0, height = 0, stride = 0, gpu = 0;
		for (int tries = 0; tries < 4; tries++) {
			offset = ctl->scan_offset;
			width = ctl->scan_width;
			height = ctl->scan_height;
			stride = ctl->scan_stride;
			gpu = ctl->scan_gpu;
			__atomic_thread_fence(__ATOMIC_ACQUIRE);        /* (the reads above before seq's again) */
			const uint32_t again = __atomic_load_n(&ctl->seq, __ATOMIC_ACQUIRE);
			if (again == s) {
				break;
			}
			s = again;
		}
		seen = s;
		if (gpu != 0 && d->sf) {
			sf_gpu_show(d, gpu);
		} else if (stride != 0 && d->sf && d->sf_scan) {
			if (sf_scan_show(d, offset, width, height, stride) != 0 && !ctl->scan_refused) {
				say("darwin-launcher: display: a %ux%u frame of the display's memory not shown by darwin-sfshow: the frames are "
				    "drawn again\n", width, height);
				__atomic_store_n(&ctl->scan_refused, 1, __ATOMIC_RELEASE);
			}
		} else if (stride == 0 || d->plane == 0) {
			present(d);
		} else if (scan_show(d, offset, width, height, stride) != 0) {
			/* (shown all the same, stretched by the processor; and the kernel told to draw the frames again) */
			if (!ctl->scan_refused) {
				say("darwin-launcher: display: a %ux%u frame of the display's memory not shown by plane %u: the frames are drawn "
				    "again\n", width, height, d->plane);
				__atomic_store_n(&ctl->scan_refused, 1, __ATOMIC_RELEASE);
			}
			if (d->scan_map != NULL) {
				scan_copy(d, offset, width, height, stride);
			}
			display_flush(d);
		}
		ctl->shown++;
		__atomic_store_n(&ctl->taken, s, __ATOMIC_RELEASE);
	}
	return NULL;
}

/*
 * (sf) A frame whose picture the GPU holds (the window server's IOSurface `surface`, drawn by darwin-gpud's OpenGL ES into
 * a buffer of Android's it gave darwin-sfshow): the layer is given that buffer, and this waits until it says the frame is
 * shown (SurfaceFlinger's transaction complete) -- only then may the window server draw into the one before (taken).
 */
static void
sf_gpu_show(struct display *d, uint32_t surface)
{
	const uint32_t m = SFSHOW_GPU_FRAME | surface;

	if (d->sf_gone) {
		return;
	}
	if (send(d->fd, &m, sizeof(m), MSG_NOSIGNAL) != (ssize_t)sizeof(m)) {
		say("darwin-launcher: display: darwin-sfshow: %s: nothing is shown any more\n", strerror(errno));
		sf_end(d);
		return;
	}
	for (;;) {
		uint32_t back;
		const ssize_t got = sf_recv(d, &back, sizeof(back), 500);

		if (got == (ssize_t)sizeof(back) && back == m) {
			break;
		}
		if (got == (ssize_t)sizeof(back) && back < 2) {
			d->sf_out[back] = 0;
			continue;
		}
		if (got == (ssize_t)sizeof(back)) {
			continue;               /* (an earlier frame's, said late) */
		}
		if (got < 0 && errno == ETIMEDOUT) {
			/* (the display off, or SurfaceFlinger slow: the window server not held up for it) */
			if (d->gpu_late++ < 4) {
				say("darwin-launcher: display: darwin-sfshow has not said surface %u shown in 500 ms\n", surface);
			}
			break;
		}
		say("darwin-launcher: display: darwin-sfshow %s: nothing is shown any more\n", got == 0 ? "ended" : strerror(errno));
		sf_end(d);
		return;
	}
	if (d->gpu_frames++ == 0) {
		say("darwin-launcher: display: the first frame the GPU holds (surface %u) shown as it is, by its own buffer\n", surface);
	}
}

int
display_start(struct display *d, struct gsi_display *ctl, const uint8_t *pixels)
{
	pthread_t t;
	pthread_attr_t attr;
	sigset_t all, old;

	d->ctl = ctl;
	d->pixels = pixels;
	ctl->hz = d->fbdev ? 0 : d->mode.vrefresh;
	ctl->gpu_show = d->sf && d->gpu_buffers;
	ctl->scan_row = d->sf && d->sf_scan ? d->scan_row : 0;
	ctl->panel = 1;
	/* (no signal of the kernel's is this thread's: it has none of them, and blocks every one) */
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	int r = pthread_create(&t, &attr, display_main, d);
	if (r == 0 && !d->fbdev && !d->sf) {
		const int w = pthread_create(&t, &attr, holders_main, d);
		if (w != 0) {
			/* (the panel's frames go on without it) */
			say("darwin-launcher: display: the thread watching for the composer: %s\n", strerror(w));
		}
	}
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (r != 0) {
		ctl->panel = 0;
		say("darwin-launcher: display: the thread: %s\n", strerror(r));
		return -1;
	}
	return 0;
}
