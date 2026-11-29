/*
 * Bluetooth between Darwin's bluetoothd and a controller that is not Apple's: H4 packets, and what has to be
 * answered or changed on the way so that bluetoothd, which was written for Broadcom's and Apple's own
 * controllers, takes the controller it finds. Pure: no hardware, no locks; board/bt_host.c does the moving,
 * and a test runs these on a host (workbench/bt_hci_test.c, workbench/bt_wcn6750_test.c).
 *
 * What bluetoothd asks and what its parsers read was found by HakiOS's MediaTek port (hakios-mt6768,
 * redwood_btsk.c / redwood_mtkbt_skel.c) and by the OnePlus Nord 2 port of iOS built on it
 * (frxncyyy/ios-denniz, piece 0721), both under the Apple Public Source License 2.0, from bluetoothd's own
 * code and the phones' logs. Darwin 27's bluetoothd opens the same things (com.apple.uart.sk.bluetooth,
 * "marconi-bt" or "bluetooth", transport-encoding, local-mac-address).
 */
#ifndef BOARD_BT_HCI_H
#define BOARD_BT_HCI_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* H4: a packet's type, then its header; 1 command, 2 ACL data, 3 SCO data, 4 event, 5 ISO data */
#define BT_H4_COMMAND           1
#define BT_H4_ACL               2
#define BT_H4_SCO               3
#define BT_H4_EVENT             4
#define BT_H4_ISO               5
#define BT_H4_MOST              (5 + 0x3fff)    /* the longest packet there is (ISO) */

/* What is answered or changed, a bit each (bt_quirks=, default BT_Q_DEFAULT) */
#define BT_Q_VENDOR             0x01u   /* Broadcom's and Apple's vendor commands (OGF 0x3f) answered done, with the data
                                         * bluetoothd's parsers read after the status; never sent to the controller */
#define BT_Q_ERRDATA            0x02u   /* Read/Write Default Erroneous Data Reporting answered (the controller may not have it:
                                         * bluetoothd's HCI initialisation ends with it, and fails without it) */
#define BT_Q_LE_COMMANDS        0x04u   /* Read Local Supported Commands: the LE commands bluetoothd counts on, and the two above, said */
#define BT_Q_VENDOR_EVENTS      0x08u   /* the controller's own vendor events (0xff) not handed on: bluetoothd takes them for Broadcom's */
#define BT_Q_LEGACY_LE          0x10u   /* LE Read Periodic Advertiser List Size answered: the one extended-advertising command of the
                                         * initialisation, after which a controller may refuse legacy LE scanning (Core 5.x, Vol 4 E 3.1.1) */
#define BT_Q_DEBUG_LOG          0x20u   /* a Qualcomm controller's own log, ACL packets on handle 0x2edc (Linux's hci_qca.c, QCA_DEBUG_HANDLE),
                                         * not handed on: bluetoothd would take them for a connection's data */
#define BT_Q_SCAN               0x40u   /* Broadcom's multi-core LE scan (0xfe37, 0xfe29) carried out as HCI's extended scan
                                         * (0x2041, 0x2042): bt_translate */
#define BT_Q_ADV_ADDRESS        0x80u   /* an advertising set's random address asked for before the set is made kept, and given it once it
                                         * is (bt_adv_*) */
#define BT_Q_DEFAULT            (BT_Q_VENDOR | BT_Q_ERRDATA | BT_Q_LE_COMMANDS | BT_Q_VENDOR_EVENTS | BT_Q_LEGACY_LE | BT_Q_DEBUG_LOG | \
                                 BT_Q_SCAN | BT_Q_ADV_ADDRESS)

/* A whole packet's length from its first bytes: 0 while there are too few of them to say, or for a type there is not */
static inline unsigned
bt_h4_length(const uint8_t *b, unsigned have)
{
	if (have < 1) {
		return 0;
	}
	switch (b[0]) {
	case BT_H4_COMMAND:
	case BT_H4_SCO:
		return have >= 4 ? 4u + b[3] : 0;
	case BT_H4_ACL:
		return have >= 5 ? 5u + (b[3] | ((unsigned)b[4] << 8)) : 0;
	case BT_H4_EVENT:
		return have >= 3 ? 3u + b[2] : 0;
	case BT_H4_ISO:
		return have >= 5 ? 5u + ((b[3] | ((unsigned)b[4] << 8)) & 0x3fff) : 0;
	default:
		return 0;
	}
}

