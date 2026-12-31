/*
 * darwin-wifid's parts (wifid.c says what it is and does): the vendor's Wi-Fi HAL (hal.c), the wpa_supplicant spoken to for
 * the kernel (station.c), the radio's country (country.c), and the interface, the programs' start and the loop (wifid.c).
 */
#ifndef _GSI_WIFID_H_
#define _GSI_WIFID_H_

#include <net/if.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#include "gsi_wifi.h"

#define say(...)                fprintf(stderr, "darwin-wifid: " __VA_ARGS__)

/* memory a passphrase or a key was in, before it goes out of use: a memset() there the compiler may leave out */
static inline void
wipe(void *what, size_t bytes)
{
	volatile uint8_t *p = what;

	while (bytes-- > 0) {
		*p++ = 0;
	}
}

/* ---- wifid.c ---- */
extern char ifname[IFNAMSIZ];           /* the radio's station interface, as Linux calls it */
extern char how[32];                    /* what brought the radio up, for the log */
extern bool by_hand;
extern int kernel;                      /* the kernel's socket (GSI_WIFI_WIFID_FD); -1 by hand */
extern pid_t supplicant;                /* 0: none runs */
extern int command_socket, event_socket;        /* this program's ends of its control interface; -1: none */

uint64_t now_ms(void);
int left_ms(uint64_t until);
bool interface_flags(bool up);

/* ---- hal.c ---- */
bool hal_up(void);

/* ---- station.c: the wpa_supplicant's control interface, and the kernel's requests answered by it ---- */
extern bool joined;

void control_new(void);
int control(const char *command, char *reply, size_t room);
bool control_ok(const char *command);
bool next_event(char *line, size_t room, int timeout_ms);
void event(const char *line);
void tell(uint32_t op, uint32_t seq, int32_t a0, const void *body, uint32_t length);
void request(const struct gsi_wifi_msg *m, const uint8_t *body);
int do_scan(uint32_t seq, const struct gsi_wifi_scan *s);
int do_join(uint32_t seq, const struct gsi_wifi_join *j);
int do_leave(void);
void quality_now(struct gsi_wifi_quality *q);

/* ---- country.c ---- */
bool radio_country(char out[2]);
void do_country(uint32_t seq, int32_t asked);

#endif /* _GSI_WIFID_H_ */
