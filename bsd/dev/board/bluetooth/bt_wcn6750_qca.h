/*
 * Bluetooth: the firmware a Qualcomm controller is given before it is used -- its patch to the ROM ("rampatch") and
 * its configuration (NVM) -- as the files the phone's Android has (/vendor/bt_firmware/image: msbtfw11.mbn, msnv11.bin
 * on a WCN6750), and the commands that carry them and the answers to them. Pure: no hardware, no locks; bsd/dev/board/bluetooth/bt_uart.c
 * sends what is made here and hands back what the controller answers, and tests/bt_wcn6750_test.c runs these on a host.
 *
 * Qualcomm's protocol as Linux's drivers/bluetooth/btqca.c speaks it, for the chips from the WCN3991 on (the WCN6750
 * among them), which answer a vendor command of theirs with a Command Complete whose parameters are a response code
 * and the request's own sub-command, then what it says:
 *   - a TLV file: one header word, its type in the low byte (1 the patch, 2 the NVM, 4 a set of them) and the length
 *     of what follows in the three above; a TLV patch's own header says, among the rest, its "download mode": which
 *     answers the controller leaves out while the segments come;
 *   - an ELF file (.mbn, the WCN6750's patch): sent as it is, and the controller answers only its last segment (Linux:
 *     QCA_SKIP_EVT_VSE_CC for ELF_TYPE_PATCH);
 *   - either goes in segments of at most 243 bytes, each the vendor command 0xfc00 with the sub-command 0x1e (TLV
 *     request), the segment's length, and the segment; the last segment is answered whatever the mode says.
 * Before the patch a WCN6750 is sent the patch configuration (0xfc00, sub-command 0x28); after the NVM its own logging
 * is turned off (0xfc17), then HCI_Reset.
 *
 * The NVM is the phone's, changed as Linux changes it, for what the host side does (bt_qca_nvm_fit): the UART's speed
 * after the NVM (tag 17) the one the host runs at; in-band sleep (tag 17) and deep sleep (tag 27) off, as this host
 * speaks no in-band sleep protocol and could not wake a controller that sleeps; and its address (tag 2) the one Darwin
 * is given for it. And one bit as linux-firmware's msnv11.bin for the same chip has it (the sc7280 boards, whose Wi-Fi
 * is ath11k's, as here): tag 161's first word, bit 17, set in the phone's file (0x000ff001) and clear in that one
 * (0x000df003). Set, the Wi-Fi of the same chip stopped hearing 5 GHz the moment it began to join a network while
 * the patch ran, and never joined (hakios-sm7325 logs 140525, 141224, 152406, 153051); Android's own Wi-Fi driver
 * copes with it, ath11k does not. Found by halves on the phone: no NVM, the Wi-Fi joined; the phone's with tags
 * 153, 154 and 161 as linux-firmware's, it joined; 161 alone, it joined; this bit alone, it joined (logs 153440,
 * 153740, 153950, 154213).
 *
 * (From xnu-kernel-qcom's bsd/dev/board/bluetooth/bt_qca.h, by the same authors as Darwin; there the ELF patch was waited on
 * segment by segment and the NVM sent unchanged, which on this phone's file would have switched the controller to
 * 3.2 Mbit/s under a host at 115200.)
 */
#ifndef BOARD_BT_WCN6750_QCA_H
#define BOARD_BT_WCN6750_QCA_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#ifdef KERNEL
#include <libkern/libkern.h>    /* snprintf */
#else
#include <stdio.h>
#endif

#define BT_QCA_SEGMENT          243u    /* the most a segment carries */
#define BT_QCA_TLV_REQUEST      0x1e    /* the sub-command of 0xfc00 that carries a segment */
#define BT_QCA_VERSION_REQUEST  0x19    /* ... that asks for the version */
#define BT_QCA_PATCH_CONFIG     0x28    /* ... that comes before a WCN6750's patch */
#define BT_QCA_OPCODE           0xfc00u /* EDL: Qualcomm's vendor command */
#define BT_QCA_LOGGING_OPCODE   0xfc17u /* the controller's own logging: sub-command 0x14, then 0 (off) */
#define BT_QCA_BAUD_OPCODE      0xfc48u /* the UART's speed: one byte, BT_QCA_BAUD_* */
#define BT_QCA_COMMAND_MOST     (4 + 2 + BT_QCA_SEGMENT)        /* a segment's H4 command, whole */

