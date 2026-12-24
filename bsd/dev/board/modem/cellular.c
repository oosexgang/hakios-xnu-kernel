/*
 * The phone on its network: the modem put online, its SIM seen to, the registration and the signal asked for, a data session.
 *
 * The parts are files of their own: the modem's mode (bsd/dev/board/modem/dms.c), the SIM (uim.c), the data session (wds.c), the satellite
 * receiver
 * (gnss.c), and the network access service's client (nas.c), which says whether a network has the phone and how strong it is: answers to
 * questions, asked every second while the modem comes up and every two seconds afterwards, as no indication is asked for. What comes back
 * is the system's to show: sysctl kern.darwin.cellular_up, _registered, _bars, _operator, _dbm, _radio.
 *
 *   modem_online=0             the modem is not asked to go online
 *   modem_nas_wait=S           how long a network is waited for (default 90)
 *   modem_data_wait=S          ... and then the data session (default 40)
 */
#include <sys/param.h>
#include <sys/sysctl.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/board/nas.h>
#include "kernel.h"
#include "mpss.h"
#include "option.h"
#include "time.h"

#define CELLULAR_ONLINE_US      5000000ull      /* how often the modem is asked to go online until it agrees */

static struct darwin_nas_client nas;
static bool nas_opened;
static uint32_t nas_polls, nas_changes;
static volatile bool watch_wanted, watch_runs;          /* the thread that asks while the system runs */

static int cellular_up, cellular_registered, cellular_bars, cellular_dbm, cellular_radio;
static char cellular_operator[40];
SYSCTL_DECL(_kern_darwin);
SYSCTL_INT(_kern_darwin, OID_AUTO, cellular_up, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_up, 0,
    "the modem runs and its network access service answers");
SYSCTL_INT(_kern_darwin, OID_AUTO, cellular_registered, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_registered, 0,
    "registered with a network");
SYSCTL_INT(_kern_darwin, OID_AUTO, cellular_bars, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_bars, 0, "signal, 0 to 4 bars");
SYSCTL_STRING(_kern_darwin, OID_AUTO, cellular_operator, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_operator, 0,
    "the serving network: its name as the modem gives it; empty when none");
SYSCTL_INT(_kern_darwin, OID_AUTO, cellular_dbm, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_dbm, 0, "signal, dBm; 0: none read");
SYSCTL_INT(_kern_darwin, OID_AUTO, cellular_radio, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_radio, 0,
    "the radio (QMI NAS): 4 GSM, 5 UMTS, 8 LTE, 12 NR");

static const char *
cellular_radio_name(uint8_t radio)
{
	return radio == 4 ? "GSM" : radio == 5 ? "UMTS" : radio == 8 ? "LTE" : radio == 12 ? "NR" : "?";
}

/* From the link's thread, when what NAS says has changed. */
static void
cellular_changed(__unused void *context, const struct darwin_nas_state *state)
{
	nas_changes++;
	cellular_registered = state->registered;
	snprintf(cellular_operator, sizeof(cellular_operator), "%s", state->registered ? state->operator_name : "");
	cellular_bars = state->bars;
	cellular_dbm = state->has_signal ? state->dbm : 0;
	cellular_radio = state->has_signal ? state->radio_interface : 0;
	darwin_mpss_tell("mpss: nas: %s%s%s (%u-%u); signal %s%d dBm (%s): %u bars\n", state->registered ? "REGISTERED WITH A NETWORK" :
	    "not registered", state->operator_name[0] != 0 ? ", network " : "", state->operator_name, state->mcc, state->mnc,
	    state->has_signal ? "" : "none read, ", cellular_dbm, cellular_radio_name(state->radio_interface), state->bars);
	darwin_wds_registered(state->registered);
}

static void
cellular_poll(void)
{
	if (nas.connected && darwin_nas_client_poll(&nas) == 0) {
		nas_polls++;
	}
}

const char *
darwin_cellular_words(char *to, size_t size)
{
	const struct darwin_nas_state *const s = &nas.state;

	snprintf(to, size, "NAS %s, %s, %u bars (%s%d dBm, %s)", nas.connected ? "there" : "NOT THERE", s->registered ? "REGISTERED" :
	    "not registered", s->bars, s->has_signal ? "" : "none read, ", s->has_signal ? s->dbm : 0, cellular_radio_name(s->radio_interface));
	return to;
}

