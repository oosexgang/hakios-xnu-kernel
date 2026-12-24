/* As much of Linux's <linux/fb.h> as darwin-launcher asks for, for the build machine (workbench/gsi_display_test.c answers) */
#ifndef FAKE_LINUX_FB_H
#define FAKE_LINUX_FB_H

#include <stdint.h>

#define FBIOGET_VSCREENINFO     0x4600
#define FBIOPUT_VSCREENINFO     0x4601
#define FBIOGET_FSCREENINFO     0x4602
#define FBIOPAN_DISPLAY         0x4606
#define FBIOBLANK               0x4611
#define FB_BLANK_UNBLANK        0
#define FB_ACTIVATE_NOW         0
#define FB_ACTIVATE_FORCE       128

struct fb_bitfield {
	uint32_t offset, length, msb_right;
};
struct fb_var_screeninfo {
	uint32_t xres, yres, xoffset, yoffset, bits_per_pixel, activate;
	struct fb_bitfield red, green, blue, transp;
};
struct fb_fix_screeninfo {
	uint32_t smem_len, line_length;
};

#endif