/* The UART speeds a Qualcomm controller is told by number (btqca.h, enum qca_baudrate) */
#define BT_QCA_BAUD_115200      0
#define BT_QCA_BAUD_3000000     14
#define BT_QCA_BAUD_3200000     17

enum bt_qca_kind {
	BT_QCA_NOT_ONE = 0,             /* a file that is none of these, or one that says it is longer than it is */
	BT_QCA_PATCH,                   /* a TLV patch (type 1) */
	BT_QCA_NVM,                     /* a TLV configuration (type 2, or 4 around a 2) */
	BT_QCA_ELF,                     /* an ELF patch (.mbn) */
};

/* Which answers the controller leaves out while a patch's segments come (a TLV patch's download mode) */
#define BT_QCA_ANSWERS_ALL      0       /* none: each segment is answered */
#define BT_QCA_NO_VENDOR_EVENT  1       /* no vendor event */
#define BT_QCA_NO_COMPLETE      2       /* no Command Complete */
#define BT_QCA_NO_EITHER        3       /* neither: the last segment alone is answered */

struct bt_qca_file {
	enum bt_qca_kind kind;
	uint8_t mode;                   /* BT_QCA_ANSWERS_ALL ... BT_QCA_NO_EITHER */
	uint16_t product, rom_build, patch_version;     /* a TLV patch's header says them; 0 otherwise */
};

static inline uint32_t
bt_qca_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/*
 * What DATA, SIZE bytes long, is: a TLV patch or configuration whose header's length is what follows it, or an ELF file
 * of at least its identification. A TLV patch's header (after the word: total size, data length, format version,
 * signature, download mode, reserved, product, ROM build, patch version) is read for the download mode and the
 * versions, which are said in the log.
 */
static inline struct bt_qca_file
bt_qca_identify(const uint8_t *data, uint32_t size)
{
	struct bt_qca_file f = { BT_QCA_NOT_ONE, BT_QCA_ANSWERS_ALL, 0, 0, 0 };
	uint32_t word, length;

	if (data == NULL) {
		return f;
	}
	if (size >= 16 && data[0] == 0x7f && data[1] == 'E' && data[2] == 'L' && data[3] == 'F') {
		f.kind = BT_QCA_ELF;
		f.mode = BT_QCA_NO_EITHER;
		return f;
	}
	if (size < 4) {
		return f;
	}
	word = bt_qca_le32(data);
	length = word >> 8;
	if (length == 0 || length > size - 4) {
		return f;
	}
	switch (word & 0xff) {
	case 1:
		if (length < 22) {
			return f;       /* (no room for the patch's own header) */
		}
		f.kind = BT_QCA_PATCH;
		f.mode = data[4 + 10] <= BT_QCA_NO_EITHER ? data[4 + 10] : BT_QCA_ANSWERS_ALL;
		f.product = (uint16_t)(data[4 + 12] | data[4 + 13] << 8);
		f.rom_build = (uint16_t)(data[4 + 14] | data[4 + 15] << 8);
		f.patch_version = (uint16_t)(data[4 + 16] | data[4 + 17] << 8);
		return f;
	case 2:
	case 4:
		f.kind = BT_QCA_NVM;
		return f;
	default:
		return f;
	}
}

/* How many segments a file of SIZE bytes goes in */
static inline uint32_t
bt_qca_segments(uint32_t size)
{
	return (size + BT_QCA_SEGMENT - 1) / BT_QCA_SEGMENT;
}

/* A vendor command OPCODE with LENGTH bytes of PARAMETERS, as H4, into COMMAND (ROOM bytes): its length, 0: no room */
static inline unsigned
bt_qca_command(uint8_t *command, unsigned room, uint16_t opcode, const uint8_t *parameters, unsigned length)
{
	if (length > 255 || room < 4 + length) {
		return 0;
	}
	command[0] = 1;                                 /* H4: a command */
	command[1] = (uint8_t)opcode;
	command[2] = (uint8_t)(opcode >> 8);
	command[3] = (uint8_t)length;
	if (length != 0) {
		memcpy(command + 4, parameters, length);
	}
	return 4 + length;
}

/*
 * The H4 command that carries segment NUMBER of DATA (SIZE bytes), into COMMAND (ROOM bytes): its length, 0 when there
 * is no such segment or no room for it.
 */
