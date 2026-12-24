/*
 * Darwin: Apple80211, answered in the kernel.
 *
 * Darwin's Wi-Fi side -- wifid, and through it Settings and the status bar -- talks to a Wi-Fi
 * driver in requests that were once ioctls and are, where the driver offers no user client,
 * ioctls still: SIOCGA80211 and SIOCSA80211 on any socket, with a struct apple80211req that
 * names the interface, a request type, a value, and a buffer in the caller's memory
 * (IO80211.framework: Apple80211Get/Set and their kin all end there). XNU hands an interface
 * ioctl it does not know to the interface, so they arrive in drivers/net/board/net.c, which
 * passes them here when its link is a radio.
 *
 * What is asked is answered from the station boundary (sys/board/sta.h): the radio's power,
 * its channels, a scan and what it heard, the network joined. What happens there by itself is
 * told to Darwin the way a driver tells it: kernel events of class 6 (IEEE 802.11), subclass 1,
 * whose code is Apple80211's own event number and whose data begins with the interface's name
 * in 16 bytes (IO80211.framework reads them from a PF_SYSTEM socket and compares the name).
 *
 * Every request is still written to the log -- who asks, get or set, the type, the value, the
 * length -- because which of them wifid needs is found that way. Never what a request carries:
 * a network's name or its key may be in there.
 *
 * The request types and the layouts are Apple's. The old ones are as the headers of its open
 * IO80211 sources once described them (apple80211_ioctl.h, apple80211_var.h); where Darwin 16.5
 * differs the layout was read out of IO80211.framework of 16.5, which fills and reads the same
 * structures on the other side (Apple80211GetWithIOCTL, _getScanData, _addScanResultToList,
 * _performAssociation, _dispatchAsyncAssocEvent, _dispatchLinkChangedEvent).
 *
 * A join: ASSOCIATE (20) carries the network's name, perhaps its access point, and the
 * passphrase as typed (16.5's framework does not make the key of it; 27's may make it itself
 * and send the key instead, 32 bytes of kind 6), and is answered at once;
 * when the station has joined or failed, event 9 says so (with the block 27's framework reads, all 0:
 * struct apple80211_assoc_done), and ASSOCIATE_RESULT (21) gives the
 * outcome as one of Apple80211's result numbers, which the framework turns into its errors:
 * 1 success, 21 "invalid PMK" (a wrong passphrase), 9 a timeout, 2 anything else.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/kern_event.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/board/net.h>
#include <sys/board/sta.h>
#include <sys/sockio.h>
#include <sys/systm.h>

#include "log.h"

#define SIOCSA80211             0x802869c8u     /* _IOW('i', 200, struct apple80211req) */
#define SIOCGA80211             0xc02869c9u     /* _IOWR('i', 201, struct apple80211req) */

struct apple80211req {
	char req_if_name[16];
	int32_t req_type;
	int32_t req_val;
	uint32_t req_len;
	user_addr_t req_data __attribute__((aligned(8)));
};

/* (as far as they have come by: the names help reading the log) */
static const char *
type_name(int32_t type)
{
	static const struct {
		int32_t type;
		const char *name;
	} names[] = {
		{ 1, "SSID" }, { 2, "AUTH_TYPE" }, { 3, "CIPHER_KEY" }, { 4, "CHANNEL" }, { 5, "POWERSAVE" }, { 6, "PROTMODE" },
		{ 7, "TXPOWER" }, { 8, "RATE" }, { 9, "BSSID" }, { 10, "SCAN_REQ" }, { 11, "SCAN_RESULT" }, { 12, "CARD_CAPABILITIES" },
		{ 13, "STATE" }, { 14, "PHY_MODE" }, { 15, "OP_MODE" }, { 16, "RSSI" }, { 17, "NOISE" }, { 18, "INT_MIT" }, { 19, "POWER" },
		{ 20, "ASSOCIATE" }, { 21, "ASSOCIATE_RESULT" }, { 22, "DISASSOCIATE" }, { 23, "STATUS_DEV_NAME" }, { 24, "IBSS_MODE" },
		{ 25, "HOST_AP_MODE" }, { 26, "AP_MODE" }, { 27, "SUPPORTED_CHANNELS" }, { 28, "LOCALE" }, { 29, "DEAUTH" },
		{ 30, "COUNTERMEASURES" }, { 32, "RATE_SET" }, { 42, "STATION_LIST" }, { 43, "DRIVER_VERSION" },
		{ 44, "HARDWARE_VERSION" }, { 46, "RSN_IE" }, { 47, "BACKGROUND_SCAN" }, { 48, "AP_IE_LIST" }, { 49, "STATS" },
		{ 50, "ASSOCIATION_STATUS" }, { 51, "COUNTRY_CODE" }, { 54, "RADIO_INFO" }, { 57, "MCS" }, { 66, "MCS_INDEX_SET" },
		{ 79, "STA_STATS" }, { 80, "ROAM_THRESH" }, { 85, "IE" }, { 86, "SCAN_REQ_MULTIPLE" }, { 87, "BTCOEX_MODE" },
		{ 90, "SCANCACHE_CLEAR" }, { 94, "VIRTUAL_IF_CREATE" }, { 95, "VIRTUAL_IF_DELETE" }, { 103, "CURRENT_NETWORK" },
		{ 106, "RSSI_BOUNDS" }, { 107, "ROAM" }, { 207, "CHANNELS_INFO" }, { 254, "HW_SUPPORTED_CHANNELS" },
		/* (iOS 27's, read out of IO80211's gAppleIoucIndexToString) */
		{ 96, "VIRTUAL_IF_ROLE" }, { 97, "VIRTUAL_IF_PARENT" }, { 115, "POWER_DEBUG_INFO" }, { 365, "DISPLAY_STATE" },
		{ 383, "SET_PROPERTY" }, { 386, "LQM_SUMMARY" }, { 387, "COLOCATED_NETWORK_SCOPE_ID" },
		{ 390, "BEACON_SCAN_CACHE_REQ" }, { 471, "MOVING_NETWORK" }, { 473, "MIMO_CONFIG" },
		{ 481, "HEARTBEAT" }, { 483, "EXTERNAL_POWER_STATE" }, { 485, "APP_STATE" }, { 512, "INFRA_ENUMERATED" },
		{ 552, "DEVICE_TYPE_IN_DHCP_ALLOW" }, { 560, "PROTOCOL_CLEANUP_COMPLETE" }, { 563, "CONNECTION_ID" },
		{ 564, "FILTER_MONITOR_EVENTS" }, { 571, "DEVICE_ORIENTATION" }, { 572, "ACCESSORY_STATE" },
		{ 582, "REAL_TIME_3PARTY_APP" },
	};

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (names[i].type == type) {
			return names[i].name;
		}
	}
	return "?";
}

/* ---- the layouts ------------------------------------------------------------------------------------------ */

#define CHANNEL_20MHZ           0x2u
#define CHANNEL_2GHZ            0x8u
#define CHANNEL_5GHZ            0x10u
#define CHANNEL_ACTIVE          0x80u           /* the radio may send there */
#define CHANNEL_DFS             0x100u

struct apple80211_channel {
	uint32_t version, channel, flags;
};

/* SUPPORTED_CHANNELS (27) and HW_SUPPORTED_CHANNELS (254): 4824 bytes */
struct apple80211_channels {
	uint32_t version, count;
	struct apple80211_channel channels[401];
	uint32_t unused;
};

/* CHANNELS_INFO (207): 10016 bytes; of each channel a byte in each of several rows, and a word of flags */
struct apple80211_channels_info {
	uint8_t unknown_0[12];
	uint16_t count;
	uint8_t unknown_1[800];
	uint8_t number[400], indoor[400], dfs[400], passive[400], wide_40[400], wide_80[400];
	uint8_t unknown_2[1602];
	uint32_t flags[400];
	uint8_t unknown_3[3600];
} __attribute__((packed));

/* SCAN_REQ (10): 5456 bytes */
struct apple80211_scan_request {
	uint32_t version, bss_type;
	uint8_t bssid[6], unused_0[2];
	uint32_t ssid_length;
	uint8_t ssid[32];
	uint32_t scan_type;                     /* 1: asking, 2: listening only */
	uint32_t phy_mode;
	uint16_t dwell_ms, unused_1;
	uint32_t rest_ms;
	uint32_t channel_count;
	struct apple80211_channel channels[400];
	uint64_t flags;
	uint32_t unused_2;
	uint32_t name_count;                    /* networks asked for by name, each in 56 bytes */
	uint8_t names[10][56];
	uint32_t short_ssid, unused_3;
};

