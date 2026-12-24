/*
 * Darwin arch/um: the phone's Wi-Fi, and what the launcher, the kernel and the Wi-Fi's host say to each other.
 *
 * Darwin's Wi-Fi side -- wifid, Settings, the status bar -- asks the kernel for a radio through the station boundary
 * (bsd/sys/board/sta.h: power, scan, join, leave, how the network joined is heard), and sends and receives its frames
 * through en0 (bsd/sys/board/net.h). On a phone of its own both are the kernel's radio driver's. Here the radio is
 * Android's, and so is what drives it: the vendor's Wi-Fi HAL, which loads the radio's driver and firmware, and the
 * vendor's wpa_supplicant, which scans, joins and keeps the keys. darwin-wifid (gsi/daemons/wifid), a process of Android's
 * that the launcher starts before the kernel, has the HAL bring the radio up, runs a wpa_supplicant of its own on the
 * radio's interface, and answers the kernel's station requests through it.
 *
 * Frames do not pass through darwin-wifid. The kernel (bsd/dev/um/um_wifi.c) sends and receives them itself, whole
 * Ethernet frames, on a packet socket bound to the radio's interface: en0 has the interface's address, and Darwin
 * runs DHCP, ARP and the rest on it as on a cable. Linux keeps out of the way on that interface -- no IPv4 address
 * (nothing of Android's that would give it one runs), IPv6 off, no forwarding -- so that what arrives for Darwin's
 * addresses is Darwin's alone; frames merged on the way in (GRO) are switched off, since en0 takes 1514 bytes at most.
 *
 * They talk on one SOCK_SEQPACKET socket pair: a message is one read, a struct umw_msg and its body. darwin-wifid has
 * its end on UMW_WIFID_FD; the launcher gives the kernel the other (the device tree's /um-wifi: "fd"). Every request
 * of the kernel's (a seq of its own) is answered by UMW_DONE with that seq, after whatever the answer carries
 * (UMW_BSS, UMW_JOINED). What darwin-wifid says by itself has seq 0: UMW_READY whenever the radio's interface is
 * there (again), UMW_LOST when the network joined is gone without being asked, UMW_JOINED when the station moved to
 * another access point of the network.
 *
 *   darwin-wifid [-n FILE]             (umk's; FILE: a network's name on its first line, its passphrase on the
 *                                      second, which the kernel joins by itself)
 *   darwin-wifid -t [SSID [PASSPHRASE]]
 *                                      by hand, as root, with no Darwin running: what it finds, a scan, and a join
 */
#ifndef _UM_UM_WIFI_H_
#define _UM_UM_WIFI_H_

#include <stdint.h>

#define UMW_MAGIC               0x31574d55u             /* "UMW1" */
#define UMW_WIFID_FD            3                       /* (darwin-wifid's) its end of the socket */
#define UMW_BODY_MOST           2048                    /* no message's body is larger */
#define UMW_CHANNELS_MOST       96                      /* (as sta.c's list) */
#define UMW_ELEMENTS_MOST       1024                    /* (as DARWIN_STA_ELEMENTS_MOST) */

enum {
	/* the kernel's requests, each answered by UMW_DONE (a[0]: UMW_E_*) */
	UMW_POWER       = 1,    /* a[0]: 1 on, 0 off (leaving the network) */
	UMW_SCAN        = 2,    /* body: struct umw_scan; answered after one UMW_BSS for each access point heard */
	UMW_JOIN        = 3,    /* body: struct umw_join; answered once frames can pass (after UMW_JOINED) or why not */
	UMW_LEAVE       = 4,
	UMW_QUALITY     = 5,    /* answered with a body: struct umw_quality, as the radio says now */
	UMW_COUNTRY     = 6,    /* a[0]: a country's two capitals (the first << 8 | the second), for the radio to keep to;
	                         * answered with the one it keeps to now, its two letters for a body, whether it took it or not */
	/* darwin-wifid's */
	UMW_DONE        = 16,   /* a[0]: UMW_E_*; the body: what the request asked for, if it asked for something */
	UMW_BSS         = 17,   /* body: struct umw_bss */
	UMW_JOINED      = 18,   /* body: struct umw_joined: the network joined, and how it is heard */
	UMW_READY       = 19,   /* body: struct umw_ready: the radio is up, and this is its interface */
	UMW_LOST        = 20,   /* a[0]: UMW_E_*: the network joined is gone by itself (the access point sent us away) */
	UMW_GONE        = 21,   /* the radio is gone: its interface, or the wpa_supplicant, and it did not come back */
	UMW_STANDING    = 22,   /* body: struct umw_join: the network of the file darwin-wifid was given (-n FILE), which
	                         * the kernel joins whenever the radio is on until Darwin asks for another */
};

