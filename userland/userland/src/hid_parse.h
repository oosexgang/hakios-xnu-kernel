/*
 * A HID report descriptor read into the input fields it describes, and an input report read by them -- for the HID
 * devices programs make (a Bluetooth keyboard or game controller, through bluetoothd: inject.c, hid_thread). Plain C,
 * no CoreFoundation, so that the host can test it (tests/hid_test.c).
 *
 * Only what turns into events here is kept: the input main items, their usage page and usages (a list or a range),
 * size, count, logical range, whether each value is a variable or an index into the usages (an array, as a keyboard's
 * six keys are), and which report (ID) they are in; and the first application collection, which says what the device
 * is (a keyboard {1, 6}, a game pad {1, 5}, a mouse {1, 2}, consumer controls {0xc, 1}).
 */
#ifndef HID_PARSE_H
#define HID_PARSE_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define HID_FIELDS              64
#define HID_FIELD_USAGES        16
#define HID_APPLICATIONS        8

struct hid_field {
	uint8_t report;                 /* its report's ID, 0 when the device has none */
	uint16_t bit;                   /* where its first value begins, in bits after the ID */
	uint8_t size;                   /* bits a value */
	uint16_t count;                 /* values */
	uint16_t page;
	uint32_t usage_min, usage_max;  /* the usages, when a range (or none: nusages 0 and min > max) */
	uint32_t usages[HID_FIELD_USAGES];
	uint8_t nusages;
	int32_t logical_min, logical_max;
	bool array;                     /* each value an index into the usages; else each value is the usage's own */
	bool relative;
	bool constant;                  /* padding */
};

struct hid_device_layout {
	struct hid_field field[HID_FIELDS];
	unsigned nfields;
	struct { uint16_t page, usage; } application[HID_APPLICATIONS];
	unsigned napplications;
	bool has_ids;
	unsigned report_bits[256];      /* the length of each input report (by ID), in bits after the ID */
};

static inline int32_t
hid_signed(uint32_t v, unsigned bytes)
{
	return bytes == 1 ? (int8_t)v : bytes == 2 ? (int16_t)v : (int32_t)v;
}

/* DESCRIPTOR of LENGTH bytes into LAYOUT; false when it cannot be read (what was read before the fault is kept) */
static inline bool
hid_parse(const uint8_t *d, unsigned length, struct hid_device_layout *layout)
{
	struct global {
		uint16_t page;
		int32_t logical_min, logical_max;
		uint32_t size, count;
		uint8_t report;
	} g = { 0 }, stack[4];
	unsigned depth = 0, sp = 0;
	uint32_t usages[HID_FIELD_USAGES], usage_min = 1, usage_max = 0;
	unsigned nusages = 0;
	bool have_min = false, have_max = false;

	memset(layout, 0, sizeof(*layout));
	for (unsigned at = 0; at < length;) {
		uint8_t prefix = d[at];
		unsigned bytes = (prefix & 3) == 3 ? 4 : prefix & 3, tag = prefix & 0xfc;
		uint32_t v = 0;

		if (prefix == 0xfe) {                   /* a long item: skipped */
			if (at + 2 >= length) {
				return false;
			}
			at += 3u + d[at + 1];
			continue;
		}
		if (at + 1 + bytes > length) {
			return false;
		}
		for (unsigned i = 0; i < bytes; i++) {
			v |= (uint32_t)d[at + 1 + i] << (8 * i);
		}
		at += 1 + bytes;
		switch (tag) {
		/* main */
		case 0x80: {                            /* input */
			struct hid_field *f;
			unsigned per = g.size, n = g.count;

			if (layout->nfields < HID_FIELDS && per != 0 && per <= 32 && n != 0) {
				f = &layout->field[layout->nfields++];
				memset(f, 0, sizeof(*f));
				f->report = g.report;
				f->bit = (uint16_t)layout->report_bits[g.report];
				f->size = (uint8_t)per;
				f->count = (uint16_t)n;
				f->page = g.page;
				f->logical_min = g.logical_min;
				f->logical_max = g.logical_max;
				f->constant = (v & 1) != 0;
				f->array = (v & 2) == 0;
				f->relative = (v & 4) != 0;
				if (nusages != 0) {
					memcpy(f->usages, usages, nusages * sizeof(usages[0]));
					f->nusages = (uint8_t)nusages;
				}
				f->usage_min = have_min ? usage_min : 1;
				f->usage_max = have_max ? usage_max : 0;
			}
			layout->report_bits[g.report] += per * n;
		}
			__attribute__((fallthrough));   /* a main item ends the local items */
		case 0x90:                              /* output */
		case 0xb0:                              /* feature */
		case 0xc0:                              /* end collection */
			if (tag == 0xc0 && depth > 0) {
				depth--;
			}
			nusages = 0;
			have_min = have_max = false;
			break;
		case 0xa0:                              /* collection */
			if (depth == 0 && v == 1 && layout->napplications < HID_APPLICATIONS) {
				uint32_t u = nusages != 0 ? usages[0] : have_min ? usage_min : 0;

				layout->application[layout->napplications].page = u > 0xffff ? (uint16_t)(u >> 16) : g.page;
				layout->application[layout->napplications].usage = (uint16_t)u;
				layout->napplications++;
			}
			depth++;
			nusages = 0;
			have_min = have_max = false;
			break;
		/* global */
		case 0x04: g.page = (uint16_t)v; break;
		case 0x14: g.logical_min = hid_signed(v, bytes); break;
		case 0x24:
			g.logical_max = hid_signed(v, bytes);
			if (g.logical_min >= 0 && g.logical_max < g.logical_min) {
				g.logical_max = (int32_t)v;     /* (a maximum written as if signed, over a minimum of 0) */
			}
			break;
		case 0x74: g.size = v; break;
		case 0x84:
			g.report = (uint8_t)v;
			layout->has_ids = true;
			break;
		case 0x94: g.count = v; break;
		case 0xa4:
			if (sp < 4) {
				stack[sp++] = g;
			}
			break;
		case 0xb4:
			if (sp > 0) {
				g = stack[--sp];
			}
			break;
		/* local */
		case 0x08:
			if (nusages < HID_FIELD_USAGES) {
				usages[nusages++] = bytes == 4 ? v : (uint32_t)g.page << 16 | v;
			}
			break;
		case 0x18:
			usage_min = bytes == 4 ? v : (uint32_t)g.page << 16 | v;
			have_min = true;
			break;
		case 0x28:
			usage_max = bytes == 4 ? v : (uint32_t)g.page << 16 | v;
			have_max = true;
			break;
		default:
			break;
		}
	}
	/* usages kept as page << 16 | usage; a field's page is its first usage's */
	for (unsigned i = 0; i < layout->nfields; i++) {
		struct hid_field *f = &layout->field[i];
		uint32_t first = f->nusages != 0 ? f->usages[0] : f->usage_min <= f->usage_max ? f->usage_min : 0;

		if (first > 0xffff) {
			f->page = (uint16_t)(first >> 16);
		}
	}
	return true;
}