/* SCAN_RESULT (11) and CURRENT_NETWORK (103): 1164 bytes */
struct apple80211_scan_result {
	uint32_t version;
	struct apple80211_channel channel;
	uint16_t noise_known;
	int16_t noise, snr, rssi;
	uint16_t beacon_interval, capability;
	uint8_t bssid[6];
	uint8_t rate_count, unused_0;
	uint32_t rates[15];                     /* Mbit/s */
	uint8_t ssid_length, ssid[32], unused_1[3];
	uint32_t age_ms;
	uint8_t flags, unused_2;
	uint16_t elements_length;               /* comes in as the room there is */
	uint8_t elements[1024];
};

/* ASSOCIATE (20) as Darwin 16.5 has it: 592 bytes; of what follows the key (the RSN element wifid built, flags) nothing is used */
struct apple80211_assoc {
	uint32_t version;
	uint16_t mode, auth_lower, auth_upper, unused_0;
	uint32_t ssid_length;
	uint8_t ssid[32];
	uint8_t bssid[6], unused_1[2];
	uint32_t key_version, key_length, key_cipher;   /* cipher 10: a passphrase as typed; 6: the key (from 64 hex digits) */
	uint16_t key_flags, key_index;
	uint8_t key[64];
	uint8_t rest[0x250 - 0x88];
};

/*
 * ASSOCIATE (20) as Darwin 27 has it: 656 bytes, and from the kinds of authentication on 4 bytes later than 16.5's --
 * both kinds are words now (the upper one has bits past 16: 0x10000 and 0x20000 are SAE's with the longer keys), so the
 * name's length is at 0x10, the access point at 0x34, the key's length, kind and bytes at 0x40, 0x44 and 0x4c. Read
 * off _performAssociation of IO80211 27.2, which clears 0x290 bytes, writes the version (1) at 0, the mode as a half
 * word at 4, the lower kind (1, open) at 8, the upper one at 0xc, CFData's length of the name at 0x10 and its bytes at
 * 0x14; and either the key it makes of the passphrase itself (_Apple80211ParseWPAPassword: 32 bytes at 0x4c, then
 * the length 32 and kind 6 at 0x40 together) or the passphrase as typed (kind 10 at 0x44, its bytes at 0x4c, its
 * length at 0x40). Read with 16.5's layout, a phone's join of a network from Settings came in as "a name of 8 bytes,
 * any access point, authentication 0/0x1, a key of 1 bytes of kind 32" -- the upper kind (8: WPA2 with a passphrase)
 * taken for the name's length, the half word after the mode and the lower kind (1) for the two kinds, the key's version
 * and length for its length and kind -- and refused as an enterprise network's (0x1): the lower kind is 1 in the joins
 * _performAssociation makes, and read as the upper one it refused them all.
 */
struct apple80211_assoc27 {
	uint32_t version;
	uint16_t mode, unused_0;
	uint32_t auth_lower, auth_upper;
	uint32_t ssid_length;
	uint8_t ssid[32];
	uint8_t bssid[6], unused_1[2];
	uint32_t key_version, key_length, key_cipher;
	uint16_t key_flags, key_index;
	uint8_t key[64];
	uint8_t rest[0x290 - 0x8c];
};

/* a join as either asks for it */
struct join_asked {
	uint32_t auth_lower, auth_upper, ssid_length, key_length, key_cipher;
	uint8_t ssid[32], bssid[6], key[64];
};

#define CIPHER_PMK              6
#define CIPHER_PASSPHRASE       10

/*
 * The kind of authentication a join asks for (auth_upper), a bit each. 2 and 8 are WPA and WPA2 with a passphrase
 * (apple80211_var.h), what the station does. The others below were read out of IO80211 and eapolclient of iOS 16.7 by
 * the OnePlus Nord 2 port. Darwin 27 numbers them the same: _performAssociation of 27.2 takes the kind from the RSN
 * element's key management (AKM) -- 1 802.1X 0x4, 2 PSK 0x8, 3 FT-802.1X 0x80, 4 FT-PSK 0x10, 5 802.1X-SHA256 0x800,
 * 6 PSK-SHA256 0x400, 8 SAE 0x1000, 9 FT-SAE 0x2000, 12 802.1X-SHA384 0x4000, 13 FT-802.1X-SHA384 0x8000, 24 and 25
 * SAE's with the longer keys 0x10000 and 0x20000.
 */
#define AUTH_UPPER_PASSPHRASE   (0x2u | 0x8u)

static const struct {
	uint32_t bits;
	const char *name, *why;
} auth_unbuilt[] = {
	{ 0x1000, "WPA3 Personal (SAE)", "the radio's firmware leaves SAE's exchange to the host, and the station has none" },
	{ 0x0400, "WPA2 with a passphrase and SHA-256 (PSK-SHA256)", "the station's handshake is HMAC-SHA1's alone, and the "
	  "protected management frames this kind comes with are not done" },
	{ 0x1 | 0x4 | 0x80 | 0x800 | 0x4000 | 0x8000, "an enterprise network (802.1X)", "the station has no EAP" },
};

/*
 * Which of auth_unbuilt[] a join asks for when it asks for nothing the station does (-1: none of them, or WPA2 with a
 * passphrase as well, as Darwin may ask of a network that takes both: that is joined as before). Only kinds whose number
 * is known are refused; any other is left to the station, which says itself why a network cannot be joined.
 */
static int
auth_refused(uint32_t upper)
{
	if ((upper & AUTH_UPPER_PASSPHRASE) != 0) {
		return -1;
	}
	for (unsigned i = 0; i < sizeof(auth_unbuilt) / sizeof(auth_unbuilt[0]); i++) {
		if (upper & auth_unbuilt[i].bits) {
			return (int)i;
		}
	}
	return -1;
}

/* the link event's data (at least 32 bytes, or the framework drops the event) */
struct apple80211_link_changed {
	uint8_t down, unused_0[3];
	int32_t rssi;
	uint16_t snr, noise;
	uint8_t unused_1[4];
	uint8_t involuntary, unused_2[3];
	uint32_t reason, subreason;
	uint8_t unused_3[4];
};

/*
 * The end of a join (event 9) as Darwin 27 reads it. wifid of 27.2 asks for its joins with Apple80211AssociateAsync,
 * and for those IO80211's __eventRead hands what follows the interface's name to __dispatchAsyncAssocEvent, which reads
 * 0x21c bytes of it, however few came: ten records of 0x34 bytes (an access point's steps, their status and reasons:
 * JOIN_STATUS_SUBSTATE_INFO), a status at 0x208 (only logged), an extended status at 0x210 (JOIN_EXTENDED_STATUS: 1000
 * to 1010 are errors, anything else none), and at 0x214 the outcome, which is taken when the word at 0x218 is not 0;
 * when it is 0 the framework asks for ASSOCIATE_RESULT (21) instead. With nothing after the name, it read the rest of
 * its receive buffer, which is filled with 0xaa: the outcome 0xaaaaaaaa, which __errorForAssociateResult makes -3902,
 * whether the station had joined or not. So the block goes, all 0, and the outcome is still ASSOCIATE_RESULT's.
 * Read off __eventRead and __dispatchAsyncAssocEvent of IO80211 27.2.
 */
struct apple80211_assoc_done {
	uint8_t substates[10][0x34];
	uint32_t status, unused_0, extended_status, result, result_given;
};

_Static_assert(sizeof(struct apple80211_assoc_done) == 0x21c && offsetof(struct apple80211_assoc_done, extended_status) == 0x210 &&
    offsetof(struct apple80211_assoc_done, result_given) == 0x218, "the end of a join as Darwin 27 reads it");
_Static_assert(sizeof(struct apple80211_assoc) == 592 && offsetof(struct apple80211_assoc, key) == 0x48,
    "the association request as Darwin 16.5 has it");