/*
 * What a host wrote, a run of bytes in a queue of ROOM: the length of the whole packet at its head; 0 while it is not
 * all there yet; -1 when the run cannot be a host's packets (an event, which only a controller sends; a type there is
 * not; a packet longer than the queue, which would never be whole there) and is to be thrown away.
 */
static inline int
bt_h4_from_host(const uint8_t *q, unsigned have, unsigned room)
{
	unsigned n = bt_h4_length(q, have);

	if (have == 0) {
		return 0;
	}
	if (q[0] == BT_H4_EVENT || (have >= 5 && n == 0) || n > room) {
		return -1;
	}
	return n <= have ? (int)n : 0;           /* (n is 0 while its header is not all there) */
}

/* a command's opcode (H4 type 1), 0 for anything else */
static inline uint16_t
bt_opcode(const uint8_t *c, unsigned n)
{
	return n >= 4 && c[0] == BT_H4_COMMAND ? (uint16_t)(c[1] | (c[2] << 8)) : 0;
}

/* Command Complete for OPCODE with status 0 and DATA zero bytes after it, the first FIRST: into EVENT, its length */
static inline unsigned
bt_command_complete(uint8_t *event, unsigned room, uint16_t opcode, unsigned data, int first)
{
	if (room < 7 + data || data > 255 - 4) {
		return 0;
	}
	event[0] = BT_H4_EVENT;
	event[1] = 0x0e;
	event[2] = (uint8_t)(4 + data);
	event[3] = 1;                           /* (the controller may take one more command) */
	event[4] = (uint8_t)opcode;
	event[5] = (uint8_t)(opcode >> 8);
	event[6] = 0;
	memset(event + 7, 0, data);
	if (data != 0 && first >= 0) {
		event[7] = (uint8_t)first;
	}
	return 7 + data;
}

/*
 * What bluetoothd (Darwin 27, MobileBluetooth-2701.7.1) reads after the status of a vendor command's answer, for the
 * Broadcom ("BCM", "SRS") commands it sends a controller that is not Apple's own: each sender hands
 * OI_HCI_VendorCmd (bluetoothd+0x61e0c) its OCF, its parameters (the first a sub-command, for the families that have
 * them) and the parser of the answer; a parser of the status alone reads nothing more, _BCM_ByteStreamEventParser drops
 * the command unless more than one byte follows (bluetoothd then leaves: "VSC stall detected"), and the others assert
 * ByteStream_NumReadBytesAvail(*pBs) >= N for what they read -- the sum of those is the length here (a parser that
 * reads less than a longer answer leaves the rest). Byte streams get sixteen, as the MediaTek port gave 0xfce2/0x15.
 * Made from bluetoothd's code by a script (every call of OI_HCI_VendorCmd, its OCF, first parameter byte and parser);
 * a sub-command of -1 is any. Apple's own controllers' commands ("ACI") are not here: bluetoothd does not send them to
 * this one. Anything not here: the status alone.
 */
struct bt_vendor_answer {
	uint16_t opcode;
	int16_t sub;
	uint16_t length;
};

