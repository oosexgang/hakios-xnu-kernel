/*
 * The display, between its driver (iokit/Kernel/MiniIOMobileFramebuffer.cpp), the light of its panel (bsd/dev/board/video/backlight.c), the SoC's
 * registers that say what the panel is sent (bsd/dev/board/video/display_scan.c), and who has something to show.
 */
#ifndef _SYS_BOARD_DISPLAY_H_
#define _SYS_BOARD_DISPLAY_H_

#include <stdbool.h>
#include <stdint.h>
#include <sys/cdefs.h>

__BEGIN_DECLS
/* ---- shown past the window server ---- */

/* Rows of 32-bit pixels at the top left of the panel, as they are, cut to its size. */
void MiniIOMobileFramebufferShow(const uint8_t *pixels, uint32_t width, uint32_t height, uint32_t row_bytes);
/* That size, in pixels: 0 x 0 without a framebuffer to show on. */
void MiniIOMobileFramebufferPanel(uint32_t *width, uint32_t *height);
/* The bar under the boot logo (osfmk/console/video_console.c): DONE of EXPECTED; nothing where there is none. */
void darwin_boot_progress(uint32_t done, uint32_t expected);
/* If the panel has taken the frame flushed last, the surface that was on it before is let go: the GPU may draw into it again. */
void darwin_display_poll_settle(void);
/*
 * How long that will be for SURFACE (a MiniIOSurface; NULL: for any), in microseconds, a little less than the panel's next refresh is away:
 * 0 where it may be at any moment, or nobody can say. Whoever waits sleeps so long before looking again and again.
 */
uint32_t darwin_display_settle_us(const void *surface);

/* ---- where the panel's own refresh is (bsd/dev/board/video/display_scan.c) ---- */

bool darwin_display_scan_start(void);          /* the registers found and their clocks on: false where the board does not say where */
bool darwin_display_scan(uint32_t *frame, uint32_t *line);     /* the frame counter, and the line it reads out now (1 between frames) */
bool darwin_display_scan_video(void);          /* a video panel, read out without pause (else at each tearing-effect edge) */
/*
 * (bsd/dev/board/core/bus_watch.c) An access to a register at PHYSICAL is about to begin, NAME saying which; or, with 0, the last one is
 * back. One that does not come back (its block's clock is off: the whole bus hangs) is then named in the log, from another processor.
 */
void darwin_mmio_watch(const char *name, uint32_t physical);

/* ---- the panel's light ---- */

bool darwin_backlight_soft(void);              /* it is made in software: the display's driver keeps a copy of the frame to darken */
uint32_t darwin_backlight_dim(void);           /* how much of a pixel to keep then, 256 for all of it */
bool darwin_backlight_lit(void);              /* the display is lit, on or dimmed: not dark */
void darwin_backlight_set_redraw(void (*redraw)(void));        /* ... and whom to tell when that changes */
void darwin_backlight_set_cap(uint32_t level); /* the thermal limiter: the most the panel may show, 0 to 1000 */
void darwin_als_report(uint32_t millilux, const char *source); /* a light sensor's reading */
__END_DECLS

#endif /* _SYS_BOARD_DISPLAY_H_ */
