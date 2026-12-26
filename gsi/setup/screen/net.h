/*
 * darwin-installer's network (net.c): the phone's Wi-Fi through darwin-wifid, an address, and the time. Android's own
 * networking does not run in this system.
 */
#ifndef _GSI_SETUP_NET_H_
#define _GSI_SETUP_NET_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gsi_wifi.h"
#include "dhcp.h"
#include "ui.h"

struct net {
	int             fd;                     /* the socket to darwin-wifid, -1: it does not run */
	int             pid;
	uint32_t        seq;
	bool            ready, gone, lost;      /* the radio is there; is not, and will not be; the network joined is gone */
	struct gsi_wifi_ready radio;
	struct lease    lease;
	uint64_t        renew;                  /* when to ask for the address again (now_s()) */
};

/* memory a passphrase was in (bionic has explicit_bzero() for newer systems alone) */
static inline void
wipe(void *what, size_t bytes)
{
	volatile uint8_t *p = what;

	while (bytes-- > 0) {
		*p++ = 0;
	}
}

uint64_t now_s(void);
bool net_start(struct net *n, const char *wifid);
void net_stop(struct net *n);
/* a request of darwin-wifid's, its number (net_message()'s seq when it is answered); 0: it is gone */
uint32_t net_ask(struct net *n, uint32_t op, const void *body, uint32_t length);
/* the next message of darwin-wifid's, if there is one: false when there is none */
bool net_message(struct net *n, struct gsi_wifi_msg *m, uint8_t body[GSI_WIFI_BODY_MOST]);
/* an access point heard put into the list: a name once, with its strongest */
void net_heard(struct ui *u, const struct gsi_wifi_bss *b);
void net_sort(struct ui *u);
/* an address for the interface, its routes, and the clock if it is wrong; false: WHY */
bool net_address(struct net *n, char *why, size_t room);

#endif /* _GSI_SETUP_NET_H_ */
