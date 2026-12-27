/*
 * Darwin GSI: the phone's Wi-Fi, which is Android's (osfmk/gsi/gsi_wifi.h). The station boundary
 * (sys/board/sta.h) answered by darwin-wifid, and en0's frames carried on a packet socket of the radio's interface.
 *
 * The launcher gives the kernel its end of darwin-wifid's socket in the device tree (/gsi-wifi: "fd"). A thread of
 * Linux's (gsi_clone_thread(), as the input's) waits in ppoll() on that socket and on the packet socket, and puts what
 * arrives in two rings: darwin-wifid's messages, and whole Ethernet frames. When darwin-wifid says the radio is up
 * (GSI_WIFI_READY, with the interface's index), that thread opens the packet socket on it -- every frame of the
 * interface's type, all of its multicast, never the frames Linux itself sends -- and keeps it at one descriptor for as
 * long as the kernel runs (a second GSI_WIFI_READY puts a new socket in the old one's place with dup3()). The first
 * processor is then interrupted (GSI_IRQ_WIFI), and a thread of the kernel's, "gsi-wifi", empties both rings: frames to
 * en0
 * (darwin_net_input()), messages to whoever waits for them.
 *
 * The first GSI_WIFI_READY makes en0 (darwin_net_attach(), a radio with the interface's address) and offers the station
 * (darwin_sta_attach()). From then on wifid's requests reach this file on sta.c's thread, one at a time: each is
 * a message to darwin-wifid, and the thread sleeps until its GSI_WIFI_DONE is there, with what came before it -- the
 * access points a scan heard (GSI_WIFI_BSS), the network joined (GSI_WIFI_JOINED). A join that comes through sets en0's
 * link up before it returns, and configd starts DHCP on it. A network lost by itself (GSI_WIFI_LOST) sets the link down
 * and is told to sta.c (darwin_sta_lost()), which tells wifid.
 *
 * Frames that arrive bigger than en0 takes (darwin-wifid has GRO switched off; a driver may still merge) are
 * dropped and counted; so are EAPOL's, which are the wpa_supplicant's. Sending is a sendto() that never waits: a frame
 * the socket has no room for is dropped, as a full ring of a radio's drops it. Nothing of what is asked or heard is
 * written to the log but outcomes and counts: a network's name or its passphrase is never there.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/atomic.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <sys/systm.h>
#include <sys/board/net.h>
#include <sys/board/sta.h>

#include "../../../osfmk/gsi/gsi_wifi.h"

extern long gsi_linux_syscall(long nr, long a, long b, long c, long d, long e, long f);
extern long gsi_clone_thread(void *stack, void (*fn)(void *), void *arg);
extern void gsi_cpu_raise_master(uint32_t bits);
#define GSI_IRQ_WIFI            0x10    /* (osfmk/gsi/gsi_cpu.h) */

void darwin_gsi_wifi_init(void);
void gsi_wifi_irq(void);

/* Linux's (arm64) */
#define LNX_close               57
#define LNX_ppoll               73
#define LNX_nanosleep           101
#define LNX_rt_sigprocmask      135
#define LNX_socket              198
#define LNX_bind                200
#define LNX_sendto              206
#define LNX_recvfrom            207
#define LNX_setsockopt          208
#define LNX_dup3                24
#define LNX_EINTR               4
#define LNX_EAGAIN              11
#define LNX_POLLIN              0x1
#define LNX_POLLERR             0x8
#define LNX_POLLHUP             0x10
#define LNX_AF_PACKET           17
#define LNX_SOCK_RAW            3
#define LNX_SOCK_NONBLOCK       04000
#define LNX_SOCK_CLOEXEC        02000000
#define LNX_O_CLOEXEC           02000000
#define LNX_ETH_P_ALL_BE        0x0300  /* htons(ETH_P_ALL) */
#define LNX_SOL_SOCKET          1
#define LNX_SO_RCVBUFFORCE      33
#define LNX_SOL_PACKET          263
#define LNX_PACKET_ADD_MEMBERSHIP 1
#define LNX_PACKET_MR_ALLMULTI  2
#define LNX_PACKET_IGNORE_OUTGOING 23
#define LNX_PACKET_OTHERHOST    3
#define LNX_PACKET_OUTGOING     4
#define LNX_MSG_TRUNC           0x20
#define LNX_MSG_DONTWAIT        0x40
#define LNX_MSG_NOSIGNAL        0x4000

struct lnx_sockaddr_ll {
	uint16_t        family, protocol;
	int32_t         ifindex;
	uint16_t        hatype;
	uint8_t         pkttype, halen;
	uint8_t         addr[8];
};
struct lnx_packet_mreq {
	int32_t         ifindex;
	uint16_t        type, alen;
	uint8_t         address[8];
};
struct lnx_pollfd {
	int32_t         fd;
	int16_t         events, revents;
};
struct lnx_ts {
	int64_t         sec, nsec;
};

#define ETHERTYPE_EAPOL         0x888e

/* ---- the rings: Linux's thread puts at the tail, gsi-wifi takes at the head -------------------------------------- */

