/*
 * What the files of the 802.11 layer share (lx_80211.c says what the layer is): the radio as one structure, a network
 * heard and the one being joined, and the limits on them.
 */
#ifndef _LX_80211_H_
#define _LX_80211_H_

#include <linux/kernel.h>
#include <linux/etherdevice.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <net/cfg80211.h>
#include <net/mac80211.h>

#include <lx_os.h>
#include "lx.h"
#include "lx_wpa.h"

/* the noise floor ath11k measures every signal against (ATH11K_DEFAULT_NOISE_FLOOR): it reports a signal as an SNR above it */
#define LX_NOISE_FLOOR  (-95)

#define HEARD_MOST	128
#define ELEMENTS_MOST	DARWIN_STA_ELEMENTS_MOST

/* A network, as its beacons describe it. */
struct lx_heard {
	uint8_t sender[ETH_ALEN];		/* the access point's address (BSSID) */
	uint8_t name[32], name_length;
	uint16_t frequency;			/* MHz, of the channel it was heard on at its strongest */
	uint8_t says_channel;			/* the channel it says it is on (0: it does not say) */
	int8_t signal;				/* dBm, the strongest */
	uint16_t capability, interval;
	bool protected;				/* it announces WPA2 or later (an RSN element) */
	unsigned times;
	unsigned long long last;		/* when it was last heard: nanoseconds */
	uint16_t elements_length;		/* all it says of itself, as last heard (nothing, if that was too much to keep) */
	uint8_t elements[ELEMENTS_MOST];
};

/* The access point of the wanted network that was heard best, with all it says of itself. */
struct lx_target {
	bool found;
	uint8_t address[ETH_ALEN];
	uint16_t frequency, capability, interval;
	int8_t signal;
	unsigned elements_length;
	uint8_t elements[ELEMENTS_MOST];
};

/* What a management frame from the access point has answered (join() waits for these). */
enum { ANSWER_NONE, ANSWER_AUTHENTICATED, ANSWER_ASSOCIATED, ANSWER_REFUSED, ANSWER_GONE };

/* A radio: what stands behind the driver's "hw" and "wiphy". There is one. */
struct lx_radio {
	void *memory;				/* all of this was allocated as one piece, which begins here */
	struct wiphy *wiphy;
	struct ieee80211_hw hw;
	const struct ieee80211_ops *ops;
	bool registered;
	bool kept;				/* the channels' flags and powers as the driver set them have been put by */
	int applying;				/* a regulatory domain is being applied to the channels right now */
	struct workqueue_struct *work;		/* for what the driver has "the stack" run for it */
	struct linuxkpi_ieee80211_regdomain *regd;
	struct ieee80211_vif *vif;		/* the one interface, while it is up */
	void *vif_memory;
	bool started;

	/* a scan */
	volatile int scan;			/* 0: none, 1: running, 2: over, 3: given up by the driver */
	unsigned frames, others, answers;		/* received in all, of them neither beacon nor probe response, and probe responses */
	unsigned heard_count, heard_lost;
	struct lx_heard heard[HEARD_MOST];
	uint8_t want[32], want_length;		/* the name of the network that is wanted ... */
	uint8_t want_bssid[6];			/* ... and, if not all zero, the access point of that name that is wanted */
	bool target_fixed;			/* the join has chosen: heard() leaves `target` as it is */
	unsigned width;				/* MHz of the channel joined: 20, or with wifi_wide=1 what the access point offers */
	struct lx_target target;		/* ... and the best of it */