static const struct bt_vendor_answer bt_vendor_answers[] = {
{ 0xfc48,   -1,   3 },	/* _BCM_ReadRawRSSI */
	{ 0xfc4d,   -1,  16 },	/* _BCM_ReadControllerRam */
	{ 0xfc61,   -1,   3 },	/* _SRS_ReadRawRSSI */
	{ 0xfce2, 0x05,   1 },	/* _BCM_OlympicReadWBSSupport */
	{ 0xfce2, 0x0a,   1 },	/* _BCM_OlympicReadLESettings */
	{ 0xfce2, 0x0d,   8 },	/* _BCM_OlympicReadProfilingStats */
	{ 0xfce2, 0x13,  16 },	/* _BCM_OlympicCountryCodeSel */
	{ 0xfce2, 0x15,  16 },	/* _BCM_OlympicAntennaPreference */
	{ 0xfce2, 0x2c,  16 },	/* _BCM_OlympicSetExtendedScanLimits */
	{ 0xfce2, 0x2d,   4 },	/* _BCM_OlympicGetExtendedAdvNumDropped */
	{ 0xfce2, 0x2e,  16 },	/* _BCM_OlympicSetExtendedAdvLimits */
	{ 0xfce2, 0x2f,  16 },	/* _BCM_OlympicSetExtendedAdvPhyOptions */
	{ 0xfce2, 0x31,  16 },	/* _BCM_OlympicSetExtendedScanBuffers */
	{ 0xfce2, 0x36,  16 },	/* _BCM_OlympicRetainDuplicatesOnLeScanStart */
	{ 0xfce2, 0x39,  16 },	/* _BCM_OlympicSetHIDLatencyStats */
	{ 0xfce2, 0x3d,  16 },	/* _BCM_OlympicCountryCodeSelMultiBand */
	{ 0xfce2, 0x40,  16 },	/* _BCM_OlympicSetLMPHalt */
	{ 0xfce2, 0x42,  16 },	/* _BCM_OlympicDisableDiagDebugEventWakeUpAP */
	{ 0xfce2, 0x48,  16 },	/* _BCM_EnableEnhancedRSSIStats */
	{ 0xfce2, 0x49,   6 },	/* _BCM_QueryClassicConnectionMode */
	{ 0xfce9, 0x0c,   2 },	/* _BCM_LEMetaTrackSensor */
	{ 0xfce9, 0x10,   2 },	/* _BCM_LEMetaMatchingRulesBatched */
	{ 0xfce9, 0x11,   2 },	/* _BCM_LEMetaConfigMatchingAddressListBatched */
	{ 0xfce9, 0x12,   2 },	/* _BCM_LEMetaScanPCFBatched */
	{ 0xfce9, 0x1c,   1 },	/* _BCM_LEMetaGetZoneCapacity */
	{ 0xfce9, 0x38,   3 },	/* _BCM_LEMetaAdvMatchingRuleEnhancedV2 */
	{ 0xfce9, 0x39,   2 },	/* _BCM_LEMetaAdvMatchingRuleStatus */
	{ 0xfce9, 0x4b,   5 },	/* _BCM_LEMetaAddToFilterAcceptListWithOptionsPollStats */
	{ 0xfce9, 0x4e,   2 },	/* _BCM_LEMetaTrackSensorV2 */
	{ 0xfce9, 0x58,   2 },	/* _BCM_LEMetaTrackSensorV3 */
	{ 0xfd21,   -1,  16 },	/* _BCM_AntennaDiversity */
	{ 0xfd23, 0x0a,   1 },	/* _BCM_ReadLocalControllerCachedInfo */
	{ 0xfd48,   -1,   1 },	/* _BCM_CreateMultipleAdvInstance */
	{ 0xfd97,   -1,   1 },	/* _BCM_Load_MSFFile */
	{ 0xfdd0, 0x01,   6 },	/* _SRS_ReadProprietaryRemoteFeatures */
	{ 0xfdd0, 0x04,   4 },	/* _SRS_AdvBufReadCommand */
	{ 0xfdd0, 0x06,   9 },	/* _SRS_LEAddDeviceAcceptListPollConnectionStats */
	{ 0xfdd0, 0x0a, 141 },	/* _SRS_GetPowerStats */
	{ 0xfdda,   -1,   4 },	/* _BCM_ProprietaryLocalFeaturesEventParser (BD_VSC_READ_PROP_LOCAL_FEATURES) */
	{ 0xfdf0,   -1, 197 },	/* _BCM_OlympicReadEnhancedProfilingStats */
	{ 0xfe07,   -1,  16 },	/* _BCM_ReadPowerCapState */
	{ 0xfe08, 0x01,   3 },	/* _BCM_EpaGpioReadStatus */
	{ 0xfe0a,   -1,   6 },	/* _BCM_ReadProprietaryRemoteFeatures */
	{ 0xfe10,   -1,  16 },	/* _BCM_OlympicReadTransmitIpaEpaCounters */
	{ 0xfe2c, 0x01,   1 },	/* _BCM_AdvBufConfig */
	{ 0xfe2c, 0x02,   5 },	/* _BCM_AdvBufReadCommand */
	{ 0xfe2c, 0x03,   1 },	/* _BCM_MatchTableConfig */
	{ 0xfe2c, 0x04,   1 },	/* _BCM_MatchTableParams */
	{ 0xfe2c, 0x05,   1 },	/* _BCM_MatchBufferConfig */
	{ 0xfe2c, 0x06,   2 },	/* _BCM_MatchBufferRead */
	{ 0xfe2c, 0x07,   1 },	/* _BCM_AdvBufMatchControl */
	{ 0xfe2c, 0x0c,   1 },	/* _BCM_MatchTableExtFilterConfig */
	{ 0xfe2c, 0x0d,   4 },	/* _BCM_AdvBufExtFilterConfig */
	{ 0xfe2c, 0x0e,   1 },	/* _BCM_MatchTableExtFilterConfigV2 */
	{ 0xfe3b,   -1, 212 },	/* _BCM_LEMetaGetLPCoreStatistics */
	{ 0xfe5d,   -1,  12 },	/* _BCM_HRBReadEnhancedTransmitPowerLevel */
	{ 0xfe61,   -1,   5 },	/* _BCM_GetEssentialPowerDatabaseEntries */
	{ 0xfe64,   -1,  16 },	/* _BCM_EnhancedReadPowerCapState */
	{ 0xfe6e,   -1,   4 },	/* _BCM_SCOBufferSizeControl */
	{ 0xfe76,   -1,   8 },	/* _BCM_SPMICoexGetDebugCounters */
	{ 0xfe76, 0x01,   8 },	/* _BCM_SPMICoexResetDebugCounters */
	{ 0xfff2, 0x04,   2 },	/* _BCM_BTLEReadConnEventCounter */
};