#define FRAMES                  256
#define FRAME_ROOM              1536
#define NOTES                   32

struct gsi_wifi_frame {
	uint32_t        length;
	uint8_t         bytes[FRAME_ROOM];
};
struct gsi_wifi_note {
	struct gsi_wifi_msg m;
	uint8_t         body[GSI_WIFI_BODY_MOST];
};

static struct gsi_wifi_frame *frames;
static struct gsi_wifi_note *notes;
static volatile uint32_t frame_head, frame_tail, note_head, note_tail;
static int32_t ctl_fd = -1;                     /* darwin-wifid's socket (-1 once it is gone) */
static volatile int32_t pkt_fd = -1;            /* the packet socket on the radio's interface (-1: none yet) */
static volatile uint32_t linux_dead;            /* Linux's thread saw darwin-wifid's end go */
/* (Linux's thread's counts) */
static volatile uint64_t frames_in, frames_full, frames_big, frames_eapol, notes_waited;
static volatile int32_t pkt_error;              /* why the packet socket was not made (a Linux errno), 0 if it was */
static uint8_t linux_stack[64 * 1024] __attribute__((aligned(16)));

/* ---- what the kernel keeps -------------------------------------------------------------------------------------- */

static LCK_GRP_DECLARE(gsi_wifi_group, "gsi-wifi");
static LCK_SPIN_DECLARE(gsi_wifi_lock, &gsi_wifi_group); /* what follows, but the rings */
static LCK_MTX_DECLARE(gsi_wifi_ask_lock, &gsi_wifi_group); /* one request at a time */

static struct gsi_wifi_ready ready;             /* as darwin-wifid said it last */
static bool attached, radio, gone;              /* en0 and the station are made; the radio is there; darwin-wifid is gone */
static bool powered, scanning, joining, joined;
static bool lost_joining;                       /* the network being joined is lost already */
static int last_error;
static struct gsi_wifi_joined joined_now;         /* the network joined or being joined, as last told */
static uint32_t wait_seq;                       /* the request waited for (0: none) */
static bool answered, collecting;
static int32_t answer;
static uint8_t answer_body[GSI_WIFI_BODY_MOST];
static uint32_t answer_length;
static struct darwin_sta_bss *heard;            /* what the last scan heard */
static unsigned heard_count;
static uint64_t frames_out, frames_out_lost;
static unsigned scan_count;
static uint32_t lost_count, quality_count;
static int gsi_wifi_kick;                       /* (the event gsi-wifi sleeps on) */

#define HEARD_MOST              128

static int
errno_of(int32_t e)
{
	switch (e) {
	case GSI_WIFI_E_OK: return 0;
	case GSI_WIFI_E_KEY: return EAUTH;
	case GSI_WIFI_E_TIMEOUT: return ETIMEDOUT;
	case GSI_WIFI_E_NOTFOUND: return ENOENT;
	case GSI_WIFI_E_REFUSED: return ECONNREFUSED;
	case GSI_WIFI_E_NORADIO: return ENXIO;
	case GSI_WIFI_E_BUSY: return EBUSY;
	case GSI_WIFI_E_RESET: return ECONNRESET;
	case GSI_WIFI_E_DOWN: return ENETDOWN;
	case GSI_WIFI_E_INVALID: return EINVAL;
	default: return EIO;
	}
}

/* ---- Linux's thread ---------------------------------------------------------------------------------------------- */

static void
linux_pause_ms(long ms)
{
	struct lnx_ts ts = { .sec = 0, .nsec = ms * 1000000 };

	gsi_linux_syscall(LNX_nanosleep, (long)&ts, 0, 0, 0, 0, 0);
}

/* the packet socket on interface INDEX, at the descriptor it had before if there was one */
static void
linux_packet_socket(int32_t index)
{
	struct lnx_sockaddr_ll at = { .family = LNX_AF_PACKET, .protocol = LNX_ETH_P_ALL_BE, .ifindex = index };
	struct lnx_packet_mreq all = { .ifindex = index, .type = LNX_PACKET_MR_ALLMULTI };
	int32_t one = 1, room = 4 << 20;
	long fd = gsi_linux_syscall(LNX_socket, LNX_AF_PACKET, LNX_SOCK_RAW | LNX_SOCK_NONBLOCK | LNX_SOCK_CLOEXEC,
	    LNX_ETH_P_ALL_BE, 0, 0, 0);
	long r;

	if (fd < 0) {
		pkt_error = (int32_t)-fd;
		return;
	}
	if ((r = gsi_linux_syscall(LNX_bind, fd, (long)&at, sizeof(at), 0, 0, 0)) != 0) {
		pkt_error = (int32_t)-r;
		gsi_linux_syscall(LNX_close, fd, 0, 0, 0, 0, 0);
		return;
	}
	/* (Linux 4.20 and up; before it, what Linux sends comes back marked PACKET_OUTGOING, and is dropped below) */
	gsi_linux_syscall(LNX_setsockopt, fd, LNX_SOL_PACKET, LNX_PACKET_IGNORE_OUTGOING, (long)&one, sizeof(one), 0);
	gsi_linux_syscall(LNX_setsockopt, fd, LNX_SOL_PACKET, LNX_PACKET_ADD_MEMBERSHIP, (long)&all, sizeof(all), 0);
	gsi_linux_syscall(LNX_setsockopt, fd, LNX_SOL_SOCKET, LNX_SO_RCVBUFFORCE, (long)&room, sizeof(room), 0);
	if (pkt_fd >= 0) {
		/* (in the old one's place: gsi-wifi may be sending on that number right now) */
		gsi_linux_syscall(LNX_dup3, fd, pkt_fd, LNX_O_CLOEXEC, 0, 0, 0);
		gsi_linux_syscall(LNX_close, fd, 0, 0, 0, 0, 0);
	} else {
		os_atomic_store(&pkt_fd, (int32_t)fd, release);
	}
	pkt_error = 0;
}