_Static_assert(sizeof(struct apple80211_assoc27) == 656 && offsetof(struct apple80211_assoc27, auth_lower) == 0x8 &&
    offsetof(struct apple80211_assoc27, auth_upper) == 0xc && offsetof(struct apple80211_assoc27, ssid_length) == 0x10 &&
    offsetof(struct apple80211_assoc27, bssid) == 0x34 && offsetof(struct apple80211_assoc27, key_length) == 0x40 &&
    offsetof(struct apple80211_assoc27, key_cipher) == 0x44 && offsetof(struct apple80211_assoc27, key) == 0x4c,
    "the association request as Darwin 27 has it");
_Static_assert(sizeof(struct apple80211_link_changed) == 32 && offsetof(struct apple80211_link_changed, reason) == 0x14,
    "the link event as Darwin 16.5 reads it");
_Static_assert(sizeof(struct apple80211_channels) == 4824, "the channel list as Darwin 16.5 has it");
_Static_assert(sizeof(struct apple80211_channels_info) == 10016 && offsetof(struct apple80211_channels_info, number) == 0x32e &&
    offsetof(struct apple80211_channels_info, flags) == 0x12d0, "the channels' description as Darwin 16.5 has it");
_Static_assert(sizeof(struct apple80211_scan_request) == 5456 && offsetof(struct apple80211_scan_request, channels) == 0x48 &&
    offsetof(struct apple80211_scan_request, flags) == 0x1308 && offsetof(struct apple80211_scan_request, names) == 0x1318,
    "the scan request as Darwin 16.5 has it");
_Static_assert(sizeof(struct apple80211_scan_result) == 1164 && offsetof(struct apple80211_scan_result, ssid_length) == 0x60 &&
    offsetof(struct apple80211_scan_result, age_ms) == 0x84 && offsetof(struct apple80211_scan_result, elements) == 0x8c,
    "a scan's result as Darwin 16.5 has it");

/* Apple80211's events (APPLE80211_M_...) */
enum { EVENT_POWER_CHANGED = 1, EVENT_SSID_CHANGED = 2, EVENT_BSSID_CHANGED = 3, EVENT_LINK_CHANGED = 4, EVENT_ASSOC_DONE = 9,
       EVENT_SCAN_DONE = 10, EVENT_LQM = 39 };

/*
 * THE LINK'S QUALITY (event 39, APPLE80211_M_RSSI_CHANGED). The only way wifid hears how strongly the network joined is
 * received after the join: IO80211's __eventRead hands event 39 to __dispatchlqmChangedEvent, which wants at least 0x250
 * bytes and makes a dictionary of the parts whose flag is set -- RSSI, PER_CORE_RSSI, SNR, NOISE (and CCA and the frame
 * counts, left unset here) -- and wifid's __WiFiDeviceProcessRSSIEvent scales the RSSI (x = rssi + 77.5;
 * x / (2 sqrt(x^2 + 450)) + 0.5) into the SCALED_RSSI the status bar's bars are drawn from. Never sent, the bars stood
 * at the join's value -- and without noise and SNR (zero in the link event and in CURRENT_NETWORK) at none.
 * The layout is read off __dispatchlqmChangedEvent of 27.2.
 */
struct apple80211_lqm {
	uint8_t rssi_valid, unused_0[3];
	int32_t rssi;                           /* 0x04 */
	uint8_t per_core_valid;                 /* 0x08 */
	int8_t per_core_rssi[2];                /* 0x09, 0x0a (0x80: none) */
	uint8_t snr_valid;                      /* 0x0b */
	int16_t snr;                            /* 0x0c */
	uint8_t noise_valid, unused_1;          /* 0x0e */
	int16_t noise;                          /* 0x10 */
	uint8_t rest[0x250 - 0x12];             /* CCA (0x12), the frame counts (0x64 on), ... flags unset */
};

_Static_assert(sizeof(struct apple80211_lqm) == 0x250 && offsetof(struct apple80211_lqm, snr) == 0x0c &&
               offsetof(struct apple80211_lqm, noise) == 0x10, "the LQM event as IO80211 of 27.2 reads it");

/* the noise floor a signal is said against when the station side does not say one (ath11k's own: -95 dBm) */
#define NOISE_FLOOR     (-95)

static const char interface_name[16] = "en0";   /* (drivers/net/board/net.c makes one interface, and that is its name) */

static LCK_GRP_DECLARE(apple80211_lock_group, "darwin-apple80211");
static LCK_MTX_DECLARE(apple80211_lock, &apple80211_lock_group);
static unsigned result_next;                    /* which of what the last scan heard a SCAN_RESULT request gets next */
/*
 * Where each reader of the beacon cache is (BEACON_SCAN_CACHE_REQ, 390): IO80211 reads it as it reads a scan's results,
 * an access point a request until one is refused, in a loop on one thread -- and two of wifid's threads can be at it at
 * once (Settings' query for its list, a scan that is to be served from the cache), so each thread has its own place.
 */
static struct {
	uint64_t thread;
	unsigned next;
} cache_readers[4];
static unsigned cache_reader_turn;
static bool stuck_read;                 /* the last scan's results read to the end (a80211_stuck, below) */
/*
 * A reading of the beacon cache that finds nothing gone into it for CACHE_FRESH_MS asks for a scan of every channel for
 * it (some 4 s) and is answered at once with what is there: Settings takes nothing older than 30 s from it, and its next
 * look finds the scan's. Not waited for: the reading is on one of wifid's queues, and the known networks Settings asks
 * for at the same time (4 s at most) were not answered behind it, and the list was not given. (A phone's radio keeps
 * such a cache filled by itself, listening in the background.)
 */
#define CACHE_FRESH_MS  20000
static uint32_t join_result;                    /* of the last join Darwin asked for: 0 while it runs, then Apple80211's number */

/* ---- channels ---------------------------------------------------------------------------------------- */

static unsigned
channel_number(unsigned frequency)
{
	return frequency == 2484 ? 14 : frequency < 4000 ? (frequency - 2407) / 5 : (frequency - 5000) / 5;
}

static unsigned
channel_frequency(const struct apple80211_channel *channel)
{
	bool low = channel->flags & CHANNEL_2GHZ ? true : channel->flags & CHANNEL_5GHZ ? false : channel->channel <= 14;

	if (channel->channel == 0 || channel->channel > 196 || (channel->flags & 0x2000)) {     /* (0x2000: 6 GHz) */
		return 0;
	}
	return low ? (channel->channel == 14 ? 2484 : 2407 + 5 * channel->channel) : 5000 + 5 * channel->channel;
}

static void
channel_fill(struct apple80211_channel *channel, unsigned frequency, unsigned flags)
{
	channel->version = 1;
	channel->channel = channel_number(frequency);
	channel->flags = CHANNEL_20MHZ | (frequency < 4000 ? CHANNEL_2GHZ : CHANNEL_5GHZ) | (flags & DARWIN_STA_CHANNEL_PASSIVE ?
	    0 : CHANNEL_ACTIVE) | (flags & DARWIN_STA_CHANNEL_RADAR ? CHANNEL_DFS : 0);
}

/* ---- what the caller is given back ------------------------------------------------------------------- */

/*
 * A network's name and information elements as long as the record says, but never past it: the record comes
 * from the radio's driver, which is built outside this tree, and what is taken from it goes out to Darwin.
 */
static unsigned
bss_ssid_length(const struct darwin_sta_bss *bss)
{
	return bss->ssid_length <= sizeof(bss->ssid) ? bss->ssid_length : sizeof(bss->ssid);
}

static unsigned
bss_elements_length(const struct darwin_sta_bss *bss)
{
	return bss->elements_length <= sizeof(bss->elements) ? bss->elements_length : sizeof(bss->elements);
}

/* At most as many bytes as it has room for. */
static int
give(const struct apple80211req *request, const void *data, size_t length)
{
	return request->req_data == USER_ADDR_NULL ? 0 : copyout(data, request->req_data, length < request->req_len ? length :
	       request->req_len);
}

/*
 * Darwin 27's result is 2280 bytes, past the 1164 above: in it, when the access point was heard, at 0x8d0, in ns of
 * CLOCK_MONOTONIC_RAW (mach_continuous_time) -- CoreWiFi's CWFScanResult takes its age from it (now, less it), not from
 * age_ms. Left 0, every access point was days old, and Settings dropped them all from its list (older than 30 s).
 */
