/*
 * The station as the kernel sees it: the functions of sys/board/sta.h (power, scan, join, leave, what was heard),
 * offered to the kernel once the driver has registered its radio (lx_station_offer()) and taken back before it goes.
 */

#include "lx_80211.h"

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
boundary_scan(const struct darwin_sta_scan *what)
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
		    "points heard, %u frames, %u of them answers to our asking, in %llu ms\n", what->frequency_count, what->passive ? "listening" : "asking",
		    what->dwell_ms, error, radio->heard_count, radio->frames, radio->answers, (lx_os_nanoseconds() - began) / 1000000ull);
	}
	return (error);
}

static void
boundary_heard(void (*each)(const struct darwin_sta_bss *, void *), void *context)
{
	static struct darwin_sta_bss bss;	/* (one thread calls this) */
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
boundary_join(const struct darwin_sta_join *what)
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
boundary_state(struct darwin_sta_state *state)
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
	state->phase = radio->joined ? DARWIN_STA_JOINED : radio->joining ? DARWIN_STA_JOINING : radio->scan == 1 ?
	    DARWIN_STA_SCANNING : DARWIN_STA_IDLE;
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
		*kind = DARWIN_STA_RATE_HE;
		base = rate->mcs < 12 ? he[rate->mcs] : he[11];
	} else if (rate->flags & (RATE_INFO_FLAGS_VHT_MCS | RATE_INFO_FLAGS_MCS)) {
		unsigned mcs = rate->flags & RATE_INFO_FLAGS_MCS ? rate->mcs % 8 : rate->mcs;

		*kind = rate->flags & RATE_INFO_FLAGS_MCS ? DARWIN_STA_RATE_HT : DARWIN_STA_RATE_VHT;
		if (rate->flags & RATE_INFO_FLAGS_MCS) {
			nss = rate->mcs / 8 + 1;
		}
		base = mcs < 10 ? ht[mcs] : ht[9];
		if (rate->flags & RATE_INFO_FLAGS_SHORT_GI) {
			base = base * 10 / 9;
		}
	} else {
		*kind = DARWIN_STA_RATE_LEGACY;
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
		radio->tx_mcs = kind == DARWIN_STA_RATE_LEGACY ? 0 : info->txrate.mcs;
		radio->tx_nss = kind == DARWIN_STA_RATE_LEGACY ? 0 : info->txrate.nss;
	}
	lx_os_unlock();
	if (radio->quality_asked <= 3 || (radio->quality_asked % 150) == 0) {
		lx_tell("lx: the network joined, asked of the driver (%u times, a signal %u of them): %d dBm, sent at %u kbit/s "
		    "(%s MCS %u, %u streams, %u MHz)\n", radio->quality_asked, radio->quality_signals, radio->signal, radio->tx_kbps,
		    radio->tx_kind == DARWIN_STA_RATE_HE ? "HE" : radio->tx_kind == DARWIN_STA_RATE_VHT ? "VHT" :
		    radio->tx_kind == DARWIN_STA_RATE_HT ? "HT" : "legacy", radio->tx_mcs, radio->tx_nss, radio->tx_mhz);
	}
	kfree(info);
	return (changed);
}

static unsigned
boundary_channels(struct darwin_sta_channel *channels, unsigned most)
{
	struct lx_radio *radio = the_radio;
	unsigned count = 0;

	for (unsigned band = 0; radio != NULL && band < NUM_NL80211_BANDS; band++) {
		const struct ieee80211_supported_band *has = radio->wiphy->bands[band];

		for (int i = 0; has != NULL && i < has->n_channels && count < most; i++) {
			if (!(has->channels[i].flags & IEEE80211_CHAN_DISABLED)) {
				channels[count].frequency = (uint16_t)has->channels[i].center_freq;
				channels[count++].flags = (uint16_t)((has->channels[i].flags & IEEE80211_CHAN_NO_IR ? DARWIN_STA_CHANNEL_PASSIVE :
				    0) | (has->channels[i].flags & IEEE80211_CHAN_RADAR ? DARWIN_STA_CHANNEL_RADAR : 0));
			}
		}
	}
	return (count);
}

static struct darwin_sta_ops boundary = {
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
