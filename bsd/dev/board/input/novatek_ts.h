/*
 * Novatek's NT36xxx touch controllers on SPI (NT36523, NT36672, NT36675): what their registers are, the firmware file,
 * and their reports. Nothing of a bus: bsd/dev/board/input/touch_spi.c carries the bytes.
 *
 * These are one chip with the panel's driver and keep no firmware: whoever starts them puts it in their memory first,
 * from the file the phone's vendor partition has. The chip checks what arrived against the file's own checksums.
 *
 * Protocol facts: the vendor's nt36xxx_spi driver as Xiaomi publishes it (MiCode Xiaomi_Kernel_OpenSource, surya-q-oss,
 * drivers/input/touchscreen/nt36xxx_spi).
 */
#ifndef DARWIN_NOVATEK_TS_H
#define DARWIN_NOVATEK_TS_H

#include "touch_frame.h"

/*
 * A register is reached through a window of 128 bytes: 0xff and bits 22..7 of its address choose the window, then a
 * byte with the low seven bits, bit 7 for a write.  A read's data follows that byte and one more.
 */
#define NVT_WINDOW              0xff
#define NVT_WRITE               0x80
#define NVT_READ_PREFIX         2
#define NVT_ADDRESS_LIMIT       (1u << 23)

/* where every one of them is started anew and may be read before it runs; the board file's novatek-registers say others */
#define NVT_RESET_REGISTER      0x3f0fe
#define NVT_FAST_READ_REGISTER  0x3f310
#define NVT_RESET_TO_BOOTLOADER 0x69

/* the two places the identity is, by chip */
#define NVT_IDENTITY_FIRST      0x1f64e
#define NVT_IDENTITY_SECOND     0x3f004
#define NVT_IDENTITY_BYTES      6

/* in the block the chip and its host talk through (nvt_chip.events) */
#define NVT_EVENTS_HOST_COMMAND 0x50
#define NVT_EVENTS_STATE        0x60            /* how far the firmware has started */
#define NVT_EVENTS_INFO         0x78
#define NVT_COMMAND_CHECK_FIRMWARE 0xae
#define NVT_STATE_STARTED       0xa0
#define NVT_STATE_RUNNING       0xa3
#define NVT_STATE_LAST          0xaf

/* ... and the registers the bootloader takes the firmware's whereabouts from, the same in all of these */
#define NVT_BOOT_READY          0x3f10d
#define NVT_ILM_SUM             0x3f100
#define NVT_DLM_SUM             0x3f104
#define NVT_ILM_ADDRESS         0x3f128
#define NVT_DLM_ADDRESS         0x3f12c
#define NVT_ILM_LENGTH          0x3f118
#define NVT_DLM_LENGTH          0x3f130
#define NVT_CHECK_ENABLE        0x3f30e         /* bit 7 */

struct nvt_chip {
	const char *name;
	uint8_t identity[NVT_IDENTITY_BYTES], known[NVT_IDENTITY_BYTES];        /* (known: the bytes that have to agree) */
	uint32_t events;
	uint8_t length_bytes;                   /* of the two length registers */
};

static const struct nvt_chip nvt_chips[] = {
	/* the NT36672's generations have one number, and the first byte tells them apart */
	{ "NT36672A", { 0x0a, 0, 0, 0x72, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 }, 0x21c00, 2 },
	{ "NT36672A", { 0x0b, 0, 0, 0x72, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 }, 0x21c00, 2 },
	{ "NT36672C", { 0x0c, 0, 0, 0x72, 0x66, 0x03 }, { 1, 0, 0, 1, 1, 1 }, 0x22d00, 3 },
	{ "NT36675", { 0, 0, 0, 0x75, 0x66, 0x03 }, { 0, 0, 0, 1, 1, 1 }, 0x22d00, 3 },
	{ "NT36523", { 0, 0, 0, 0x23, 0x65, 0x03 }, { 0, 0, 0, 1, 1, 1 }, 0x2fe00, 3 },
};

/* the chip of that identity; NULL: none of these */
static const struct nvt_chip *
nvt_chip_of(const uint8_t *identity)
{
	for (unsigned i = 0; i < sizeof(nvt_chips) / sizeof(nvt_chips[0]); i++) {
		unsigned same = 0;

		for (unsigned k = 0; k < NVT_IDENTITY_BYTES; k++) {
			same += !nvt_chips[i].known[k] || nvt_chips[i].identity[k] == identity[k];
		}
		if (same == NVT_IDENTITY_BYTES) {
			return &nvt_chips[i];
		}
	}
	return NULL;
}

/*
 * The firmware file: at 0 and 12 the instruction and the data memory's parts (where in the file, where in the chip, how
 * long), their checksums at 24 and 28; from 48 to the header's end more parts, 16 bytes each (where in the chip, how
 * long, where in the file, checksum); and, where byte 40 says so, overlays listed the same way at the data part's start.
 */
#define NVT_PARTS_MOST          48

struct nvt_part {
	uint32_t from, to, length;
};