#define RESULT_HEARD_AT 0x8d0

/* An access point in the form a scan's result has; the caller has said how much room for elements there is. */
static int
give_network(const struct apple80211req *request, const struct darwin_sta_bss *bss)
{
	struct apple80211_scan_result *result = kalloc_data(sizeof(*result), Z_WAITOK | Z_ZERO);
	unsigned room = sizeof(result->elements), elements = bss_elements_length(bss);
	int error;

	if (result == NULL) {
		return ENOMEM;
	}
	if (request->req_len >= sizeof(*result) && copyin(request->req_data, result, offsetof(struct apple80211_scan_result,
	    elements)) == 0 && result->elements_length < room) {
		room = result->elements_length;
	}
	bzero(result, sizeof(*result));
	result->version = 1;
	channel_fill(&result->channel, bss->frequency, 0);
	result->rssi = bss->rssi;
	result->noise_known = 1;
	result->noise = NOISE_FLOOR;
	result->snr = (int16_t)(bss->rssi > NOISE_FLOOR ? bss->rssi - NOISE_FLOOR : 0);
	result->beacon_interval = bss->beacon_interval;
	result->capability = bss->capability;
	memcpy(result->bssid, bss->bssid, sizeof(result->bssid));
	result->ssid_length = (uint8_t)bss_ssid_length(bss);
	memcpy(result->ssid, bss->ssid, result->ssid_length);
	result->age_ms = bss->age_ms;
	result->elements_length = (uint16_t)(elements <= room ? elements : 0);
	memcpy(result->elements, bss->elements, result->elements_length);
	/* the rates it says it has (elements 1 and 50: units of 500 kbit/s, the top bit marks the ones everybody must have) */
	for (unsigned at = 0; at + 2 <= elements && at + 2 + bss->elements[at + 1] <= elements;
	    at += 2 + bss->elements[at + 1]) {
		for (unsigned i = 0; (bss->elements[at] == 1 || bss->elements[at] == 50) && i < bss->elements[at + 1]; i++) {
			unsigned rate = (bss->elements[at + 2 + i] & 0x7f) / 2;

			if (rate != 0 && rate <= 54 && result->rate_count < 15) {
				result->rates[result->rate_count++] = rate;
			}
		}
	}
	error = give(request, result, sizeof(*result));
	kfree_data(result, sizeof(*result));
	if (error == 0 && request->req_data != USER_ADDR_NULL && request->req_len >= RESULT_HEARD_AT + sizeof(uint64_t)) {
		uint64_t now_ns, heard_ns;

		absolutetime_to_nanoseconds(mach_continuous_time(), &now_ns);
		heard_ns = (uint64_t)bss->age_ms * NSEC_PER_MSEC;
		heard_ns = heard_ns < now_ns ? now_ns - heard_ns : 0;
		error = copyout(&heard_ns, request->req_data + RESULT_HEARD_AT, sizeof(heard_ns));
	}
	return error;
}

/* ---- get ---------------------------------------------------------------------------------------------- */

