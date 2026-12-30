/*
 * Where the driver meets 802.11 itself: under Linux that is mac80211 and cfg80211, under FreeBSD
 * LinuxKPI's stand-in for them on top of net80211, and here it is ours -- the functions that
 * LinuxKPI's headers (net/mac80211.h, net/cfg80211.h) declare under linuxkpi_ names, as far as
 * the driver calls them, and a station: the layer that asks the driver for things, in
 * mac80211's order (FreeBSD's linux_80211.c shows it).
 *
 * What is here: the radio as the driver describes it when it registers; the regulatory domain
 * the driver hands over, applied to the radio's channels the way cfg80211 applies it; one
 * interface in station mode; a scan of every channel the domain allows; and the joining of one
 * network that is protected with WPA2 and a passphrase -- found by its name, authenticated to
 * (open system), associated with, the keys agreed in the four-way handshake (lx_wpa.c) and
 * given to the driver --, after which Ethernet frames pass between the kernel and the driver
 * (the firmware puts them into 802.11 and ciphers them: the driver's "frame mode" Ethernet).
 *
 * What is not: more than one network, roaming, power saving, 40 MHz and wider channels, HE,
 * protected management frames, and the check of the packet numbers of the group's frames that
 * the driver leaves to this layer.
 *
 * On the phone, 13 October, this scans -- 26 channels in 4.1 s, the access points around heard
 * with their channels and strengths -- and joins: the handshake is through 130 ms after the
 * association, and Darwin has the network (bsd/dev/board/wifi.c, step_driver(), has the
 * account). What is said of other people's networks names them: it is for the log of the run.
 * The name of the network to join and its passphrase are never said, only their lengths.
 */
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

int linuxkpi_debug_80211;			/* (which of the headers' own remarks are printed: none) */

#define HEARD_MOST	128
#define ELEMENTS_MOST	HAKIOS_STA_ELEMENTS_MOST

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
	unsigned frames, others;		/* received in all, and of them neither beacon nor probe response */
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

static struct lx_radio *the_radio;
static const uint8_t no_network[ETH_ALEN];	/* the address of the network an interface has joined, while it has joined none */

static struct lx_radio *
radio_of(struct ieee80211_hw *hw)
{
	return (__containerof(hw, struct lx_radio, hw));
}

/* ---- the radio, as the driver makes and registers it -------------------------------------------- */

struct ieee80211_hw *
linuxkpi_ieee80211_alloc_hw(size_t private, const struct ieee80211_ops *ops)
{
	size_t ours = roundup2(sizeof(struct lx_radio), 64);
	uint8_t *memory = kzalloc(64 + offsetof(struct wiphy, priv) + ours + private, GFP_KERNEL);
	struct lx_radio *radio;
	struct wiphy *wiphy;

	if (memory == NULL) {
		return (NULL);
	}
	wiphy = (struct wiphy *)roundup2((uintptr_t)memory, 64);
	radio = (struct lx_radio *)wiphy->priv;
	radio->memory = memory;
	radio->wiphy = wiphy;
	radio->ops = ops;
	radio->hw.wiphy = wiphy;
	radio->hw.priv = (uint8_t *)radio + ours;
	radio->work = alloc_ordered_workqueue("wifi-80211", 0);
	mutex_init(&wiphy->mtx);
	return (&radio->hw);
}

struct ieee80211_hw *
linuxkpi_wiphy_to_ieee80211_hw(struct wiphy *wiphy)
{
	return (&((struct lx_radio *)wiphy->priv)->hw);
}

void
linuxkpi_set_ieee80211_dev(struct ieee80211_hw *hw)
{
}

int
linuxkpi_80211_wiphy_register(struct wiphy *wiphy)
{
	return (0);
}

/* ieee80211_register_hw(): the driver has described its radio, and from here on may be asked for things. */
int
linuxkpi_ieee80211_ifattach(struct ieee80211_hw *hw)
{
	struct lx_radio *radio = radio_of(hw);
	char bands[96] = "";

	for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {
		if (hw->wiphy->bands[band] != NULL) {
			snprintf(bands + strlen(bands), sizeof(bands) - strlen(bands), " %d in band %u,", hw->wiphy->bands[band]->n_channels,
			    band);
		}
	}
	printf("lx: the driver registers a radio: channels:%s (0: 2.4 GHz, 1: 5 GHz, 3: 6 GHz); %s; up to %d names and %u "
	    "bytes of extras in a scan\n", bands, is_zero_ether_addr(hw->wiphy->perm_addr) ? "IT HAS NO ADDRESS" :
	    "it has an address", hw->wiphy->max_scan_ssids, hw->wiphy->max_scan_ie_len);
	radio->registered = true;
	the_radio = radio;
	return (0);
}

/* The driver takes its radio back, and frees the channels next: nobody may be at them when this returns. */
void
linuxkpi_ieee80211_unregister_hw(struct ieee80211_hw *hw)
{
	struct lx_radio *radio = radio_of(hw);

	lx_os_lock();
	radio->registered = false;
	while (radio->applying != 0) {
		lx_os_sleep(&radio->applying, 5 * 1000000ull);
	}
	if (the_radio == radio) {
		the_radio = NULL;
	}
	lx_os_unlock();
}

void
linuxkpi_ieee80211_iffree(struct ieee80211_hw *hw)
{
	struct lx_radio *radio = radio_of(hw);

	if (radio->work != NULL) {
		destroy_workqueue(radio->work);
		radio->work = NULL;
	}
}

void
linuxkpi_wiphy_free(struct wiphy *wiphy)
{
	struct lx_radio *radio = (struct lx_radio *)wiphy->priv;

	kfree(radio->regd);
	kfree(radio->memory);
}

/* ---- the regulatory domain ------------------------------------------------------------------------ */

/*
 * What cfg80211 does with a domain (Linux: net/wireless/reg.c, handle_channel()): a channel
 * may be used if a rule covers its 20 MHz, and takes the rule's limits; otherwise it is
 * disabled. The driver reads the result off the channels when it tells the firmware which it
 * may use (reg.c: ath11k_reg_update_chan_list()), and so does the scan below.
 */
static void
regd_apply(struct lx_radio *radio)
{
	const struct linuxkpi_ieee80211_regdomain *regd = radio->regd;
	char said[160] = "";

	for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {
		struct ieee80211_supported_band *has = radio->wiphy->bands[band];
		int allowed = 0;

		for (int i = 0; has != NULL && i < has->n_channels; i++) {
			struct linuxkpi_ieee80211_channel *channel = &has->channels[i];
			const struct ieee80211_reg_rule *rule = NULL;

			if (!radio->kept) {
				channel->orig_flags = channel->flags;
				channel->orig_mpwr = channel->max_power;
			}
			for (int r = 0; r < regd->n_reg_rules && rule == NULL; r++) {
				if (regd->reg_rules[r].freq_range.start_freq_khz <= ((int)channel->center_freq - 10) * 1000 &&
				    regd->reg_rules[r].freq_range.end_freq_khz >= ((int)channel->center_freq + 10) * 1000) {
					rule = &regd->reg_rules[r];
				}
			}
			channel->flags = channel->orig_flags & ~(IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_IR | IEEE80211_CHAN_RADAR);
			if (rule == NULL) {
				channel->flags |= IEEE80211_CHAN_DISABLED;
				continue;
			}
			if (rule->flags & NL80211_RRF_NO_IR) {
				channel->flags |= IEEE80211_CHAN_NO_IR;
			}
			if (rule->flags & NL80211_RRF_DFS) {
				channel->flags |= IEEE80211_CHAN_RADAR;
			}
			channel->max_reg_power = rule->power_rule.max_eirp / 100;	/* (hundredths of a dBm) */
			channel->max_antenna_gain = rule->power_rule.max_antenna_gain / 100;
			channel->max_power = channel->orig_mpwr != 0 && channel->orig_mpwr < channel->max_reg_power ?
			    channel->orig_mpwr : channel->max_reg_power;
			allowed++;
		}
		if (has != NULL) {
			snprintf(said + strlen(said), sizeof(said) - strlen(said), " %d of %d in band %u,", allowed, has->n_channels, band);
		}
	}
	radio->kept = true;
	/* (the country's two letters may come from a beacon's country element, through the firmware: printed only as letters) */
	printf("lx: the regulatory domain \"%c%c\" (%d rules) allows the radio's channels:%s\n",
	    regd->alpha2[0] >= 0x20 && regd->alpha2[0] <= 0x7e ? regd->alpha2[0] : '?',
	    regd->alpha2[1] >= 0x20 && regd->alpha2[1] <= 0x7e ? regd->alpha2[1] : '?', regd->n_reg_rules, said);
}

/*
 * The driver's domain for its radio (which it has from the firmware). It keeps its own copy and
 * may free it. The driver calls this from work of its own, one call at a time, and may be
 * waiting for that work to end while it holds the radio's lock: so that lock is not taken here.
 * A domain that comes when the radio is no longer registered is not applied (the firmware sends
 * one whenever the country changes, also while the driver is on its way down).
 */
int
linuxkpi_regulatory_set_wiphy_regd_sync(struct wiphy *wiphy, struct linuxkpi_ieee80211_regdomain *regd)
{
	struct lx_radio *radio = (struct lx_radio *)wiphy->priv;
	struct linuxkpi_ieee80211_regdomain *copy, *old;
	size_t size;

	if (regd == NULL) {
		return (-EINVAL);
	}
	size = sizeof(*regd) + regd->n_reg_rules * sizeof(regd->reg_rules[0]);
	copy = kmalloc(size, GFP_KERNEL);
	if (copy == NULL) {
		return (-ENOMEM);
	}
	memcpy(copy, regd, size);
	lx_os_lock();
	if (!radio->registered) {
		lx_os_unlock();
		kfree(copy);
		return (-ENODEV);
	}
	radio->applying++;
	lx_os_unlock();
	old = radio->regd;
	radio->regd = copy;
	wiphy->regd = copy;
	regd_apply(radio);
	lx_os_lock();
	radio->applying--;
	lx_os_wakeup(&radio->applying);
	lx_os_unlock();
	kfree(old);
	return (0);
}

/* IEEE 802.11-2020, Annex E: a channel's centre, in MHz */
uint32_t
linuxkpi_ieee80211_channel_to_frequency(uint32_t channel, enum nl80211_band band)
{
	switch (band) {
	case NL80211_BAND_2GHZ:
		return (channel == 14 ? 2484 : 2407 + 5 * channel);
	case NL80211_BAND_5GHZ:
		return (channel >= 182 && channel <= 196 ? 4000 + 5 * channel : 5000 + 5 * channel);
	case NL80211_BAND_6GHZ:
		return (channel == 2 ? 5935 : 5950 + 5 * channel);
	default:
		return (0);
	}
}

static unsigned
channel_of(unsigned frequency)
{
	return (frequency == 2484 ? 14 : frequency < 2484 ? (frequency - 2407) / 5 : frequency < 5950 ? (frequency - 5000) / 5 :
	       (frequency - 5950) / 5);
}

uint32_t
linuxkpi_ieee80211_frequency_to_channel(uint32_t frequency, uint32_t flags)
{
	return (channel_of(frequency));
}

/* The channel of that frequency among those the radio was registered with. */
struct linuxkpi_ieee80211_channel *
linuxkpi_ieee80211_get_channel(struct wiphy *wiphy, uint32_t frequency)
{
	for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {
		struct ieee80211_supported_band *has = wiphy->bands[band];

		for (int i = 0; has != NULL && i < has->n_channels; i++) {
			if (has->channels[i].center_freq == frequency) {
				return (&has->channels[i]);
			}
		}
	}
	return (NULL);
}

/* ---- what the driver has the layer above do for it ------------------------------------------------- */

void
linuxkpi_ieee80211_queue_work(struct ieee80211_hw *hw, struct work_struct *work)
{
	queue_work(radio_of(hw)->work, work);
}

void
linuxkpi_ieee80211_queue_delayed_work(struct ieee80211_hw *hw, struct delayed_work *work, int delay)
{
	queue_delayed_work(radio_of(hw)->work, work, delay);
}

/* (flags: all interfaces, or those that are up; here the one there is is up for as long as it is there) */
void
linuxkpi_ieee80211_iterate_interfaces(struct ieee80211_hw *hw, enum ieee80211_iface_iter flags,
    void (*function)(void *, uint8_t *, struct ieee80211_vif *), void *argument)
{
	struct ieee80211_vif *vif = radio_of(hw)->vif;

	if (vif != NULL) {
		function(argument, vif->addr, vif);
	}
}

/* (no network has been joined: there are no stations and no channel is held) */
void
linuxkpi_ieee80211_iterate_stations_atomic(struct ieee80211_hw *hw, void (*function)(void *, struct ieee80211_sta *), void *argument)
{
}

void
linuxkpi_ieee80211_iterate_chan_contexts(struct ieee80211_hw *hw,
    void (*function)(struct ieee80211_hw *, struct ieee80211_chanctx_conf *, void *), void *argument)
{
}

/* The one station there can be: the access point of the network being joined. */
struct ieee80211_sta *
linuxkpi_ieee80211_find_sta(struct ieee80211_vif *vif, const u8 *address)
{
	struct lx_radio *radio = the_radio;

	return (radio != NULL && radio->sta != NULL && memcmp(radio->sta->addr, address, ETH_ALEN) == 0 ? radio->sta : NULL);
}

struct ieee80211_sta *
linuxkpi_ieee80211_find_sta_by_ifaddr(struct ieee80211_hw *hw, const uint8_t *address, const uint8_t *own)
{
	struct lx_radio *radio = radio_of(hw);

	return (radio->sta != NULL && memcmp(radio->sta->addr, address, ETH_ALEN) == 0 ? radio->sta : NULL);
}

/*
 * What a scan has learnt of an access point. The driver asks this of the one it is associating
 * with, to see whether that announces RSN: it then tells the firmware to let nothing but the
 * handshake through until the keys are set (mac.c: ath11k_peer_assoc_h_crypto()).
 */
