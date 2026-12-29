/*
 * Darwin: the station boundary.
 *
 * On one side whatever does the scanning and the joining with a radio: the station logic over
 * ath11k on the phone (makedefs/lx in the repository). On the other whoever wants a network: the
 * Apple80211 requests of Darwin's Wi-Fi side, answered in bsd/dev/board/net/apple80211.c, and the
 * kernel's own join of the network it was given in a file (bsd/dev/board/net/wifi.c). Frames do
 * not pass here, and neither does "the link is up": those go through bsd/sys/board/net.h,
 * which the station side calls itself.
 *
 * Between the two stands bsd/dev/board/net/sta.c: one thread, on which every call into the station
 * side is made, one at a time, and what the last scan heard, kept for whoever asks.
 *
 * Nothing but C's own types here: the station side is not compiled as XNU's code.
 */
#ifndef _SYS_DARWIN_STA_H_
#define _SYS_DARWIN_STA_H_

#include <stdbool.h>
#include <stdint.h>

#define DARWIN_STA_ELEMENTS_MOST       1024

/* One access point, as a scan heard it. */
struct darwin_sta_bss {
	uint8_t bssid[6];
	uint8_t ssid[32], ssid_length;
	uint16_t frequency;                     /* MHz */
	int16_t rssi;                           /* dBm */
	uint16_t beacon_interval;               /* in units of 1024 microseconds */
	uint16_t capability;                    /* the beacon's capability field */
	uint32_t age_ms;                        /* how long ago it was last heard */
	uint16_t elements_length;               /* the beacon's information elements as received: who asks */
	uint8_t elements[DARWIN_STA_ELEMENTS_MOST];    /* reads the network's protection out of them itself */
};

/* What to scan for. All zero: every channel, the radio's own way. */
struct darwin_sta_scan {
	uint8_t ssid[32], ssid_length;          /* ask for this network by name (a hidden one answers only then) */
	uint16_t frequencies[64], frequency_count;      /* only these channels */
	bool passive;                           /* only listen */
	uint16_t dwell_ms;                      /* on each channel; 0: the radio's own */
};

enum { DARWIN_STA_OPEN, DARWIN_STA_WPA2_PSK };

struct darwin_sta_join {
	uint8_t ssid[32], ssid_length;
	uint8_t bssid[6];                       /* all zero: the access point of that name heard best */
	int security;
	uint8_t pmk[32];                        /* WPA2 with a passphrase: the key made of the passphrase and the name ... */
	uint8_t passphrase[64], passphrase_length;      /* ... or, if this is not empty, the passphrase itself */
};

enum darwin_sta_phase { DARWIN_STA_OFF, DARWIN_STA_IDLE, DARWIN_STA_SCANNING, DARWIN_STA_JOINING, DARWIN_STA_JOINED };

struct darwin_sta_state {
	enum darwin_sta_phase phase;
	struct darwin_sta_bss bss;             /* the network joined or being joined */
	int last_error;                         /* why the last join failed or the network was lost (an errno); 0: it was not */
	/* how the network joined is heard and spoken to now, as the radio last said (quality()); 0: not known */
	int16_t noise;                          /* dBm: the noise floor the radio measures its signal against */
	uint32_t tx_kbps;                       /* the rate frames are sent at */
	uint8_t tx_mcs, tx_nss;                 /* ... as an MCS index and spatial streams (both 0 for a legacy rate) */
	uint8_t tx_kind;                        /* DARWIN_STA_RATE_* */
	uint16_t tx_mhz;                        /* the channel width it is sent on */
	char country[2];                        /* the regulatory domain the radio keeps to, its ISO code ("00": the world's) */
};

enum { DARWIN_STA_RATE_LEGACY, DARWIN_STA_RATE_HT, DARWIN_STA_RATE_VHT, DARWIN_STA_RATE_HE };

#define DARWIN_STA_CHANNEL_PASSIVE     1u      /* the radio may only listen there */
#define DARWIN_STA_CHANNEL_RADAR       2u      /* ... and has to look out for radar */

struct darwin_sta_channel {
	uint16_t frequency;                     /* MHz */
	uint16_t flags;
};

/*
 * What the station side supplies. All but state() are called on one thread, one at a time, and
 * may take as long as the thing takes: scan() returns when the scan is over, join() when frames
 * can pass or it is known why not. Each gives 0 or an errno.
 */