/* The bytes after the status bluetoothd's parser reads in the answer to vendor command OP with first parameter SUB */
static inline unsigned
bt_vendor_answer_length(uint16_t op, int sub)
{
	unsigned any = 0;

	for (unsigned i = 0; i < sizeof(bt_vendor_answers) / sizeof(bt_vendor_answers[0]); i++) {
		if (bt_vendor_answers[i].opcode != op) {
			continue;
		}
		if (bt_vendor_answers[i].sub == sub) {
			return bt_vendor_answers[i].length;
		}
		if (bt_vendor_answers[i].sub == -1) {
			any = bt_vendor_answers[i].length;
		}
	}
	return any;
}

/*
 * A command bluetoothd wrote: the answer it gets from the kernel instead of the controller, into EVENT, its length;
 * 0: the command goes to the controller.
 */
static inline unsigned
bt_answer_here(const uint8_t *c, unsigned n, uint32_t quirks, uint8_t *event, unsigned room)
{
	uint16_t op = bt_opcode(c, n);

	if (op == 0) {
		return 0;
	}
	if ((op == 0x0c5a || op == 0x0c5b) && (quirks & BT_Q_ERRDATA)) {
		/* Read (0x0c5a): status, then the mode, 0, reporting off -- which is what a controller without it does */
		return bt_command_complete(event, room, op, op == 0x0c5a ? 1 : 0, 0);
	}
	if (op == 0x204a && (quirks & BT_Q_LEGACY_LE)) {
		return bt_command_complete(event, room, op, 1, 0x10);   /* (sixteen, what one such controller said itself) */
	}
	if ((op >> 10) != 0x3f || !(quirks & BT_Q_VENDOR)) {
		return 0;
	}
	/*
	 * A vendor command: done, with as many bytes after the status as bluetoothd's parser of its answer reads, zeros
	 * (bt_vendor_answer_length). 0xfd1b (the factory calibration table) has its table's number first, as the MediaTek
	 * port found (64 bytes, 0x51). (Write_BD_ADDR, 0xfc01, is among the status-only ones: the controller keeps the address
	 * the NVM gave it, which is Darwin's.)
	 */
	{
		uint8_t sub = n >= 5 ? c[4] : 0;

		if (op == 0xfd1b) {
			return bt_command_complete(event, room, op, 64, sub != 0 ? sub : 0x51);
		}
		/* (the answers of 0xfe2c, the advertising buffers and match tables, begin with the sub-command, which bluetoothd's
		 * parsers check: "SubOpcode Incorrect", and the match table it sets up for a scan taken for failed) */
		return bt_command_complete(event, room, op, bt_vendor_answer_length(op, n >= 5 ? (int)sub : -1), op == 0xfe2c ? sub : -1);
	}
}

/*
 * Scanning. bluetoothd takes this phone for an iPhone 11 and its controller for that iPhone's Broadcom chip (by the
 * device type, MGIsDeviceOfType), and scans the way that chip does, through two vendor commands of its multi-core scan
 * -- which a controller that is not Broadcom's would only be told were done, and would never scan. They are carried out
 * as HCI's own extended scan, which the controller runs (bluetoothd's senders, bluetoothd+0xe9db8 and +0xeab04):
 *   0xfe37 OlympicLESetScanParametersMultiCore: own address type, filter policy, PHYs (a mask of 1M, 2M, coded), two
 *          bytes of the chip's cores, then for each PHY its scan type, interval and window (16 bits each) and a third
 *          16-bit value for the other core  ->  0x2041 LE_Set_Extended_Scan_Parameters, the cores' bytes left out;
 *   0xfe29 OlympicLESetScanEnable: a byte whose bit 0 enables, one, one that filters duplicates (0 or 1), two more,
 *          then the duration and the period (16 bits each)  ->  0x2042 LE_Set_Extended_Scan_Enable.
 * The controller's Command Complete of the HCI command goes back to bluetoothd as the vendor command's (bt_rewrite,
 * with what bt_translate left in *ORIGINAL). Its advertising reports (LE Extended Advertising Report) bluetoothd's
 * event mask lets through as they are.
 */