static int
get(struct apple80211req *request)
{
	struct darwin_sta_state *state;
	int error = 0;

	switch (request->req_type) {
	case 43:
	case 44: {                              /* the driver's and the hardware's name: the text alone, in 256 bytes */
		static const char name[256] = "darwin: ath11k for the WCN6750";

		return give(request, name, sizeof(name));
	}
	case 12: {
		/*
		 * What the card can do, a bit each (apple80211_var.h: APPLE80211_CAP_*): the 13 bytes are the
		 * bits alone, from the first (the framework hands in a buffer that begins after the old
		 * header's version word). AES, AES-CCM, power management, short slot and preamble, WPA2, WME,
		 * short guard interval at 20 MHz. Read wrong, the framework sees no WPA2 and builds no join
		 * for a WPA2 network ("Unable to join"). Not 52 (protected management frames) nor 75 (SAE): the
		 * station does neither, and with them Darwin would build joins of the kinds set_join() refuses.
		 */
		uint8_t bits[13] = { 0 };
		static const uint8_t has[] = { 2, 3, 6, 9, 10, 14, 17, 19 };

		for (unsigned i = 0; i < sizeof(has); i++) {
			bits[has[i] / 8] |= (uint8_t)(1u << (has[i] % 8));
		}
		return give(request, bits, sizeof(bits));
	}
	case 19: {                              /* the radio's power: one radio. Until the driver is up it counts as on: it */
		struct {                        /* is being brought up, and Darwin asks this once, early */
			uint32_t version, radios, state[4];
		} answer = { .version = 1, .radios = 1, .state = { !darwin_sta_present() || darwin_sta_powered() } };

		return give(request, &answer, sizeof(answer));
	}
	case 15:                                /* the mode: a station (APPLE80211_M_STA) */
		request->req_val = 1;
		return 0;
	case 106: {
		/*
		 * The bounds wifid's auto-join weighs a known network's strength by (RSSI_BOUNDS, asked once as
		 * wifid starts): version 1, the least and the most RSSI it counts with (its own defaults, -19 and
		 * 65, unchanged), and the threshold in dBm. Left unanswered, wifid keeps a threshold of 7, above
		 * every network ever heard, and auto-join turns each known network down ("Below minimum RSSI
		 * threshold"): only a tap joins one. wifi_rssi_threshold=DBM: the weakest network auto-join
		 * takes, -127 to -1 (default -80). (Found by the OnePlus Nord 2 port of iOS, frxncyyy/ios-denniz.)
		 */
		struct {
			uint32_t version;
			int32_t least, most, threshold;
		} answer = { .version = 1, .least = -19, .most = 65, .threshold = -80 };
		int32_t threshold = 0;

		if (PE_parse_boot_argn("wifi_rssi_threshold", &threshold, sizeof(threshold)) && threshold >= -127 && threshold <= -1) {
			answer.threshold = threshold;
		}
		return give(request, &answer, sizeof(answer));
	}
	case 27:
	case 254: {                             /* the channels the radio may tune to */
		struct apple80211_channels *answer;
		struct darwin_sta_channel channels[96];
		unsigned count = darwin_sta_channels(channels, 96);

		if (count == 0 || (answer = kalloc_data(sizeof(*answer), Z_WAITOK | Z_ZERO)) == NULL) {
			return count == 0 ? ENXIO : ENOMEM;
		}
		answer->version = 1;
		answer->count = count;
		for (unsigned i = 0; i < count; i++) {
			channel_fill(&answer->channels[i], channels[i].frequency, channels[i].flags);
		}
		error = give(request, answer, sizeof(*answer));
		kfree_data(answer, sizeof(*answer));
		return error;
	}
	case 207: {                             /* ... and more of each */
		struct apple80211_channels_info *answer;
		struct darwin_sta_channel channels[96];
		unsigned count = darwin_sta_channels(channels, 96);

		if (count == 0 || (answer = kalloc_data(sizeof(*answer), Z_WAITOK | Z_ZERO)) == NULL) {
			return count == 0 ? ENXIO : ENOMEM;
		}
		answer->count = (uint16_t)count;
		for (unsigned i = 0; i < count; i++) {
			struct apple80211_channel channel;

			channel_fill(&channel, channels[i].frequency, channels[i].flags);
			answer->number[i] = (uint8_t)channel.channel;
			answer->dfs[i] = (channels[i].flags & DARWIN_STA_CHANNEL_RADAR) != 0;
			answer->passive[i] = (channels[i].flags & DARWIN_STA_CHANNEL_PASSIVE) != 0;
			answer->flags[i] = channel.flags;
		}
		error = give(request, answer, sizeof(*answer));
		kfree_data(answer, sizeof(*answer));
		return error;
	}
	case 5:                                 /* power save: off (APPLE80211_POWERSAVE_MODE_DISABLED); the radio's own is not told */
		request->req_val = 0;
		return 0;
	/*
	 * The regulatory country the radio keeps to: three bytes, the code and a NUL. Not known (a radio of the world's rules
	 * and nothing set yet), wifid's scan manager for Settings' scans had no channels ("UI-SCAN: Failed to get country code
	 * for scan manager") and its locale manager no locale ("Error copying locale -3903").
	 */
	case 51: {
		char code[3] = { 0 };

		if (!darwin_sta_country(code) || request->req_len < 2) {
			return ENXIO;
		}
		return give(request, code, sizeof(code));
	}
	case 21:                                /* how the last join went (0: not over yet) */
		lck_mtx_lock(&apple80211_lock);
		request->req_val = (int32_t)join_result;
		lck_mtx_unlock(&apple80211_lock);
		return 0;
	case 390: {                             /* what every scan heard of late, as SCAN_RESULT has it (age_ms: since) */
		struct darwin_sta_bss *bss = kalloc_data(sizeof(*bss), Z_WAITOK);
		uint64_t thread = thread_tid(current_thread());
		unsigned index, i;
		bool there;

		if (bss == NULL) {
			return ENOMEM;
		}
		lck_mtx_lock(&apple80211_lock);
		for (i = 0; i < sizeof(cache_readers) / sizeof(cache_readers[0]) && cache_readers[i].thread != thread; i++) {
		}
		if (i == sizeof(cache_readers) / sizeof(cache_readers[0])) {
			i = cache_reader_turn++ % (sizeof(cache_readers) / sizeof(cache_readers[0]));
			cache_readers[i].thread = thread;
			cache_readers[i].next = 0;
		}
		index = cache_readers[i].next++;
		lck_mtx_unlock(&apple80211_lock);
		if (index == 0) {
			darwin_sta_cache_refresh(CACHE_FRESH_MS);       /* (a reading begins) */
		}
		there = darwin_sta_cached(index, bss);
		if (!there) {
			/* (that was all: this thread's next request begins again) */
			lck_mtx_lock(&apple80211_lock);
			if (cache_readers[i].thread == thread) {
				cache_readers[i].thread = 0;
			}
			lck_mtx_unlock(&apple80211_lock);
		}
		error = there ? give_network(request, bss) : EIO;
		kfree_data(bss, sizeof(*bss));
		return error;
	}
	case 11: {                              /* what the last scan heard, one access point a request; EIO: that was all */
		struct darwin_sta_bss *bss = kalloc_data(sizeof(*bss), Z_WAITOK);
		unsigned index;
		bool there;

		if (bss == NULL) {
			return ENOMEM;
		}
		lck_mtx_lock(&apple80211_lock);
		index = result_next++;
		lck_mtx_unlock(&apple80211_lock);
		there = darwin_sta_heard(index, bss);
		stuck_read = stuck_read || !there;
		error = there ? give_network(request, bss) : EIO;
		kfree_data(bss, sizeof(*bss));
		return error;
	}
	default:
		break;
	}

	/* the rest is about the network joined, and there is none unless the station says so */
	if ((state = kalloc_data(sizeof(*state), Z_WAITOK)) == NULL) {
		return ENOMEM;
	}
	darwin_sta_state(state);
	switch (request->req_type) {
	case 13:                                /* the state: APPLE80211_S_INIT 0, _SCAN 1, _AUTH 2, _ASSOC 3, _RUN 4 */
		request->req_val = state->phase == DARWIN_STA_JOINED ? 4 : state->phase == DARWIN_STA_JOINING ? 2 :
		    state->phase == DARWIN_STA_SCANNING ? 1 : 0;
		break;
	case 1:                                 /* its name; the length goes back in the request */
		if (state->phase != DARWIN_STA_JOINED) {
			error = ENXIO;
		} else if ((error = give(request, state->bss.ssid, bss_ssid_length(&state->bss))) == 0) {
			request->req_len = bss_ssid_length(&state->bss);
		}
		break;
	case 9:                                 /* its access point's address */
		error = state->phase != DARWIN_STA_JOINED ? ENXIO : give(request, state->bss.bssid, 6);
		break;
	case 4: {                               /* its channel */
		struct {
			uint32_t version;
			struct apple80211_channel channel;
		} answer = { .version = 1 };

		if (state->phase != DARWIN_STA_JOINED) {
			error = ENXIO;
		} else {
			channel_fill(&answer.channel, state->bss.frequency, 0);
			error = give(request, &answer, sizeof(answer));
		}
		break;
	}
	case 16: {                              /* how strongly it is heard: dBm, per radio and all together, twice over */
		struct {
			uint32_t version, radios, unit;
			int32_t each[4], all, each_ext[4], all_ext;
		} answer = { .version = 1, .radios = 1, .each = { state->bss.rssi }, .all = state->bss.rssi,
			     .each_ext = { state->bss.rssi }, .all_ext = state->bss.rssi };

		error = state->phase != DARWIN_STA_JOINED ? ENXIO : give(request, &answer, sizeof(answer));
		break;
	}
	case 103:                               /* all of it, as a scan's result */
		error = state->phase != DARWIN_STA_JOINED ? ENXIO : give_network(request, &state->bss);
		break;
	case 17: {                              /* the noise it is heard against: as RSSI (16), in dBm */
		int noise = state->noise != 0 ? state->noise : NOISE_FLOOR;
		struct {
			uint32_t version, radios, unit;
			int32_t each[4], all, each_ext[4], all_ext;
		} answer = { .version = 1, .radios = 1, .each = { noise }, .all = noise, .each_ext = { noise }, .all_ext = noise };

		error = state->phase != DARWIN_STA_JOINED ? ENXIO : give(request, &answer, sizeof(answer));
		break;
	}
	case 8: {                               /* the rate frames are sent at, Mbit/s, per radio */
		struct {
			uint32_t version, radios, rate[4];
		} answer = { .version = 1, .radios = 1, .rate = { (state->tx_kbps + 500) / 1000 } };

		error = state->phase != DARWIN_STA_JOINED || state->tx_kbps == 0 ? ENXIO : give(request, &answer, sizeof(answer));
		break;
	}
	case 57: {                              /* ... and its MCS index */
		struct {
			uint32_t version, index;
		} answer = { .version = 1, .index = state->tx_mcs };

		error = state->phase != DARWIN_STA_JOINED || state->tx_kind == DARWIN_STA_RATE_LEGACY ? ENXIO :
		    give(request, &answer, sizeof(answer));
		break;
	}
	case 14: {                              /* the PHY modes: those the radio has, the one in use (APPLE80211_MODE_*) */
		/* 11a 0x2, 11b 0x4, 11g 0x8, 11n 0x10, 11ac 0x80, 11ax 0x100 */
		uint32_t active = state->tx_kind == DARWIN_STA_RATE_HE ? 0x100 : state->tx_kind == DARWIN_STA_RATE_VHT ? 0x80 :
		    state->tx_kind == DARWIN_STA_RATE_HT ? 0x10 : state->bss.frequency >= 5000 ? 0x2 : 0x8;
		struct {
			uint32_t version, modes, active;
		} answer = { .version = 1, .modes = 0x2 | 0x4 | 0x8 | 0x10 | 0x80 | 0x100, .active = active };

		error = state->phase != DARWIN_STA_JOINED ? ENXIO : give(request, &answer, sizeof(answer));
		break;
	}
	case 2: {                               /* how it was joined: open system, then WPA2 with a passphrase */
		struct {
			uint32_t version, lower, upper, extended;
		} answer = { .version = 1, .lower = 1, .upper = 8 };

		error = state->phase != DARWIN_STA_JOINED ? ENXIO : give(request, &answer, sizeof(answer));
		break;
	}
	default:
		error = EOPNOTSUPP;
		break;
	}
	kfree_data(state, sizeof(*state));
	return error;
}

/* ---- set ---------------------------------------------------------------------------------------------- */