/* outcomes, which the kernel says as its own errnos */
enum {
	UMW_E_OK        = 0,
	UMW_E_KEY       = 1,    /* the passphrase is wrong (EAUTH: Apple80211's "invalid PMK") */
	UMW_E_TIMEOUT   = 2,    /* nothing came of it in time (ETIMEDOUT) */
	UMW_E_NOTFOUND  = 3,    /* no such network is heard (ENOENT) */
	UMW_E_REFUSED   = 4,    /* the access point would not have us (ECONNREFUSED) */
	UMW_E_NORADIO   = 5,    /* there is no radio to ask (ENXIO) */
	UMW_E_BUSY      = 6,    /* (EBUSY) */
	UMW_E_IO        = 7,    /* anything else (EIO) */
	UMW_E_RESET     = 8,    /* the access point sent the station away (ECONNRESET) */
	UMW_E_DOWN      = 9,    /* the radio went away (ENETDOWN) */
	UMW_E_INVALID   = 10,   /* what was asked makes no sense (EINVAL) */
};

struct umw_msg {
	uint32_t        magic, op;
	uint32_t        seq;            /* the request's; 0 for what darwin-wifid says by itself */
	uint32_t        length;         /* of the body, which follows */
	int32_t         a[4];
};

struct umw_scan {
	uint8_t         ssid[32], ssid_length;  /* ask for this network by name too */
	uint8_t         passive;
	uint16_t        dwell_ms;
	uint16_t        frequency_count;
	uint16_t        frequencies[64];        /* MHz; none: all */
};

enum { UMW_OPEN = 0, UMW_PSK = 1 };

struct umw_join {
	uint8_t         ssid[32], ssid_length;
	uint8_t         bssid[6];               /* all zero: any of the network's */
	uint8_t         security;               /* UMW_OPEN, UMW_PSK */
	uint8_t         pmk[32], has_pmk;       /* the key made of the passphrase and the name ... */
	uint8_t         passphrase[64], passphrase_length;      /* ... or the passphrase as typed (WPA3 needs this one) */
};

struct umw_bss {
	uint8_t         bssid[6];
	uint8_t         ssid[32], ssid_length;
	uint8_t         pad;
	uint16_t        frequency;              /* MHz */
	int16_t         rssi;                   /* dBm */
	uint16_t        beacon_interval;        /* TU */
	uint16_t        capability;
	uint32_t        age_ms;
	uint16_t        elements_length;
	uint8_t         elements[UMW_ELEMENTS_MOST];
};

enum { UMW_RATE_LEGACY, UMW_RATE_HT, UMW_RATE_VHT, UMW_RATE_HE };      /* (as DARWIN_STA_RATE_*) */

struct umw_quality {
	int16_t         rssi, noise;            /* dBm; noise 0: not known */
	uint32_t        tx_kbps;
	uint8_t         tx_mcs, tx_nss, tx_kind;
	uint8_t         pad;
	uint16_t        tx_mhz;
	uint16_t        frequency;
};

struct umw_joined {
	struct umw_quality      quality;
	struct umw_bss          bss;
};

struct umw_ready {
	char            name[16];               /* the interface's, as Linux calls it */
	int32_t         index;                  /* ... its index */
	uint8_t         address[6];
	char            country[2];             /* the regulatory domain, "00": the world's (the radio's own, as Linux has it) */
	uint16_t        channel_count;
	uint16_t        pad;
	struct {
		uint16_t        frequency;      /* MHz */
		uint16_t        flags;          /* DARWIN_STA_CHANNEL_* */
	}               channels[UMW_CHANNELS_MOST];
	char            how[32];                /* what brought the radio up, for the log */
};

_Static_assert(sizeof(struct umw_joined) <= UMW_BODY_MOST, "UMW_BODY_MOST");
_Static_assert(sizeof(struct umw_ready) <= UMW_BODY_MOST, "UMW_BODY_MOST");

#endif /* _UM_UM_WIFI_H_ */