static inline unsigned
bt_translate(const uint8_t *c, unsigned n, uint32_t quirks, uint8_t *out, unsigned room, uint16_t *original)
{
	uint16_t op = bt_opcode(c, n);

	if (!(quirks & BT_Q_SCAN) || n < 4 || n != 4u + c[3]) {
		return 0;
	}
	if (op == 0xfe37 && n >= 4 + 5) {
		unsigned phys = c[6] & 7, count = (phys & 1) + ((phys >> 1) & 1) + ((phys >> 2) & 1), at = 9, length = 4;

		if (count == 0 || n < 9 + 7 * count || room < 4 + 3 + 5 * count) {
			return 0;
		}
		out[0] = BT_H4_COMMAND;
		out[1] = 0x41;
		out[2] = 0x20;
		out[length++] = c[4];
		out[length++] = c[5];
		out[length++] = (uint8_t)phys;
		for (unsigned i = 0; i < count; i++, at += 7) {
			memcpy(out + length, c + at, 5);        /* type, interval, window */
			length += 5;
		}
		out[3] = (uint8_t)(length - 4);
		*original = op;
		return length;
	}
	if (op == 0xfe29 && n >= 4 + 9 && room >= 4 + 6) {
		uint8_t filter = c[6] ? 1 : 0;

		out[0] = BT_H4_COMMAND;
		out[1] = 0x42;
		out[2] = 0x20;
		out[3] = 6;
		out[4] = c[4] & 1;
		out[5] = filter;
		out[6] = c[9];                          /* duration (bluetoothd writes it before the period) */
		out[7] = c[10];
		out[8] = c[11];                         /* period */
		out[9] = c[12];
		*original = op;
		return 10;
	}
	return 0;
}

/* A Command Complete or Command Status of TRANSLATED (an HCI opcode bt_translate sent): given ORIGINAL's opcode */
static inline bool
bt_untranslate(uint8_t *p, unsigned n, uint16_t translated, uint16_t original)
{
	unsigned at;

	if (n >= 6 && p[0] == BT_H4_EVENT && p[1] == 0x0e) {
		at = 4;                                 /* credits, then the opcode */
	} else if (n >= 7 && p[0] == BT_H4_EVENT && p[1] == 0x0f) {
		at = 5;                                 /* status, credits, then the opcode */
	} else {
		return false;
	}
	if ((uint16_t)(p[at] | p[at + 1] << 8) != translated) {
		return false;
	}
	p[at] = (uint8_t)original;
	p[at + 1] = (uint8_t)(original >> 8);
	return true;
}

/*
 * A packet from the controller, changed in place for bluetoothd: its length after, 0 when it is not to be handed on.
 */
static inline unsigned
bt_rewrite(uint8_t *p, unsigned n, uint32_t quirks)
{
	if (n >= 3 && p[0] == BT_H4_EVENT && p[1] == 0xff && (quirks & BT_Q_VENDOR_EVENTS)) {
		return 0;
	}
	if (n >= 5 && p[0] == BT_H4_ACL && p[1] == 0xdc && p[2] == 0x2e && (quirks & BT_Q_DEBUG_LOG)) {
		return 0;
	}
	/* Read Local Supported Commands (0x1002): 64 bytes of bits after the status */
	if ((quirks & BT_Q_LE_COMMANDS) && n >= 7 + 64 && p[0] == BT_H4_EVENT && p[1] == 0x0e && p[2] >= 4 + 64 && p[4] == 0x02 &&
	    p[5] == 0x10 && p[6] == 0) {
		static const uint8_t le[4] = { 0xf7, 0xff, 0xff, 0x7f };        /* octets 25 to 28: the LE commands of 4.0 to 4.2 */

		for (unsigned i = 0; i < 4; i++) {
			p[7 + 25 + i] |= le[i];
		}
		p[7 + 24] |= 0x60;                      /* LE Read Buffer Size, LE Read Local Supported Features */
		if (quirks & BT_Q_ERRDATA) {
			p[7 + 18] |= 0x0c;              /* Read/Write Default Erroneous Data Reporting: answered by bt_answer_here() */
		}
	}
	return n;
}