/* The services looked up. Without the first two there is nothing to do; without one of the others, only less. */
static bool
cellular_open(struct darwin_qrtr_router *router)
{
	static const struct { const char *name; bool (*start)(struct darwin_qrtr_router *); } others[] = {
		{ "LOC (the satellite receiver)", darwin_gnss_start }, { "UIM (the SIM)", darwin_uim_start }, { "WDS (data)", darwin_wds_start },
	};

	if (!nas_opened) {
		nas_opened = darwin_nas_client_open(&nas, &router->ops, cellular_changed, NULL) == 0;
	}
	if (!nas_opened || !darwin_dms_start(router)) {
		darwin_mpss_say("mpss: no port for %s\n", nas_opened ? "DMS (the modem's mode)" : "NAS (the network)");
		return false;
	}
	for (unsigned i = 0; i < countof(others); i++) {
		if (!others[i].start(router)) {
			darwin_mpss_say("mpss: no port for %s\n", others[i].name);
		}
	}
	return true;
}

bool
darwin_cellular_start(struct darwin_qrtr_router *router, bool keep)
{
	uint32_t wait_seconds = 90, wait_data = 40, ask_online = 1;
	uint64_t began = now_us(), asked = 0, end;
	bool online = false, registered = false;
	char words[96];

	PE_parse_boot_argn("modem_nas_wait", &wait_seconds, sizeof(wait_seconds));
	PE_parse_boot_argn("modem_online", &ask_online, sizeof(ask_online));
	PE_parse_boot_argn("modem_data_wait", &wait_data, sizeof(wait_data));
	if (!cellular_open(router)) {
		return false;
	}
	/* a network is waited for so long, and once it is there the data session, if one is wanted, for so long again */
	end = began + wait_seconds * 1000000ull;
	while (now_us() < end) {
		if (ask_online != 0 && !online && darwin_dms_there() && (asked == 0 || now_us() - asked > CELLULAR_ONLINE_US)) {
			online = darwin_dms_online();
			asked = now_us();
		}
		darwin_uim_advance(online);
		cellular_poll();
		darwin_wds_advance();
		sleep_ms(1000);
		if (!nas.state.registered || !nas.state.has_signal) {
			continue;
		}
		if (!registered) {
			registered = true;
			end = now_us() + wait_data * 1000000ull;
			darwin_mpss_tell("mpss: nas: registered; the data session is given up to %u s to come up\n", wait_data);
		}
		if (darwin_wds_up() || darwin_boot_option("modem_data_off")) {
			break;
		}
	}
	cellular_up = nas.connected;
	darwin_uim_stop();
	if (!keep) {
		darwin_wds_stop();
	}
	darwin_mpss_tell("mpss: after %llu ms: DMS %s, the modem %s; %s; NAS asked %u times, answered %u, %u changes\n",
	    (now_us() - began) / 1000, darwin_dms_there() ? "there" : "NOT THERE", online ? "online" : "NOT PUT ONLINE",
	    darwin_cellular_words(words, sizeof(words)), nas_polls, nas.answers, nas_changes);
	return nas.connected;
}

/* ---- while the system runs ------------------------------------------------------------------------------------------------------ */

static void
cellular_watch(__unused void *parameter, __unused wait_result_t result)
{
	while (watch_wanted) {
		cellular_poll();
		cellular_up = nas.connected;
		darwin_wds_advance();           /* (a session refused, or ended by the network, is asked for again) */
		darwin_gnss_advance();
		for (unsigned ms = 0; ms < 2000 && watch_wanted; ms += 100) {
			sleep_ms(100);
			/* gpsd asked for a session or gave help: at once, its sessions are short */
			if (darwin_gnss_hurry()) {
				darwin_gnss_advance();
			}
		}
	}
	watch_runs = false;
	thread_terminate(current_thread());
}

void
darwin_cellular_watch(void)
{
	thread_t thread;

	watch_wanted = watch_runs = true;
	if (kernel_thread_start(cellular_watch, NULL, &thread) != KERN_SUCCESS) {
		watch_wanted = watch_runs = false;
		darwin_mpss_tell("mpss: no thread: the network is not asked after\n");
		return;
	}
	thread_deallocate(thread);
}

void
darwin_cellular_stop(void)
{
	watch_wanted = false;
	for (unsigned ms = 0; ms < 3000 && watch_runs; ms++) {
		sleep_ms(1);
	}
	if (nas_opened) {
		darwin_nas_client_close(&nas);
		nas_opened = false;
	}
	darwin_gnss_stop();
	darwin_uim_stop();
	darwin_wds_stop();
	darwin_dms_stop();
	cellular_up = cellular_registered = cellular_bars = cellular_dbm = cellular_radio = 0;
	cellular_operator[0] = 0;
}
