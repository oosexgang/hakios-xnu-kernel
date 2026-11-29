/*
 * The modem's own GNSS receiver through QMI LOC (service 16), as the GPS daemon's device library needs
 * it: a session started and stopped on request, the latest position report, what the receiver hears of the
 * satellites, and the help it is given -- a rough position and the time, as Android's location HAL gives
 * them before a session. Wire IDs and TLVs follow Qualcomm's location_service_v02.h (Register Events 0x21,
 * Start 0x22, Stop 0x23, Position Report 0x24, GNSS SV Info 0x25, Engine State 0x2b, Inject UTC Time 0x38,
 * Inject Position 0x39, Set Operation Mode 0x4a). Transport-independent like board/nas.h.
 */
#ifndef _SYS_HAKIOS_LOC_H_
#define _SYS_HAKIOS_LOC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * What sysctl kern.hakios.gnss gives (version 2). The kernel uses no floating point: the report's
 * numbers travel as their IEEE bits, as the modem sent them, and the reader converts them --
 * darwin/userland/gnss_device.cpp, which declares the same layout: keep the two together.
 */
#define HAKIOS_GNSS_HAS_ALT     (1u << 0)
#define HAKIOS_GNSS_HAS_VACC    (1u << 1)
#define HAKIOS_GNSS_HAS_SPEED   (1u << 2)
#define HAKIOS_GNSS_HAS_COURSE  (1u << 3)
#define HAKIOS_GNSS_HAS_UTC     (1u << 4)

struct hakios_gnss_fix {
	uint32_t version;       /* 2 */
	uint32_t valid;         /* 1: a position report with latitude, longitude and its uncertainty */
	uint64_t lat;           /* double, degrees (WGS 84) */
	uint64_t lon;           /* double, degrees */
	uint32_t alt;           /* float, metres above the ellipsoid */
	uint32_t hacc;          /* float, horizontal uncertainty (circular), metres */
	uint32_t vacc;          /* float, vertical uncertainty, metres */
	uint32_t speed;         /* float, horizontal speed, m/s */
	uint32_t course;        /* float, heading, degrees from north */
	uint32_t has;           /* HAKIOS_GNSS_HAS_*: which of alt..course and utc_ms the report had */
	int64_t utc_ms;         /* the fix's time, ms since 1970 */
	uint32_t satellites;    /* used in the fix */
	uint32_t session_status; /* 0 success, 1 in progress (intermediate), 2 failure, 3 timeout, 7 engine locked... */
};

/*
 * Help for the receiver, which sysctl kern.hakios.gnss_inject takes (version 1) from gpsd's device: a position
 * known some other way (locationd's, from Wi-Fi) or the time. Numbers as IEEE bits, as above.
 */
#define HAKIOS_GNSS_HINT_POSITION       1
#define HAKIOS_GNSS_HINT_TIME           2
#define HAKIOS_GNSS_HINT_FROM_WIFI      3       /* QMI LOC position source: eQMI_LOC_POSITION_SRC_WIFI */
#define HAKIOS_GNSS_HINT_FROM_OTHER     6       /* eQMI_LOC_POSITION_SRC_OTHER */

struct hakios_gnss_hint {
	uint32_t version;       /* 1 */
	uint32_t kind;          /* HAKIOS_GNSS_HINT_* */
	uint64_t lat, lon;      /* position: double, degrees */
	uint32_t hacc;          /* position: float, metres (circular) */
	uint32_t unc_ms;        /* time: its uncertainty, ms */
	int64_t utc_ms;         /* time: now; position: when it was so */
	uint32_t source;        /* position: HAKIOS_GNSS_HINT_FROM_* */
	uint32_t reserved;
};

/* What the last GNSS SV Info indication said. */
struct hakios_loc_sky {
	uint32_t listed;        /* satellites in it */
	uint32_t heard;         /* with a signal */
	uint32_t tracked;       /* being tracked */
	uint32_t best_snr;      /* float bits, dB-Hz: the strongest */
	uint32_t by_system[8];  /* heard, by QMI LOC system: 1 GPS, 2 Galileo, 3 SBAS, 4 Compass, 5 GLONASS, 6 BeiDou, 7 QZSS */
};

struct hakios_loc_state {
	struct hakios_gnss_fix fix;
	int32_t engine;            /* Engine State: 1 on, 2 off; 0: none told */
	uint32_t reports;          /* position reports received */
	uint32_t fixes;            /* of them, with a position */
	uint32_t technology;       /* of the last report: bit 0 satellite, 1 cell, 2 Wi-Fi, 3 sensors... */
	int32_t last_error;        /* the last failed response's QMI error; 0: none */
	struct hakios_loc_sky sky;
	uint32_t sky_reports;      /* GNSS SV Info indications received */
	uint32_t sky_tlv_size;     /* the last one's list, bytes: 1 + 28 a satellite when it was read */
	int32_t mode_status;       /* the last indication's status (0 success) for Set Operation Mode, */
	int32_t position_status;   /* Inject Position, */
	int32_t time_status;       /* and Inject UTC Time; -1: none yet */
	uint32_t positions_given, times_given;
};

/* Apply one complete QMI LOC frame. 1: state changed; 0: ignored; -1: malformed. */
int hakios_loc_apply(struct hakios_loc_state *state, const void *frame, size_t length);

struct hakios_qrtr_ops;
struct hakios_qrtr_port;

struct hakios_loc_client {
	const struct hakios_qrtr_ops *transport;
	struct hakios_qrtr_port *port;
	struct hakios_loc_state state;
	void (*changed)(void *context, const struct hakios_loc_state *state);
	void *context;
	uint32_t peer_node, peer_port;
	uint16_t transaction;
	uint32_t answers;          /* LOC frames received */
	bool connected;            /* the modem's LOC server is there */
	bool running;              /* a session was started and not stopped */
};

int hakios_loc_client_open(struct hakios_loc_client *client, const struct hakios_qrtr_ops *transport,
    void (*changed)(void *, const struct hakios_loc_state *), void *context);
/*
 * Register for position reports, satellites, engine and session state; standalone operation (no network
 * assistance server here); a periodic session (1 s, high accuracy).
 */
int hakios_loc_client_start(struct hakios_loc_client *client);
/* Give the receiver a rough position or the time (struct hakios_gnss_hint). */
int hakios_loc_client_hint(struct hakios_loc_client *client, const struct hakios_gnss_hint *hint);
int hakios_loc_client_stop(struct hakios_loc_client *client);
void hakios_loc_client_close(struct hakios_loc_client *client);

#endif