struct cfg80211_bss *
linuxkpi_cfg80211_get_bss(struct wiphy *wiphy, struct linuxkpi_ieee80211_channel *channel, const uint8_t *bssid,
    const uint8_t *ssid, size_t ssid_length, enum ieee80211_bss_type type, enum ieee80211_privacy privacy)
{
	struct lx_radio *radio = (struct lx_radio *)wiphy->priv;

	if (!radio->target.found || bssid == NULL || memcmp(radio->target.address, bssid, ETH_ALEN) != 0) {
		return (NULL);
	}
	radio->bss_elements.data = radio->target.elements;
	radio->bss_elements.len = radio->target.elements_length;
	radio->bss.ies = radio->bss.beacon_ies = &radio->bss_elements;
	radio->bss.signal = radio->target.signal * 100;
	return (&radio->bss);
}

void
linuxkpi_cfg80211_put_bss(struct wiphy *wiphy, struct cfg80211_bss *bss)
{
}

/* (nothing is queued for sending: there is nothing to wake, and nothing sent to account for) */
void
linuxkpi_ieee80211_wake_queues(struct ieee80211_hw *hw)
{
}

void
linuxkpi_ieee80211_stop_queues(struct ieee80211_hw *hw)
{
}

void
linuxkpi_ieee80211_handle_wake_tx_queue(struct ieee80211_hw *hw, struct ieee80211_txq *queue)
{
}

void
linuxkpi_ieee80211_tx_status(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	dev_kfree_skb_any(skb);
}

void
linuxkpi_ieee80211_tx_status_ext(struct ieee80211_hw *hw, struct ieee80211_tx_status *status)
{
	if (status->skb != NULL) {
		dev_kfree_skb_any(status->skb);
	}
}

void
linuxkpi_ieee80211_free_txskb(struct ieee80211_hw *hw, struct sk_buff *skb, int status)
{
	dev_kfree_skb_any(skb);
}

void
linuxkpi_ieee80211_beacon_loss(struct ieee80211_vif *vif)
{
	printf("lx: the driver reports beacons lost\n");
}

void
linuxkpi_ieee80211_connection_loss(struct ieee80211_vif *vif)
{
	printf("lx: the driver reports the connection lost\n");
}

/* (the driver's recovery after its firmware has died, which nothing here goes through) */
void
linuxkpi_ieee80211_restart_hw(struct ieee80211_hw *hw)
{
}

/* ---- elements --------------------------------------------------------------------------------------- */

/* The element of that number among `length` bytes of elements (number, length, contents; one after another), or NULL. */
static const uint8_t *
element(const uint8_t *elements, unsigned length, unsigned number)
{
	for (unsigned at = 0; at + 2 <= length && at + 2 + elements[at + 1] <= length; at += 2 + elements[at + 1]) {
		if (elements[at] == number) {
			return (elements + at);
		}
	}
	return (NULL);
}

/* A vendor's element (221) that begins with these four bytes. */
static const uint8_t *
vendor_element(const uint8_t *elements, unsigned length, const uint8_t *begins)
{
	for (unsigned at = 0; at + 2 <= length && at + 2 + elements[at + 1] <= length; at += 2 + elements[at + 1]) {
		if (elements[at] == 221 && elements[at + 1] >= 4 && memcmp(elements + at + 2, begins, 4) == 0) {
			return (elements + at);
		}
	}
	return (NULL);
}

static const uint8_t wmm[4] = { 0x00, 0x50, 0xf2, 0x02 };	/* Microsoft's, which is how WMM is announced */

/* ---- what the radio hears -------------------------------------------------------------------------- */

/*
 * A beacon or an answer to a probe (IEEE 802.11-2020, 9.3.3): after the 24 bytes every
 * management frame begins with -- the sender's network is the third address -- a time stamp, the
 * beacon interval, the capabilities, and then elements, of which the name (0), the channel the
 * sender says it is on (3) and whether it announces RSN (48) are taken. Of the network that is
 * wanted, the access point heard best is kept whole.
 */
static void
heard(struct lx_radio *radio, const uint8_t *frame, unsigned length, unsigned frequency, int signal)
{
	struct lx_heard *network = NULL;
	const uint8_t *elements = frame + 36, *name = element(elements, length - 36, 0);

	lx_os_lock();
	if (name != NULL && radio->want_length != 0 && name[1] == radio->want_length &&
	    memcmp(name + 2, radio->want, radio->want_length) == 0 && (!radio->target.found || signal > radio->target.signal) &&
	    length - 36 <= ELEMENTS_MOST && radio->sta == NULL && !radio->target_fixed &&
	    (is_zero_ether_addr(radio->want_bssid) || memcmp(radio->want_bssid, frame + 16, ETH_ALEN) == 0)) {
		/*
		 * (Only the access point that was asked for, if one was, and only until the join has chosen: a stronger beacon of
		 * the same name must not replace the address, capability and elements of the one the join is made with.)
		 */
		radio->target.found = true;
		memcpy(radio->target.address, frame + 16, ETH_ALEN);
		radio->target.frequency = (uint16_t)frequency;
		radio->target.interval = (uint16_t)(frame[32] | frame[33] << 8);
		radio->target.capability = (uint16_t)(frame[34] | frame[35] << 8);
		radio->target.signal = (int8_t)signal;
		radio->target.elements_length = length - 36;
		memcpy(radio->target.elements, elements, length - 36);
	}
	for (unsigned i = 0; i < radio->heard_count && network == NULL; i++) {
		if (memcmp(radio->heard[i].sender, frame + 16, ETH_ALEN) == 0) {
			network = &radio->heard[i];
		}
	}
	if (network == NULL) {
		if (radio->heard_count == HEARD_MOST) {
			radio->heard_lost++;
			lx_os_unlock();
			return;
		}
		network = &radio->heard[radio->heard_count++];
		bzero(network, sizeof(*network));
		memcpy(network->sender, frame + 16, ETH_ALEN);
		network->signal = -128;
	}
	network->times++;
	network->last = lx_os_nanoseconds();
	network->interval = (uint16_t)(frame[32] | frame[33] << 8);
	network->capability = (uint16_t)(frame[34] | frame[35] << 8);
	if (length - 36 <= ELEMENTS_MOST) {
		network->elements_length = (uint16_t)(length - 36);
		memcpy(network->elements, elements, length - 36);
	}
	if (radio->sta != NULL && memcmp(radio->target.address, frame + 16, ETH_ALEN) == 0) {
		radio->signal = (int8_t)signal;
	}
	if (signal > network->signal) {
		network->signal = (int8_t)signal;
		network->frequency = (uint16_t)frequency;
	}
	if (name != NULL && name[1] <= sizeof(network->name) && (name[1] != 0 || network->name_length == 0)) {
		network->name_length = name[1];
		memcpy(network->name, name + 2, name[1]);
	}
	if (element(elements, length - 36, 3) != NULL && element(elements, length - 36, 3)[1] == 1) {
		network->says_channel = element(elements, length - 36, 3)[2];
	}
	network->protected = element(elements, length - 36, 48) != NULL;
	lx_os_unlock();
}

/* The driver's word that the scan it was asked for is over. */
void
linuxkpi_ieee80211_scan_completed(struct ieee80211_hw *hw, struct cfg80211_scan_info *info)
{
	struct lx_radio *radio = radio_of(hw);

	lx_os_lock();
	radio->scan = info != NULL && info->aborted ? 3 : 2;
	lx_os_wakeup(&radio->scan);
	lx_os_unlock();
}

/* What was heard, the strongest first. Names and addresses of other people's networks: for the log of the run only. */
static void
say_heard(struct lx_radio *radio)
{
	unsigned on_channel[200] = { 0 }, low = 0, high = 0, open = 0, nameless = 0;
	int strongest = -128, weakest = 127;
	char line[400] = "";
	bool said[HEARD_MOST] = { false };

	for (unsigned n = 0; n < radio->heard_count; n++) {
		const struct lx_heard *network = NULL;
		char name[33], address[18];
		unsigned which = 0, channel;
		bool wanted;

		for (unsigned i = 0; i < radio->heard_count; i++) {
			if (!said[i] && (network == NULL || radio->heard[i].signal > network->signal)) {
				network = &radio->heard[i];
				which = i;
			}
		}
		said[which] = true;
		for (unsigned i = 0; i < network->name_length; i++) {
			name[i] = network->name[i] >= 0x20 && network->name[i] < 0x7f ? (char)network->name[i] : '?';
		}
		name[network->name_length] = 0;
		channel = channel_of(network->frequency);
		if (channel < nitems(on_channel)) {
			on_channel[channel]++;
		}
		*(network->frequency < 4000 ? &low : &high) += 1;
		open += !(network->capability & 0x10);
		nameless += network->name_length == 0 || network->name[0] == 0;
		strongest = network->signal > strongest ? network->signal : strongest;
		weakest = network->signal < weakest ? network->signal : weakest;
		/* (the network that is wanted is the user's own: its name is not said even here) */
		wanted = radio->want_length != 0 && network->name_length == radio->want_length &&
		    memcmp(network->name, radio->want, radio->want_length) == 0;
		/* (nor is its address said: the BSSID of the user's own access point says where the user is) */
		snprintf(address, sizeof(address), "%02x:%02x:%02x:%02x:%02x:%02x", network->sender[0], network->sender[1],
		    network->sender[2], network->sender[3], network->sender[4], network->sender[5]);
		printf("lx: heard: channel %3u (%u MHz) %4d dBm  %s  %s, %u times  \"%s\"\n", channel,
		    network->frequency, network->signal, wanted ? "xx:xx:xx:xx:xx:xx" : address, !(network->capability & 0x10) ? "open" :
		    network->protected ? "RSN" : "protected", network->times, wanted ? "(the network that is wanted)" : name);
	}
	for (unsigned channel = 0; channel < nitems(on_channel); channel++) {
		if (on_channel[channel] != 0) {
			snprintf(line + strlen(line), sizeof(line) - strlen(line), " %u on %u,", on_channel[channel], channel);
		}
	}
	printf("lx: THE SCAN HEARD %u NETWORKS (access points): %u at 2.4 GHz, %u at 5 GHz; by channel:%s the strongest at %d dBm, "
	    "the weakest at %d; %u open, %u without a name; %u frames in all, %u of them neither beacon nor answer to a probe%s\n",
	    radio->heard_count, low, high, line, radio->heard_count ? strongest : 0, radio->heard_count ? weakest : 0, open, nameless,
	    radio->frames, radio->others, radio->heard_lost ? "; MORE WERE HEARD THAN THERE WAS ROOM FOR" : "");
}

/* ---- frames ------------------------------------------------------------------------------------------ */

/* A frame for the driver to send: `length` bytes at the returned place, in a buffer the radio can read. */
static struct sk_buff *
frame_new(struct lx_radio *radio, unsigned length, uint8_t **bytes)
{
	struct sk_buff *skb = dev_alloc_skb(length + 256);
	struct ieee80211_tx_info *info;

	if (skb == NULL) {
		return (NULL);
	}
	skb_reserve(skb, 128);			/* (room in front for what the driver puts there) */
	*bytes = skb_put(skb, length);
	info = IEEE80211_SKB_CB(skb);
	bzero(info, sizeof(*info));
	info->control.vif = radio->vif;
	info->band = radio->channel != NULL ? radio->channel->def.chan->band : NL80211_BAND_2GHZ;
	return (skb);
}

static void
frame_send(struct lx_radio *radio, struct sk_buff *skb)
{
	struct ieee80211_tx_control control = { .sta = radio->sta };

	radio->ops->tx(&radio->hw, &control, skb);
}

/* The 24 bytes a management frame to the access point begins with (the kind: 0xb0 authentication, 0x00 association request, ...). */
static uint8_t *
management(struct lx_radio *radio, uint8_t *frame, unsigned kind)
{
	bzero(frame, 24);
	frame[0] = (uint8_t)kind;
	memcpy(frame + 4, radio->target.address, ETH_ALEN);
	memcpy(frame + 10, radio->vif->addr, ETH_ALEN);
	memcpy(frame + 16, radio->target.address, ETH_ALEN);
	return (frame + 24);
}

/* An Ethernet frame, through the driver's data path: Ethernet if the firmware takes it, else native 802.11 (WCN7850/ath12k). */
static bool
ethernet_send(struct lx_radio *radio, const uint8_t *frame, unsigned length)
{
	struct sk_buff *skb;
	uint8_t *bytes;
	bool ethernet = radio->vif != NULL && (radio->vif->offload_flags & IEEE80211_OFFLOAD_ENCAP_ENABLED) != 0;
	bool qos = !ethernet && radio->sta != NULL && radio->sta->wme;
	unsigned tid = qos && length >= 16 && frame[12] == 0x08 && frame[13] == 0x00 ? frame[15] >> 5 : 0;

	if (radio->vif == NULL || radio->sta == NULL || length < 14 ||
	    (skb = frame_new(radio, ethernet ? length : length - 14 + 24 + (qos ? 2 : 0) + 8, &bytes)) == NULL) {
		radio->sent_lost++;
		return (false);
	}
	if (ethernet) {
		memcpy(bytes, frame, length);
		IEEE80211_SKB_CB(skb)->flags |= IEEE80211_TX_CTL_HW_80211_ENCAP;
	} else {
		/*
		 * A firmware that does not take Ethernet (ath12k on a WCN7850 of phones: no ETH_OFFLOAD
		 * service) takes 802.11 ("native Wi-Fi"), as mac80211 makes it: a data frame to the
		 * access point (To DS: BSSID, SA, DA), marked protected once there is a key for the
		 * firmware to cipher it with, then LLC and SNAP with the type, then the Ethernet payload.
		 */
		unsigned header = qos ? 26 : 24;

		bzero(bytes, header);
		bytes[0] = qos ? 0x88 : 0x08;
		bytes[1] = (uint8_t)(0x01 | (radio->pairwise_key != NULL ? 0x40 : 0));
		memcpy(bytes + 4, radio->target.address, ETH_ALEN);
		memcpy(bytes + 10, radio->vif->addr, ETH_ALEN);
		memcpy(bytes + 16, frame, ETH_ALEN);
		if (qos) {
			bytes[24] = (uint8_t)tid;
		}
		memcpy(bytes + header, "\xaa\xaa\x03\x00\x00\x00", 6);
		memcpy(bytes + header + 6, frame + 12, 2);
		memcpy(bytes + header + 8, frame + 14, length - 14);
		skb->priority = tid;
	}
	IEEE80211_SKB_CB(skb)->control.hw_key = radio->pairwise_key;
	radio->sent++;
	radio->sent_at = lx_os_nanoseconds();
	frame_send(radio, skb);
	return (true);
}