struct darwin_sta_ops {
	int (*power)(bool on);                  /* off: leave the network, stop the radio; on: start it */
	int (*scan)(const struct darwin_sta_scan *what);
	void (*heard)(void (*each)(const struct darwin_sta_bss *bss, void *context), void *context);   /* by the last scan */
	int (*join)(const struct darwin_sta_join *what);
	int (*leave)(void);
	void (*state)(struct darwin_sta_state *state);         /* on any thread; does not sleep */
	unsigned (*channels)(struct darwin_sta_channel *channels, unsigned most);      /* what the radio may tune to */
	/* while a network is joined, every few seconds: how it is heard now, asked of the radio (it may sleep); true: the
	 * signal or the rate changed since it was last asked. NULL: the radio cannot tell. */
	bool (*quality)(void);
	/*
	 * The regulatory country Darwin's locale settled on (two capitals), for the radio to keep to: 0, or an errno. NULL:
	 * the radio works its country out itself (a firmware that reads it off the access points it hears).
	 */
	int (*country)(const char code[2]);
	uint8_t address[6];
};

/* What happens, said to whoever listens (the Apple80211 side). */
enum darwin_sta_event {
	DARWIN_STA_POWER,                      /* status: 1 on, 0 off */
	DARWIN_STA_SCAN_DONE,                  /* status: 0, or the scan's errno */
	DARWIN_STA_JOIN_DONE,                  /* status: 0, or the join's errno */
	DARWIN_STA_LINK,                       /* status: 1 a network is joined, 0 it has been left when asked,
	                                         * an errno: it was lost (the access point showed us the door) */
	DARWIN_STA_QUALITY,                    /* the network joined is heard differently now (state(): bss.rssi, noise, tx_*) */
};

/* ---- the station side ---- */
void     darwin_sta_attach(const struct darwin_sta_ops *ops);         /* NULL: it is going away (waits for a call under way) */
void     darwin_sta_lost(int error);                                   /* the network joined is gone by itself */

/* ---- who wants a network: each asks and returns; the outcome is an event. 0, or an errno ---- */
bool     darwin_sta_present(void);
int      darwin_sta_ask_power(bool on);
int      darwin_sta_ask_scan(const struct darwin_sta_scan *what);
int      darwin_sta_ask_join(const struct darwin_sta_join *what);     /* Darwin's (Apple80211) */
/* ... and joined again whenever the radio is turned on, until some other network is asked for (the kernel's) */
int      darwin_sta_ask_join_standing(const struct darwin_sta_join *what);
/*
 * While JOIN_DONE is told: whether the join that is over was asked for with darwin_sta_ask_join(). Not when it was the
 * standing network's, or one this layer asked for itself (the standing network again after a join that failed, after
 * it was lost, or as the radio came on), which Darwin knows nothing of.
 */
bool     darwin_sta_join_by_darwin(void);
int      darwin_sta_ask_leave(void);
bool     darwin_sta_busy(void);                                        /* something asked for is not over yet */
bool     darwin_sta_powered(void);
/* the `index`th access point the last scan heard: true, or false when there are not that many */
bool     darwin_sta_heard(unsigned index, struct darwin_sta_bss *bss);
unsigned darwin_sta_heard_count(void);                                 /* how many the last scan heard */
/*
 * The beacon cache to be made fresh: when no scan has ended into it for `fresh_ms` and none is under way or asked for, a
 * scan of every channel for it alone (Darwin not told) is asked for; not waited for.
 */
void     darwin_sta_cache_refresh(unsigned fresh_ms);
/* the `index`th access point heard by any scan of late (the beacon cache; age_ms: since then), or false past the last */
bool     darwin_sta_cached(unsigned index, struct darwin_sta_bss *bss);
void     darwin_sta_state(struct darwin_sta_state *state);
unsigned darwin_sta_channels(struct darwin_sta_channel *channels, unsigned most);
bool     darwin_sta_address(uint8_t *address);
/* the regulatory country, a NUL after it: Darwin's as it last set it, before that the radio's; false: none known */
bool     darwin_sta_country(char code[3]);
void     darwin_sta_ask_country(const char code[2]);                  /* Darwin's (wifid's locale), for the radio too */

/* ---- the listener: bsd/dev/board/net/apple80211.c ---- */
void     darwin_apple80211_event(enum darwin_sta_event event, int status);
void     darwin_apple80211_summary(void);                              /* what was asked in this run, to the log */
#endif
