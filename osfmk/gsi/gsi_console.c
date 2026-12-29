/*
 * Darwin GSI: the kernel's serial line (pexpert/arm/pe_serial.c's "darwin,gsi-console"): the launcher's
 * descriptors, GSI_FD_LOG out and its standard input in.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "gsi_boot.h"
#include "gsi_linux.h"

#define LNX_POLLIN 1

struct lnx_pollfd {
	int32_t fd;
	int16_t events, revents;
};

void gsi_console_putc(uint8_t c);
int gsi_console_getc(void);
uint32_t gsi_display_frame(void);
void gsi_set_time(long secs);

extern struct gsi_boot gsi_boot_info;

/*
 * Darwin set the time of day (iokit's GenericARMPE.cpp, setGMTTimeOfDay()): Linux's clock is set to it, which the
 * launcher keeps for the next start (gsi/host/clock.c), as Android's framework keeps its own. Without the
 * privilege, as when the launcher is not root, Linux's clock stays.
 */
void
gsi_set_time(long secs)
{
	struct lnx_timespec ts = { secs, 0 };

	(void)gsi_sys2(LNX_clock_settime, LNX_CLOCK_REALTIME, &ts);
}

/*
 * A frame drawn into the framebuffer (iokit's MiniIOMobileFramebuffer, at the end of a swap): counted, and the
 * launcher's display thread woken to put it on the panel (gsi/host/display.c; struct gsi_display). Its number
 * (seq's value for it), 0 if nothing shows it.
 */
uint32_t
gsi_display_frame(void)
{
	struct gsi_display *d = (struct gsi_display *)(uintptr_t)gsi_boot_info.fb_ctl;
	if (d == NULL || !d->panel) {
		return 0;
	}
	d->scan_stride = 0;
	d->scan_gpu = 0;
	const uint32_t seq = __atomic_add_fetch(&d->seq, 1, __ATOMIC_RELEASE);
	gsi_sys6(LNX_futex, &d->seq, LNX_FUTEX_WAKE, 1, 0, 0, 0);
	return seq;
}

/*
 * A frame of the window server's in the display's memory, at `phys`, shown as it is: the launcher has the display
 * controller fetch it there (struct gsi_display). Its number, as gsi_display_frame()'s; 0 if nothing shows it.
 */
uint32_t gsi_display_scanout(uint64_t phys, uint32_t width, uint32_t height, uint32_t stride);
uint32_t
gsi_display_scanout(uint64_t phys, uint32_t width, uint32_t height, uint32_t stride)
{
	struct gsi_display *d = (struct gsi_display *)(uintptr_t)gsi_boot_info.fb_ctl;
	if (d == NULL || !d->panel || phys < gsi_boot_info.scanout_phys ||
	    phys - gsi_boot_info.scanout_phys >= gsi_boot_info.scanout_size) {
		return 0;
	}
	d->scan_offset = (uint32_t)(phys - gsi_boot_info.scanout_phys);
	d->scan_width = width;
	d->scan_height = height;
	d->scan_stride = stride;
	d->scan_gpu = 0;
	const uint32_t seq = __atomic_add_fetch(&d->seq, 1, __ATOMIC_RELEASE);
	gsi_sys6(LNX_futex, &d->seq, LNX_FUTEX_WAKE, 1, 0, 0, 0);
	return seq;
}

/*
 * A frame of the window server's whose picture the GPU holds (the IOSurface `surface`: darwin-gpud's OpenGL ES drew it
 * into a buffer of Android's), shown as it is: the launcher has the layer on SurfaceFlinger show that buffer (struct
 * gsi_display's scan_gpu). Its number, as gsi_display_frame()'s; 0 if nothing shows it.
 */