static bool
linux_messages(void)
{
	bool any = false;

	for (;;) {
		uint32_t tail = note_tail;

		while (tail - os_atomic_load(&note_head, acquire) == NOTES) {
			notes_waited++;         /* (gsi-wifi empties it soon: nothing of darwin-wifid's may be lost) */
			if (any) {
				gsi_cpu_raise_master(GSI_IRQ_WIFI);
			}
			linux_pause_ms(2);
		}
		struct gsi_wifi_note *n = &notes[tail % NOTES];
		long got = gsi_linux_syscall(LNX_recvfrom, ctl_fd, (long)n, sizeof(*n), LNX_MSG_DONTWAIT, 0, 0);

		if (got == -LNX_EINTR) {
			continue;
		}
		if (got == -LNX_EAGAIN) {
			return any;
		}
		if (got <= 0) {
			os_atomic_store(&linux_dead, 1, release);
			return true;
		}
		if (got < (long)sizeof(n->m) || n->m.magic != GSI_WIFI_MAGIC || n->m.length > (uint32_t)got - sizeof(n->m)) {
			continue;
		}
		if (n->m.op == GSI_WIFI_READY && n->m.length >= sizeof(struct gsi_wifi_ready)) {
			linux_packet_socket(((const struct gsi_wifi_ready *)(const void *)n->body)->index);
		}
		os_atomic_store(&note_tail, tail + 1, release);
		any = true;
	}
}

static bool
linux_frames(int32_t fd)
{
	static uint8_t drop[FRAME_ROOM];
	bool any = false;

	for (unsigned i = 0; i < 64; i++) {
		uint32_t tail = frame_tail;
		bool full = tail - os_atomic_load(&frame_head, acquire) == FRAMES;
		struct gsi_wifi_frame *f = &frames[tail % FRAMES];
		struct lnx_sockaddr_ll from;
		uint32_t from_length = sizeof(from);
		long got = gsi_linux_syscall(LNX_recvfrom, fd, (long)(full ? drop : f->bytes), FRAME_ROOM,
		    LNX_MSG_DONTWAIT | LNX_MSG_TRUNC, (long)&from, (long)&from_length);

		if (got == -LNX_EINTR) {
			continue;
		}
		if (got < 0) {
			break;
		}
		if (from.pkttype == LNX_PACKET_OUTGOING || from.pkttype == LNX_PACKET_OTHERHOST || got < 14) {
			continue;
		}
		if (got > DARWIN_NET_FRAME_MAX) {
			frames_big++;
			continue;
		}
		if (full) {
			frames_full++;
			continue;
		}
		if (((uint32_t)f->bytes[12] << 8 | f->bytes[13]) == ETHERTYPE_EAPOL) {
			frames_eapol++;
			continue;
		}
		f->length = (uint32_t)got;
		frames_in++;
		os_atomic_store(&frame_tail, tail + 1, release);
		any = true;
	}
	return any;
}

static void
linux_main(__unused void *arg)
{
	uint64_t all = ~0ULL;

	gsi_linux_syscall(LNX_rt_sigprocmask, 0 /* SIG_BLOCK */, (long)&all, 0, 8, 0, 0);
	for (;;) {
		struct lnx_pollfd pfd[2];
		struct lnx_ts second = { .sec = 1 };
		const int32_t pk = os_atomic_load(&pkt_fd, acquire);
		const bool alive = !os_atomic_load(&linux_dead, acquire);
		unsigned n = 0, ctl_at = 2, pk_at = 2;
		bool any = false;

		if (alive) {
			ctl_at = n;
			pfd[n++] = (struct lnx_pollfd){ .fd = ctl_fd, .events = LNX_POLLIN };
		}
		if (pk >= 0) {
			pk_at = n;
			pfd[n++] = (struct lnx_pollfd){ .fd = pk, .events = LNX_POLLIN };
		}
		long r = gsi_linux_syscall(LNX_ppoll, (long)pfd, n, (long)&second, 0, 0, 0);

		if (r < 0 && r != -LNX_EINTR) {
			linux_pause_ms(10);
			continue;
		}
		if (r <= 0) {
			continue;
		}
		if (ctl_at < n && (pfd[ctl_at].revents & (LNX_POLLIN | LNX_POLLHUP | LNX_POLLERR))) {
			any |= linux_messages();
		}
		/* (an interface that went down is an error on the socket until it is read: left there, ppoll() never sleeps again) */
		if (pk_at < n && (pfd[pk_at].revents & (LNX_POLLIN | LNX_POLLERR | LNX_POLLHUP))) {
			any |= linux_frames(pk);
		}
		if (any) {
			gsi_cpu_raise_master(GSI_IRQ_WIFI);
		}
	}
}

