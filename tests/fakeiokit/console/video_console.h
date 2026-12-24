/* The boot framebuffer as the text console knows it (osfmk/console/video_console.h): what a driver reads of it. */
#ifndef FAKE_VIDEO_CONSOLE_H
#define FAKE_VIDEO_CONSOLE_H
#include <stdint.h>

struct vc_info {
	unsigned int    v_height, v_width, v_depth, v_rowbytes;
	unsigned long   v_baseaddr;
	unsigned int    v_type;
	char            v_name[32];
	uint64_t        v_physaddr;
};
#endif