uint32_t gsi_display_gpu(uint32_t surface);
uint32_t
gsi_display_gpu(uint32_t surface)
{
	struct gsi_display *d = (struct gsi_display *)(uintptr_t)gsi_boot_info.fb_ctl;
	if (d == NULL || !d->panel || !d->gpu_show || surface == 0) {
		return 0;
	}
	d->scan_stride = 0;
	d->scan_gpu = surface;
	const uint32_t seq = __atomic_add_fetch(&d->seq, 1, __ATOMIC_RELEASE);
	gsi_sys6(LNX_futex, &d->seq, LNX_FUTEX_WAKE, 1, 0, 0, 0);
	return seq;
}

/* whether the launcher can show a frame the GPU holds (gsi_display_gpu()) */
int gsi_display_gpu_ok(void);
int
gsi_display_gpu_ok(void)
{
	const struct gsi_display *d = (const struct gsi_display *)(uintptr_t)gsi_boot_info.fb_ctl;
	return d != NULL && d->panel && d->gpu_show;
}

/* the number of the frame on the panel now (its flip done), as the launcher last said */
uint32_t gsi_display_taken(void);
uint32_t
gsi_display_taken(void)
{
	const struct gsi_display *d = (const struct gsi_display *)(uintptr_t)gsi_boot_info.fb_ctl;
	return d != NULL ? __atomic_load_n(&d->taken, __ATOMIC_ACQUIRE) : 0;
}

/* whether the launcher has refused to show a frame of the display's memory (its controller would not) */
int gsi_display_scan_refused(void);
int
gsi_display_scan_refused(void)
{
	const struct gsi_display *d = (const struct gsi_display *)(uintptr_t)gsi_boot_info.fb_ctl;
	return d != NULL && __atomic_load_n(&d->scan_refused, __ATOMIC_ACQUIRE) != 0;
}

/* the display's memory: its first byte's physical address and its bytes, 0 if there is none */
uint64_t gsi_display_memory(uint64_t *phys);
uint64_t
gsi_display_memory(uint64_t *phys)
{
	const struct gsi_display *d = (const struct gsi_display *)(uintptr_t)gsi_boot_info.fb_ctl;
	if (d == NULL || !d->panel || gsi_boot_info.scanout_size == 0) {
		return 0;
	}
	*phys = gsi_boot_info.scanout_phys;
	return gsi_boot_info.scanout_size;
}

/* whether the launcher shows the display on a panel, whose light it can then set (gsi_display_backlight()) */
bool gsi_display_backlight_ok(void);
bool
gsi_display_backlight_ok(void)
{
	const struct gsi_display *d = (const struct gsi_display *)(uintptr_t)gsi_boot_info.fb_ctl;

	return d != NULL && d->panel;
}

/* the panel's light: 1 to 1000 of its range, linear; 0 dark (struct gsi_display's backlight) */
void gsi_display_backlight(uint32_t permille);
void
gsi_display_backlight(uint32_t permille)
{
	struct gsi_display *d = (struct gsi_display *)(uintptr_t)gsi_boot_info.fb_ctl;

	if (d == NULL || !d->panel) {
		return;
	}
	d->backlight = permille;
	__atomic_add_fetch(&d->backlight_seq, 1, __ATOMIC_RELEASE);
	gsi_sys6(LNX_futex, &d->seq, LNX_FUTEX_WAKE, 1, 0, 0, 0);
}

/* the bytes a row of the display's memory that its frames must keep to (struct gsi_display's scan_row), 0: any */
uint32_t gsi_display_row(void);
uint32_t
gsi_display_row(void)
{
	const struct gsi_display *d = (const struct gsi_display *)(uintptr_t)gsi_boot_info.fb_ctl;

	return d != NULL && gsi_boot_info.scanout_size != 0 ? d->scan_row : 0;
}

/* the refresh of the panel the launcher shows the frames on (Hz), 0 if none or not known */
uint32_t gsi_display_hz(void);
uint32_t
gsi_display_hz(void)
{
	const struct gsi_display *d = (const struct gsi_display *)(uintptr_t)gsi_boot_info.fb_ctl;

	return d != NULL && d->panel ? d->hz : 0;
}