/* ---- the station boundary, asked on sta.c's thread ------------------------------------------------------------ */

static void
bss_from(struct darwin_sta_bss *to, const struct gsi_wifi_bss *from)
{
	bzero(to, sizeof(*to));
	memcpy(to->bssid, from->bssid, 6);
	to->ssid_length = from->ssid_length <= 32 ? from->ssid_length : 32;
	memcpy(to->ssid, from->ssid, to->ssid_length);
	to->frequency = from->frequency;
	to->rssi = from->rssi;
	to->beacon_interval = from->beacon_interval;
	to->capability = from->capability;
	to->age_ms = from->age_ms;
	to->elements_length = from->elements_length <= DARWIN_STA_ELEMENTS_MOST ? from->elements_length :
	    DARWIN_STA_ELEMENTS_MOST;
	memcpy(to->elements, from->elements, to->elements_length);
}

/*
 * One request to darwin-wifid, and its answer: an errno. ANSWER (ROOM bytes) gets the answer's body. SECONDS: how
 * long it may take before it is given up (ETIMEDOUT).
 */
static int
ask(uint32_t op, int32_t a0, const void *body, uint32_t length, void *out, uint32_t room, unsigned seconds)
{
	static uint32_t seq;
	struct {
		struct gsi_wifi_msg m;
		uint8_t body[256];
	} q;
	uint64_t deadline, given_up;
	int error;
	long r;

	if (length > sizeof(q.body)) {
		return EINVAL;
	}
	lck_mtx_lock(&gsi_wifi_ask_lock);
	lck_spin_lock(&gsi_wifi_lock);
	if (gone || !radio) {
		lck_spin_unlock(&gsi_wifi_lock);
		lck_mtx_unlock(&gsi_wifi_ask_lock);
		return ENXIO;
	}
	if (++seq == 0) {
		seq = 1;
	}
	wait_seq = seq;
	answered = false;
	collecting = op == GSI_WIFI_SCAN;
	if (collecting) {
		heard_count = 0;
	}
	lck_spin_unlock(&gsi_wifi_lock);

	bzero(&q.m, sizeof(q.m));
	q.m = (struct gsi_wifi_msg){ .magic = GSI_WIFI_MAGIC, .op = op, .seq = seq, .length = length, .a = { a0 } };
	memcpy(q.body, body, length);
	clock_interval_to_deadline(1000, NSEC_PER_MSEC, &given_up);
	while ((r = gsi_linux_syscall(LNX_sendto, ctl_fd, (long)&q, sizeof(q.m) + length, LNX_MSG_DONTWAIT | LNX_MSG_NOSIGNAL,
	    0, 0)) < 0 && (r == -LNX_EINTR || r == -LNX_EAGAIN) && mach_absolute_time() < given_up) {
		delay(1000);
	}
	memset_s(&q, sizeof(q), 0, sizeof(q));          /* (a passphrase may be in it) */
	error = r == (long)(sizeof(q.m) + length) ? 0 : ENXIO;
	clock_interval_to_deadline(seconds, NSEC_PER_SEC, &deadline);
	lck_spin_lock(&gsi_wifi_lock);
	while (error == 0 && !answered && !gone) {
		wait_result_t w;

		assert_wait_deadline((event_t)&wait_seq, THREAD_UNINT, deadline);
		lck_spin_unlock(&gsi_wifi_lock);
		w = thread_block(THREAD_CONTINUE_NULL);
		lck_spin_lock(&gsi_wifi_lock);
		if (w == THREAD_TIMED_OUT && !answered) {
			error = ETIMEDOUT;
		}
	}
	if (error == 0) {
		error = answered ? errno_of(answer) : ENXIO;
	}
	if (answered && out != NULL) {
		memcpy(out, answer_body, answer_length < room ? answer_length : room);
	}
	wait_seq = 0;
	collecting = false;
	lck_spin_unlock(&gsi_wifi_lock);
	lck_mtx_unlock(&gsi_wifi_ask_lock);
	return error;
}

static int
sta_power(bool on)
{
	int error = ask(GSI_WIFI_POWER, on, NULL, 0, NULL, 0, 20);
	bool was_joined;

	lck_spin_lock(&gsi_wifi_lock);
	was_joined = joined;
	if (error == 0) {
		powered = on;
	}
	if (!on) {
		joined = false;
	}
	lck_spin_unlock(&gsi_wifi_lock);
	if (!on && was_joined) {
		darwin_net_link_state(false);
	}
	return error;
}