static int
set_scan(const struct apple80211req *request, char *said, size_t said_size)
{
	struct apple80211_scan_request *asked;
	struct darwin_sta_scan *what;
	unsigned unknown = 0;
	int error = 0;

	/* Darwin 26's wifid sends 5528 bytes (72 more than the layout above, Darwin 16's): the fields above are read from its start */
	if (request->req_len < sizeof(*asked)) {
		return EINVAL;
	}
	if (!darwin_sta_present()) {
		return EBUSY;                   /* (the radio is still being brought up: the framework tries again) */
	}
	asked = kalloc_data(sizeof(*asked), Z_WAITOK);
	what = kalloc_data(sizeof(*what), Z_WAITOK | Z_ZERO);
	if (asked == NULL || what == NULL || (error = copyin(request->req_data, asked, sizeof(*asked))) != 0) {
		error = asked == NULL || what == NULL ? ENOMEM : error;
		goto out;
	}
	if (asked->ssid_length <= sizeof(what->ssid)) {
		what->ssid_length = (uint8_t)asked->ssid_length;
		memcpy(what->ssid, asked->ssid, asked->ssid_length);
	}
	what->passive = asked->scan_type == 2;
	what->dwell_ms = asked->dwell_ms;
	/* (more channels than there is room to name: every channel) */
	for (unsigned i = 0; i < asked->channel_count && i < 400 && asked->channel_count <= 64; i++) {
		unsigned frequency = channel_frequency(&asked->channels[i]);

		if (frequency != 0) {
			what->frequencies[what->frequency_count++] = (uint16_t)frequency;
		} else {
			unknown++;
		}
	}
	snprintf(said, said_size, " (a scan: type %u, %u channels of which %u are not the radio's, %u ms on each, a name of %u bytes, "
	    "%u more names, flags %#llx)", asked->scan_type, asked->channel_count, unknown, asked->dwell_ms, asked->ssid_length,
	    asked->name_count, (unsigned long long)asked->flags);
	if (asked->channel_count != 0 && asked->channel_count <= 64 && what->frequency_count == 0) {
		error = EINVAL;                 /* (nothing of what is asked for is a channel of this radio's) */
	} else {
		/*
		 * (the list being read is not started again here: what it holds stays until the scan is over, and whoever is
		 * reading it -- the asker itself, maybe -- reads on; the scan's end starts it again)
		 */
		error = darwin_sta_ask_scan(what);
	}
out:
	if (asked != NULL) {
		kfree_data(asked, sizeof(*asked));
	}
	if (what != NULL) {
		kfree_data(what, sizeof(*what));
	}
	return error;
}

/*
 * The join asked for, in whichever layout the request has: Darwin 27's when it is as long as one (656 bytes; 16.5's is
 * 592). As much of it is read as comes before what is not used.
 */
static int
join_read(const struct apple80211req *request, struct join_asked *asked)
{
	union {
		struct apple80211_assoc old;
		struct apple80211_assoc27 now;
	} *in;
	int error;

	if (request->req_len < offsetof(struct apple80211_assoc, rest)) {
		return EINVAL;
	}
	if ((in = kalloc_data(sizeof(*in), Z_WAITOK | Z_ZERO)) == NULL) {
		return ENOMEM;
	}
	if (request->req_len >= sizeof(struct apple80211_assoc27)) {
		if ((error = copyin(request->req_data, &in->now, offsetof(struct apple80211_assoc27, rest))) == 0) {
			asked->auth_lower = in->now.auth_lower;
			asked->auth_upper = in->now.auth_upper;
			asked->ssid_length = in->now.ssid_length;
			memcpy(asked->ssid, in->now.ssid, sizeof(asked->ssid));
			memcpy(asked->bssid, in->now.bssid, sizeof(asked->bssid));
			asked->key_length = in->now.key_length;
			asked->key_cipher = in->now.key_cipher;
			memcpy(asked->key, in->now.key, sizeof(asked->key));
		}
	} else if ((error = copyin(request->req_data, &in->old, offsetof(struct apple80211_assoc, rest))) == 0) {
		asked->auth_lower = in->old.auth_lower;
		asked->auth_upper = in->old.auth_upper;
		asked->ssid_length = in->old.ssid_length;
		memcpy(asked->ssid, in->old.ssid, sizeof(asked->ssid));
		memcpy(asked->bssid, in->old.bssid, sizeof(asked->bssid));
		asked->key_length = in->old.key_length;
		asked->key_cipher = in->old.key_cipher;
		memcpy(asked->key, in->old.key, sizeof(asked->key));
	}
	memset_s(in, sizeof(*in), 0, sizeof(*in));
	kfree_data(in, sizeof(*in));
	return error;
}

static int
set_join(const struct apple80211req *request, char *said, size_t said_size)
{
	struct join_asked *asked;
	struct darwin_sta_join *what;
	int error = 0, refused;

	if (request->req_len < offsetof(struct apple80211_assoc, rest)) {
		return EINVAL;
	}
	asked = kalloc_data(sizeof(*asked), Z_WAITOK | Z_ZERO);
	what = kalloc_data(sizeof(*what), Z_WAITOK | Z_ZERO);
	if (asked == NULL || what == NULL || (error = join_read(request, asked)) != 0) {
		error = asked == NULL || what == NULL ? ENOMEM : error;
		goto out;
	}
	/* (lengths and kinds only: the name, the access point and the key stay out of the log) */
	snprintf(said, said_size, " (a join: a name of %u bytes, %s access point, authentication %#x/%#x, a key of %u bytes of kind %u)",
	    asked->ssid_length, asked->bssid[0] | asked->bssid[1] | asked->bssid[2] | asked->bssid[3] | asked->bssid[4] |
	    asked->bssid[5] ? "a given" : "any", asked->auth_lower, asked->auth_upper, asked->key_length, asked->key_cipher);
	/*
	 * Refused here, with the reason said, rather than handed to the station as WPA2 with a passphrase: it would scan, find
	 * the network cannot be joined that way and give back only "failed", after leaving the network joined before.
	 */
	if ((refused = auth_refused(asked->auth_upper)) >= 0) {
		darwin_say("apple80211: A JOIN OF %s IS REFUSED (authentication %#x): %s; the station joins WPA2 networks with a "
		    "passphrase\n", auth_unbuilt[refused].name, asked->auth_upper, auth_unbuilt[refused].why);
		error = EINVAL;
		goto out;
	}
	if (asked->ssid_length == 0 || asked->ssid_length > sizeof(what->ssid)) {
		error = EINVAL;
		goto out;
	}
	what->ssid_length = (uint8_t)asked->ssid_length;
	memcpy(what->ssid, asked->ssid, asked->ssid_length);
	memcpy(what->bssid, asked->bssid, sizeof(what->bssid));
	if (asked->key_length == 0) {
		what->security = DARWIN_STA_OPEN;
	} else if (asked->key_cipher == CIPHER_PASSPHRASE && asked->key_length >= 8 && asked->key_length <= 63) {
		what->security = DARWIN_STA_WPA2_PSK;
		what->passphrase_length = (uint8_t)asked->key_length;
		memcpy(what->passphrase, asked->key, asked->key_length);
	} else if (asked->key_cipher == CIPHER_PMK && asked->key_length == sizeof(what->pmk)) {
		what->security = DARWIN_STA_WPA2_PSK;
		memcpy(what->pmk, asked->key, sizeof(what->pmk));
	} else {
		darwin_say("apple80211: A JOIN WITH A KEY OF KIND %u (%u bytes) IS REFUSED: the station takes a passphrase of 8 to 63 "
		    "bytes (kind 10) or its key of 32 (kind 6), nothing else (WEP is not done)\n", asked->key_cipher, asked->key_length);
		error = EINVAL;
		goto out;
	}
	lck_mtx_lock(&apple80211_lock);
	join_result = 0;
	lck_mtx_unlock(&apple80211_lock);
	error = darwin_sta_ask_join(what);
out:
	if (asked != NULL) {
		memset_s(asked, sizeof(*asked), 0, sizeof(*asked));
		kfree_data(asked, sizeof(*asked));
	}
	if (what != NULL) {
		memset_s(what, sizeof(*what), 0, sizeof(*what));
		kfree_data(what, sizeof(*what));
	}
	return error;
}