/*
 * An 802.11 data frame made into the Ethernet frame it carries, in place: the driver hands two
 * kinds over in 802.11 although the firmware had them as Ethernet -- the handshake's, and what
 * was sent to everybody and deciphered (dp_rx.c: ath11k_dp_rx_h_undecap()). The header is 24
 * bytes, more with a fourth address, the QoS field, the HT field and, if the driver left it
 * there, the cipher's 8 bytes; then 8 bytes of LLC and SNAP whose last two are the type.
 */
static bool
to_ethernet(struct sk_buff *skb, bool cipher_header_gone)
{
	const uint8_t *f = skb->data;
	unsigned control = f[0] | f[1] << 8, header = 24;
	uint8_t to[ETH_ALEN], from[ETH_ALEN], type[2], *e;

	if ((control & 0x000c) != 0x0008 || skb->len < 32) {
		return (false);
	}
	memcpy(to, control & 0x0100 ? f + 16 : f + 4, ETH_ALEN);
	memcpy(from, (control & 0x0300) == 0x0300 ? f + 24 : control & 0x0200 ? f + 16 : f + 10, ETH_ALEN);
	header += (control & 0x0300) == 0x0300 ? 6 : 0;
	header += control & 0x0080 ? 2 : 0;
	header += (control & 0x8080) == 0x8080 ? 4 : 0;
	header += (control & 0x4000) && !cipher_header_gone ? 8 : 0;
	if (skb->len < header + 8 || f[header] != 0xaa || f[header + 1] != 0xaa || f[header + 2] != 0x03) {
		return (false);
	}
	memcpy(type, f + header + 6, 2);
	e = skb_pull(skb, header + 8 - 14);
	memcpy(e, to, ETH_ALEN);
	memcpy(e + 6, from, ETH_ALEN);
	memcpy(e + 12, type, 2);
	return (true);
}

/* A message of the handshake from the access point: answered at once; the keys are for join() to give to the driver. */
static void
handshake_message(struct lx_radio *radio, const uint8_t *frame, unsigned length)
{
	uint8_t reply[14 + LX_WPA_REPLY_MOST];
	unsigned reply_length = 0;
	const char *why = "";
	int said;

	radio->eapol++;
	if (radio->sta == NULL || memcmp(frame + 6, radio->target.address, ETH_ALEN) != 0) {
		return;
	}
	said = lx_wpa_message(&radio->wpa, frame + 14, length - 14, reply + 14, &reply_length, &why);
	bool reply_sent = false;
	if (reply_length != 0) {
		memcpy(reply, radio->target.address, ETH_ALEN);
		memcpy(reply + 6, radio->vif->addr, ETH_ALEN);
		reply[12] = 0x88;
		reply[13] = 0x8e;
		reply_sent = ethernet_send(radio, reply, 14 + reply_length);
	}
	lx_tell("lx: the handshake: a message of %u bytes from the access point: %s%s (reply %u bytes, sent %d, eth_offload %d, wme %d)\n",
	    length - 14, said == LX_WPA_ANSWER ?
	    "its first; answered with ours (message 2)" : said == LX_WPA_KEYS ? "its second, SIGNED WITH THE KEY WE HAVE TOO, and "
	    "with the group's key; answered (message 4)" : said == LX_WPA_GROUP ? "a new key for the group; answered" :
	    said == LX_WPA_AGAIN ? "one already taken, sent again; answered, nothing installed again" : said == LX_WPA_REFUSED ?
	    "REFUSED, the network is left: " : said == LX_WPA_BAD ? "NOT GOOD: " : "not one to answer", why,
	    reply_length, reply_sent ? 1 : 0,
	    radio->vif != NULL && (radio->vif->offload_flags & IEEE80211_OFFLOAD_ENCAP_ENABLED) != 0 ? 1 : 0,
	    radio->sta != NULL && radio->sta->wme ? 1 : 0);
	if (said == LX_WPA_GROUP && radio->joined) {
		lx_os_lock();
		memcpy(radio->group_next, radio->wpa.group, sizeof(radio->group_next));
		radio->group_next_length = radio->wpa.group_length;
		radio->group_next_index = radio->wpa.group_index;
		lx_os_unlock();
		queue_work(radio->work, &radio->group_work);
	}
	if (said != LX_WPA_NOTHING) {
		/*
		 * The result of the handshake is not last-writer-wins: once message 3 has passed its MIC (KEYS) a later frame -- an
		 * unsigned one from anyone in range can say BAD or ANSWER -- must not hide it, or the join would time out although
		 * the keys are agreed (IEEE 802.11i, 8.5.3: only a verified message counts). Nor must it hide a signed message 3
		 * that was refused (REFUSED), for which the join is given up.
		 */
		lx_os_lock();
		if (radio->handshake != LX_WPA_KEYS && radio->handshake != LX_WPA_REFUSED) {
			radio->handshake = said;
			radio->handshake_why = why;
		}
		lx_os_wakeup(&radio->handshake);
		lx_os_unlock();
	}
}

/*
 * One line for an Ethernet frame E of LENGTH bytes: the first frames to everybody that come in, and the first ARP
 * the station sends. Whether the network's broadcasts come through and are answered is what decides whether a
 * computer beside the phone can reach it: its first frame to the phone is an ARP request to everybody, and while
 * that goes unanswered the computer says "no route to host" although the phone itself reaches the Internet.
 */
static void
frame_told(const char *what, const uint8_t *e, unsigned length, unsigned flags)
{
	const char *how = flags & RX_FLAG_MMIC_ERROR ? ", MICHAEL'S CHECK FAILED" : !(flags & RX_FLAG_8023) && flags & RX_FLAG_DECRYPTED ?
	    ", to everybody on the air too, deciphered with the group's key" : flags & RX_FLAG_8023 ? ", to us alone on the air (the "
	    "access point made it so)" : "";

	if (e[12] == 0x08 && e[13] == 0x06 && length >= 42) {
		lx_tell("lx: %s: ARP %s, %u.%u.%u.%u (%02x:%02x:%02x:%02x:%02x:%02x) asks for %u.%u.%u.%u, %u bytes%s\n", what,
		    e[21] == 1 ? "request" : e[21] == 2 ? "REPLY" : "of an unknown kind", e[28], e[29], e[30], e[31], e[22], e[23],
		    e[24], e[25], e[26], e[27], e[38], e[39], e[40], e[41], length, how);
	} else {
		lx_tell("lx: %s: type 0x%02x%02x from %02x:%02x:%02x:%02x:%02x:%02x to %02x:%02x:%02x:%02x:%02x:%02x, %u bytes%s\n",
		    what, e[12], e[13], e[6], e[7], e[8], e[9], e[10], e[11], e[0], e[1], e[2], e[3], e[4], e[5], length, how);
	}
}

/* The station and the interface taken for a frame received, or false while they are being taken down */
static bool
station_use(struct lx_radio *radio)
{
	__atomic_add_fetch(&radio->station_users, 1, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&radio->station_closing, __ATOMIC_SEQ_CST)) {
		__atomic_sub_fetch(&radio->station_users, 1, __ATOMIC_SEQ_CST);
		return false;
	}
	return true;
}

static void
station_done(struct lx_radio *radio)
{
	__atomic_sub_fetch(&radio->station_users, 1, __ATOMIC_SEQ_CST);
}

/* Before the station or the interface is freed: no frame received starts acting on them, and those that had, have finished */
static void
station_close(struct lx_radio *radio)
{
	__atomic_store_n(&radio->station_closing, true, __ATOMIC_SEQ_CST);
	for (unsigned ms = 0; __atomic_load_n(&radio->station_users, __ATOMIC_SEQ_CST) != 0 && ms < 1000; ms++) {
		lx_pause_ms(1);
	}
}

static void
station_open(struct lx_radio *radio)
{
	__atomic_store_n(&radio->station_closing, false, __ATOMIC_SEQ_CST);
}

/*
 * A frame whose Michael check failed (TKIP, which only the group's frames can be ciphered with here): somebody may be
 * trying keys against the group's. Twice within 60 s and the station does what TKIP's countermeasures ask (IEEE
 * 802.11-2020, TKIP countermeasures procedures): it leaves the network -- the access point told so, deauthentication with
 * reason 14, Michael's check failed -- and joins none for 60 s: station_join() refuses until then (board/sta.c, which joins
 * the network of the file again once it is lost, tries again later). The report of the failure that a station also sends
 * the access point, an EAPOL-Key frame with its error bit, is not sent.
 */
static void
michael_failed(struct lx_radio *radio)
{
	unsigned long long now = lx_os_nanoseconds(), before = radio->michael_failed_at;
	struct sk_buff *skb;
	uint8_t *frame;

	radio->mic_wrong++;
	radio->michael_failed_at = now;
	if (!radio->joined || before == 0 || now - before > 60000000000ull) {
		return;
	}
	radio->michael_failed_at = 0;
	radio->left_until = now + 60000000000ull;
	lx_tell("lx: MICHAEL'S CHECK FAILED TWICE WITHIN 60 S (TKIP's countermeasures): the network is left, and none is joined "
	    "for 60 s\n");
	radio->joined = false;
	radio->last_error = ECONNRESET;
	lx_os_net_link(0);
	if (station_use(radio)) {
		if (radio->vif != NULL && radio->sta != NULL && (skb = frame_new(radio, 26, &frame)) != NULL) {
			frame = management(radio, frame, 0xc0);
			frame[0] = 14;
			frame[1] = 0;
			frame_send(radio, skb);
		}
		station_done(radio);
	}
	lx_os_station_lost(ECONNRESET);
}

/* An Ethernet frame the radio has received; FLAGS: the driver's description of it (RX_FLAG_...). */
static void
ethernet_received(struct lx_radio *radio, struct sk_buff *skb, unsigned flags)
{
	/* (the frame that arrived is not the one that was sent, or not the one its sender ciphered: nothing of it is believed) */
	if (flags & RX_FLAG_FAILED_FCS_CRC) {
		return;
	}
	if (flags & RX_FLAG_MMIC_ERROR) {
		michael_failed(radio);
		return;
	}
	if (skb->len >= 14 && skb->data[12] == 0x88 && skb->data[13] == 0x8e) {
		if (station_use(radio)) {
			handshake_message(radio, skb->data, skb->len);
			station_done(radio);
		}
	} else if (radio->joined && skb->len >= 14) {
		/*
		 * Once the keys are set the network's frames come ciphered, and the driver says it deciphered them (ath11k: dp_rx.c,
		 * ath11k_dp_rx_h_mpdu()); one that came in the clear can have been sent by anyone in range. Only the handshake's,
		 * above, may (mac80211 drops the others the same way: ieee80211_drop_unencrypted()).
		 */
		if (!(flags & RX_FLAG_DECRYPTED)) {
			radio->unciphered++;
			return;
		}
		*(skb->data[0] & 1 ? &radio->received_group : &radio->received) += 1;
		radio->received_at = lx_os_nanoseconds();
		if (skb->data[0] & 1 && radio->told_group < 16) {
			radio->told_group++;
			frame_told("to everybody", skb->data, skb->len, flags);
		}
		lx_os_net_input(skb->data, skb->len);
	}
}

/* Whole seconds since AT (nanoseconds; 0: never, and 0 is said) */
static unsigned long long
seconds_since(unsigned long long at)
{
	return at != 0 ? (lx_os_nanoseconds() - at) / 1000000000ull : 0;
}

/* A management frame from the access point of the network being joined. */
static void
management_received(struct lx_radio *radio, const uint8_t *f, unsigned length)
{
	int answer = ANSWER_NONE;
	unsigned status = 0;

	if (radio->sta == NULL || length < 26 || memcmp(f + 10, radio->target.address, ETH_ALEN) != 0 ||
	    memcmp(f + 4, radio->vif->addr, ETH_ALEN) != 0) {
		return;
	}
	if (f[0] == 0xd0 && length >= 26 && radio->told_action < 16) {
		/* (what the access point asks that is not answered here: 10/7 a request to move to another (802.11v), 8/0 a
		 * question whether we are still the station it knows (SA query)) */
		radio->told_action++;
		lx_tell("lx: an action frame from the access point: category %u, action %u, %u bytes\n", f[24], f[25], length);
	}
	/*
	 * (Each answer only while the join waits for it: an authentication answered again by the access point -- our
	 * acknowledgement lost -- must not end the wait for the association with "refused", and an association response that
	 * comes after the first, from the access point or from anyone in range, must not rewrite the elements and number
	 * station_join() is reading.)
	 */
	if (f[0] == 0xb0 && length >= 30 && radio->reached == IEEE80211_STA_NONE) {
		/* authentication: algorithm, step (2: the answer), status */
		status = f[28] | f[29] << 8;
		answer = (f[26] | f[27] << 8) != 2 ? ANSWER_NONE : status == 0 ? ANSWER_AUTHENTICATED : ANSWER_REFUSED;
	} else if (f[0] == 0x10 && length >= 30 && radio->reached == IEEE80211_STA_AUTH) {
		/* association response: capabilities, status, our number, elements */
		status = f[26] | f[27] << 8;
		answer = status == 0 ? ANSWER_ASSOCIATED : ANSWER_REFUSED;
		lx_os_lock();
		if (radio->answer == ANSWER_NONE) {
			radio->aid = (uint16_t)((f[28] | f[29] << 8) & 0x3fff);
			radio->answer_length = length - 30 < ELEMENTS_MOST ? length - 30 : ELEMENTS_MOST;
			memcpy(radio->answer_elements, f + 30, radio->answer_length);
		} else {
			answer = ANSWER_NONE;
		}
		lx_os_unlock();
	} else if (f[0] == 0xd0 && length >= 28 && f[24] == 3 && radio->reached >= IEEE80211_STA_ASSOC && lx_os_option("wifi_ba")) {
		/* an action frame, block ack's: ADDBA request (0) or DELBA (2); done on the driver's terms in ba_handle() */
		unsigned tid;

		lx_os_lock();
		if (f[25] == 0 && length >= 33) {
			unsigned params = f[27] | f[28] << 8;

			tid = params >> 2 & 7;
			radio->ba[tid].start = true;
			radio->ba[tid].amsdu = params & 1;
			radio->ba[tid].size = (uint16_t)(params >> 6);
			radio->ba[tid].token = f[26];
			radio->ba[tid].timeout = (uint16_t)(f[29] | f[30] << 8);
			radio->ba[tid].ssn = (uint16_t)((f[31] | f[32] << 8) >> 4);
			radio->ba_asked |= (uint8_t)(1u << tid);
		} else if (f[25] == 2) {
			tid = (f[26] | f[27] << 8) >> 12 & 7;
			radio->ba[tid].start = false;
			radio->ba_asked |= (uint8_t)(1u << tid);
		}
		lx_os_unlock();
		queue_work(radio->work, &radio->ba_work);
		return;
	} else if (f[0] == 0xc0 || f[0] == 0xa0) {	/* the access point shows us the door: with a reason */
		status = f[24] | f[25] << 8;
		answer = ANSWER_GONE;
		lx_tell("lx: THE ACCESS POINT %s US, reason %u, %llu s after we joined; the last data frame sent %llu s before, "
		    "received %llu s before\n", f[0] == 0xc0 ? "DEAUTHENTICATES" : "DISASSOCIATES", status, seconds_since(radio->joined_at),
		    seconds_since(radio->sent_at), seconds_since(radio->received_at));
		if (radio->joined) {
			radio->joined = false;
			radio->last_error = ECONNRESET;
			lx_os_net_link(0);
			lx_os_station_lost(ECONNRESET);
		}
	}
	if (answer != ANSWER_NONE) {
		lx_os_lock();
		radio->answer = answer;
		radio->answer_status = (uint16_t)status;
		lx_os_wakeup(&radio->answer);
		lx_os_unlock();
	}
}