static inline unsigned
bt_qca_segment(uint8_t *command, unsigned room, const uint8_t *data, uint32_t size, uint32_t number)
{
	uint32_t at = number * BT_QCA_SEGMENT, length;

	if (number >= bt_qca_segments(size)) {
		return 0;
	}
	length = size - at < BT_QCA_SEGMENT ? size - at : BT_QCA_SEGMENT;
	if (room < 6 + length) {
		return 0;
	}
	command[0] = 1;
	command[1] = (uint8_t)BT_QCA_OPCODE;
	command[2] = (uint8_t)(BT_QCA_OPCODE >> 8);
	command[3] = (uint8_t)(2 + length);
	command[4] = BT_QCA_TLV_REQUEST;
	command[5] = (uint8_t)length;
	memcpy(command + 6, data + at, length);
	return 6 + length;
}

/* Is segment NUMBER of a file of SIZE bytes answered, in MODE? (the last always is) */
static inline bool
bt_qca_answered(uint8_t mode, uint32_t size, uint32_t number)
{
	return mode == BT_QCA_ANSWERS_ALL || mode == BT_QCA_NO_COMPLETE || number + 1 >= bt_qca_segments(size);
}

/*
 * The parameters of the controller's answer to a vendor command of Qualcomm's with sub-command REQUEST, in EVENT (an
 * H4 packet of N bytes): the offset of what follows the response code and the request, and the response code in
 * *CODE; 0 when the event is no such answer (another event, which the caller passes over). Two forms: a Command
 * Complete of OPCODE (the WCN3991 on): 04 0e length credits opcode(2) code request ...; and the older chips' vendor
 * event: 04 ff length code request ...
 */
static inline unsigned
bt_qca_answer(const uint8_t *event, unsigned n, uint16_t opcode, uint8_t request, uint8_t *code)
{
	if (n >= 8 && event[0] == 4 && event[1] == 0x0e && event[2] >= 5 && 3u + event[2] <= n &&
	    event[4] == (uint8_t)opcode && event[5] == (uint8_t)(opcode >> 8) && event[7] == request) {
		*code = event[6];
		return 8;
	}
	if (n >= 5 && event[0] == 4 && event[1] == 0xff && event[2] >= 2 && 3u + event[2] <= n && event[4] == request) {
		*code = event[3];
		return 5;
	}
	return 0;
}

/*
 * What the controller's EVENT (an H4 packet of N bytes) says of a segment: 1 taken, -1 refused (its code), 0 not an
 * answer to a segment at all.
 */
static inline int
bt_qca_segment_answer(const uint8_t *event, unsigned n)
{
	uint8_t code = 0xff;

	if (bt_qca_answer(event, n, BT_QCA_OPCODE, BT_QCA_TLV_REQUEST, &code) == 0) {
		/* a Command Complete of 0xfc00 with nothing after its status: the older chips' plain answer */
		if (n == 7 && event[0] == 4 && event[1] == 0x0e && event[2] == 4 && event[4] == (uint8_t)BT_QCA_OPCODE &&
		    event[5] == (uint8_t)(BT_QCA_OPCODE >> 8)) {
			return event[6] == 0 ? 1 : -1;
		}
		return 0;
	}
	return code == 0 ? 1 : -1;
}

struct bt_qca_version {
	uint32_t product, soc_id;
	uint16_t patch, rom;
};

/*
 * The answer to the version request (0xfc00, 0x19): true and *V when EVENT is it. In a Command Complete (the WCN3991
 * on) one byte more comes before the version (btqca.c: rlen + 1, edl->data + 1) -- a WCN6750 says 0x0c there.
 */
static inline bool
bt_qca_version_answer(const uint8_t *event, unsigned n, struct bt_qca_version *v)
{
	uint8_t code = 0xff;
	unsigned at = bt_qca_answer(event, n, BT_QCA_OPCODE, BT_QCA_VERSION_REQUEST, &code);

	if (at == 8) {
		at++;
	}
	if (at == 0 || code != 0 || n < at + 12) {
		return false;
	}
	v->product = bt_qca_le32(event + at);
	v->patch = (uint16_t)(event[at + 4] | event[at + 5] << 8);
	v->rom = (uint16_t)(event[at + 6] | event[at + 7] << 8);
	v->soc_id = bt_qca_le32(event + at + 8);
	return true;
}