struct nvt_firmware {
	unsigned count;
	struct nvt_part part[NVT_PARTS_MOST];   /* the first two: the instruction memory's and the data memory's */
	uint32_t sum[2];                        /* theirs */
};

static uint32_t
nvt_le32(const uint8_t *at)
{
	return at[0] | (uint32_t)at[1] << 8 | (uint32_t)at[2] << 16 | (uint32_t)at[3] << 24;
}

/* A part taken in, if it is inside the file and the chip. (As the vendor's driver does, one byte more than the length
 * said is sent: the length registers and the file's checksums count from 0.) */
static bool
nvt_part(struct nvt_firmware *firmware, uint64_t size, uint32_t from, uint32_t to, uint32_t length)
{
	if (length == 0) {
		return firmware->count >= 2;    /* (an empty entry of the list; the first two are needed) */
	}
	if (firmware->count == NVT_PARTS_MOST || (uint64_t)from + length + 1 > size ||
	    (uint64_t)to + length + 1 > NVT_ADDRESS_LIMIT) {
		return false;
	}
	firmware->part[firmware->count++] = (struct nvt_part){ from, to, length };
	return true;
}

/* NULL: the file is one, and `firmware' says what goes where; else what is wrong with it */
static const char *
nvt_firmware_read(const uint8_t *file, uint64_t size, struct nvt_firmware *firmware)
{
	uint32_t end, overlays;

	firmware->count = 0;
	if (size < 4096 || size > 1 << 20) {
		return "not the size of one";
	}
	end = nvt_le32(file);
	if (end < 0x30 || end > 0x30 + 16 * NVT_PARTS_MOST || end > size) {
		return "no header";
	}
	if (!nvt_part(firmware, size, end, nvt_le32(file + 4), nvt_le32(file + 8)) ||
	    !nvt_part(firmware, size, nvt_le32(file + 12), nvt_le32(file + 16), nvt_le32(file + 20))) {
		return "its program or its data lies outside the file";
	}
	firmware->sum[0] = nvt_le32(file + 24);
	firmware->sum[1] = nvt_le32(file + 28);
	for (uint32_t at = 0x30; at + 16 <= end; at += 16) {
		if (!nvt_part(firmware, size, nvt_le32(file + at + 8), nvt_le32(file + at), nvt_le32(file + at + 4))) {
			return "a part of it lies outside the file";
		}
	}
	overlays = file[0x28] & 0x10 ? file[0x28] & 0xf : 0;
	for (uint32_t i = 0; i < overlays; i++) {
		uint64_t at = (uint64_t)firmware->part[1].from + 16 * i;

		if (at + 16 > size || !nvt_part(firmware, size, nvt_le32(file + at + 8), nvt_le32(file + at), nvt_le32(file + at + 4))) {
			return "an overlay of it lies outside the file";
		}
	}
	return NULL;
}

/* What the running firmware says of itself: a version and its complement, then the largest coordinates. */
#define NVT_INFO_BYTES          8

static bool
nvt_info(const uint8_t *info, uint8_t *revision, uint32_t *max_x, uint32_t *max_y)
{
	if ((uint8_t)(info[0] + info[1]) != 0xff) {
		return false;
	}
	*revision = info[0];
	*max_x = (uint32_t)info[4] << 8 | info[5];
	*max_y = (uint32_t)info[6] << 8 | info[7];
	return *max_x > 1 && *max_y > 1;
}

/* A report: ten places of six bytes, each a finger's number and state, 12 bits of x and of y, width and pressure. */
#define NVT_REPORT_BYTES        (6 * TOUCH_CONTACTS)

enum nvt_says { NVT_FINGERS, NVT_NONSENSE, NVT_FIRMWARE_GONE };

static enum nvt_says
nvt_report(const uint8_t *report, uint32_t max_x, uint32_t max_y, struct touch_frame *frame)
{
	struct touch_frame result = { 0 };
	unsigned same = 1;

	while (same < NVT_REPORT_BYTES && report[same] == report[0]) {
		same++;
	}
	if (same == NVT_REPORT_BYTES && (report[0] == 0x77 || report[0] == 0xfd || report[0] == 0xfe)) {
		return NVT_FIRMWARE_GONE;       /* (the chip was reset under it, or its watchdog has stopped it) */
	}
	for (unsigned i = 0; i < TOUCH_CONTACTS; i++) {
		const uint8_t *at = report + 6 * i;
		unsigned finger = at[0] >> 3, state = at[0] & 7;
		uint32_t x = (uint32_t)at[1] << 4 | at[3] >> 4, y = (uint32_t)at[2] << 4 | (at[3] & 0xf);

		if (finger == 0 || finger > TOUCH_CONTACTS || (state != 1 && state != 2)) {
			continue;                       /* (an empty place) */
		}
		if (x > max_x || y > max_y || (result.active >> (finger - 1) & 1)) {
			return NVT_NONSENSE;
		}
		result.active |= (uint16_t)(1u << (finger - 1));
		result.x[finger - 1] = x;
		result.y[finger - 1] = y;
	}
	*frame = result;
	return NVT_FINGERS;
}

#endif /* DARWIN_NOVATEK_TS_H */