/*
 * Advertising sets. At its start bluetoothd gives five of its advertising sets their random addresses (LE Set
 * Advertising Set Random Address, 0x2035, handles 0, 1, 2, 4, 5) before any of them is made (LE Set Extended
 * Advertising Parameters, 0x2036) -- which the Broadcom controller it takes this one for allows, and which Core 5.x
 * (Vol 4 E 7.8.52) has a controller refuse: Unknown Advertising Identifier (0x42), from this one five times at every
 * start (logs/172455-run.log in hakios-sm7325). Here such a refusal goes back as done, the address is kept, and the set
 * is given it the moment it is made: the answer to its 0x2036 is held while 0x2035 goes to the controller again, then
 * handed on, before bluetoothd can enable the set (it waits for that answer; this controller takes one command at a
 * time, and bluetoothd sends one at a time, so the last 0x2035 and 0x2036 sent are the ones answered). A set removed
 * (0x203c), all of them (0x203d) or the controller reset (0x0c03) has its kept address forgotten.
 */
#define BT_ADV_SETS             16u

struct bt_adv {
	uint8_t address[BT_ADV_SETS][6];        /* the address each set waits to be given */
	uint32_t kept;                          /* a bit a set whose address waits */
	uint8_t asked[6];                       /* the address of the last 0x2035 bluetoothd sent */
	uint8_t asked_set, made_set;            /* the sets of the last 0x2035 and 0x2036 bluetoothd sent */
	bool giving;                            /* a 0x2035 of ours is at the controller: its answer is not bluetoothd's */
	uint32_t given;                         /* how many addresses were given late */
};

/* A command bluetoothd sent the controller, seen on its way */
static inline void
bt_adv_sent(struct bt_adv *a, const uint8_t *c, unsigned n)
{
	switch (bt_opcode(c, n)) {
	case 0x2035:
		if (n >= 4 + 7) {
			a->asked_set = c[4];
			memcpy(a->asked, c + 5, 6);
		}
		break;
	case 0x2036:
		if (n >= 4 + 1) {
			a->made_set = c[4];
		}
		break;
	case 0x203c:
		if (n >= 4 + 1 && c[4] < BT_ADV_SETS) {
			a->kept &= ~(1u << c[4]);
		}
		break;
	case 0x203d:
	case 0x0c03:
		a->kept = 0;
		break;
	default:
		break;
	}
}

#define BT_ADV_PASS             0       /* hand the packet on (it may have been changed) */
#define BT_ADV_HOLD             1       /* keep it back: the command made into COMMAND goes to the controller first */
#define BT_ADV_RELEASE          2       /* the answer to that command: not handed on; what was kept back is, now */

/* A packet from the controller: what is to be done with it; COMMAND (of ROOM) and *LENGTH the command to send for HOLD */
static inline int
bt_adv_answer(struct bt_adv *a, uint8_t *p, unsigned n, uint8_t *command, unsigned room, unsigned *length)
{
	uint16_t op;

	if (n < 7 || p[0] != BT_H4_EVENT || p[1] != 0x0e) {
		return BT_ADV_PASS;
	}
	op = (uint16_t)(p[4] | p[5] << 8);
	if (op == 0x2035 && a->giving) {
		a->giving = false;
		return BT_ADV_RELEASE;
	}
	if (op == 0x2035 && p[6] == 0x42 && a->asked_set < BT_ADV_SETS) {
		memcpy(a->address[a->asked_set], a->asked, 6);
		a->kept |= 1u << a->asked_set;
		p[6] = 0;
		return BT_ADV_PASS;
	}
	if (op == 0x2036 && a->made_set < BT_ADV_SETS && (a->kept & (1u << a->made_set))) {
		a->kept &= ~(1u << a->made_set);
		if (p[6] != 0 || room < 4 + 7) {
			return BT_ADV_PASS;     /* (not made: what it was asked waits no more either) */
		}
		command[0] = BT_H4_COMMAND;
		command[1] = 0x35;
		command[2] = 0x20;
		command[3] = 7;
		command[4] = a->made_set;
		memcpy(command + 5, a->address[a->made_set], 6);
		*length = 4 + 7;
		a->giving = true;
		a->given++;
		return BT_ADV_HOLD;
	}
	return BT_ADV_PASS;
}

#endif /* BOARD_BT_HCI_H */