static int
sta_scan(const struct darwin_sta_scan *what)
{
	struct gsi_wifi_scan s;
	int error;

	bzero(&s, sizeof(s));
	s.ssid_length = what->ssid_length <= 32 ? what->ssid_length : 0;
	memcpy(s.ssid, what->ssid, s.ssid_length);
	s.passive = what->passive;
	s.dwell_ms = what->dwell_ms;
	s.frequency_count = what->frequency_count <= 64 ? what->frequency_count : 64;
	memcpy(s.frequencies, what->frequencies, s.frequency_count * sizeof(s.frequencies[0]));
	lck_spin_lock(&gsi_wifi_lock);
	scanning = true;
	lck_spin_unlock(&gsi_wifi_lock);
	error = ask(GSI_WIFI_SCAN, 0, &s, sizeof(s), NULL, 0, 45);
	lck_spin_lock(&gsi_wifi_lock);
	scanning = false;
	lck_spin_unlock(&gsi_wifi_lock);
	if (++scan_count <= 300 || error != 0) {
		printf("gsi-wifi: a scan (%u channels%s): %d, %u heard\n", s.frequency_count, s.passive ? ", listening" : "", error,
		    heard_count);
	}
	return error;
}

/* (sta.c's thread, after the scan: nothing writes the list until it asks for another) */
static void
sta_heard(void (*each)(const struct darwin_sta_bss *bss, void *context), void *context)
{
	for (unsigned i = 0; i < heard_count; i++) {
		each(&heard[i], context);
	}
}

static int
sta_join(const struct darwin_sta_join *what)
{
	struct gsi_wifi_join j;
	int error;

	bzero(&j, sizeof(j));
	j.ssid_length = what->ssid_length <= 32 ? what->ssid_length : 32;
	memcpy(j.ssid, what->ssid, j.ssid_length);
	memcpy(j.bssid, what->bssid, 6);
	j.security = what->security == DARWIN_STA_WPA2_PSK ? GSI_WIFI_PSK : GSI_WIFI_OPEN;
	j.passphrase_length = what->passphrase_length <= 64 ? what->passphrase_length : 64;
	memcpy(j.passphrase, what->passphrase, j.passphrase_length);
	if (j.security == GSI_WIFI_PSK && j.passphrase_length == 0) {
		memcpy(j.pmk, what->pmk, 32);
		j.has_pmk = 1;
	}
	lck_spin_lock(&gsi_wifi_lock);
	joining = true;
	joined = lost_joining = false;
	bzero(&joined_now, sizeof(joined_now));
	lck_spin_unlock(&gsi_wifi_lock);
	error = ask(GSI_WIFI_JOIN, 0, &j, sizeof(j), NULL, 0, 60);
	memset_s(&j, sizeof(j), 0, sizeof(j));
	lck_spin_lock(&gsi_wifi_lock);
	joining = false;
	if (error == 0 && lost_joining) {
		/* (joined, and lost again before this thread was here to say so: nobody would be told of the loss) */
		error = last_error != 0 ? last_error : ECONNRESET;
	}
	joined = error == 0;
	last_error = error;
	lck_spin_unlock(&gsi_wifi_lock);
	if (error == 0) {
		bool still;

		darwin_net_link_state(true);
		lck_spin_lock(&gsi_wifi_lock);
		still = joined;
		lck_spin_unlock(&gsi_wifi_lock);
		if (!still) {
			darwin_net_link_state(false);   /* (lost as the link came up: down is the last word) */
		}
	}
	printf("gsi-wifi: a join: %d (%llu frames in, %llu out so far)\n", error, frames_in, frames_out);
	return error;
}

static int
sta_leave(void)
{
	bool was_joined;

	(void)ask(GSI_WIFI_LEAVE, 0, NULL, 0, NULL, 0, 15);
	lck_spin_lock(&gsi_wifi_lock);
	was_joined = joined;
	joined = false;
	last_error = 0;
	lck_spin_unlock(&gsi_wifi_lock);
	if (was_joined) {
		darwin_net_link_state(false);
	}
	return 0;
}

/* (on any thread) */
static void
sta_state(struct darwin_sta_state *state)
{
	bzero(state, sizeof(*state));
	lck_spin_lock(&gsi_wifi_lock);
	state->country[0] = ready.country[0];
	state->country[1] = ready.country[1];
	state->phase = !radio || !powered ? DARWIN_STA_OFF : joined ? DARWIN_STA_JOINED : joining ? DARWIN_STA_JOINING :
	    scanning ? DARWIN_STA_SCANNING : DARWIN_STA_IDLE;
	state->last_error = last_error;
	if (joined) {
		bss_from(&state->bss, &joined_now.bss);
		state->bss.rssi = joined_now.quality.rssi;
		state->noise = joined_now.quality.noise;
		state->tx_kbps = joined_now.quality.tx_kbps;
		state->tx_mcs = joined_now.quality.tx_mcs;
		state->tx_nss = joined_now.quality.tx_nss;
		state->tx_kind = joined_now.quality.tx_kind;
		state->tx_mhz = joined_now.quality.tx_mhz;
	}
	lck_spin_unlock(&gsi_wifi_lock);
}