/*
 * One of the panel's refreshes and their period, in mach_absolute_time()'s units, as Android's Choreographer says
 * them (struct gsi_display's vsync_at): false while not known.
 */
extern uint64_t mach_absolute_time(void);
bool gsi_display_vsync(uint64_t *at, uint64_t *period);
bool
gsi_display_vsync(uint64_t *at, uint64_t *period)
{
	const struct gsi_display *d = (const struct gsi_display *)(uintptr_t)gsi_boot_info.fb_ctl;
	uint64_t counter, a;

	if (d == NULL || !d->panel) {
		return false;
	}
	a = __atomic_load_n(&d->vsync_at, __ATOMIC_ACQUIRE);
	if (a == 0 || d->vsync_ticks == 0) {
		return false;
	}
	__asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(counter) :: "memory");
	*at = a + (mach_absolute_time() - counter);
	*period = d->vsync_ticks;
	return true;
}

/*
 * The console's output goes out a line at a time. A write(2) for each character cost Linux a system call, and the
 * file under it (the GSI's console.log on /data) an update, for every character the system said: 5 % of the kernel's
 * own time on a phone at rest. A line goes at its newline or when the buffer is full, and what is held goes before
 * the console is read and before anything else writes (gsi_early_puts(), the machine's end). Two processors may write
 * at once (the console's ring, kprintf()): the one that has the buffer fills it, the other writes its character
 * straight away, as all of them did before.
 */
static char gsi_con_line[256];
static uint32_t gsi_con_len, gsi_con_busy;

static void
gsi_console_out(void)
{
	if (gsi_con_len != 0) {
		gsi_sys3(LNX_write, GSI_FD_LOG, gsi_con_line, gsi_con_len);
		gsi_con_len = 0;
	}
}

void
gsi_console_putc(uint8_t c)
{
	if (__atomic_exchange_n(&gsi_con_busy, 1, __ATOMIC_ACQUIRE) != 0) {
		gsi_sys3(LNX_write, GSI_FD_LOG, &c, 1);
		return;
	}
	gsi_con_line[gsi_con_len++] = (char)c;
	if (c == '\n' || gsi_con_len == sizeof(gsi_con_line)) {
		gsi_console_out();
	}
	__atomic_store_n(&gsi_con_busy, 0, __ATOMIC_RELEASE);
}

void gsi_console_flush(void);
void
gsi_console_flush(void)
{
	if (__atomic_exchange_n(&gsi_con_busy, 1, __ATOMIC_ACQUIRE) != 0) {
		return;
	}
	gsi_console_out();
	__atomic_store_n(&gsi_con_busy, 0, __ATOMIC_RELEASE);
}

/*
 * Whether the console has input: the launcher's standard input, unless that is /dev/null -- what Android's init gives
 * its services, the GSI's darwin-launcher among them. Without input there is no serial keyboard (SERIALMODE_INPUT): its
 * thread polls every 16 ms, 62 wakes of a processor a second, each to read nothing.
 */
bool gsi_console_input(void);
bool
gsi_console_input(void)
{
	uint64_t st[16];                /* (Linux's struct stat on arm64: st_mode at 16, st_rdev at 32) */

	if (gsi_sys2(LNX_fstat, 0, st) != 0) {
		return false;
	}
	const uint32_t mode = (uint32_t)st[2];
	return !((mode & 0170000) == 0020000 && st[4] == ((1 << 8) | 3));     /* (a character device, 1:3) */
}

int
gsi_console_getc(void)
{
	struct lnx_pollfd pfd = { .fd = 0, .events = LNX_POLLIN };
	struct lnx_timespec zero = { 0, 0 };
	uint8_t c;

	gsi_console_flush();
	if (gsi_sys5(LNX_ppoll, &pfd, 1, &zero, 0, 0) != 1 || !(pfd.revents & LNX_POLLIN)) {
		return -1;
	}
	if (gsi_sys3(LNX_read, 0, &c, 1) != 1) {
		return -1;
	}
	return c;
}
