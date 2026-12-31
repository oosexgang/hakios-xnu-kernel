/* What a touch controller's report says once it is decoded: which fingers are down and where (bsd/dev/board/input/synaptics_tcm.h,
 * bsd/dev/board/input/novatek_ts.h, bsd/dev/board/input/touch_spi.c). */
#ifndef DARWIN_TOUCH_FRAME_H
#define DARWIN_TOUCH_FRAME_H

#define TOUCH_CONTACTS          10

struct touch_frame {
	uint16_t active;                        /* bit n: finger n is down */
	uint32_t x[TOUCH_CONTACTS], y[TOUCH_CONTACTS];
};

#endif /* DARWIN_TOUCH_FRAME_H */