static unsigned
sta_channels(struct darwin_sta_channel *channels, unsigned most)
{
	unsigned count;

	lck_spin_lock(&gsi_wifi_lock);
	count = ready.channel_count < most ? ready.channel_count : most;
	for (unsigned i = 0; i < count; i++) {
		channels[i].frequency = ready.channels[i].frequency;
		channels[i].flags = ready.channels[i].flags;
	}
	lck_spin_unlock(&gsi_wifi_lock);
	return count;
}

static bool
sta_quality(void)
{
	struct gsi_wifi_quality q;
	bool changed = false;

	bzero(&q, sizeof(q));
	if (ask(GSI_WIFI_QUALITY, 0, NULL, 0, &q, sizeof(q), 10) != 0) {
		return false;
	}
	lck_spin_lock(&gsi_wifi_lock);
	if (joined) {
		changed = q.rssi != joined_now.quality.rssi || q.tx_kbps != joined_now.quality.tx_kbps;
		joined_now.quality = q;
	}
	lck_spin_unlock(&gsi_wifi_lock);
	if (++quality_count <= 2 || quality_count == 30 || quality_count % 300 == 0) {
		printf("gsi-wifi: the network joined: %d dBm, sent at %u kbit/s over %u MHz; frames %llu in, %llu out, %llu out "
		    "lost, %llu too big, %llu with no room\n", q.rssi, q.tx_kbps, q.tx_mhz, frames_in, frames_out, frames_out_lost,
		    frames_big, frames_full);
	}
	return changed;
}

/* The country Darwin has, for the radio (sta.c, ops->country): what it keeps to afterwards is what the station says */
static int
sta_country(const char code[2])
{
	char now[2] = { 0 };
	int error = ask(GSI_WIFI_COUNTRY, (int32_t)((uint8_t)code[0] << 8 | (uint8_t)code[1]), NULL, 0, now, sizeof(now), 10);

	if (now[0] != 0) {
		lck_spin_lock(&gsi_wifi_lock);
		ready.country[0] = now[0];
		ready.country[1] = now[1];
		lck_spin_unlock(&gsi_wifi_lock);
	}
	return error;
}

static struct darwin_sta_ops ops = {
	.power = sta_power,
	.scan = sta_scan,
	.heard = sta_heard,
	.join = sta_join,
	.leave = sta_leave,
	.state = sta_state,
	.channels = sta_channels,
	.quality = sta_quality,
	.country = sta_country,
};

/* ---- en0's frames ----------------------------------------------------------------------------------------------- */

/* (en0's thread: one at a time) */
static bool
link_transmit(mbuf_t packet, size_t length)
{
	static uint8_t frame[DARWIN_NET_FRAME_MAX];
	const int32_t fd = os_atomic_load(&pkt_fd, acquire);
	long r;

	if (fd < 0 || length > sizeof(frame) || length < 14 || mbuf_copydata(packet, 0, length, frame) != 0) {
		frames_out_lost++;
		return false;
	}
	do {
		r = gsi_linux_syscall(LNX_sendto, fd, (long)frame, (long)length, LNX_MSG_DONTWAIT | LNX_MSG_NOSIGNAL, 0, 0);
	} while (r == -LNX_EINTR);
	if (r != (long)length) {
		frames_out_lost++;
		return false;
	}
	frames_out++;
	return true;
}

static struct darwin_net_link gsi_wifi_link = {
	.name = "the phone's Wi-Fi (Android's)",
	.unit = 0,
	.wireless = true,
	.up = false,
	.transmit = link_transmit,
};

/* ---- gsi-wifi: what Linux's thread has put in the rings ---------------------------------------------------------- */

static void
note_ready(const struct gsi_wifi_ready *r)
{
	bool first;

	lck_spin_lock(&gsi_wifi_lock);
	ready = *r;
	ready.name[sizeof(ready.name) - 1] = 0;
	ready.how[sizeof(ready.how) - 1] = 0;
	if (ready.channel_count > GSI_WIFI_CHANNELS_MOST) {
		ready.channel_count = GSI_WIFI_CHANNELS_MOST;
	}
	first = !attached;
	radio = powered = true;
	lck_spin_unlock(&gsi_wifi_lock);
	printf("gsi-wifi: the radio is up (%s), interface %s (%d), %u channels, country %c%c; frames on a packet socket: %s "
	    "(%d)\n", ready.how, ready.name, ready.index, ready.channel_count, ready.country[0] ? ready.country[0] : '?',
	    ready.country[1] ? ready.country[1] : '?', pkt_fd >= 0 && pkt_error == 0 ? "yes" : "NO", pkt_error);
	if (!first) {
		if (memcmp(gsi_wifi_link.address, r->address, 6) != 0) {
			printf("gsi-wifi: the interface has another address now: en0 keeps the first\n");
		}
		return;
	}
	memcpy(gsi_wifi_link.address, r->address, 6);
	memcpy(ops.address, r->address, 6);
	if (!darwin_net_attach(&gsi_wifi_link)) {
		printf("gsi-wifi: en0 is taken: no Wi-Fi\n");
		return;
	}
	attached = true;
	darwin_sta_attach(&ops);
}