/*
 * A frame the radio has received, with the driver's description behind it (where, how strong,
 * and in which form: an Ethernet frame, or 802.11 as it was on the air).
 */
void
linuxkpi_ieee80211_rx(struct ieee80211_hw *hw, struct sk_buff *skb, struct ieee80211_sta *sta, struct napi_struct *napi,
    struct list_head *list)
{
	struct lx_radio *radio = radio_of(hw);
	const struct ieee80211_rx_status *status = IEEE80211_SKB_RXCB(skb);

	radio->frames++;
	radio->group_air += !(status->flag & RX_FLAG_8023) && skb->len >= 24 && (skb->data[0] & 0x0c) == 0x08 && (skb->data[4] & 1);
	if (status->flag & RX_FLAG_8023) {
		ethernet_received(radio, skb, status->flag);
	} else if (skb->len >= 36 && (skb->data[0] == 0x80 || skb->data[0] == 0x50)) {	/* a beacon, an answer to a probe */
		heard(radio, skb->data, skb->len, status->freq, status->signal);
	} else if (skb->len >= 24 && (skb->data[0] & 0x0c) == 0x00) {
		radio->others++;
		if (station_use(radio)) {
			management_received(radio, skb->data, skb->len);
			station_done(radio);
		}
	} else if (to_ethernet(skb, (status->flag & RX_FLAG_IV_STRIPPED) != 0)) {
		ethernet_received(radio, skb, status->flag);
	} else {
		radio->others++;
		radio->group_lost += skb->len >= 10 && (skb->data[0] & 0x0c) == 0x08 && (skb->data[4] & 1);
	}
	dev_kfree_skb_any(skb);
}

/* ---- the station: an interface, a scan ---------------------------------------------------------------- */

/* The radio started and an interface in station mode on it, as mac80211 brings one up. 0, or an errno. */
static int
station_up(struct lx_radio *radio)
{
	struct ieee80211_hw *hw = &radio->hw;
	struct ieee80211_vif *vif;
	int ret;

	if (radio->vif != NULL) {
		return (0);
	}
	if (is_zero_ether_addr(hw->wiphy->perm_addr)) {
		lx_tell("lx: THE RADIO HAS NO ADDRESS (the kernel was given none, and the firmware has none): no interface is made\n");
		return (EADDRNOTAVAIL);
	}
	radio->vif_memory = kzalloc(64 + sizeof(*vif) + hw->vif_data_size, GFP_KERNEL);
	if (radio->vif_memory == NULL) {
		return (ENOMEM);
	}
	vif = (struct ieee80211_vif *)roundup2((uintptr_t)radio->vif_memory, 64);
	vif->type = NL80211_IFTYPE_STATION;
	memcpy(vif->addr, hw->wiphy->perm_addr, ETH_ALEN);
	memcpy(vif->bss_conf.addr, hw->wiphy->perm_addr, ETH_ALEN);
	vif->bss_conf.vif = vif;
	vif->bss_conf.bssid = no_network;	/* (the driver compares every beacon's sender with it) */
	vif->link_conf[0] = &vif->bss_conf;
	/* the firmware is to take Ethernet frames and to give them, if the driver offers that (its frame mode) */
	if (ieee80211_hw_check(hw, SUPPORTS_TX_ENCAP_OFFLOAD)) {
		vif->offload_flags |= IEEE80211_OFFLOAD_ENCAP_ENABLED;
	}
	if (ieee80211_hw_check(hw, SUPPORTS_RX_DECAP_OFFLOAD)) {
		vif->offload_flags |= IEEE80211_OFFLOAD_DECAP_ENABLED;
	}

	mutex_lock(&hw->wiphy->mtx);
	ret = radio->ops->start(hw);
	printf("lx: the radio is started: %d\n", ret);
	if (ret == 0) {
		radio->started = true;
		ret = radio->ops->add_interface(hw, vif);
		lx_tell("lx: an interface in station mode is added to it: %d (Ethernet frames %s the firmware, %s it)\n", ret,
		    vif->offload_flags & IEEE80211_OFFLOAD_ENCAP_ENABLED ? "to" : "NOT to", vif->offload_flags &
		    IEEE80211_OFFLOAD_DECAP_ENABLED ? "from" : "NOT from");
		if (ret == 0) {
			radio->vif = vif;
		} else {
			/* (as mac80211's ieee80211_do_open() does: started again, the driver would refuse, being on already) */
			radio->ops->stop(hw, false);
			radio->started = false;
		}
	}
	mutex_unlock(&hw->wiphy->mtx);
	if (ret != 0) {
		kfree(radio->vif_memory);
		radio->vif_memory = NULL;
	}
	return (-ret);
}

static void
station_down(struct lx_radio *radio)
{
	struct ieee80211_hw *hw = &radio->hw;

	station_close(radio);           /* (the receive path reads the interface's address) */
	mutex_lock(&hw->wiphy->mtx);
	if (radio->vif != NULL) {
		radio->ops->remove_interface(hw, radio->vif);
		radio->vif = NULL;
	}
	if (radio->started) {
		radio->ops->stop(hw, false);
		radio->started = false;
	}
	mutex_unlock(&hw->wiphy->mtx);
	kfree(radio->vif_memory);
	radio->vif_memory = NULL;
	station_open(radio);
	printf("lx: the interface is removed and the radio stopped\n");
}

/*
 * A scan of every channel the regulatory domain allows, or of those `what` names. With a name
 * the radio asks for that network on every channel where it may send (a probe request; and the
 * access points that hear it answer); without one it asks for any network there, or, if it
 * is to be `quiet`, only listens. 0 when the driver has said the scan is over.
 */
static int
station_scan(struct lx_radio *radio, const uint8_t *name, unsigned name_length, bool quiet, const struct hakios_sta_scan *what)
{
	struct ieee80211_hw *hw = &radio->hw;
	struct ieee80211_scan_request *request;
	struct cfg80211_ssid asked;
	unsigned long long began;
	int channels = 0, ret;

	for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {
		channels += hw->wiphy->bands[band] != NULL ? hw->wiphy->bands[band]->n_channels : 0;
	}
	request = kzalloc(sizeof(*request) + channels * sizeof(request->req.channels[0]), GFP_KERNEL);
	if (request == NULL) {
		return (ENOMEM);
	}
	request->req.wiphy = hw->wiphy;
	for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {
		struct ieee80211_supported_band *has = hw->wiphy->bands[band];

		for (int i = 0; has != NULL && i < has->n_channels; i++) {
			bool wanted = what == NULL || what->frequency_count == 0;

			for (unsigned k = 0; what != NULL && k < what->frequency_count && !wanted; k++) {
				wanted = what->frequencies[k] == has->channels[i].center_freq;
			}
			if (wanted && !(has->channels[i].flags & IEEE80211_CHAN_DISABLED)) {
				request->req.channels[request->req.n_channels++] = &has->channels[i];
			}
		}
	}
	if (request->req.n_channels == 0) {
		kfree(request);
		return (EINVAL);
	}
	if (!quiet) {				/* (a name of no length asks for every network) */
		bzero(&asked, sizeof(asked));
		memcpy(asked.ssid, name, name_length);
		asked.ssid_len = (uint8_t)name_length;
		request->req.ssids = &asked;
		request->req.n_ssids = 1;
	}
	if (what != NULL && what->dwell_ms != 0) {
		request->req.duration = what->dwell_ms;
	}
	radio->scan = 1;
	radio->frames = radio->others = radio->heard_count = radio->heard_lost = 0;
	began = lx_os_nanoseconds();
	mutex_lock(&hw->wiphy->mtx);
	ret = radio->ops->hw_scan(hw, radio->vif, request);
	mutex_unlock(&hw->wiphy->mtx);
	printf("lx: THE DRIVER IS ASKED TO SCAN %d channels, %s: %d\n", request->req.n_channels, quiet ? "listening only" :
	    name_length != 0 ? "asking for one network by name where it may send" : "asking for any network where it may send", ret);
	if (ret == 0) {
		lx_os_lock();
		while (radio->scan == 1 && lx_os_nanoseconds() - began < 40000000000ull) {
			lx_os_sleep(&radio->scan, 100 * 1000000ull);
		}
		lx_os_unlock();
		printf("lx: %llu ms later the scan is %s\n", (lx_os_nanoseconds() - began) / 1000000ull, radio->scan == 2 ? "OVER" :
		    radio->scan == 3 ? "GIVEN UP by the driver" : "NOT OVER: the driver has not said so");
		say_heard(radio);
		if (radio->scan == 1 && radio->ops->cancel_hw_scan != NULL) {
			mutex_lock(&hw->wiphy->mtx);
			radio->ops->cancel_hw_scan(hw, radio->vif);
			mutex_unlock(&hw->wiphy->mtx);
		}
	}
	kfree(request);
	return (ret != 0 ? -ret : radio->scan == 2 ? 0 : ETIMEDOUT);
}

/* An interface, a scan that only listens, and down again: what the radio hears is said. 0, or an errno. */
int
lx_station_scan(void)
{
	struct lx_radio *radio = the_radio;
	int error;

	if (radio == NULL || !radio->registered) {
		printf("lx: no radio is registered: nothing to scan with\n");
		return (ENXIO);
	}
	if ((error = station_up(radio)) == 0) {
		error = station_scan(radio, NULL, 0, true, NULL);
	}
	station_down(radio);
	return (error);
}

/* ---- the station: block ack -------------------------------------------------------------------------- */

/*
 * The access point's requests to send us frames in aggregates (A-MPDU) for a traffic class, and to
 * stop doing so, as mac80211 handles them (net/mac80211/agg-rx.c): the driver told (its
 * ampdu_action, which sets up the firmware's reorder queue for the class), then the answer, ADDBA
 * response, with the window size the driver can take. Without this every frame goes on its own
 * and the link carries about a third of what it could. On the driver's work queue: the driver's
 * call sends WMI commands, which the thread that brought the request must be free to see answered.
 */
static void
ba_handle(struct work_struct *work)
{
	struct lx_radio *radio = __containerof(work, struct lx_radio, ba_work);
	struct ieee80211_hw *hw = &radio->hw;

	for (unsigned tid = 0; tid < 8; tid++) {
		struct ieee80211_ampdu_params params = { .sta = radio->sta, .tid = (uint8_t)tid };
		struct sk_buff *skb;
		uint8_t *frame;
		bool asked;
		int ret = 0;

		lx_os_lock();
		asked = (radio->ba_asked & 1u << tid) != 0;
		radio->ba_asked &= (uint8_t)~(1u << tid);
		params.ssn = radio->ba[tid].ssn;
		params.timeout = radio->ba[tid].timeout;
		params.amsdu = radio->ba[tid].amsdu;
		params.buf_size = radio->ba[tid].size == 0 || radio->ba[tid].size > hw->max_rx_aggregation_subframes ?
		    hw->max_rx_aggregation_subframes : radio->ba[tid].size;
		lx_os_unlock();
		if (!asked || radio->sta == NULL || radio->reached < IEEE80211_STA_ASSOC) {
			continue;
		}
		mutex_lock(&hw->wiphy->mtx);
		if (radio->ba[tid].active) {			/* a new request for a class that has one: the old one goes first */
			params.action = IEEE80211_AMPDU_RX_STOP;
			radio->ops->ampdu_action(hw, radio->vif, &params);
			radio->ba[tid].active = false;
		}
		if (radio->ba[tid].start) {
			params.action = IEEE80211_AMPDU_RX_START;
			ret = radio->ops->ampdu_action(hw, radio->vif, &params);
			radio->ba[tid].active = ret == 0;
		}
		mutex_unlock(&hw->wiphy->mtx);
		if (!radio->ba[tid].start) {
			continue;
		}
		radio->ba_sessions += ret == 0;
		radio->ba_refused += ret != 0;
		lx_tell("lx: BLOCK ACK for traffic class %u: the access point asks to send aggregates of up to %u frames; the driver "
		    "takes %u: %d\n", tid, radio->ba[tid].size, params.buf_size, ret);
		if ((skb = frame_new(radio, 24 + 9, &frame)) == NULL) {
			continue;
		}
		frame = management(radio, frame, 0xd0);
		frame[0] = 3;				/* block ack */
		frame[1] = 1;				/* ADDBA response */
		frame[2] = radio->ba[tid].token;
		frame[3] = ret == 0 ? 0 : 37;		/* success, or "the request has been declined" */
		frame[4] = 0;
		{
			unsigned answer = (params.amsdu ? 1u : 0u) | 2u | tid << 2 | (unsigned)params.buf_size << 6;

			frame[5] = (uint8_t)answer;
			frame[6] = (uint8_t)(answer >> 8);
		}
		frame[7] = (uint8_t)params.timeout;
		frame[8] = (uint8_t)(params.timeout >> 8);
		frame_send(radio, skb);
	}
}

