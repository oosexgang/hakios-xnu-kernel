/*
 * darwin-installer's DHCP (RFC 2131), the messages alone (dhcp.c): nothing of Linux's here, so that it is tested anywhere.
 */
#ifndef _GSI_SETUP_DHCP_H_
#define _GSI_SETUP_DHCP_H_

#include <stdint.h>

#define DHCP_MOST       1500            /* an IPv4 packet of either way */

enum { DHCP_DISCOVER = 1, DHCP_OFFER, DHCP_REQUEST, DHCP_DECLINE, DHCP_ACK, DHCP_NAK };

/* addresses as they are on the wire */
struct lease {
	uint32_t        address, mask, router, server;
	uint32_t        dns[3];
	uint32_t        seconds;
};

/* a whole IPv4 packet (header, UDP, message) to everybody: KIND of TRANSACTION, for the address L names in a request */
int dhcp_make(uint8_t *packet, int kind, uint32_t transaction, const uint8_t mac[6], const struct lease *l);
/* the KIND of the answer PACKET is to TRANSACTION, and L of it; 0: it is no answer to it, or damaged */
int dhcp_read(const uint8_t *packet, int length, uint32_t transaction, const uint8_t mac[6], struct lease *l);

#endif /* _GSI_SETUP_DHCP_H_ */
