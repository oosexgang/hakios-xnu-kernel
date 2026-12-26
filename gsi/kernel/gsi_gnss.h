/*
 * Darwin GSI: the satellite navigation receiver of the phone the kernel runs on, which Android drives, and what the
 * kernel and the receiver's host say to each other.
 *
 * Darwin's GNSS device (userland/components/location/gnss_device.cpp, in gpsd) reads the kernel's sysctl kern.darwin.gnss
 * (sys/board/loc.h's struct darwin_gnss_fix) once a second while a session runs, starts and stops the session with
 * kern.darwin.gnss_run, and gives the receiver what locationd knows (kern.darwin.gnss_inject). On a phone of its own
 * that is the modem's receiver (bsd/dev/board/mpss.c); here it is Android's, through its GNSS HAL -- the vendor's,
 * whatever its version, HIDL or AIDL -- which darwin-gnssd (gsi/daemons/gnssd, Java under app_process) drives. The
 * kernel (bsd/dev/gsi/gsi_gnss.c) is mpss.c's source of fixes (darwin_gnss_set_source()).
 *
 * One SOCK_SEQPACKET socket pair, one struct gsi_gnss_msg a message. Numbers are little-endian; the floating-point ones
 * travel as their IEEE bits, as struct darwin_gnss_fix keeps them (the kernel does no floating point).
 *
 *   darwin-gnssd -> kernel   GSI_GNSS_HELLO a[0] the HAL: HIDL major * 10 + minor (21: 2.1), AIDL 100 + its version, 0 none
 *   kernel -> darwin-gnssd   GSI_GNSS_RUN a[0] 1: a session (one fix a second), 0: none
 *   kernel -> darwin-gnssd   GSI_GNSS_HINT a position known some other way: lat, lon, hacc
 *   darwin-gnssd -> kernel   GSI_GNSS_FIX a fix: every field below, `has' DARWIN_GNSS_HAS_*
 *   darwin-gnssd -> kernel   GSI_GNSS_SATS a[0] satellites used in the fix, a[1] in view
 */
#ifndef _GSI_GNSS_H_
#define _GSI_GNSS_H_

#include <stdint.h>

#define GSI_GNSS_MAGIC          0x314e5347u             /* "GSN1" */
#define GSI_GNSS_GNSSD_FD       3                       /* (darwin-gnssd's) its end of the socket */

enum {
	GSI_GNSS_HELLO  = 1,
	GSI_GNSS_RUN    = 2,
	GSI_GNSS_HINT   = 3,
	GSI_GNSS_FIX    = 4,
	GSI_GNSS_SATS   = 5,
};

struct gsi_gnss_msg {
	uint32_t        magic, op;              /* 0, 4 */
	int32_t         a[2];                   /* 8 */
	uint64_t        lat, lon;               /* 16, 24: double, degrees (WGS 84) */
	uint32_t        alt, hacc, vacc;        /* 32: float, metres (altitude above the ellipsoid) */
	uint32_t        speed, course;          /* 44: float, m/s and degrees from north */
	uint32_t        has;                    /* 52 */
	int64_t         utc_ms;                 /* 56 */
	uint32_t        reserved[2];            /* 64 */
};                                              /* 72 bytes */

#endif /* _GSI_GNSS_H_ */