/* ---- the station: joining a network -------------------------------------------------------------------- */

/* Wait for the access point's answer to a management frame: one of the ANSWER_s, or ANSWER_NONE when the time is up. */
static int
answer_wait(struct lx_radio *radio, unsigned ms)
{
	unsigned long long began = lx_os_nanoseconds();
	int answer;

	lx_os_lock();
	while (radio->answer == ANSWER_NONE && lx_os_nanoseconds() - began < ms * 1000000ull) {
		lx_os_sleep(&radio->answer, 20 * 1000000ull);
	}
	answer = radio->answer;
	lx_os_unlock();
	return (answer);
}

/* The rates among `count` bytes of a rates element that the band has, as bits in the band's own order; and the "basic" ones. */
static uint32_t
rates_of(const struct ieee80211_supported_band *band, const uint8_t *rates, unsigned count, uint32_t *basic)
{
	uint32_t has = 0;

	for (unsigned i = 0; i < count; i++) {
		for (int r = 0; r < band->n_bitrates; r++) {
			if (band->bitrates[r].bitrate == (rates[i] & 0x7f) * 5u) {	/* (half megabits there, tenths here) */
				has |= 1u << r;
				*basic |= rates[i] & 0x80 ? 1u << r : 0;
			}
		}
	}
	return (has);
}

/*
 * What the access point says it can do, into the form the driver reads it in when it tells the
 * firmware about the peer (mac.c: ath11k_peer_assoc_prepare()): rates, the HT and VHT
 * capabilities, WMM. `elements` are the association response's, or the beacon's before that.
 */
static void
station_abilities(struct lx_radio *radio, const uint8_t *elements, unsigned length)
{
	struct ieee80211_supported_band *band = radio->wiphy->bands[radio->channel->def.chan->band];
	struct ieee80211_sta *sta = radio->sta;
	struct ieee80211_bss_conf *conf = &radio->vif->bss_conf;
	const uint8_t *e;
	uint32_t rates = 0, basic = 0;

	if ((e = element(elements, length, 1)) != NULL) {
		rates |= rates_of(band, e + 2, e[1], &basic);
	}
	if ((e = element(elements, length, 50)) != NULL) {
		rates |= rates_of(band, e + 2, e[1], &basic);
	}
	sta->deflink.supp_rates[band->band] = rates;
	conf->basic_rates = basic;
	sta->wme = conf->qos = vendor_element(elements, length, wmm) != NULL;
	sta->deflink.bandwidth = radio->width == 80 ? IEEE80211_STA_RX_BW_80 : radio->width == 40 ? IEEE80211_STA_RX_BW_40 :
	    IEEE80211_STA_RX_BW_20;
	sta->deflink.rx_nss = 1;
	sta->deflink.smps_mode = IEEE80211_SMPS_OFF;
	if ((e = element(elements, length, 45)) != NULL && e[1] >= 26 && band->ht_cap.ht_supported) {	/* HT capabilities */
		struct ieee80211_sta_ht_cap *ht = &sta->deflink.ht_cap;

		ht->ht_supported = true;
		/* (without the bits for 40 MHz where the channel is 20 MHz wide) */
		ht->cap = (uint16_t)((e[2] | e[3] << 8) & (radio->width > 20 ? 0xffff : ~(IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
		    IEEE80211_HT_CAP_SGI_40)));
		ht->ampdu_factor = e[4] & 3;
		ht->ampdu_density = e[4] >> 2 & 7;
		memcpy(&ht->mcs, e + 5, sizeof(ht->mcs));
		sta->deflink.rx_nss = ht->mcs.rx_mask[1] != 0 ? 2 : 1;
	}
	if ((e = element(elements, length, 191)) != NULL && e[1] >= 12 && band->vht_cap.vht_supported) {	/* VHT capabilities */
		struct ieee80211_sta_vht_cap *vht = &sta->deflink.vht_cap;

		vht->vht_supported = true;
		vht->cap = e[2] | e[3] << 8 | e[4] << 16 | (uint32_t)e[5] << 24;
		memcpy(&vht->vht_mcs, e + 6, sizeof(vht->vht_mcs));
	}
	if ((e = element(elements, length, 61)) != NULL && e[1] >= 22) {	/* HT operation: the protection in use */
		conf->ht_operation_mode = (uint16_t)(e[4] | e[5] << 8);
	}
	if ((e = element(elements, length, 5)) != NULL && e[1] >= 2 && e[3] != 0) {	/* the TIM: every how many beacons */
		conf->dtim_period = e[3];
	}
}

/*
 * Our association request's elements, after the two fixed fields: the name, our rates, what
 * 802.11h asks of a station where the access point uses it, RSN (what we agree to of what it
 * offers: CCMP between the two, its cipher for the group, a passphrase's key), our HT and VHT
 * capabilities if it has them, and WMM. Returns their length.
 */
static unsigned
request_elements(struct lx_radio *radio, uint8_t *out, unsigned group_cipher)
{
	const struct lx_target *target = &radio->target;
	struct linuxkpi_ieee80211_channel *channel = radio->channel->def.chan;
	struct ieee80211_supported_band *band = radio->wiphy->bands[channel->band];
	uint8_t *at = out;
	int count = band->n_bitrates;

	*at++ = 0;
	*at++ = radio->want_length;
	memcpy(at, radio->want, radio->want_length);
	at += radio->want_length;
	*at++ = 1;
	*at++ = (uint8_t)(count < 8 ? count : 8);
	for (int r = 0; r < count; r++) {
		if (r == 8) {
			*at++ = 50;
			*at++ = (uint8_t)(count - 8);
		}
		*at++ = (uint8_t)(band->bitrates[r].bitrate / 5 | (radio->vif->bss_conf.basic_rates & 1u << r ? 0x80 : 0));
	}
	if (target->capability & 0x0100) {	/* spectrum management: the power we can send with, the channels we have */
		*at++ = 33;
		*at++ = 2;
		*at++ = 0;
		*at++ = (uint8_t)channel->max_power;
		*at++ = 36;
		*at++ = 2;
		*at++ = (uint8_t)channel_of(channel->center_freq);
		*at++ = 1;
	}
	radio->rsn[0] = 48;
	radio->rsn[1] = 20;
	memcpy(radio->rsn + 2, "\x01\x00\x00\x0f\xac\x04\x01\x00\x00\x0f\xac\x04\x01\x00\x00\x0f\xac\x02\x00\x00", 20);
	radio->rsn[7] = (uint8_t)group_cipher;
	memcpy(at, radio->rsn, 22);
	at += 22;
	if (element(target->elements, target->elements_length, 45) != NULL && band->ht_cap.ht_supported) {
		uint16_t cap = (uint16_t)(band->ht_cap.cap & (radio->width > 20 ? 0xffff : ~(IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
		    IEEE80211_HT_CAP_SGI_40)));

		*at++ = 45;
		*at++ = 26;
		bzero(at, 26);
		at[0] = (uint8_t)cap;
		at[1] = (uint8_t)(cap >> 8);
		at[2] = (uint8_t)(band->ht_cap.ampdu_factor | band->ht_cap.ampdu_density << 2);
		memcpy(at + 3, &band->ht_cap.mcs, sizeof(band->ht_cap.mcs));
		at += 26;
	}
	if (element(target->elements, target->elements_length, 191) != NULL && band->vht_cap.vht_supported) {
		*at++ = 191;
		*at++ = 12;
		at[0] = (uint8_t)band->vht_cap.cap;
		at[1] = (uint8_t)(band->vht_cap.cap >> 8);
		at[2] = (uint8_t)(band->vht_cap.cap >> 16);
		at[3] = (uint8_t)(band->vht_cap.cap >> 24);
		memcpy(at + 4, &band->vht_cap.vht_mcs, sizeof(band->vht_cap.vht_mcs));
		at += 12;
	}
	if (vendor_element(target->elements, target->elements_length, wmm) != NULL) {
		memcpy(at, "\xdd\x07\x00\x50\xf2\x02\x00\x01\x00", 9);
		at += 9;
	}
	return ((unsigned)(at - out));
}

/*
 * What kind of protection the access point offers (its RSN element: version, the group's
 * cipher, the ciphers and the kinds of key management it takes, capabilities). NULL if we can
 * join it -- CCMP, a passphrase's key (kind 2), management frames unprotected --, and
 * *group_cipher is then what it ciphers frames to everybody with; else what stands in the way.
 */
static const char *
protection(const struct lx_target *target, unsigned *group_cipher)
{
	const uint8_t *rsn = element(target->elements, target->elements_length, 48), *at, *end;
	bool ccmp = false, passphrase = false;
	unsigned count;

	if (rsn == NULL) {
		return (target->capability & 0x10 ? "it is protected by something older than WPA2" : "it is not protected at all: an "
		       "open network is not joined by this");
	}
	at = rsn + 2;
	end = at + rsn[1];
	if (end - at < 8 || at[2] != 0x00 || at[3] != 0x0f || at[4] != 0xac) {
		return ("its RSN element is not one this reads");
	}
	*group_cipher = at[5];
	count = at[6] | at[7] << 8;
	at += 8;
	for (; count != 0 && end - at >= 4; count--, at += 4) {
		ccmp |= at[0] == 0x00 && at[1] == 0x0f && at[2] == 0xac && at[3] == 4;
	}
	if (end - at < 2) {
		return ("its RSN element names no kind of key management");
	}
	count = at[0] | at[1] << 8;
	at += 2;
	for (; count != 0 && end - at >= 4; count--, at += 4) {
		passphrase |= at[0] == 0x00 && at[1] == 0x0f && at[2] == 0xac && at[3] == 2;
	}
	/* (TKIP for what goes to everybody, CCMP between the two: WPA/WPA2 mixed, many routers' default, for old stations) */
	if (*group_cipher != 4 && *group_cipher != 2) {
		return ("it ciphers frames to everybody with something other than CCMP or TKIP, which is not done here");
	}
	if (!ccmp) {
		return ("it does not offer CCMP");
	}
	if (!passphrase) {
		return ("it does not take a passphrase's key of the WPA2 kind (WPA3 only, or an enterprise network)");
	}
	if (end - at >= 2 && (at[0] & 0x40)) {
		return ("it requires protected management frames, which are not done here");
	}
	return (NULL);
}

/*
 * A key for the driver to give the firmware: CCMP for frames between us and the access point, and for the group's
 * CCMP or TKIP (KEYLEN 32: its key and the two Michael keys, the one to receive with at 24, as mac80211 lays it out).
 */
static struct ieee80211_key_conf *
key_set(struct lx_radio *radio, const uint8_t *key, unsigned keylen, unsigned index, bool pairwise, int *error)
{
	struct ieee80211_key_conf *conf = kzalloc(sizeof(*conf) + 32, GFP_KERNEL);
	const bool tkip = keylen == 32;

	if (conf == NULL) {
		*error = -ENOMEM;
		return (NULL);
	}
	conf->cipher = tkip ? WLAN_CIPHER_SUITE_TKIP : WLAN_CIPHER_SUITE_CCMP;
	conf->keyidx = (uint8_t)index;
	conf->keylen = (uint8_t)keylen;
	conf->iv_len = 8;
	conf->icv_len = tkip ? 4 : 8;
	conf->flags = pairwise ? IEEE80211_KEY_FLAG_PAIRWISE : 0;
	conf->link_id = -1;
	memcpy(conf->key, key, keylen);
	mutex_lock(&radio->wiphy->mtx);
	*error = radio->ops->set_key(&radio->hw, SET_KEY, radio->vif, pairwise ? radio->sta : NULL, conf);
	mutex_unlock(&radio->wiphy->mtx);
	return (conf);
}

static void
key_drop(struct lx_radio *radio, struct ieee80211_key_conf **conf, bool pairwise)
{
	if (*conf != NULL) {
		mutex_lock(&radio->wiphy->mtx);
		radio->ops->set_key(&radio->hw, DISABLE_KEY, radio->vif, pairwise ? radio->sta : NULL, *conf);
		mutex_unlock(&radio->wiphy->mtx);
		explicit_bzero((*conf)->key, (*conf)->keylen);
		kfree(*conf);
		*conf = NULL;
	}
}

/* The access point has changed the group's key (it does every so often): the new one to the driver, the old one gone. */
static void
group_rekey(struct work_struct *work)
{
	struct lx_radio *radio = __containerof(work, struct lx_radio, group_work);
	struct ieee80211_key_conf *old = radio->group_key, *fresh;
	uint8_t key[32];
	unsigned length, index;
	int error = 0;

	lx_os_lock();
	memcpy(key, radio->group_next, sizeof(key));
	length = radio->group_next_length;
	index = radio->group_next_index;
	lx_os_unlock();
	radio->rekeys++;
	if (old != NULL && old->keyidx == index) {
		/*
		 * (the new key under the old one's number: the driver disables a key by its number, so the old one goes first --
		 * as mac80211's ieee80211_hw_key_replace() does -- or the disabling would take the new one away)
		 */
		key_drop(radio, &old, false);
		radio->group_key = NULL;
	}
	fresh = key_set(radio, key, length, index, false, &error);
	explicit_bzero(key, sizeof(key));
	lx_tell("lx: the group's new key (number %u) is given to the driver: %d\n", index, error);
	if (error != 0) {
		/*
		 * The firmware did not take the new key: the old one stays (it is not dropped for a key that is not there), and the
		 * new configuration, which key_set() returns even then, is wiped and freed; nothing was installed to disable.
		 */
		if (fresh != NULL) {
			explicit_bzero(fresh->key, fresh->keylen);
			kfree(fresh);
		}
		return;
	}
	radio->group_key = fresh;
	if (old != NULL) {
		key_drop(radio, &old, false);
	}
}

