/*
 * Darwin GSI: the launcher's input devices (input.c), for bsd/dev/gsi/gsi_input.c.
 */
#ifndef _GSI_HOST_INPUT_H_
#define _GSI_HOST_INPUT_H_

#include <stdint.h>

#define INPUT_TOUCH     1       /* /gsi-input/inputN "kind" */
#define INPUT_KEYS      2

struct input_dev {
	int fd;
	uint32_t kind;
	int32_t x_min, x_max, y_min, y_max;
	char name[64];
};

/* the touch screen (of the panel's shape, if more than one) and the keys, taken from Android: how many (at most max) */
int input_probe(struct input_dev *devs, int max, uint32_t panel_width, uint32_t panel_height);

#endif /* _GSI_HOST_INPUT_H_ */