	/* the network joined */
	struct ieee80211_sta *sta;		/* its access point, as the driver knows it */
	void *sta_memory;
	struct ieee80211_chanctx_conf *channel;
	struct cfg80211_bss bss;		/* what the driver may ask of the access point's beacon */
	struct cfg80211_bss_ies bss_elements;
	volatile int answer;
	uint16_t answer_status, aid;
	unsigned answer_length;
	uint8_t answer_elements[ELEMENTS_MOST];	/* of the association response */
	uint8_t rsn[24];			/* our RSN element, as the association request has it */
	struct lx_wpa wpa;
	volatile int handshake;			/* the last thing lx_wpa_message() said */
	const char *handshake_why;
	struct work_struct group_work;		/* a new group key, later on */
	/*
	 * ... and the key it is to give, copied under lx_os_lock() as it came: the receive path writes the handshake's state
	 * while the work may be reading it, and two renewals close together would hand the driver a key half of each
	 */
	uint8_t group_next[32];
	unsigned group_next_length, group_next_index;
	/* block ack: the access point's requests to send us frames in aggregates, by traffic class (TID) */
	struct work_struct ba_work;
	volatile uint8_t ba_asked;		/* TIDs with a request (ADDBA or DELBA) not yet dealt with */
	struct {
		bool start;			/* ADDBA (else DELBA) */
		bool active;			/* the driver takes aggregates of it */
		bool amsdu;
		uint8_t token;
		uint16_t ssn, size, timeout;
	} ba[8];
	unsigned ba_sessions, ba_refused;
	struct ieee80211_key_conf *pairwise_key, *group_key;
	volatile bool joined;			/* keys set: frames pass */
	volatile bool joining;
	int reached;				/* how far the access point has come as the driver's station (IEEE80211_STA_...) */
	int8_t signal;				/* dBm: of the network joined, its last beacon or (quality) the driver's average */
	/* what the driver last said of the network joined (boundary_quality): its rate, how it is sent */
	uint32_t tx_kbps;
	uint8_t tx_mcs, tx_nss, tx_kind;
	uint16_t tx_mhz;
	unsigned quality_asked, quality_signals;
	int last_error;
	unsigned sent, sent_lost, received, received_group, eapol, rekeys;
	/*
	 * The receive and send paths' use of the station and the interface (a reply to the access point, its address, a frame
	 * Darwin sends), against station_leave() and station_down() freeing them: users counts the frames being acted on,
	 * closing keeps new ones off.
	 */
	int station_users;
	bool station_closing;
	unsigned group_lost, mic_wrong;		/* frames to everybody not made into Ethernet; Michael's check failed */
	unsigned unciphered;			/* frames dropped for coming unciphered once the keys were set */
	unsigned long long michael_failed_at;	/* nanoseconds: the last frame Michael's check failed on (0: none to count) */
	unsigned long long left_until;		/* nanoseconds: no network is joined before this (TKIP's countermeasures) */
	unsigned group_air;			/* frames addressed to everybody on the air (the group's key), as the driver gave them */
	unsigned told_group, told_arp;		/* of frame_told()'s lines, so many said */
	unsigned told_action;			/* action frames from the access point said */
	unsigned long long sent_at, received_at;	/* nanoseconds: the last data frame sent, received */
	unsigned long long joined_at;		/* nanoseconds */
};

extern struct lx_radio *the_radio;
extern const uint8_t no_network[ETH_ALEN];	/* the address of the network an interface has joined, while it has joined none */

static inline struct lx_radio *
radio_of(struct ieee80211_hw *hw)
{
	return (__containerof(hw, struct lx_radio, hw));
}

/* ---- lx_80211.c: the radio, elements, frames, the interface and a scan ---- */

extern const uint8_t wmm[4];            /* the vendor element WMM is announced with */

int station_up(struct lx_radio *radio);
void station_down(struct lx_radio *radio);
void station_open(struct lx_radio *radio);
void station_close(struct lx_radio *radio);
int station_scan(struct lx_radio *radio, const uint8_t *name, unsigned name_length, bool quiet, const struct darwin_sta_scan *what);
unsigned channel_of(unsigned frequency);
const uint8_t *element(const uint8_t *elements, unsigned length, unsigned number);
const uint8_t *vendor_element(const uint8_t *elements, unsigned length, const uint8_t *begins);
struct sk_buff *frame_new(struct lx_radio *radio, unsigned length, uint8_t **bytes);
void frame_send(struct lx_radio *radio, struct sk_buff *skb);
uint8_t *management(struct lx_radio *radio, uint8_t *frame, unsigned kind);
void ba_handle(struct work_struct *work);

/* ---- lx_mlme.c: joining a network and leaving it ---- */

int station_join(struct lx_radio *radio, const struct darwin_sta_join *what);
void station_leave(struct lx_radio *radio);

#endif