static void
note(const struct gsi_wifi_note *n)
{
	const uint32_t length = n->m.length;

	switch (n->m.op) {
	case GSI_WIFI_READY:
		if (length >= sizeof(struct gsi_wifi_ready)) {
			note_ready((const struct gsi_wifi_ready *)(const void *)n->body);
		}
		break;
	case GSI_WIFI_DONE:
		lck_spin_lock(&gsi_wifi_lock);
		if (n->m.seq != 0 && n->m.seq == wait_seq) {
			answer = n->m.a[0];
			answer_length = length < sizeof(answer_body) ? length : sizeof(answer_body);
			memcpy(answer_body, n->body, answer_length);
			answered = true;
			thread_wakeup((event_t)&wait_seq);
		}
		lck_spin_unlock(&gsi_wifi_lock);
		break;
	case GSI_WIFI_BSS:
		if (length >= sizeof(struct gsi_wifi_bss) - GSI_WIFI_ELEMENTS_MOST) {
			struct gsi_wifi_bss b;

			bzero(&b, sizeof(b));
			memcpy(&b, n->body, length < sizeof(b) ? length : sizeof(b));
			lck_spin_lock(&gsi_wifi_lock);
			if (collecting && n->m.seq == wait_seq && heard_count < HEARD_MOST) {
				bss_from(&heard[heard_count++], &b);
			}
			lck_spin_unlock(&gsi_wifi_lock);
		}
		break;
	case GSI_WIFI_JOINED:
		if (length >= sizeof(struct gsi_wifi_joined) - GSI_WIFI_ELEMENTS_MOST) {
			lck_spin_lock(&gsi_wifi_lock);
			bzero(&joined_now, sizeof(joined_now));
			memcpy(&joined_now, n->body, length < sizeof(joined_now) ? length : sizeof(joined_now));
			lost_joining = false;   /* (what was lost before this was the network before) */
			lck_spin_unlock(&gsi_wifi_lock);
			if (n->m.seq == 0) {
				printf("gsi-wifi: the station moved to another access point of the network\n");
			}
		}
		break;
	case GSI_WIFI_LOST: {
		bool was_joined;

		lck_spin_lock(&gsi_wifi_lock);
		was_joined = joined;
		joined = false;
		lost_joining = joining;
		last_error = errno_of(n->m.a[0]);
		lck_spin_unlock(&gsi_wifi_lock);
		if (was_joined) {
			lost_count++;
			printf("gsi-wifi: the network is lost (%d), %u times so far\n", errno_of(n->m.a[0]), lost_count);
			darwin_net_link_state(false);
			darwin_sta_lost(errno_of(n->m.a[0]));
		}
		break;
	}
	case GSI_WIFI_STANDING:
		/* the network darwin-wifid was given to join (its -n file): joined whenever the radio is on (sta.c) */
		if (length >= sizeof(struct gsi_wifi_join) && attached) {
			struct gsi_wifi_join j;
			struct darwin_sta_join what;
			int error;

			memcpy(&j, n->body, sizeof(j));
			bzero(&what, sizeof(what));
			what.ssid_length = j.ssid_length <= sizeof(what.ssid) ? j.ssid_length : sizeof(what.ssid);
			memcpy(what.ssid, j.ssid, what.ssid_length);
			memcpy(what.bssid, j.bssid, sizeof(what.bssid));
			what.security = j.security == GSI_WIFI_PSK ? DARWIN_STA_WPA2_PSK : DARWIN_STA_OPEN;
			memcpy(what.pmk, j.pmk, sizeof(what.pmk));
			what.passphrase_length = j.passphrase_length <= sizeof(what.passphrase) ? j.passphrase_length :
			    sizeof(what.passphrase);
			memcpy(what.passphrase, j.passphrase, what.passphrase_length);
			error = darwin_sta_ask_join_standing(&what);
			printf("gsi-wifi: a network to join whenever the radio is on was given (%u bytes of name, %s): %d\n",
			    what.ssid_length, what.security == DARWIN_STA_OPEN ? "open" : "WPA2/WPA3", error);
			memset_s(&j, sizeof(j), 0, sizeof(j));
			memset_s(&what, sizeof(what), 0, sizeof(what));
		}
		break;
	case GSI_WIFI_GONE:
		lck_spin_lock(&gsi_wifi_lock);
		radio = powered = joined = false;
		lck_spin_unlock(&gsi_wifi_lock);
		printf("gsi-wifi: darwin-wifid says the radio is gone\n");
		darwin_net_link_state(false);
		break;
	default:
		break;
	}
}

/*
 * A DHCP server's acknowledgement to en0 (an IPv4 UDP datagram from port 67 to 68, BOOTREPLY, option 53 DHCPACK): the
 * address iOS was given, said -- the console's one sign that en0 reaches the network beyond the access point.
 */
