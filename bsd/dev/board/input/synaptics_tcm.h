/*
 * Synaptics' TouchComm ("TCM", version 1), which its S3908, S3910 and their family speak: what a message is, what the
 * controller says of itself, and its reports. Nothing of a bus: bsd/dev/board/input/touch_spi.c carries the messages.
 *
 * Protocol facts: the generic synaptics_tcm driver of the vendors' kernels (LineageOS android_kernel_oneplus_sm8350,
 * drivers/input/touchscreen/synaptics_tcm).
 *
 * The controller answers every read with a message: 0xa5, a code, the payload's length (little-endian), the payload,
 * 0x5a. Codes below 0x10 are the status of the last command, the others are reports it makes unasked. A message longer
 * than what was read goes on in the next read, behind 0xa5 0x03. A command is its code, its payload's length and the
 * payload, with no marker.
 */
#ifndef DARWIN_SYNAPTICS_TCM_H
#define DARWIN_SYNAPTICS_TCM_H

#include "touch_frame.h"

#define TCM_MARKER              0xa5
#define TCM_PADDING             0x5a
#define TCM_HEADER              4

#define TCM_IDENTIFY            0x02            /* commands */
#define TCM_RUN_APPLICATION     0x14
#define TCM_GET_APPLICATION     0x20
#define TCM_GET_REPORT_CONFIG   0x25

#define TCM_STATUS_IDLE         0x00            /* a message's code: the status of a command ... */
#define TCM_STATUS_OK           0x01
#define TCM_STATUS_BUSY         0x02
#define TCM_STATUS_CONTINUED    0x03
#define TCM_STATUS_FIRST_ERROR  0x0b
#define TCM_REPORT_IDENTIFY     0x10            /* ... or a report: who it is, made after every reset */
#define TCM_REPORT_TOUCH        0x11
#define TCM_STATUS_NONE         0xff

#define TCM_MODE_APPLICATION    0x01            /* what runs: the touch firmware */
#define TCM_MODE_HOST_DOWNLOAD  0x02            /* nothing: the chip has no flash and waits for its firmware */
#define TCM_MODE_BOOTLOADER     0x0b
#define TCM_MODE_TDDI_BOOTLOADER 0x0c

#define TCM_IDENTIFY_BYTES      24
#define TCM_APPLICATION_BYTES   38              /* (as much of it as is used; the whole is 46) */
#define TCM_CONFIG_MOST         512             /* bytes of the report's layout */

/* A message's first four bytes, or false where they are none: no controller of these, or one that is not awake. */
static bool
tcm_header(const uint8_t *rx, uint8_t *code, uint32_t *length)
{
	if (rx[0] != TCM_MARKER) {
		return false;
	}
	*code = rx[1];
	*length = rx[2] | (uint32_t)rx[3] << 8;
	if (*code == TCM_STATUS_IDLE || *code == TCM_STATUS_BUSY || *code == TCM_STATUS_CONTINUED || *code == TCM_STATUS_NONE) {
		*length = 0;                    /* (nothing to say: what follows is not a payload) */
	}
	return true;
}

struct tcm_identity {
	uint8_t mode;
	char part[17];
	uint32_t build;
};

static bool
tcm_identity(const uint8_t *payload, uint32_t length, struct tcm_identity *who)
{
	if (length < TCM_IDENTIFY_BYTES) {
		return false;
	}
	who->mode = payload[1];
	for (unsigned i = 0; i < 16; i++) {
		char c = (char)payload[2 + i];

		who->part[i] = c == 0 || (c >= ' ' && c <= '~') ? c : '?';
	}
	who->part[16] = 0;
	who->build = payload[18] | (uint32_t)payload[19] << 8 | (uint32_t)payload[20] << 16 | (uint32_t)payload[21] << 24;
	return true;
}

/* 0: the firmware runs; its largest coordinates and how many objects it follows at most */
struct tcm_application {
	uint32_t status, max_x, max_y, max_objects;
};

static bool
tcm_application(const uint8_t *payload, uint32_t length, struct tcm_application *app)
{
	if (length < TCM_APPLICATION_BYTES) {
		return false;
	}
	app->status = payload[2] | (uint32_t)payload[3] << 8;
	app->max_x = payload[32] | (uint32_t)payload[33] << 8;
	app->max_y = payload[34] | (uint32_t)payload[35] << 8;
	app->max_objects = payload[36] | (uint32_t)payload[37] << 8;
	return true;
}

/*
 * A touch report has no layout of its own: the controller says it, as a little program (TCM_GET_REPORT_CONFIG) whose
 * steps take so many bits off the report, the lowest of a byte first, and may be gone through once for every object.
 */