static int
set(const struct apple80211req *request, char *said, size_t said_size)
{
	switch (request->req_type) {
	case 20:
		return set_join(request, said, said_size);
	case 22:                                /* leave the network */
		return darwin_sta_ask_leave();
	case 19: {                              /* the radio's power */
		struct {
			uint32_t version, radios, state[4];
		} asked;
		int error;

		if (request->req_len < sizeof(asked) || (error = copyin(request->req_data, &asked, sizeof(asked))) != 0) {
			return request->req_len < sizeof(asked) ? EINVAL : error;
		}
		snprintf(said, said_size, " (power: %s)", asked.state[0] ? "on" : "off");
		return darwin_sta_ask_power(asked.state[0] != 0);
	}
	case 10:
		return set_scan(request, said, said_size);
	/*
	 * The country wifid's locale manager settled on (struct apple80211_country_code_data: a version, then the code and a
	 * NUL): kept, read back as the country, and the radio asked to keep to it. Refused, wifid set it again every few
	 * seconds for as long as it ran.
	 */
	case 51: {
		uint8_t given[8] = { 0 };
		char code[2];

		if (request->req_len < 6 || request->req_data == USER_ADDR_NULL ||
		    copyin(request->req_data, given, request->req_len < sizeof(given) ? request->req_len : sizeof(given)) != 0) {
			return EINVAL;
		}
		code[0] = (char)given[4];
		code[1] = (char)given[5];
		if (!((code[0] >= 'A' && code[0] <= 'Z') || (code[0] >= '0' && code[0] <= '9')) ||
		    !((code[1] >= 'A' && code[1] <= 'Z') || (code[1] >= '0' && code[1] <= '9'))) {
			snprintf(said, said_size, " (no country: %02x %02x %02x %02x %02x %02x)", given[0], given[1], given[2], given[3],
			    given[4], given[5]);
			return EINVAL;
		}
		snprintf(said, said_size, " (the country %c%c)", code[0], code[1]);
		darwin_sta_ask_country(code);
		return 0;
	}
	/*
	 * What wifid tells the driver of the phone around it, to be taken and acted on as the driver can: the display on or
	 * off (365), on a charger or not (483), the foreground application's state (485), the device's orientation (571),
	 * accessories (572), a network that moves (471), how many antennas to use (473), a third party's real-time
	 * application (582), its heartbeat (481), its properties (383), which events it wants (564), the infrastructure
	 * interface counted (512), a protocol cleaned up (560, configd). Refused, wifid asked again and again -- the charger's
	 * state 58 times in a run -- and took the driver for one that did not keep up. This radio has nothing to change for
	 * any of them yet; what was said is kept for the run's summary.
	 */
	case 365: case 383: case 471: case 473: case 481: case 483: case 485: case 512: case 560: case 564: case 571:
	case 572: case 582: {
		uint8_t first = 0;

		if (request->req_len > 0 && request->req_data != USER_ADDR_NULL) {
			(void)copyin(request->req_data, &first, 1);
		}
		snprintf(said, said_size, " (taken: value %d, first byte %u)", request->req_val, first);
		return 0;
	}
	default:
		return EOPNOTSUPP;
	}
}

/* ---- events -------------------------------------------------------------------------------------------- */

/* (milliseconds of the Mach clock -- the GSI's is the host's, since the phone started -- as wifid's own times are) */
static unsigned long long
now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static void
post(uint32_t code, const void *data, uint32_t length)
{
	struct kev_msg message = { .vendor_code = KEV_VENDOR_APPLE, .kev_class = KEV_IEEE80211_CLASS, .kev_subclass = 1,
		                   .event_code = code };
	char name[16];

	memcpy(name, interface_name, sizeof(name));
	message.dv[0].data_length = sizeof(name);
	message.dv[0].data_ptr = name;
	if (length != 0) {
		message.dv[1].data_length = length;
		message.dv[1].data_ptr = __DECONST(void *, data);
	}
	kev_post_msg(&message);
}

/*
 * How often the link's quality is told. wifid takes each report a long way -- its link-quality manager, the usage
 * analytics, a dozen requests of its own -- and on the GSI's processors that took it 1 to 7 s a report. Told every 2 s
 * (the station side's tick, bsd/dev/board/core/sta.c), the reports piled up on wifid's event socket faster than it read
 * them, and the end of a scan (event 10, on the same socket, behind them) reached it 40 s late or not before the
 * 45 s Settings waits for a scan: the list of other networks stayed empty. So a report goes when the signal has moved
 * by LQM_STEP_DB or more and LQM_MIN_MS have passed since the last one, and every LQM_IDLE_MS anyway; the first
 * LQM_FIRST after a join go every LQM_MIN_MS, moved or not: one told before wifid had set the link up to take it was
 * lost, and with it the bars, while the signal held still.
 */
#define LQM_MIN_MS      10000
#define LQM_IDLE_MS     30000
#define LQM_STEP_DB     3
#define LQM_FIRST       3
static unsigned long long lqm_told_ms;          /* when it was last told (under apple80211_lock) */
static int lqm_told_rssi;                       /* ... the signal then */
static unsigned lqm_told_count;                 /* ... and how many times since the join */

/* How the network joined is heard now, to wifid (event 39): at once (the link has just come up), or when it is due. */
static void
post_quality(bool at_once)
{
	struct darwin_sta_state *state = kalloc_data(sizeof(*state), Z_WAITOK | Z_ZERO);
	struct apple80211_lqm *lqm = kalloc_data(sizeof(*lqm), Z_WAITOK | Z_ZERO);
	static unsigned said;

	if (state != NULL && lqm != NULL) {
		darwin_sta_state(state);
		if (state->phase == DARWIN_STA_JOINED && state->bss.rssi < 0) {
			int noise = state->noise != 0 ? state->noise : NOISE_FLOOR;
			unsigned long long now = now_ms(), since;
			int moved;
			bool due;

			lck_mtx_lock(&apple80211_lock);
			if (at_once) {
				lqm_told_count = 0;
			}
			since = now - lqm_told_ms;
			moved = state->bss.rssi > lqm_told_rssi ? state->bss.rssi - lqm_told_rssi : lqm_told_rssi - state->bss.rssi;
			due = at_once || since >= LQM_IDLE_MS || (since >= LQM_MIN_MS && (moved >= LQM_STEP_DB ||
			    lqm_told_count < LQM_FIRST));
			if (due) {
				lqm_told_ms = now;
				lqm_told_rssi = state->bss.rssi;
				lqm_told_count++;
			}
			lck_mtx_unlock(&apple80211_lock);
			if (!due) {
				goto out;
			}

			lqm->rssi_valid = 1;
			lqm->rssi = state->bss.rssi;
			lqm->per_core_valid = 1;
			lqm->per_core_rssi[0] = (int8_t)state->bss.rssi;
			lqm->per_core_rssi[1] = (int8_t)0x80;
			lqm->snr_valid = 1;
			lqm->snr = (int16_t)(state->bss.rssi > noise ? state->bss.rssi - noise : 0);
			lqm->noise_valid = 1;
			lqm->noise = (int16_t)noise;
			post(EVENT_LQM, lqm, sizeof(*lqm));
			if (said < 20) {
				said++;
				printf("apple80211: the link's quality told: %d dBm, noise %d, SNR %d, sent at %u kbit/s\n", lqm->rssi,
				    lqm->noise, lqm->snr, state->tx_kbps);
			}
		}
	}
out:
	if (state != NULL) {
		kfree_data(state, sizeof(*state));
	}
	if (lqm != NULL) {
		kfree_data(lqm, sizeof(*lqm));
	}
}

/* What the station side says has happened (drivers/wifi/board/sta.c calls this, on its thread or the station's). */
/*
 * Boot-arg a80211_stuck=SECONDS: from that long after boot on (1: from the start; the first minutes of a boot are busy
 * with everything else starting, and wifid may not scan at all before someone asks), STUCK_MS after each scan's end was
 * posted and every STUCK_MS after that -- at most STUCK_PER_SCAN times a scan, STUCK_TIMES a boot -- which processes have
 * had the processor since the last time (ustacks_top_now()) and where every thread of wifid is (ustacks_now(), both
 * osfmk/arm64/user_exception_trace.c), with whether the results have been read to the end (SCAN_RESULT's EIO) yet.
 * wifid has been seen to read them at once and then take most of a minute over them before the scan's requester heard
 * of it: on the GSI's four processors, busy all the time with backboardd (one of them), the kernel and the daemons that
 * a boot starts, its dozen threads with work to do waited for one.
 */
extern void ustacks_now(const char *name);
extern void ustacks_top_now(void);
#define STUCK_MS        6000
#define STUCK_PER_SCAN  6
#define STUCK_TIMES     30
static thread_call_t stuck_call;
static unsigned stuck_told, stuck_again;