/* One step of the station's state as the driver is told of it (mac80211: drv_sta_state()). */
static int
station_state(struct lx_radio *radio, enum ieee80211_sta_state from, enum ieee80211_sta_state to)
{
	int ret;

	mutex_lock(&radio->wiphy->mtx);
	ret = radio->ops->sta_state(&radio->hw, radio->vif, radio->sta, from, to);
	mutex_unlock(&radio->wiphy->mtx);
	return (ret);
}

static void
bss_changed(struct lx_radio *radio, u64 what)
{
	/*
	 * mac80211's ieee80211_bss_info_change_notify(): a driver of one call (ath11k) gets it all through
	 * bss_info_changed; a driver of links (ath12k) has none, and gets what is the interface's through
	 * vif_cfg_changed first, then the rest, its link's, through link_info_changed.
	 */
	const u64 of_the_interface = BSS_CHANGED_ASSOC | BSS_CHANGED_IDLE | BSS_CHANGED_PS | BSS_CHANGED_IBSS |
	    BSS_CHANGED_ARP_FILTER | BSS_CHANGED_SSID | BSS_CHANGED_MLD_VALID_LINKS | BSS_CHANGED_MLD_TTLM;

	mutex_lock(&radio->wiphy->mtx);
	if (radio->ops->bss_info_changed != NULL) {
		radio->ops->bss_info_changed(&radio->hw, radio->vif, &radio->vif->bss_conf, what);
	} else {
		if ((what & of_the_interface) != 0 && radio->ops->vif_cfg_changed != NULL) {
			radio->ops->vif_cfg_changed(&radio->hw, radio->vif, what & of_the_interface);
		}
		if ((what & ~of_the_interface) != 0 && radio->ops->link_info_changed != NULL) {
			radio->ops->link_info_changed(&radio->hw, radio->vif, &radio->vif->bss_conf, what & ~of_the_interface);
		}
	}
	mutex_unlock(&radio->wiphy->mtx);
}

/* Everything a join has made, undone in mac80211's order; as far as it got. */
static void
station_leave(struct lx_radio *radio)
{
	struct ieee80211_hw *hw = &radio->hw;
	struct ieee80211_vif *vif = radio->vif;
	int state = radio->reached;

	/* (a reply the receive path was making to the access point finished, and no other begun, before the handshake's state
	 * is cleared and the station freed) */
	station_close(radio);
	if (radio->joined) {
		radio->joined = false;
		lx_os_net_link(0);
	}
	if (radio->sta != NULL && state >= IEEE80211_STA_AUTH && radio->answer != ANSWER_GONE) {
		struct sk_buff *skb;
		uint8_t *frame;

		if ((skb = frame_new(radio, 26, &frame)) != NULL) {	/* deauthentication, reason 3: we are leaving */
			frame = management(radio, frame, 0xc0);
			frame[0] = 3;
			frame[1] = 0;
			frame_send(radio, skb);
			lx_pause_ms(50);
		}
	}
	cancel_work_sync(&radio->group_work);
	explicit_bzero(radio->group_next, sizeof(radio->group_next));	/* (the work that reads it is not running) */
	cancel_work_sync(&radio->ba_work);
	radio->ba_asked = 0;
	bzero(radio->ba, sizeof(radio->ba));		/* (the driver forgets the classes' queues with the station) */
	key_drop(radio, &radio->group_key, false);
	key_drop(radio, &radio->pairwise_key, true);
	explicit_bzero(&radio->wpa, sizeof(radio->wpa));
	for (; radio->sta != NULL && state > IEEE80211_STA_NOTEXIST; state--) {
		station_state(radio, state, state - 1);
	}
	if (vif != NULL && vif->cfg.assoc) {
		vif->cfg.assoc = false;
		vif->cfg.aid = 0;
		bss_changed(radio, BSS_CHANGED_ASSOC);
	}
	if (radio->channel != NULL) {
		mutex_lock(&hw->wiphy->mtx);
		radio->ops->unassign_vif_chanctx(hw, vif, &vif->bss_conf, radio->channel);
		vif->bss_conf.chanctx_conf = NULL;
		radio->ops->remove_chanctx(hw, radio->channel);
		mutex_unlock(&hw->wiphy->mtx);
		kfree(radio->channel);
		radio->channel = NULL;
	}
	if (vif != NULL) {
		vif->bss_conf.bssid = no_network;
		bss_changed(radio, BSS_CHANGED_BSSID);
	}
	kfree(radio->sta_memory);
	radio->sta_memory = radio->sta = NULL;
	radio->reached = IEEE80211_STA_NOTEXIST;
	station_open(radio);
}

/*
 * How wide the channel is to be: with wifi_wide=1 as wide as the access point says it works (its
 * HT operation element: the second 20 MHz above or below; its VHT operation element: 80 MHz around
 * a centre) and as the radio may tune (every 20 MHz of it allowed here); else 20 MHz. 80 MHz
 * only at 5 GHz. mac80211 does this in ieee80211_determine_chan_mode().
 */
static void
station_width(struct lx_radio *radio, struct linuxkpi_ieee80211_channel *primary, struct cfg80211_chan_def *def)
{
	const struct lx_target *target = &radio->target;
	struct ieee80211_supported_band *band = radio->wiphy->bands[primary->band];
	const uint8_t *ht = element(target->elements, target->elements_length, 61);
	const uint8_t *vht = element(target->elements, target->elements_length, 192);
	unsigned offset;

	def->chan = primary;
	def->width = NL80211_CHAN_WIDTH_20;
	def->center_freq1 = primary->center_freq;
	radio->width = 20;
	if (!lx_os_option("wifi_wide") || ht == NULL || ht[1] < 22 || !band->ht_cap.ht_supported ||
	    !(band->ht_cap.cap & IEEE80211_HT_CAP_SUP_WIDTH_20_40) || !(ht[3] & 4)) {
		return;
	}
	if (vht != NULL && vht[1] >= 3 && vht[2] == 1 && primary->band == NL80211_BAND_5GHZ && band->vht_cap.vht_supported) {
		unsigned center = 5000 + 5 * vht[3];
		bool all = true;

		for (unsigned frequency = center - 30; frequency <= center + 30; frequency += 20) {
			struct linuxkpi_ieee80211_channel *c = linuxkpi_ieee80211_get_channel(radio->wiphy, frequency);

			all &= c != NULL && !(c->flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_80MHZ));
		}
		if (all && primary->center_freq >= center - 30 && primary->center_freq <= center + 30) {
			def->width = NL80211_CHAN_WIDTH_80;
			def->center_freq1 = center;
			radio->width = 80;
			return;
		}
	}
	offset = ht[3] & 3;		/* the second 20 MHz: 1 above, 3 below, 0 none */
	if (offset == 1 || offset == 3) {
		struct linuxkpi_ieee80211_channel *second = linuxkpi_ieee80211_get_channel(radio->wiphy, offset == 1 ?
		    primary->center_freq + 20 : primary->center_freq - 20);

		if (second != NULL && !(second->flags & IEEE80211_CHAN_DISABLED) && !(primary->flags & (offset == 1 ?
		    IEEE80211_CHAN_NO_HT40PLUS : IEEE80211_CHAN_NO_HT40MINUS))) {
			def->width = NL80211_CHAN_WIDTH_40;
			def->center_freq1 = offset == 1 ? primary->center_freq + 10 : primary->center_freq - 10;
			radio->width = 40;
		}
	}
}

/*
 * Join the network of that name with that passphrase, in the order mac80211 goes through
 * (net/mac80211/mlme.c of Linux: ieee80211_mgd_auth(), ieee80211_mgd_assoc(), and what the
 * supplicant does after them): the access point found by a scan that asks for the network; the
 * channel taken; the access point made a station the driver knows; authentication; association;
 * the handshake; the keys. 0 when frames can pass, or an errno with the reason said. A network
 * that was joined before is left first. The access point is the one a scan has heard best --
 * the last scan, if that heard the network, or one made now.
 */