/* The two hexadecimal digits of the firmware's file names (msbtfw%02x.mbn, msnv%02x.bin), from the ROM version */
static inline uint8_t
bt_qca_rom_digits(const struct bt_qca_version *v)
{
	return (uint8_t)(((v->rom & 0x0f00) >> 4) | (v->rom & 0x000f));
}

/*
 * The phone's NVM, NVM (SIZE bytes, a copy that may be changed), made fit for this host as bsd/dev/board/bluetooth/bt_uart.c drives the
 * controller: tag 17 (the HCI transport's settings) with in-band sleep off and the UART's speed BAUD (BT_QCA_BAUD_*),
 * tag 27 (deep sleep) off, tag 2 the address ADDRESS (as Darwin writes it, most significant byte first; NULL: left as
 * it is). What was changed is written into SAID (ROOM bytes). The number of tags changed, -1 when the file is not an
 * NVM this understands (nothing is changed then).
 */
#define BT_QCA_NVM_KEEP_DEEP_SLEEP 0x1u     /* (bt_qca_nvm_fit's LEAVE) tag 27 left as the file has it */

static inline int
bt_qca_nvm_fit(uint8_t *nvm, uint32_t size, uint8_t baud, const uint8_t *address, char *said, unsigned room, unsigned leave)
{
	uint32_t word, length, at = 4, i = 0;
	int changed = 0;
	unsigned used = 0;

	if (said != NULL && room != 0) {
		said[0] = 0;
	}
	if (nvm == NULL || size < 4) {
		return -1;
	}
	word = bt_qca_le32(nvm);
	length = word >> 8;
	if ((word & 0xff) == 4) {               /* a set: the first of its NVMs, as Linux takes it */
		if (size < 8) {
			return -1;
		}
		word = bt_qca_le32(nvm + 4);
		length = word >> 8;
		at = 8;
	}
	if ((word & 0xff) != 2 || length > size - at) {
		return -1;
	}
	/* tags: an id and a length (16 bits each), 8 bytes reserved, then the length's bytes */
	while (i + 12 <= length) {
		uint8_t *tag = nvm + at + i;
		uint16_t id = (uint16_t)(tag[0] | tag[1] << 8), n = (uint16_t)(tag[2] | tag[3] << 8);
		uint8_t *data = tag + 12;

		if (i + 12 + n > length) {
			return -1;
		}
		if (id == 17 && n >= 2) {
			uint8_t before0 = data[0], before1 = data[1];

			data[0] &= (uint8_t)~0x80;
			data[1] = baud;
			if (data[0] != before0 || data[1] != before1) {
				changed++;
			}
			if (said != NULL && used < room) {
				used += (unsigned)snprintf(said + used, room - used, "tag 17 (transport) %02x %02x -> %02x %02x; ",
				    before0, before1, data[0], data[1]);
			}
		} else if (id == 27 && n >= 1 && !(leave & BT_QCA_NVM_KEEP_DEEP_SLEEP)) {
			uint8_t before = data[0];

			data[0] &= (uint8_t)~0x01;
			changed += data[0] != before;
			if (said != NULL && used < room) {
				used += (unsigned)snprintf(said + used, room - used, "tag 27 (deep sleep) %02x -> %02x; ", before, data[0]);
			}
		} else if (id == 161 && n >= 4) {
			uint32_t before = bt_qca_le32(data), after = before & ~(1u << 17);

			data[2] = (uint8_t)(after >> 16);
			changed += after != before;
			if (said != NULL && used < room) {
				used += (unsigned)snprintf(said + used, room - used, "tag 161 %#x -> %#x (bit 17: the Wi-Fi's 5 GHz); ", before,
				    after);
			}
		} else if (id == 2 && n == 6 && address != NULL) {
			uint8_t before[6];

			memcpy(before, data, 6);
			for (unsigned k = 0; k < 6; k++) {
				data[k] = address[5 - k];       /* (the NVM has it least significant byte first) */
			}
			changed += memcmp(before, data, 6) != 0;
			if (said != NULL && used < room) {
				used += (unsigned)snprintf(said + used, room - used, "tag 2 (address) %02x:%02x:%02x:%02x:%02x:%02x -> "
				    "%02x:%02x:%02x:%02x:%02x:%02x; ", before[5], before[4], before[3], before[2], before[1], before[0],
				    address[0], address[1], address[2], address[3], address[4], address[5]);
			}
		}
		i += 12 + n;
	}
	return changed;
}

#endif /* BOARD_BT_WCN6750_QCA_H */