static void
stuck_check(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	if (stuck_again <= STUCK_PER_SCAN && stuck_told < STUCK_TIMES) {
		uint64_t deadline;

		stuck_told++;
		printf("apple80211: %u ms after a scan's end, its results %s: who has had the processor, where wifid's threads are\n",
		    STUCK_MS * stuck_again, stuck_read ? "read" : "not all read yet");
		ustacks_top_now();
		ustacks_now("wifid");
		stuck_again++;
		clock_interval_to_deadline(STUCK_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(stuck_call, deadline);
	}
}

static void
stuck_arm(void)
{
	static int on = -1;
	clock_sec_t now_s, boot_s;
	clock_nsec_t ns;
	uint64_t deadline;

	if (on < 0) {
		on = 0;
		(void)PE_parse_boot_argn("a80211_stuck", &on, sizeof(on));
		if (on > 0) {
			stuck_call = thread_call_allocate(stuck_check, NULL);
		}
	}
	if (on <= 0 || stuck_call == NULL || stuck_told >= STUCK_TIMES) {
		return;
	}
	/* (the Mach clock is the host's, running since the phone started; the calendar knows when this kernel did) */
	clock_get_calendar_nanotime(&now_s, &ns);
	clock_get_boottime_nanotime(&boot_s, &ns);
	if (now_s < boot_s + (clock_sec_t)on) {
		return;
	}
	stuck_read = false;
	stuck_again = 1;
	clock_interval_to_deadline(STUCK_MS, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(stuck_call, deadline);
}

void
darwin_apple80211_event(enum darwin_sta_event event, int status)
{
	static unsigned said;

	/*
	 * (not the link's quality, asked every 2 s while a network is joined: the rest went unsaid after a few minutes; the end
	 * of a scan always, with when: what wifid does after it is read off the requests that follow)
	 */
	if (event == DARWIN_STA_SCAN_DONE) {
		printf("apple80211: the station says: a scan is over, %d, %u heard, @%llu ms\n", status, darwin_sta_heard_count(),
		    now_ms());
	} else if (said < 200 && event != DARWIN_STA_QUALITY) {
		said++;
		printf("apple80211: the station says: %s, %d\n", event == DARWIN_STA_POWER ? "power" : event == DARWIN_STA_JOIN_DONE ?
		    "a join is over" : "the link", status);
	}
	switch (event) {
	case DARWIN_STA_POWER:
		post(EVENT_POWER_CHANGED, NULL, 0);
		break;
	case DARWIN_STA_SCAN_DONE:
		lck_mtx_lock(&apple80211_lock);
		result_next = 0;
		lck_mtx_unlock(&apple80211_lock);
		stuck_arm();
		post(EVENT_SCAN_DONE, NULL, 0);
		break;
	case DARWIN_STA_JOIN_DONE:
		/*
		 * Only the end of a join Darwin asked for is its outcome: one the kernel asked for itself (its own network, as
		 * the radio comes on, after it was lost, or after Darwin's join failed) would be taken for that of Darwin's,
		 * as joined when it failed. Darwin hears of those by the link's events.
		 */
		if (!darwin_sta_join_by_darwin()) {
			break;
		}
		lck_mtx_lock(&apple80211_lock);
		join_result = status == 0 ? 1 : status == EAUTH ? 21 : status == ETIMEDOUT ? 9 : 2;
		lck_mtx_unlock(&apple80211_lock);
		{
			static const struct apple80211_assoc_done done;         /* (all 0: ask ASSOCIATE_RESULT) */

			post(EVENT_ASSOC_DONE, &done, sizeof(done));
		}
		break;
	case DARWIN_STA_LINK: {
		struct apple80211_link_changed link = { .down = status != 1, .involuntary = status != 1 && status != 0,
			                                .reason = status != 1 && status != 0 ? 4 : 0 };      /* (4: gone, not asked) */
		struct darwin_sta_state *state = kalloc_data(sizeof(*state), Z_WAITOK | Z_ZERO);

		if (state != NULL) {
			darwin_sta_state(state);
			link.rssi = status == 1 ? state->bss.rssi : 0;
			if (status == 1) {
				int noise = state->noise != 0 ? state->noise : NOISE_FLOOR;

				link.noise = (uint16_t)(int16_t)noise;
				link.snr = (uint16_t)(state->bss.rssi > noise ? state->bss.rssi - noise : 0);
			}
			kfree_data(state, sizeof(*state));
		}
		post(EVENT_SSID_CHANGED, NULL, 0);
		post(EVENT_BSSID_CHANGED, NULL, 0);
		post(EVENT_LINK_CHANGED, &link, sizeof(link));
		if (status == 1) {
			post_quality(true);
		}
		break;
	}
	case DARWIN_STA_QUALITY:
		post_quality(false);
		break;
	}
}

/* ---- the requests as they arrive --------------------------------------------------------------------- */

/*
 * How often each kind of request came and how it fared: said when the run ends, because the
 * lines said along the way can be lost with the middle of a long log.
 */
static struct {
	int32_t type;
	bool set;
	unsigned times, answered;
	int last_error;
} kinds[96];
static unsigned kind_count;

static void
note(const struct apple80211req *request, bool is_set, int error)
{
	unsigned i;

	lck_mtx_lock(&apple80211_lock);
	for (i = 0; i < kind_count && !(kinds[i].type == request->req_type && kinds[i].set == is_set); i++) {
	}
	if (i < sizeof(kinds) / sizeof(kinds[0])) {
		if (i == kind_count) {
			kinds[kind_count++] = (typeof(kinds[0])) { .type = request->req_type, .set = is_set };
		}
		kinds[i].times++;
		kinds[i].answered += error == 0;
		kinds[i].last_error = error != 0 ? error : kinds[i].last_error;
	}
	lck_mtx_unlock(&apple80211_lock);
}

void
darwin_apple80211_summary(void)
{
	static bool said;

	if (said) {
		return;
	}
	said = true;
	/*
	 * (darwin_say(): this is said on the way back to the loader too, interrupts off, where the console's printf panics --
	 * and the quiesces after this one would not be run)
	 */
	for (unsigned i = 0; i < kind_count; i++) {
		if (kinds[i].last_error != 0) {
			darwin_say("apple80211: in this run: %s %d (%s) %u times, answered %u times; the last refusal: %d%s\n",
			    kinds[i].set ? "set" : "get", kinds[i].type, type_name(kinds[i].type), kinds[i].times, kinds[i].answered,
			    kinds[i].last_error, kinds[i].last_error == EOPNOTSUPP ? " (not built)" : "");
		} else {
			darwin_say("apple80211: in this run: %s %d (%s) %u times, answered %u times\n", kinds[i].set ? "set" : "get",
			    kinds[i].type, type_name(kinds[i].type), kinds[i].times, kinds[i].answered);
		}
	}
}

/* An Apple80211 request for the radio's interface, from the process that is running now. */
errno_t
darwin_apple80211_ioctl(u_long command, void *data)
{
	static unsigned said, scans_said;
	struct apple80211req *request = data;
	char who[32] = "?", what[200] = "";
	bool is_set = command == SIOCSA80211;
	int error;

	if (command != SIOCSA80211 && command != SIOCGA80211) {
		return EOPNOTSUPP;
	}
	proc_selfname(who, sizeof(who));
	/*
	 * A set changes the radio for everybody: its power, the network joined -- and with a join the network the kernel
	 * was given, which it replaces -- or a scan. Only wifid has that say, and it runs as root; what the radio is and
	 * what it heard anybody may read.
	 */
	error = !is_set ? get(request) : suser(kauth_cred_get(), NULL) != 0 ? EPERM : set(request, what, sizeof(what));
	note(request, is_set, error);
	/*
	 * (a request that is repeated for ever is said a few hundred times; a scan, its results and the cache of them many
	 * more, with the thread that asks -- the thread NSLog names, [pid:thread] -- and when)
	 */
	if (request->req_type == 10 || request->req_type == 11 || request->req_type == 86 || request->req_type == 90 ||
	    request->req_type == 390 ? scans_said++ < 2000 : said++ < 800) {
		printf("apple80211: %s[%llu] %s %d (%s), value %d, %u bytes%s @%llu ms: %s", who, (unsigned long long)thread_tid(current_thread()),
		    is_set ? "sets" : "gets", request->req_type, type_name(request->req_type), request->req_val, request->req_len,
		    what, now_ms(), error == 0 ? "answered\n" : error == EOPNOTSUPP ? "REFUSED\n" : "");
		if (error != 0 && error != EOPNOTSUPP) {
			printf("error %d\n", error);
		}
	}
	return error;
}