static int
station_join(struct lx_radio *radio, const struct hakios_sta_join *what)
{
	const uint8_t *name = what->ssid;
	unsigned name_length = what->ssid_length;
	struct ieee80211_hw *hw = &radio->hw;
	struct ieee80211_vif *vif;
	struct linuxkpi_ieee80211_channel *channel;
	struct lx_target *target = &radio->target;
	struct sk_buff *skb;
	uint8_t *frame;
	const uint8_t *e;
	const char *obstacle;
	unsigned long long began;
	unsigned group_cipher = 0, length;
	int ret, error = 0, answer = ANSWER_NONE;

	if (name_length == 0 || name_length > sizeof(radio->want)) {
		return (EINVAL);
	}
	if (what->security != HAKIOS_STA_WPA2_PSK) {
		lx_tell("lx: a network without WPA2 and a passphrase is asked for: that is not built\n");
		return (ENOTSUP);
	}
	if (radio->sta != NULL) {
		station_leave(radio);
		lx_tell("lx: the network joined before is left\n");
	}
	began = lx_os_nanoseconds();
	if (began < radio->left_until) {
		lx_tell("lx: no network is joined for 60 s after Michael's check failed twice (TKIP's countermeasures): %llu s to go\n",
		    (radio->left_until - began) / 1000000000ull + 1);
		return (EAGAIN);
	}
	INIT_WORK(&radio->group_work, group_rekey);
	INIT_WORK(&radio->ba_work, ba_handle);
	radio->ba_asked = 0;
	bzero(radio->ba, sizeof(radio->ba));
	memcpy(radio->want, name, name_length);
	radio->want_length = (uint8_t)name_length;
	/* (under the lock: heard() writes the target under it, from the receive thread) */
	lx_os_lock();
	bzero(target, sizeof(*target));
	memcpy(radio->want_bssid, what->bssid, ETH_ALEN);
	radio->target_fixed = false;
	lx_os_unlock();
	if ((ret = station_up(radio)) != 0) {
		return (ret);
	}
	vif = radio->vif;
	lx_os_lock();
	for (unsigned i = 0; i < radio->heard_count; i++) {
		const struct lx_heard *network = &radio->heard[i];

		if (network->name_length == name_length && memcmp(network->name, name, name_length) == 0 && network->elements_length != 0 &&
		    (is_zero_ether_addr(what->bssid) || memcmp(what->bssid, network->sender, ETH_ALEN) == 0) &&
		    (!target->found || network->signal > target->signal)) {
			target->found = true;
			memcpy(target->address, network->sender, ETH_ALEN);
			target->frequency = network->frequency;
			target->interval = network->interval;
			target->capability = network->capability;
			target->signal = network->signal;
			target->elements_length = network->elements_length;
			memcpy(target->elements, network->elements, network->elements_length);
		}
	}
	lx_os_unlock();
	for (unsigned attempt = 0; attempt < 3 && !target->found; attempt++) {
		station_scan(radio, name, name_length, false, NULL);
	}
	/* the choice is made: a beacon heard from here on does not change it (the join goes on with this one's address and elements) */
	lx_os_lock();
	radio->target_fixed = true;
	lx_os_unlock();
	if (!target->found) {
		lx_tell("lx: THE NETWORK THAT IS WANTED WAS NOT HEARD (a name of %u bytes), in three scans\n", name_length);
		return (ENOENT);
	}
	channel = linuxkpi_ieee80211_get_channel(hw->wiphy, target->frequency);
	if ((e = element(target->elements, target->elements_length, 3)) != NULL && e[1] == 1 && channel != NULL &&
	    linuxkpi_ieee80211_get_channel(hw->wiphy, linuxkpi_ieee80211_channel_to_frequency(e[2], channel->band)) != NULL) {
		/* (a beacon can be heard on the channel next to its own: where it says it is counts) */
		channel = linuxkpi_ieee80211_get_channel(hw->wiphy, linuxkpi_ieee80211_channel_to_frequency(e[2], channel->band));
	}
	obstacle = protection(target, &group_cipher);
	lx_tell("lx: the network that is wanted: an access point on channel %u (%u MHz) at %d dBm, capabilities %#x, beacons every "
	    "%u units; HT %s, VHT %s, WMM %s; %s%s\n", channel != NULL ? channel_of(channel->center_freq) : 0, channel != NULL ?
	    channel->center_freq : 0, target->signal, target->capability, target->interval, element(target->elements,
	    target->elements_length, 45) ? "yes" : "no", element(target->elements, target->elements_length, 191) ? "yes" : "no",
	    vendor_element(target->elements, target->elements_length, wmm) ? "yes" : "no", obstacle == NULL ? (group_cipher == 2 ?
	    "WPA2 with a passphrase, CCMP, and TKIP to everybody: it can be joined" : "WPA2 with a passphrase and CCMP: it can be joined") :
	    "IT CANNOT BE JOINED: ", obstacle == NULL ? "" : obstacle);
	if (obstacle != NULL || channel == NULL || (channel->flags & IEEE80211_CHAN_DISABLED)) {
		return (ENOTSUP);
	}

	/* the key of the name and the passphrase, and what the handshake needs besides */
	began = lx_os_nanoseconds();
	bzero(&radio->wpa, sizeof(radio->wpa));
	radio->wpa.group_cipher = group_cipher;
	if (what->passphrase_length != 0) {
		lx_wpa_pmk(what->passphrase, what->passphrase_length, name, name_length, radio->wpa.pmk);
	} else {
		memcpy(radio->wpa.pmk, what->pmk, sizeof(radio->wpa.pmk));
	}
	memcpy(radio->wpa.own, vif->addr, ETH_ALEN);
	memcpy(radio->wpa.peer, target->address, ETH_ALEN);
	get_random_bytes(radio->wpa.own_nonce, sizeof(radio->wpa.own_nonce));
	radio->wpa.rsn = radio->rsn;
	radio->wpa.rsn_length = 22;
	/* (the access point's own, which its message 3 must repeat: protection() has found it there) */
	e = element(target->elements, target->elements_length, 48);
	radio->wpa.target_rsn = e;
	radio->wpa.target_rsn_length = e != NULL ? 2u + e[1] : 0;
	radio->handshake = LX_WPA_NOTHING;
	lx_tell("lx: the key of the name (%u bytes) and the passphrase (%u bytes; 0: the key itself was given) is there: %llu ms\n",
	    name_length, what->passphrase_length, (lx_os_nanoseconds() - began) / 1000000ull);

	/* the access point's address, and its channel, 20 MHz wide */
	vif->bss_conf.bssid = target->address;
	vif->bss_conf.beacon_int = target->interval;
	vif->bss_conf.assoc_capability = target->capability;
	vif->bss_conf.dtim_period = 1;
	vif->bss_conf.use_short_slot = (target->capability & 0x0400) != 0 || channel->band != NL80211_BAND_2GHZ;
	vif->bss_conf.use_short_preamble = (target->capability & 0x0020) != 0;
	memcpy(vif->cfg.ap_addr, target->address, ETH_ALEN);
	memcpy(vif->cfg.ssid, name, name_length);
	vif->cfg.ssid_len = name_length;
	bss_changed(radio, BSS_CHANGED_BSSID);
	radio->channel = kzalloc(sizeof(*radio->channel) + hw->chanctx_data_size + 64, GFP_KERNEL);
	radio->sta_memory = kzalloc(64 + sizeof(*radio->sta) + hw->sta_data_size, GFP_KERNEL);
	if (radio->channel == NULL || radio->sta_memory == NULL) {
		kfree(radio->channel);		/* (not given to the driver: station_leave() is not to take it back from it) */
		radio->channel = NULL;
		error = ENOMEM;
		goto out;
	}
	station_width(radio, channel, &radio->channel->def);
	radio->channel->min_def = radio->channel->def;
	radio->channel->rx_chains_static = radio->channel->rx_chains_dynamic = 2;
	vif->bss_conf.chanreq.oper = radio->channel->def;
	mutex_lock(&hw->wiphy->mtx);
	ret = radio->ops->add_chanctx(hw, radio->channel);
	if (ret == 0) {
		vif->bss_conf.chanctx_conf = radio->channel;
		ret = radio->ops->assign_vif_chanctx(hw, vif, &vif->bss_conf, radio->channel);
		if (ret != 0) {
			/* (as mac80211 undoes it: the context removed; the interface, never given it, is not taken off it) */
			vif->bss_conf.chanctx_conf = NULL;
			radio->ops->remove_chanctx(hw, radio->channel);
		}
	}
	mutex_unlock(&hw->wiphy->mtx);
	lx_tell("lx: the channel is taken, %u MHz wide around %u MHz: %d\n", radio->width, radio->channel->def.center_freq1, ret);
	if (ret != 0) {
		kfree(radio->channel);
		radio->channel = NULL;
		error = -ret;
		goto out;
	}

	/* the access point as a station of the driver's: the firmware learns of it, and the radio goes to its channel */
	radio->sta = (struct ieee80211_sta *)roundup2((uintptr_t)radio->sta_memory, 64);
	memcpy(radio->sta->addr, target->address, ETH_ALEN);
	memcpy(radio->sta->deflink.addr, target->address, ETH_ALEN);
	radio->sta->deflink.sta = radio->sta;
	radio->sta->link[0] = &radio->sta->deflink;
	station_abilities(radio, target->elements, target->elements_length);
	ret = station_state(radio, IEEE80211_STA_NOTEXIST, IEEE80211_STA_NONE);
	lx_tell("lx: the access point is made known to the driver: %d\n", ret);
	if (ret != 0) {
		kfree(radio->sta_memory);
		radio->sta_memory = radio->sta = NULL;
		error = -ret;
		goto out;
	}
	radio->reached = IEEE80211_STA_NONE;

	/* authentication, of the kind that asks nothing ("open system": the passphrase is proved in the handshake) */
	for (unsigned attempt = 0; attempt < 3 && answer == ANSWER_NONE; attempt++) {
		radio->answer = ANSWER_NONE;
		if ((skb = frame_new(radio, 30, &frame)) == NULL) {
			break;
		}
		frame = management(radio, frame, 0xb0);
		memcpy(frame, "\x00\x00\x01\x00\x00\x00", 6);	/* algorithm 0, step 1, status 0 */
		frame_send(radio, skb);
		answer = answer_wait(radio, 500);
	}
	lx_tell("lx: AUTHENTICATION: %s (status %u)\n", answer == ANSWER_AUTHENTICATED ? "the access point accepts" : answer ==
	    ANSWER_NONE ? "NO ANSWER from the access point to three requests" : "THE ACCESS POINT REFUSES", radio->answer_status);
	if (answer != ANSWER_AUTHENTICATED || (ret = station_state(radio, IEEE80211_STA_NONE, IEEE80211_STA_AUTH)) != 0) {
		error = answer == ANSWER_NONE ? ETIMEDOUT : ECONNREFUSED;
		goto out;
	}
	radio->reached = IEEE80211_STA_AUTH;

	/* association: what we can do, and that we want its protection */
	answer = ANSWER_NONE;
	for (unsigned attempt = 0; attempt < 3 && answer == ANSWER_NONE; attempt++) {
		radio->answer = ANSWER_NONE;
		if ((skb = frame_new(radio, 28 + 300, &frame)) == NULL) {
			break;
		}
		frame = management(radio, frame, 0x00);
		/* capabilities: an infrastructure network, protected, and of the access point's own what a station repeats */
		frame[0] = (uint8_t)(0x01 | 0x10 | (target->capability & 0x20));
		frame[1] = (uint8_t)((target->capability & 0x0500) >> 8);
		frame[2] = 10;				/* we listen at least every tenth beacon */
		frame[3] = 0;
		length = request_elements(radio, frame + 4, group_cipher);
		skb_trim(skb, 28 + length);
		frame_send(radio, skb);
		answer = answer_wait(radio, 500);
	}
	lx_tell("lx: ASSOCIATION: %s (status %u); we are its station number %u; its answer has %u bytes of elements\n", answer ==
	    ANSWER_ASSOCIATED ? "THE ACCESS POINT ACCEPTS" : answer == ANSWER_NONE ? "NO ANSWER from the access point to three "
	    "requests" : "THE ACCESS POINT REFUSES", radio->answer_status, radio->aid, radio->answer_length);
	if (answer != ANSWER_ASSOCIATED) {
		error = answer == ANSWER_NONE ? ETIMEDOUT : ECONNREFUSED;
		goto out;
	}
	station_abilities(radio, radio->answer_elements, radio->answer_length);
	radio->sta->aid = radio->aid;
	if ((ret = station_state(radio, IEEE80211_STA_AUTH, IEEE80211_STA_ASSOC)) != 0) {
		error = -ret;
		goto out;
	}
	radio->reached = IEEE80211_STA_ASSOC;
	vif->cfg.assoc = true;
	vif->cfg.aid = radio->aid;
	bss_changed(radio, BSS_CHANGED_ASSOC | BSS_CHANGED_BEACON_INT | BSS_CHANGED_ERP_SLOT | BSS_CHANGED_ERP_PREAMBLE |
	    BSS_CHANGED_QOS);
	if ((e = vendor_element(radio->answer_elements, radio->answer_length, wmm)) != NULL && e[1] >= 24 && e[6] == 1) {
		/* WMM's parameters: for each of the four classes how long to wait and how long to hold the air */
		mutex_lock(&hw->wiphy->mtx);
		for (unsigned i = 0; i < 4; i++) {
			const uint8_t *record = e + 10 + 4 * i;
			static const uint8_t classes[4] = { IEEE80211_AC_BE, IEEE80211_AC_BK, IEEE80211_AC_VI, IEEE80211_AC_VO };
			struct ieee80211_tx_queue_params params = { .aifs = record[0] & 0x0f, .cw_min = (uint16_t)((1u << (record[1] &
				                                    0x0f)) - 1), .cw_max = (uint16_t)((1u << (record[1] >> 4)) - 1),
				                                    .txop = (uint16_t)(record[2] | record[3] << 8), .acm = record[0] >> 4 &
				                                    1 };

			radio->ops->conf_tx(hw, vif, 0, classes[record[0] >> 5 & 3], &params);
		}
		mutex_unlock(&hw->wiphy->mtx);
	}
	lx_tell("lx: the driver is told of the association (rates %#x, HT %s, VHT %s, %u streams)\n",
	    radio->sta->deflink.supp_rates[channel->band], radio->sta->deflink.ht_cap.ht_supported ? "yes" : "no",
	    radio->sta->deflink.vht_cap.vht_supported ? "yes" : "no", radio->sta->deflink.rx_nss);

	/* the handshake: the access point begins it; its messages come in as frames and are answered where they come in */
	began = lx_os_nanoseconds();
	lx_os_lock();
	/*
	 * (A message that is not good does not end the wait: it may be a forged frame, and a frame that fails its check is discarded
	 * -- IEEE 802.11i, 8.5.3 -- while the genuine messages can still come. The reason is still said below if the time runs out.)
	 */
	while (radio->handshake != LX_WPA_KEYS && radio->handshake != LX_WPA_REFUSED && radio->answer != ANSWER_GONE &&
	    lx_os_nanoseconds() - began < 8000000000ull) {
		lx_os_sleep(&radio->handshake, 20 * 1000000ull);
	}
	lx_os_unlock();
	if (radio->handshake != LX_WPA_KEYS) {
		lx_tell("lx: THE HANDSHAKE DID NOT COME THROUGH in %llu ms: %s%s (%u of its messages came)\n", (lx_os_nanoseconds() - began) /
		    1000000ull, radio->answer == ANSWER_GONE ? "the access point has shown us the door (a wrong passphrase gives this)" :
		    radio->handshake == LX_WPA_REFUSED ? "its message 3 was refused: " : radio->handshake == LX_WPA_BAD ? "a message was "
		    "not good: " : radio->handshake == LX_WPA_ANSWER ? "our message 2 was not answered (a wrong passphrase gives this)" :
		    "the access point did not begin it", radio->handshake == LX_WPA_BAD || radio->handshake == LX_WPA_REFUSED ?
		    radio->handshake_why : "", radio->eapol);
		error = EAUTH;
		goto out;
	}
	lx_pause_ms(30);			/* (for message 4 to have left unciphered, before there is a key to cipher with) */
	radio->pairwise_key = key_set(radio, radio->wpa.pairwise, 16, 0, true, &ret);
	explicit_bzero(radio->wpa.pairwise, sizeof(radio->wpa.pairwise));	/* (the driver's now: no handshake after this one) */
	if (ret == 0) {
		radio->group_key = key_set(radio, radio->wpa.group, radio->wpa.group_length, radio->wpa.group_index, false, &ret);
	}
	lx_tell("lx: THE KEYS ARE GIVEN TO THE DRIVER, %llu ms after the association: ours with the access point, and the group's "
	    "(number %u, %u bytes): %d\n", (lx_os_nanoseconds() - began) / 1000000ull, radio->wpa.group_index,
	    radio->wpa.group_length, ret);
	if (ret != 0 || (ret = station_state(radio, IEEE80211_STA_ASSOC, IEEE80211_STA_AUTHORIZED)) != 0) {
		error = -ret;
		goto out;
	}
	radio->reached = IEEE80211_STA_AUTHORIZED;
	radio->sent = radio->sent_lost = radio->received = radio->received_group = radio->rekeys = 0;
	radio->group_lost = radio->mic_wrong = radio->told_group = radio->told_arp = radio->group_air = radio->told_action = 0;
	radio->unciphered = 0;
	radio->joined_at = lx_os_nanoseconds();
	radio->signal = target->signal;
	radio->joined = true;
	lx_os_net_link(1);
	lx_tell("lx: THE NETWORK IS JOINED: frames can pass\n");
	return (0);
out:
	station_leave(radio);
	return (error);
}

/* ---- for the rest of the layer ---------------------------------------------------------------------------- */

/* Join the network the kernel was given the name and passphrase of. 0 when frames can pass, or an errno. */
int
lx_station_join(void)
{
	static struct hakios_sta_join what;
	struct lx_radio *radio = the_radio;
	unsigned name_length = sizeof(what.ssid), passphrase_length = sizeof(what.passphrase);
	int error;

	if (radio == NULL || !radio->registered) {
		lx_tell("lx: no radio is registered: nothing to join with\n");
		return (ENXIO);
	}
	bzero(&what, sizeof(what));
	if (!lx_os_network(what.ssid, &name_length, what.passphrase, &passphrase_length)) {
		return (ENOENT);
	}
	what.ssid_length = (uint8_t)name_length;
	what.passphrase_length = (uint8_t)passphrase_length;
	what.security = HAKIOS_STA_WPA2_PSK;
	lx_os_net_attach(radio->wiphy->perm_addr);
	error = station_join(radio, &what);
	explicit_bzero(&what, sizeof(what));
	return (error);
}

/* What has passed since the network was joined. */
void
lx_station_say(void)
{
	struct lx_radio *radio = the_radio;

	if (radio != NULL) {
		lx_tell("lx: the network is %s, %llu s after it was joined: %u frames sent (%u could not be), %u received for us and "
		    "%u sent to everybody (%u of them to everybody on the air; %u more to everybody not understood; Michael's check "
		    "failed on %u); %u dropped for coming unciphered; %u messages of the handshake, the group's key changed %u times; "
		    "block ack: %u classes taken, %u refused\n", radio->joined ? "joined" : "NOT joined", radio->joined_at != 0 ?
		    (lx_os_nanoseconds() - radio->joined_at) / 1000000000ull : 0, radio->sent, radio->sent_lost, radio->received,
		    radio->received_group, radio->group_air, radio->group_lost, radio->mic_wrong, radio->unciphered, radio->eapol,
		    radio->rekeys, radio->ba_sessions, radio->ba_refused);
	}
}

