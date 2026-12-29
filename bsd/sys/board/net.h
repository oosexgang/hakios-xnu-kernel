/*
 * en0, and what stands behind it.
 *
 * The network interface Darwin uses here is made in bsd/dev/board/net/net.c with the kernel's own
 * interface KPI: Ethernet as far as the rest of the kernel and user space can tell. What carries
 * the frames is a "link", a driver of its own that knows nothing about interfaces: QEMU's virtio
 * network device today (bsd/dev/board/net/virtio_net.c), the phone's radio or frames carried over
 * the boot loader's USB channel tomorrow. This is all the two know of each other.
 *
 * A link driver
 *   - fills in a struct darwin_net_link and calls darwin_net_attach() once, when it is ready
 *     to carry frames (for a radio: when its firmware is up, not when it has joined a network);
 *   - hands every frame that arrives to darwin_net_input(): from its own thread, or from
 *     the poll function the interface's thread calls for it. Not from interrupt context;
 *   - says with darwin_net_link_state() when frames can pass and when they no longer can
 *     (the cable, or for a radio: associated and the keys set). configd starts DHCP on that.
 * A frame is what goes over an Ethernet cable without the checksum at its end: destination,
 * source, type, payload; at most DARWIN_NET_FRAME_MAX bytes. A radio whose frames are 802.11
 * converts in its driver (or has its firmware do it: "Ethernet decap/encap").
 */
#ifndef _SYS_DARWIN_NET_H_
#define _SYS_DARWIN_NET_H_

#include <sys/kpi_mbuf.h>

#define DARWIN_NET_FRAME_MAX   1514
#define DARWIN_NET_UNITS       2       /* en0: the radio (or virtio); en1: the modem's packets (bsd/dev/board/modem/cell.c) */

struct darwin_net_link {
	const char *    name;           /* for the log */
	unsigned        unit;           /* which enN this is (0 unless said otherwise) */
	uint8_t         address[6];     /* the interface's Ethernet address */
	bool            wireless;       /* the interface is told to be Wi-Fi (its "subfamily"), which is how the
	                                 * network stack and configd tell a radio from a cable */
	bool            up;             /* frames can pass from the start (else: wait for darwin_net_link_state()) */
	/*
	 * Send one frame: a chain of mbufs, `length` bytes in all, the Ethernet header first. The
	 * packet stays the caller's: copy it (mbuf_copydata()). Returns false if it had to be dropped.
	 * Called by one thread at a time, never from interrupt context.
	 */
	bool            (*transmit)(mbuf_t packet, size_t length);
	/*
	 * Optional. Look whether frames have arrived and call darwin_net_input() for each; returns
	 * how many there were. The interface's thread calls it every 2 ms while frames are coming and
	 * every 10 ms when none has for a while. A link that has a thread or an interrupt of its own
	 * leaves it NULL.
	 */
	unsigned        (*poll)(void);
};

/* Make en<unit> on top of that link (the structure must stay). One link per unit, once: false if there is one already. */
bool darwin_net_attach(const struct darwin_net_link *link);
/* A frame has arrived (on en0 / on en<unit>). Copied; the buffer is the caller's again on return. */
void darwin_net_input(const uint8_t *frame, size_t length);
void darwin_net_input_unit(unsigned unit, const uint8_t *frame, size_t length);
/* Frames can pass now / can no longer pass (on en0 / on en<unit>). */
void darwin_net_link_state(bool up);
void darwin_net_link_state_unit(unsigned unit, bool up);

/* an Apple80211 request (SIOCGA80211, SIOCSA80211) for the interface of a radio: bsd/dev/board/net/apple80211.c */
errno_t darwin_apple80211_ioctl(u_long command, void *data);
void darwin_virtio_net_init(void);     /* boot-arg virtio_net=1: QEMU's virtio network device */

/* Cellular data plane (en1) & telemetry shared between native MPSS and GSI modem (bsd/dev/board/modem/cell.c, cellular.c, wds.c). */
typedef bool (*darwin_cell_tx_fn)(const uint8_t *packet, size_t length, bool is_ethernet);
void darwin_cell_set_transport(darwin_cell_tx_fn tx);
void darwin_cell_attach_unit(void);
void darwin_cell_session(bool up, uint32_t address, uint32_t mask, uint32_t gateway, uint32_t dns1, uint32_t dns2, uint32_t mtu);
void darwin_cell_deliver(const uint8_t *packet, size_t length, bool is_ethernet);

void darwin_cellular_publish_radio(bool up, bool registered, bool sim_ready, bool airplane, uint8_t bars,
    int32_t dbm, uint8_t radio, uint16_t mcc, uint16_t mnc, const char *op_name);
void darwin_cellular_publish_identity(const char *imei, const char *iccid, const char *number);
void darwin_cellular_publish_data(bool active, uint32_t mtu, uint32_t ip, uint32_t gw, uint32_t dns1, uint32_t dns2);
void darwin_cellular_set_control(int (*handler)(const char *cmd));

#endif /* _SYS_DARWIN_NET_H_ */
