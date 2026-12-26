/*
 * Darwin GSI: the phone's Wi-Fi, and what the launcher, the kernel and the Wi-Fi's host say to each other.
 *
 * Darwin's Wi-Fi side -- wifid, Settings, the status bar -- asks the kernel for a radio through the station boundary
 * (bsd/sys/board/sta.h: power, scan, join, leave, how the network joined is heard), and sends and receives its frames
 * through en0 (bsd/sys/board/net.h). On a phone of its own both are the kernel's radio driver's. Here the radio is
 * Android's, and so is what drives it: the vendor's Wi-Fi HAL, which loads the radio's driver and firmware, and the
 * vendor's wpa_supplicant, which scans, joins and keeps the keys. darwin-wifid (gsi/daemons/wifid), a process of Android's
 * that the launcher starts before the kernel, has the HAL bring the radio up, runs a wpa_supplicant of its own on the
 * radio's interface, and answers the kernel's station requests through it.
 *
 * Frames do not pass through darwin-wifid. The kernel (bsd/dev/gsi/gsi_wifi.c) sends and receives them itself, whole
 * Ethernet frames, on a packet socket bound to the radio's interface: en0 has the interface's address, and Darwin
 * runs DHCP, ARP and the rest on it as on a cable. Linux keeps out of the way on that interface -- no IPv4 address
 * (nothing of Android's that would give it one runs), IPv6 off, no forwarding -- so that what arrives for Darwin's
 * addresses is Darwin's alone; frames merged on the way in (GRO) are switched off, since en0 takes 1514 bytes at most.
 *
 * They talk on one SOCK_SEQPACKET socket pair: a message is one read, a struct gsi_wifi_msg and its body. darwin-wifid
 * has its end on GSI_WIFI_WIFID_FD; the launcher gives the kernel the other (the device tree's /gsi-wifi: "fd"). Every
 * request of the kernel's (a seq of its own) is answered by GSI_WIFI_DONE with that seq, after whatever the answer
 * carries
 * (GSI_WIFI_BSS, GSI_WIFI_JOINED). What darwin-wifid says by itself has seq 0: GSI_WIFI_READY whenever the radio's
 * interface is there (again), GSI_WIFI_LOST when the network joined is gone without being asked, GSI_WIFI_JOINED when
 * the station moved to another access point of the network.
 *
 *   darwin-wifid [-n FILE]             (darwin-launcher's; FILE: a network's name on its first line, its passphrase on the
 *                                      second, which the kernel joins by itself)
 *   darwin-wifid -t [SSID [PASSPHRASE]]
 *                                      by hand, as root, with no Darwin running: what it finds, a scan, and a join
 */
#ifndef _GSI_WIFI_H_
#define _GSI_WIFI_H_

#include <stdint.h>

#define GSI_WIFI_MAGIC          0x31575347u             /* "GSW1" */
#define GSI_WIFI_WIFID_FD       3                       /* (darwin-wifid's) its end of the socket */
#define GSI_WIFI_BODY_MOST      2048                    /* no message's body is larger */
#define GSI_WIFI_CHANNELS_MOST  96                      /* (as sta.c's list) */
#define GSI_WIFI_ELEMENTS_MOST  1024                    /* (as DARWIN_STA_ELEMENTS_MOST) */

enum {
	/* the kernel's requests, each answered by GSI_WIFI_DONE (a[0]: GSI_WIFI_E_*) */
	GSI_WIFI_POWER  = 1,    /* a[0]: 1 on, 0 off (leaving the network) */
	GSI_WIFI_SCAN   = 2,    /* body: struct gsi_wifi_scan; answered after one GSI_WIFI_BSS for each access point heard */
	GSI_WIFI_JOIN   = 3,    /* body: struct gsi_wifi_join; answered once frames can pass (after GSI_WIFI_JOINED) or why not */
	GSI_WIFI_LEAVE  = 4,
	GSI_WIFI_QUALITY = 5,   /* answered with a body: struct gsi_wifi_quality, as the radio says now */
	GSI_WIFI_COUNTRY = 6,   /* a[0]: a country's two capitals (the first << 8 | the second), for the radio to keep to;
	                         * answered with the one it keeps to now, its two letters for a body, whether it took it or not */
	/* darwin-wifid's */
	GSI_WIFI_DONE   = 16,   /* a[0]: GSI_WIFI_E_*; the body: what the request asked for, if it asked for something */
	GSI_WIFI_BSS    = 17,   /* body: struct gsi_wifi_bss */
	GSI_WIFI_JOINED = 18,   /* body: struct gsi_wifi_joined: the network joined, and how it is heard */
	GSI_WIFI_READY  = 19,   /* body: struct gsi_wifi_ready: the radio is up, and this is its interface */
	GSI_WIFI_LOST   = 20,   /* a[0]: GSI_WIFI_E_*: the network joined is gone by itself (the access point sent us away) */
	GSI_WIFI_GONE   = 21,   /* the radio is gone: its interface, or the wpa_supplicant, and it did not come back */
	GSI_WIFI_STANDING = 22, /* body: struct gsi_wifi_join: the network of the file darwin-wifid was given (-n FILE), which
	                         * the kernel joins whenever the radio is on until Darwin asks for another */
};