/* Leave the network, if one is joined, and take the interface down. */
void
lx_station_leave(void)
{
	struct lx_radio *radio = the_radio;

	if (radio == NULL || radio->vif == NULL) {
		return;
	}
	lx_station_say();
	if (radio->sta != NULL) {
		station_leave(radio);
		lx_tell("lx: the network is left\n");
	}
	station_down(radio);
}

/* An Ethernet frame from the kernel for the network. 0, or an errno. */
int
lx_station_send(const unsigned char *frame, unsigned long length)
{
	struct lx_radio *radio = the_radio;
	int error;

	/*
	 * (counted as the receive path's frames are, so that station_leave() and station_down() do not free the station, the
	 * interface or the key under it; the driver's tx takes only its spinlocks, so the leaving's bounded wait is not held up)
	 */
	if (radio == NULL || !station_use(radio)) {
		return (ENETDOWN);
	}
	if (!radio->joined) {
		station_done(radio);
		return (ENETDOWN);
	}
	if (length >= 42 && frame[12] == 0x08 && frame[13] == 0x06 && radio->told_arp < 16) {
		radio->told_arp++;
		frame_told("sent", frame, (unsigned)length, 0);
	}
	error = ethernet_send(radio, frame, (unsigned)length) ? 0 : ENOBUFS;
	station_done(radio);
	return (error);
}

/* ---- the station boundary: what the kernel asks through sys/board/sta.h --------------------------------- */

static int
boundary_power(bool on)
{
	struct lx_radio *radio = the_radio;

	if (radio == NULL || !radio->registered) {
		return (ENXIO);
	}
	if (on) {
		return (station_up(radio));
	}
	if (radio->sta != NULL) {
		station_leave(radio);
		lx_tell("lx: the network is left\n");
	}
	station_down(radio);
	return (0);
}

static int
boundary_scan(const struct hakios_sta_scan *what)
{
	static unsigned said;
	struct lx_radio *radio = the_radio;
	unsigned long long began;
	int error;

	if (radio == NULL || !radio->registered) {
		return (ENXIO);
	}
	if ((error = station_up(radio)) != 0) {
		return (error);
	}
	began = lx_os_nanoseconds();
	error = station_scan(radio, what->ssid, what->ssid_length <= sizeof(what->ssid) ? what->ssid_length : 0, what->passive, what);
	if (said < 24) {			/* (the first few are told: whoever asks goes on asking as long as the system runs) */
		said++;
		lx_tell("lx: a scan for the kernel: %u channels named (0: all), %s, %u ms on each (0: the radio's own): %d; %u access "
		    "points heard, %u frames, in %llu ms\n", what->frequency_count, what->passive ? "listening" : "asking",
		    what->dwell_ms, error, radio->heard_count, radio->frames, (lx_os_nanoseconds() - began) / 1000000ull);
	}
	return (error);
}

static void
boundary_heard(void (*each)(const struct hakios_sta_bss *, void *), void *context)
{
	static struct hakios_sta_bss bss;	/* (one thread calls this) */
	struct lx_radio *radio = the_radio;

	for (unsigned i = 0; radio != NULL && i < radio->heard_count; i++) {
		const struct lx_heard *network = &radio->heard[i];

		lx_os_lock();
		bzero(&bss, sizeof(bss));
		memcpy(bss.bssid, network->sender, ETH_ALEN);
		memcpy(bss.ssid, network->name, network->name_length);
		bss.ssid_length = network->name_length;
		/* (a beacon can be heard on the channel next to its own: where it says it is counts) */
		bss.frequency = network->says_channel != 0 ? (uint16_t)linuxkpi_ieee80211_channel_to_frequency(network->says_channel,
		    network->frequency < 4000 ? NL80211_BAND_2GHZ : NL80211_BAND_5GHZ) : network->frequency;
		bss.rssi = network->signal;
		bss.beacon_interval = network->interval;
		bss.capability = network->capability;
		bss.age_ms = (uint32_t)((lx_os_nanoseconds() - network->last) / 1000000ull);
		bss.elements_length = network->elements_length;
		memcpy(bss.elements, network->elements, network->elements_length);
		lx_os_unlock();
		each(&bss, context);
	}
}

static int
boundary_join(const struct hakios_sta_join *what)
{
	struct lx_radio *radio = the_radio;
	int error;

	if (radio == NULL || !radio->registered) {
		return (ENXIO);
	}
	radio->joining = true;
	error = station_join(radio, what);
	radio->last_error = error;
	radio->joining = false;
	return (error);
}

static int
boundary_leave(void)
{
	struct lx_radio *radio = the_radio;

	if (radio != NULL && radio->sta != NULL) {
		lx_station_say();
		station_leave(radio);
		radio->last_error = 0;
		lx_tell("lx: the network is left\n");
	}
	return (0);
}

/* (on any thread: nothing here but reading) */
static void
boundary_state(struct hakios_sta_state *state)
{
	struct lx_radio *radio = the_radio;

	bzero(state, sizeof(*state));
	if (radio != NULL && radio->regd != NULL) {
		state->country[0] = (char)radio->regd->alpha2[0];
		state->country[1] = (char)radio->regd->alpha2[1];
	}
	if (radio == NULL || radio->vif == NULL) {
		return;
	}
	lx_os_lock();
	state->phase = radio->joined ? HAKIOS_STA_JOINED : radio->joining ? HAKIOS_STA_JOINING : radio->scan == 1 ?
	    HAKIOS_STA_SCANNING : HAKIOS_STA_IDLE;
	state->last_error = radio->last_error;
	if ((radio->joined || radio->joining) && radio->target.found) {
		memcpy(state->bss.bssid, radio->target.address, ETH_ALEN);
		memcpy(state->bss.ssid, radio->want, radio->want_length);
		state->bss.ssid_length = radio->want_length;
		state->bss.frequency = radio->channel != NULL && radio->channel->def.chan != NULL ?
		    radio->channel->def.chan->center_freq : radio->target.frequency;
		state->bss.rssi = radio->joined ? radio->signal : radio->target.signal;
		state->noise = LX_NOISE_FLOOR;
		state->tx_kbps = radio->tx_kbps;
		state->tx_mcs = radio->tx_mcs;
		state->tx_nss = radio->tx_nss;
		state->tx_kind = radio->tx_kind;
		state->tx_mhz = radio->tx_mhz;
		state->bss.beacon_interval = radio->target.interval;
		state->bss.capability = radio->target.capability;
		state->bss.elements_length = (uint16_t)radio->target.elements_length;
		memcpy(state->bss.elements, radio->target.elements, radio->target.elements_length);
	}
	lx_os_unlock();
}

/*
 * HOW THE NETWORK JOINED IS HEARD NOW. The signal of the join was the one ever said: the radio's firmware keeps the
 * access point's beacons to itself once it is joined (beacon filtering), and the driver marks the data frames it hands up
 * RX_FLAG_NO_SIGNAL_VAL -- so radio->signal stood at the join's value for as long as the network was kept. mac80211 asks
 * the driver instead, as `iw station dump` does: sta_statistics(), whose signal is the average over the frames the
 * firmware received (rssi_comb), or the beacons' if none (WMI_REQUEST_VDEV_STAT), and whose tx rate is the last one used.
 * The noise floor is the driver's own assumption (LX_NOISE_FLOOR).
 */

/* a rate in kbit/s from what mac80211 says of it (802.11n/ac/ax at 20 MHz, one stream, the long guard interval) */
static uint32_t
rate_kbps(const struct rate_info *rate, uint8_t *kind, uint16_t *mhz)
{
	static const uint16_t ht[10] = { 6500, 13000, 19500, 26000, 39000, 52000, 58500, 65000, 78000, 86700 };
	static const uint16_t he[12] = { 8600, 17200, 25800, 34400, 51600, 68800, 77400, 86000, 103200, 114700, 129000, 143400 };
	uint32_t base, factor100;
	unsigned nss = rate->nss != 0 ? rate->nss : 1;

	switch (rate->bw) {
	case RATE_INFO_BW_40: *mhz = 40; factor100 = 208; break;
	case RATE_INFO_BW_80: *mhz = 80; factor100 = 450; break;
	case RATE_INFO_BW_160: *mhz = 160; factor100 = 900; break;
	default: *mhz = 20; factor100 = 100; break;
	}
	if (rate->flags & RATE_INFO_FLAGS_HE_MCS) {
		*kind = HAKIOS_STA_RATE_HE;
		base = rate->mcs < 12 ? he[rate->mcs] : he[11];
	} else if (rate->flags & (RATE_INFO_FLAGS_VHT_MCS | RATE_INFO_FLAGS_MCS)) {
		unsigned mcs = rate->flags & RATE_INFO_FLAGS_MCS ? rate->mcs % 8 : rate->mcs;

		*kind = rate->flags & RATE_INFO_FLAGS_MCS ? HAKIOS_STA_RATE_HT : HAKIOS_STA_RATE_VHT;
		if (rate->flags & RATE_INFO_FLAGS_MCS) {
			nss = rate->mcs / 8 + 1;
		}
		base = mcs < 10 ? ht[mcs] : ht[9];
		if (rate->flags & RATE_INFO_FLAGS_SHORT_GI) {
			base = base * 10 / 9;
		}
	} else {
		*kind = HAKIOS_STA_RATE_LEGACY;
		*mhz = 20;
		return (uint32_t)rate->legacy * 100;    /* (units of 100 kbit/s) */
	}
	return base * factor100 / 100 * nss;
}

static bool
boundary_quality(void)
{
	struct lx_radio *radio = the_radio;
	struct station_info *info;
	bool changed = false;

	if (radio == NULL || !radio->joined || radio->sta == NULL || radio->ops->sta_statistics == NULL ||
	    (info = kzalloc(sizeof(*info), GFP_KERNEL)) == NULL) {
		return (false);
	}
	radio->ops->sta_statistics(&radio->hw, radio->vif, radio->sta, info);
	radio->quality_asked++;
	lx_os_lock();
	if (info->filled & BIT_ULL(NL80211_STA_INFO_SIGNAL) && info->signal < 0 && info->signal > -120) {
		radio->quality_signals++;
		changed |= radio->signal != info->signal;
		radio->signal = info->signal;
	}
	if (info->filled & BIT_ULL(NL80211_STA_INFO_TX_BITRATE)) {
		uint8_t kind;
		uint16_t mhz;
		uint32_t kbps = rate_kbps(&info->txrate, &kind, &mhz);

		changed |= kbps != radio->tx_kbps;
		radio->tx_kbps = kbps;
		radio->tx_kind = kind;
		radio->tx_mhz = mhz;
		radio->tx_mcs = kind == HAKIOS_STA_RATE_LEGACY ? 0 : info->txrate.mcs;
		radio->tx_nss = kind == HAKIOS_STA_RATE_LEGACY ? 0 : info->txrate.nss;
	}
	lx_os_unlock();
	if (radio->quality_asked <= 3 || (radio->quality_asked % 150) == 0) {
		lx_tell("lx: the network joined, asked of the driver (%u times, a signal %u of them): %d dBm, sent at %u kbit/s "
		    "(%s MCS %u, %u streams, %u MHz)\n", radio->quality_asked, radio->quality_signals, radio->signal, radio->tx_kbps,
		    radio->tx_kind == HAKIOS_STA_RATE_HE ? "HE" : radio->tx_kind == HAKIOS_STA_RATE_VHT ? "VHT" :
		    radio->tx_kind == HAKIOS_STA_RATE_HT ? "HT" : "legacy", radio->tx_mcs, radio->tx_nss, radio->tx_mhz);
	}
	kfree(info);
	return (changed);
}

static unsigned
boundary_channels(struct hakios_sta_channel *channels, unsigned most)
{
	struct lx_radio *radio = the_radio;
	unsigned count = 0;

	for (unsigned band = 0; radio != NULL && band < NUM_NL80211_BANDS; band++) {
		const struct ieee80211_supported_band *has = radio->wiphy->bands[band];

		/* apple80211's channel_fill() only encodes 2.4/5 GHz; skip 6 GHz rather than mislabelling ch 191..423 as 5 GHz. */
		if (band == NL80211_BAND_6GHZ) {
			continue;
		}
		for (int i = 0; has != NULL && i < has->n_channels && count < most; i++) {
			if (!(has->channels[i].flags & IEEE80211_CHAN_DISABLED)) {
				channels[count].frequency = (uint16_t)has->channels[i].center_freq;
				channels[count++].flags = (uint16_t)((has->channels[i].flags & IEEE80211_CHAN_NO_IR ? HAKIOS_STA_CHANNEL_PASSIVE :
				    0) | (has->channels[i].flags & IEEE80211_CHAN_RADAR ? HAKIOS_STA_CHANNEL_RADAR : 0));
			}
		}
	}
	return (count);
}

static struct hakios_sta_ops boundary = {
	.power = boundary_power,
	.scan = boundary_scan,
	.heard = boundary_heard,
	.join = boundary_join,
	.leave = boundary_leave,
	.state = boundary_state,
	.channels = boundary_channels,
	.quality = boundary_quality,
};

/*
 * The radio is the kernel's to ask from now on: an interface is brought up on it, and the
 * kernel is given the calls above. 0, or an errno.
 */
int
lx_station_offer(void)
{
	struct lx_radio *radio = the_radio;
	int error;

	if (radio == NULL || !radio->registered) {
		lx_tell("lx: no radio is registered: there is no station to offer\n");
		return (ENXIO);
	}
	{
		unsigned char given[ETH_ALEN];

		if (lx_os_radio_address(given) && memcmp(given, radio->wiphy->perm_addr, ETH_ALEN) != 0) {
			memcpy(radio->wiphy->perm_addr, given, ETH_ALEN);
			lx_tell("lx: the station takes the machine's address for the radio, not the firmware's\n");
		}
	}
	lx_os_net_attach(radio->wiphy->perm_addr);
	if ((error = station_up(radio)) != 0) {
		return (error);
	}
	memcpy(boundary.address, radio->wiphy->perm_addr, ETH_ALEN);
	lx_os_station(&boundary);
	return (0);
}

/* ... and no longer: returns when no call of the kernel's is under way. */
void
lx_station_withdraw(void)
{
	lx_os_station(NULL);
}