#define TCM_END                 0
#define TCM_FOREACH_ACTIVE      1
#define TCM_FOREACH_OBJECT      2
#define TCM_FOREACH_END         3
#define TCM_PAD_TO_BYTE         4               /* (the steps from here on are followed by their width in bits) */
#define TCM_OBJECT_INDEX        6
#define TCM_OBJECT_CLASS        7               /* 0 lifted, 1 a finger, 2 a finger in a glove */
#define TCM_OBJECT_X            8
#define TCM_OBJECT_Y            9
#define TCM_ACTIVE_OBJECTS      24

#define TCM_OBJECTS_MOST        32

static uint32_t
tcm_bits(const uint8_t *report, uint32_t length, uint32_t at, uint32_t width)
{
	uint32_t value = 0;

	for (uint32_t i = 0; i < width; i++) {
		if ((at + i) / 8 < length && (report[(at + i) / 8] >> ((at + i) % 8) & 1)) {
			value |= 1u << i;
		}
	}
	return value;
}

/* The fingers of a report by the layout `config'. False, and nothing to believe, where the two do not go together. */
static bool
tcm_report(const uint8_t *config, uint32_t config_length, const uint8_t *report, uint32_t length, uint32_t max_objects,
    uint32_t max_x, uint32_t max_y, struct touch_frame *frame)
{
	struct touch_frame result = { 0 };
	struct { uint32_t index, class, x, y; } object = { 0 };
	uint32_t at = 0, step = 0, loop = 0, loop_at = 0, round = 0, kind = TCM_END, bits = length * 8;
	int32_t counted = -1;                   /* how many objects the report says are in it */

	if (max_objects == 0 || max_objects > TCM_OBJECTS_MOST) {
		max_objects = TCM_OBJECTS_MOST;
	}
	while (step < config_length && config[step] != TCM_END) {
		uint8_t what = config[step++];
		uint32_t width, value;

		switch (what) {
		case TCM_FOREACH_ACTIVE:
		case TCM_FOREACH_OBJECT:
			if (kind != TCM_END) {
				return false;           /* (a loop in a loop) */
			}
			kind = what;
			loop = step;
			loop_at = at;
			round = 0;
			memset(&object, 0, sizeof(object));
			if (what == TCM_FOREACH_ACTIVE && (counted == 0 || (counted < 0 && at >= bits))) {
				while (step < config_length && config[step] != TCM_FOREACH_END) {
					step += config[step] > TCM_PAD_TO_BYTE ? 2 : 1;
				}
				step++;                 /* (none: past the loop) */
				kind = TCM_END;
			}
			continue;
		case TCM_FOREACH_END:
			if (kind == TCM_END || at == loop_at) {
				return false;
			}
			if (at > bits) {
				/* (the report ends where no object is any more; but not in the middle of one it counted) */
				if (kind == TCM_FOREACH_ACTIVE ? counted >= 0 : loop_at < bits) {
					return false;
				}
				*frame = result;
				return true;
			}
			if ((object.class == 1 || object.class == 2) && object.index < TOUCH_CONTACTS) {
				if (object.x > max_x || object.y > max_y || (result.active >> object.index & 1)) {
					return false;
				}
				result.active |= (uint16_t)(1u << object.index);
				result.x[object.index] = object.x;
				result.y[object.index] = object.y;
			}
			round++;
			if (round < (kind == TCM_FOREACH_OBJECT ? max_objects :
			    counted >= 0 ? MIN((uint32_t)counted, TCM_OBJECTS_MOST) : at < bits ? TCM_OBJECTS_MOST : 0)) {
				memset(&object, 0, sizeof(object));
				object.index = round;   /* (until the object says another) */
				loop_at = at;
				step = loop;
			} else {
				kind = TCM_END;
			}
			continue;
		case TCM_PAD_TO_BYTE:
			at = (at + 7) & ~7u;
			continue;
		}
		if (step >= config_length || (width = config[step++]) == 0 || width > 32) {
			return false;
		}
		value = tcm_bits(report, length, at, width);
		at += width;
		switch (what) {
		case TCM_OBJECT_INDEX:
			object.index = value;
			break;
		case TCM_OBJECT_CLASS:
			object.class = value;
			break;
		case TCM_OBJECT_X:
			object.x = value;
			break;
		case TCM_OBJECT_Y:
			object.y = value;
			break;
		case TCM_ACTIVE_OBJECTS:
			if (at > bits) {
				return false;
			}
			counted = (int32_t)MIN(value, TCM_OBJECTS_MOST);
			break;
		}
	}
	if (kind != TCM_END) {
		return false;
	}
	*frame = result;
	return true;
}

#endif /* DARWIN_SYNAPTICS_TCM_H */