static void
dhcp_seen(const uint8_t *b, uint32_t length)
{
	static unsigned said;
	uint32_t ihl, at, end;

	if (said >= 8 || length < 14 + 20 + 8 + 240 || b[12] != 0x08 || b[13] != 0x00 || (b[14] >> 4) != 4 || b[23] != 17) {
		return;
	}
	ihl = (b[14] & 0xfu) * 4;
	at = 14 + ihl;          /* the UDP header */
	if (ihl < 20 || at + 8 + 240 > length || b[at] != 0 || b[at + 1] != 67 || b[at + 2] != 0 || b[at + 3] != 68) {
		return;
	}
	const uint8_t *bootp = b + at + 8;
	end = length - (at + 8);
	if (bootp[0] != 2 || bootp[236] != 99 || bootp[237] != 130 || bootp[238] != 83 || bootp[239] != 99) {
		return;
	}
	for (uint32_t o = 240; o + 2 < end && bootp[o] != 255;) {
		if (bootp[o] == 0) {
			o++;
			continue;
		}
		if (bootp[o] == 53 && bootp[o + 1] == 1 && bootp[o + 2] == 5) {
			said++;
			printf("gsi-wifi: DHCP gave en0 %u.%u.%u.%u (from %u.%u.%u.%u)\n", bootp[16], bootp[17], bootp[18], bootp[19],
			    b[26], b[27], b[28], b[29]);
			return;
		}
		o += 2 + bootp[o + 1];
	}
}

static void
gsi_wifi_runs(__unused void *parameter, __unused wait_result_t result)
{
	bool said_dead = false;

	for (;;) {
		while (frame_head != os_atomic_load(&frame_tail, acquire)) {
			const struct gsi_wifi_frame *f = &frames[frame_head % FRAMES];

			if (attached) {
				dhcp_seen(f->bytes, f->length);
				darwin_net_input(f->bytes, f->length);
			}
			os_atomic_store(&frame_head, frame_head + 1, release);
		}
		while (note_head != os_atomic_load(&note_tail, acquire)) {
			struct gsi_wifi_note *n = &notes[note_head % NOTES];

			note(n);
			memset_s(n->body, sizeof(n->body), 0, sizeof(n->body));         /* (a standing network's passphrase) */
			os_atomic_store(&note_head, note_head + 1, release);
		}
		if (os_atomic_load(&linux_dead, acquire) && !said_dead) {
			said_dead = true;
			lck_spin_lock(&gsi_wifi_lock);
			gone = true;
			radio = powered = joined = false;
			thread_wakeup((event_t)&wait_seq);
			lck_spin_unlock(&gsi_wifi_lock);
			printf("gsi-wifi: darwin-wifid is gone: no Wi-Fi from here on\n");
			darwin_net_link_state(false);
			if (attached) {
				darwin_sta_attach(NULL);
			}
		}
		assert_wait((event_t)&gsi_wifi_kick, THREAD_UNINT);
		if (frame_head != os_atomic_load(&frame_tail, acquire) || note_head != os_atomic_load(&note_tail, acquire) ||
		    (os_atomic_load(&linux_dead, acquire) && !said_dead)) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			continue;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/* (the first processor's interrupt, gsi_cpu.c gsi_irq_handler()) */
void
gsi_wifi_irq(void)
{
	thread_wakeup((event_t)&gsi_wifi_kick);
}

void
darwin_gsi_wifi_init(void)
{
	DTEntry node;
	void const *value;
	unsigned int size;
	thread_t thread;

	if (SecureDTLookupEntry(NULL, "/gsi-wifi", &node) != kSuccess) {
		printf("gsi-wifi: the launcher started no darwin-wifid: no Wi-Fi\n");
		return;
	}
	if (SecureDTGetProperty(node, "fd", &value, &size) != kSuccess || size < 4) {
		printf("gsi-wifi: /gsi-wifi has no fd: no Wi-Fi\n");
		return;
	}
	ctl_fd = *(const int32_t *)value;
	frames = kalloc_data(FRAMES * sizeof(*frames), Z_WAITOK | Z_ZERO);
	notes = kalloc_data(NOTES * sizeof(*notes), Z_WAITOK | Z_ZERO);
	heard = kalloc_data(HEARD_MOST * sizeof(*heard), Z_WAITOK | Z_ZERO);
	if (frames == NULL || notes == NULL || heard == NULL) {
		printf("gsi-wifi: no memory for the rings: no Wi-Fi\n");
		return;
	}
	if (kernel_thread_start(gsi_wifi_runs, NULL, &thread) != KERN_SUCCESS) {
		printf("gsi-wifi: no thread: no Wi-Fi\n");
		return;
	}
	thread_set_thread_name(thread, "gsi-wifi");
	thread_deallocate(thread);
	if (gsi_clone_thread(linux_stack + sizeof(linux_stack), linux_main, NULL) < 0) {
		printf("gsi-wifi: Linux's thread did not start: no Wi-Fi\n");
		return;
	}
	printf("gsi-wifi: darwin-wifid's, descriptor %d: en0 comes once it says the radio is up\n", ctl_fd);
}