/* the VALUE-th value of field F in REPORT (its bytes after the ID, LENGTH of them); false past its end */
static inline bool
hid_value(const struct hid_field *f, unsigned index, const uint8_t *report, unsigned length, int32_t *value)
{
	unsigned bit = f->bit + index * f->size;
	uint64_t v = 0;

	if (bit + f->size > length * 8) {
		return false;
	}
	for (unsigned i = 0; i < f->size; i++) {
		unsigned b = bit + i;

		v |= (uint64_t)((report[b / 8] >> (b % 8)) & 1) << i;
	}
	if (f->logical_min < 0 && f->size < 32 && (v >> (f->size - 1)) & 1) {
		v |= ~0ull << f->size;          /* (signed) */
	}
	*value = (int32_t)v;
	return true;
}

/* the usage (page << 16 | usage) of the INDEX-th variable of field F, or what array value VALUE names; 0: none */
static inline uint32_t
hid_usage(const struct hid_field *f, unsigned index, int32_t value)
{
	unsigned n;

	if (f->array) {
		if (value < f->logical_min || value > f->logical_max) {
			return 0;
		}
		n = (unsigned)(value - f->logical_min);
	} else {
		n = index;
	}
	if (f->nusages != 0) {
		return n < f->nusages ? f->usages[n] : f->usages[f->nusages - 1];
	}
	if (f->usage_min <= f->usage_max && f->usage_min + n <= f->usage_max) {
		return (f->usage_min > 0xffff ? 0 : (uint32_t)f->page << 16) | (f->usage_min + n);
	}
	return 0;
}

/*
 * The keys held in REPORT (with its ID first when the device has IDs), as usages page << 16 | usage, into KEYS (at most
 * ROOM): every variable of one bit that is 1 and every array value that names a usage, of the pages that are keys or
 * buttons -- keyboard 7, buttons 9, consumer 0xc. Returns how many, or -1 for a report the layout has no fields of.
 */
static inline int
hid_keys(const struct hid_device_layout *layout, const uint8_t *report, unsigned length, uint32_t *keys, unsigned room)
{
	uint8_t id = 0;
	unsigned n = 0;
	bool any = false;

	if (layout->has_ids) {
		if (length == 0) {
			return -1;
		}
		id = report[0];
		report++;
		length--;
	}
	for (unsigned i = 0; i < layout->nfields; i++) {
		const struct hid_field *f = &layout->field[i];

		if (f->report != id || f->constant) {
			continue;
		}
		any = true;
		if (f->page != 0x07 && f->page != 0x09 && f->page != 0x0c) {
			continue;
		}
		for (unsigned k = 0; k < f->count; k++) {
			int32_t value;
			uint32_t usage;

			if (!hid_value(f, k, report, length, &value)) {
				break;
			}
			if (!f->array && (f->size != 1 || value == 0)) {
				continue;
			}
			usage = hid_usage(f, k, value);
			if ((usage & 0xffff) == 0 || (f->page == 0x07 && (usage & 0xffff) <= 3)) {
				continue;               /* none, or a keyboard's "error" usages */
			}
			if (n < room) {
				keys[n++] = usage;
			}
		}
	}
	return any ? (int)n : -1;
}

#endif /* HID_PARSE_H */
