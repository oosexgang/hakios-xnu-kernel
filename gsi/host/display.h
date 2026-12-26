/*
 * Darwin GSI: the launcher's display (display.c).
 */
#ifndef _GSI_HOST_DISPLAY_H_
#define _GSI_HOST_DISPLAY_H_

#include <stdint.h>
#include <drm/drm_mode.h>

#include "fbpixel.h"

struct gsi_display;

struct display {
	int fd;                         /* the DRM device's, the fbdev framebuffer's, or (sf) darwin-sfshow's socket */
	int fbdev;                      /* 1: an fbdev framebuffer (a phone without DRM), not DRM */
	int sf;                         /* 1: a layer of SurfaceFlinger's (darwin-sfshow), not DRM */
	int sf_pid;                     /* (sf) darwin-sfshow */
	int sf_out[2];                  /* (sf) the buffer drawn, not yet back from it */
	int sf_gone;                    /* (sf) it has ended: nothing is shown */
	/* (sf) the launcher's end of the socket between darwin-gpud and darwin-sfshow, on which gpud gives the layer the
	 * buffers its OpenGL ES draws the window server's frames into (gsi/kernel/gsi_gles.h), until gpud has it (-1);
	 * and whether it has, its GPU being OpenGL ES: frames the GPU holds are then shown as they are (struct gsi_display's
	 * scan_gpu) */
	int sf_gpu;
	int gpu_buffers;
	unsigned gpu_frames, gpu_late;  /* (sf) frames the GPU held, shown; those not said shown in time */
	int px_way;                     /* (fbdev) FBPIXEL_COPY, _SWAP_RB or _EACH (fbpixel.h): the kernel's pixels into it */
	struct fbpixel px;              /* (fbdev) its pixels' format; (DRM) none: 32 bits, as the kernel's */
	uint8_t var[160];               /* (fbdev) its struct fb_var_screeninfo, for panning */
	uint32_t conn, conn_type, crtc;
	uint32_t fb;                    /* (DRM) the framebuffer the panel shows */
	struct drm_mode_modeinfo mode;
	uint32_t width, height, pitch;  /* the panel's mode, and its buffer's bytes a row */
	uint64_t size;
	uint8_t *map;                   /* the buffer drawn into: (DRM) shown at display_flush, (fbdev) the one shown */
	/* (DRM) the buffers: two, one shown while the other is drawn into, as minui's DRM backend has them (one if a second
	 * was not to be had: drawn into as it is shown); (sf) two too, of memory darwin-sfshow maps, one copied into the
	 * layer while the other is drawn into */
	uint32_t fbs[2], handles[2];
	uint8_t *maps[2];
	int nbuf, back;                 /* how many; which is drawn into (map) */
	int flips;                      /* 1: frames shown by page flips; -1: those fail, and the buffer shown is drawn into */
	int flip_pending;
	unsigned flipped, flips_late;   /* (counted, and said now and then) */
	struct gsi_display *ctl;        /* the kernel's word on its frames */
	const uint8_t *pixels;          /* its framebuffer */
	int dirty_said;                 /* (DIRTYFB's failing said) */
	/* (DRM) the display's memory (display_memory()), its frames shown by the CRTC's plane, stretched by its scaler: the
	 * memory's handle and the launcher's mapping of it, the plane and its properties' numbers, framebuffers made of the
	 * memory so far (at most SCAN_FBS, the least used given up for another), and the frame on the panel */
	uint32_t scan_handle;
	uint8_t *scan_map;
	uint64_t scan_bytes;
	uint32_t plane, p_fb, p_crtc, p_sx, p_sy, p_sw, p_sh, p_cx, p_cy, p_cw, p_ch;
#define SCAN_FBS        8
	struct {
		uint32_t fb, offset, width, height, stride;
		uint64_t used;
	} scan_fbs[SCAN_FBS];
	uint64_t scan_uses;
	int scan_on;                    /* the panel shows a frame of the display's memory */
	/* (sf) the display's memory is darwin-sfshow's buffer (display_memory_sf()): its frames shown as parts of it, the
	 * buffer's rows scan_row bytes, which the kernel keeps its frames to; scan_n numbers the frames said */
	int sf_scan;
	uint32_t scan_row, scan_n;
	uint32_t bl_seen;               /* struct gsi_display's backlight_seq last put on the panel */
	uint32_t scan_offset, scan_width, scan_height, scan_stride;     /* ... that one */
	unsigned scanned;               /* (frames so shown, said now and then) */
};

/* the ways tried, in this order */
#define DISPLAY_DRM     1       /* the DRM device's (path) first connected panel at its preferred mode, its buffer black */
#define DISPLAY_SF      2       /* a layer of SurfaceFlinger's, above all others (darwin-sfshow, gsi/daemons/sfshow) */
#define DISPLAY_SF_FIRST 8      /* ... tried before DRM, not after it (darwin-launcher -F auto) */
#define DISPLAY_FBDEV   4       /* the fbdev framebuffer (/dev/graphics/fb0, /dev/fb0), unless one only the vendor's
                                 * composer may drive */
/* the panel, the first of `ways` there is: 0, or -1 (said why) */
int display_open(struct display *d, const char *path, int ways);
/* the thread that shows the kernel's frames: 0, or -1 */
int display_start(struct display *d, struct gsi_display *ctl, const uint8_t *pixels);
/* what was drawn into d->map shown, at the panel's next refresh (a page flip: a commit, which a command-mode panel and
 * one a driver idles need to be sent a frame); d->map is then the other buffer, to draw the next frame into whole */
void display_flush(struct display *d);

/* n of the kernel's pixels (BGRA) into the buffer drawn into, at row y from column x, as its format has them */
void display_row(struct display *d, uint32_t y, uint32_t x, const uint32_t *from, uint32_t n);

/* a pixel's bytes in the buffer drawn into */
static inline uint32_t
display_bytes(const struct display *d)
{
	return d->px_way == FBPIXEL_EACH ? d->px.bytes : 4;
}
/*
 * The display's memory (gsi_boot.h's struct gsi_display): `bytes` of Android's (a dma-buf of ION's system heap, not cached)
 * that the panel's plane can show, stretched to the panel -- tried once, as the kernel's frames will want it, before
 * the memory is said to be there. Its descriptor (close-on-exec, out of the way of GSI_FD_*), or -1 (said why).
 */
int display_memory(struct display *d, uint64_t bytes);
/*
 * (sf) The display's memory as one buffer of Android's, made by darwin-sfshow (sfshow.h's struct sfshow_scan) -- bytes
 * at least, its rows the panel's width at least -- whose frames the layer shows as parts of it, nothing copied: its
 * descriptor (a dma-buf, for GSI_FD_SCANOUT and the GPU), or -1 if there is none.
 */
int display_memory_sf(struct display *d, uint64_t bytes);
/* ... and given back (the GPU's host could not take it: the frames are copied) */
void display_memory_drop(struct display *d);
/* the picture on the panel now, as the framebuffer's rows have it (struct gsi_display's width, height, stride), into
 * out: the framebuffer's, or the frame of the display's memory shown, stretched as the panel shows it */
void display_picture(struct display *d, uint8_t *out);
/* the panel let go: the buffer gone, the device closed (its master with it), for another to take */
void display_close(struct display *d);

#endif /* _GSI_HOST_DISPLAY_H_ */