/* outcomes, which the kernel says as its own errnos */
enum {
	GSI_WIFI_E_OK   = 0,
	GSI_WIFI_E_KEY  = 1,    /* the passphrase is wrong (EAUTH: Apple80211's "invalid PMK") */
	GSI_WIFI_E_TIMEOUT = 2, /* nothing came of it in time (ETIMEDOUT) */
	GSI_WIFI_E_NOTFOUND = 3, /* no such network is heard (ENOENT) */
	GSI_WIFI_E_REFUSED = 4, /* the access point would not have us (ECONNREFUSED) */
	GSI_WIFI_E_NORADIO = 5, /* there is no radio to ask (ENXIO) */
	GSI_WIFI_E_BUSY = 6,    /* (EBUSY) */
	GSI_WIFI_E_IO   = 7,    /* anything else (EIO) */
	GSI_WIFI_E_RESET = 8,   /* the access point sent the station away (ECONNRESET) */
	GSI_WIFI_E_DOWN = 9,    /* the radio went away (ENETDOWN) */
	GSI_WIFI_E_INVALID = 10, /* what was asked makes no sense (EINVAL) */
};

struct gsi_wifi_msg {
	uint32_t        magic, op;
	uint32_t        seq;            /* the request's; 0 for what darwin-wifid says by itself */
	uint32_t        length;         /* of the body, which follows */
	int32_t         a[4];
};

struct gsi_wifi_scan {
	uint8_t         ssid[32], ssid_length;  /* ask for this network by name too */
	uint8_t         passive;
	uint16_t        dwell_ms;
	uint16_t        frequency_count;
	uint16_t        frequencies[64];        /* MHz; none: all */
};

enum { GSI_WIFI_OPEN = 0, GSI_WIFI_PSK = 1 };

struct gsi_wifi_join {
	uint8_t         ssid[32], ssid_length;
	uint8_t         bssid[6];               /* all zero: any of the network's */
	uint8_t         security;               /* GSI_WIFI_OPEN, GSI_WIFI_PSK */
	uint8_t         pmk[32], has_pmk;       /* the key made of the passphrase and the name ... */
	uint8_t         passphrase[64], passphrase_length;      /* ... or the passphrase as typed (WPA3 needs this one) */
};

struct gsi_wifi_bss {
	uint8_t         bssid[6];
	uint8_t         ssid[32], ssid_length;
	uint8_t         pad;
	uint16_t        frequency;              /* MHz */
	int16_t         rssi;                   /* dBm */
	uint16_t        beacon_interval;        /* TU */
	uint16_t        capability;
	uint32_t        age_ms;
	uint16_t        elements_length;
	uint8_t         elements[GSI_WIFI_ELEMENTS_MOST];
};

enum { GSI_WIFI_RATE_LEGACY, GSI_WIFI_RATE_HT, GSI_WIFI_RATE_VHT, GSI_WIFI_RATE_HE }; /* (as DARWIN_STA_RATE_*) */

struct gsi_wifi_quality {
	int16_t         rssi, noise;            /* dBm; noise 0: not known */
	uint32_t        tx_kbps;
	uint8_t         tx_mcs, tx_nss, tx_kind;
	uint8_t         pad;
	uint16_t        tx_mhz;
	uint16_t        frequency;
};

struct gsi_wifi_joined {
	struct gsi_wifi_quality quality;
	struct gsi_wifi_bss     bss;
};

struct gsi_wifi_ready {
	char            name[16];               /* the interface's, as Linux calls it */
	int32_t         index;                  /* ... its index */
	uint8_t         address[6];
	char            country[2];             /* the regulatory domain, "00": the world's (the radio's own, as Linux has it) */
	uint16_t        channel_count;
	uint16_t        pad;
	struct {
		uint16_t        frequency;      /* MHz */
		uint16_t        flags;          /* DARWIN_STA_CHANNEL_* */
	}               channels[GSI_WIFI_CHANNELS_MOST];
	char            how[32];                /* what brought the radio up, for the log */
};

_Static_assert(sizeof(struct gsi_wifi_joined) <= GSI_WIFI_BODY_MOST, "GSI_WIFI_BODY_MOST");
_Static_assert(sizeof(struct gsi_wifi_ready) <= GSI_WIFI_BODY_MOST, "GSI_WIFI_BODY_MOST");

#endif /* _GSI_WIFI_H_ */
