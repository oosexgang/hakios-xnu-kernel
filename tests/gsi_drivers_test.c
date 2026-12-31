/*
 * The drivers of the GSI that speak to Linux for Darwin (bsd/dev/gsi): the disks, the touch screen and the keys, the sound and
 * the microphone, the sensors and the flashlight, the cameras, the receiver of positions and the Wi-Fi, each compiled as it is
 * over the fake kernel. The test is Linux: gsi_linux_syscall() here has files with a page cache in front of the medium, sockets
 * that take so many messages and no more, input devices that lose events and go, and it counts what is asked of it.
 *
 *   gsi_drivers_test SCENARIO      one scenario a process: the drivers keep their state in statics
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE                             /* (memmem()) */
#endif
#include <string.h>
#include <unistd.h>
#include <sys/board/audio.h>
#include <sys/board/input.h>
#include <sys/board/loc.h>
#include <sys/board/motion.h>
#include <sys/board/net.h>
#include <sys/board/sta.h>
#include <sys/board/uapi/camera.h>
#include <sys/buf_internal.h>
#include <sys/ubc.h>

#include "gsi_audio.h"
#include "gsi_camera.h"
#include "gsi_gnss.h"
#include "gsi_sensors.h"
#include "gsi_wifi.h"
#include "gsi_modem.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited_ = 0; !(cond) && waited_ < (ms) * 10; waited_++) { usleep(100); } } while (0)

/* ---- Linux ---- */

#define EVENT_BYTES     24
#define FDS             32
#define QUEUE           64
#define MOST            4096

enum { NOTHING, SOCKET, EVENTS, DISK, PACKETS };
struct message {
	uint32_t length;
	uint8_t bytes[MOST];
};
static struct end {
	int kind;
	struct message in[QUEUE], out[QUEUE];   /* for the kernel to read; of the kernel's */
	unsigned in_head, in_tail, out_head, out_tail;
	unsigned room;                          /* so many unread messages of the kernel's and no more */
	unsigned interrupted;                   /* so many calls yet are interrupted first */
	bool closed;                            /* the other end is gone; an input device: unplugged */
	int error;                              /* a packet socket's, said by ppoll() until a call has taken it */
	/* a disk: Linux's page cache, and the medium under it */
	uint8_t *cache, *medium;
	size_t size, most;                      /* (a transfer moves at most so much at a time; 0: all of it) */
	int flushes, flush_error;
} ends[FDS];
static pthread_mutex_t linux_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t linux_said = PTHREAD_COND_INITIALIZER;
static volatile unsigned polls;                 /* ppoll()s begun */
static int last_socket = 20;
static uint8_t *pictures;                       /* the cameras' memfd */

/* the touch screen's and the keys' state, as the ioctls tell it */
static int32_t slot_ids[10], slot_x[10], slot_y[10], slot_now;
static uint8_t keys_down[96];
static int ioctl_error;

static struct end *
end_of(long fd)
{
	if (fd < 0 || fd >= FDS || ends[fd].kind == NOTHING) {
		fprintf(stderr, "FAIL: a descriptor Linux does not know: %ld\n", fd);
		_exit(1);
	}
	return &ends[fd];
}

static void
opened(int fd, int kind)
{
	ends[fd].kind = kind;
	ends[fd].room = QUEUE;
}

/* a message for the kernel to read */
static void
say(int fd, const void *bytes, size_t length)
{
	struct end *e = &ends[fd];

	pthread_mutex_lock(&linux_lock);
	if (e->in_tail - e->in_head == QUEUE || length > MOST) {
		fprintf(stderr, "FAIL: the test says too much\n");
		_exit(1);
	}
	e->in[e->in_tail % QUEUE].length = (uint32_t)length;
	memcpy(e->in[e->in_tail++ % QUEUE].bytes, bytes, length);
	pthread_cond_broadcast(&linux_said);
	pthread_mutex_unlock(&linux_lock);
}

static void
hang_up(int fd)
{
	pthread_mutex_lock(&linux_lock);
	ends[fd].closed = true;
	pthread_cond_broadcast(&linux_said);
	pthread_mutex_unlock(&linux_lock);
}

/* the next message of the kernel's: its length, 0 if there is none */
static size_t
heard(int fd, void *bytes, size_t room)
{
	struct end *e = &ends[fd];
	size_t length = 0;

	pthread_mutex_lock(&linux_lock);
	if (e->out_head != e->out_tail) {
		const struct message *m = &e->out[e->out_head++ % QUEUE];

		length = m->length;
		memcpy(bytes, m->bytes, length < room ? length : room);
	}
	pthread_mutex_unlock(&linux_lock);
	return length;
}

static unsigned
unread(int fd)
{
	unsigned n;

	pthread_mutex_lock(&linux_lock);
	n = ends[fd].in_tail - ends[fd].in_head;
	pthread_mutex_unlock(&linux_lock);
	return n;
}

static void
takes(int fd, unsigned room)
{
	pthread_mutex_lock(&linux_lock);
	ends[fd].room = room;
	pthread_mutex_unlock(&linux_lock);
}

struct iov { uint8_t *base; size_t length; };
struct poll_fd { int32_t fd; int16_t events, revents; };

static long
transfer(struct end *e, bool write, const struct iov *iov, long n, size_t offset)
{
	size_t done = 0;

	for (long i = 0; i < n; i++) {
		size_t length = iov[i].length;

		if (e->most != 0 && done + length > e->most) {
			length = e->most - done;
		}
		if (offset >= e->size) {
			break;
		}
		length = length < e->size - offset ? length : e->size - offset;
		memcpy(write ? e->cache + offset : iov[i].base, write ? iov[i].base : e->cache + offset, length);
		offset += length;
		done += length;
	}
	return (long)done;
}

static short
state_of(struct end *e)
{
	return (short)((e->in_head != e->in_tail ? 0x1 : 0) | (e->error != 0 ? 0x8 : 0) | (!e->closed ? 0 :
	       e->kind == EVENTS ? 0x18 : 0x11));
}

static long
answered_poll(struct poll_fd *fds, long n, const int64_t *time)
{
	struct timespec until;
	long ready = 0;

	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_sec += time != NULL ? time[0] : 3600;
	polls++;
	for (;;) {
		for (long i = 0; i < n; i++) {
			fds[i].revents = fds[i].fd < 0 ? 0 : state_of(end_of(fds[i].fd));
			ready += fds[i].revents != 0;
		}
		if (ready != 0 || pthread_cond_timedwait(&linux_said, &linux_lock, &until) != 0) {
			return ready;
		}
	}
}

static long
answered(long nr, long a, long b, long c, long d, long e, long f)
{
	static const long with_fd[] = { 29, 63, 67, 68, 69, 70, 83, 200, 206, 207, 208 };
	struct end *at = NULL;

	for (unsigned i = 0; i < sizeof(with_fd) / sizeof(with_fd[0]); i++) {
		if (nr == with_fd[i]) {
			at = end_of(a);
			if (at->interrupted > 0) {
				at->interrupted--;
				return -4;
			}
		}
	}
	switch (nr) {
	case 206: {                     /* sendto() */
		if (at->closed) {
			return -32;
		}
		if (at->out_tail - at->out_head >= at->room) {
			return -11;
		}
		struct message *m = &at->out[at->out_tail++ % QUEUE];
		m->length = (uint32_t)c;
		memcpy(m->bytes, (const void *)b, (size_t)c < MOST ? (size_t)c : MOST);
		return c;
	}
	case 63:                        /* read() */
	case 207: {                     /* recvfrom() */
		if (at->error != 0) {
			const int error = at->error;

			at->error = 0;
			return -error;
		}
		if (at->in_head == at->in_tail) {
			return !at->closed ? -11 : at->kind == EVENTS ? -19 : 0;
		}
		const struct message *m = &at->in[at->in_head++ % QUEUE];
		memcpy((void *)b, m->bytes, m->length < (size_t)c ? m->length : (size_t)c);
		if (nr == 207 && e != 0) {
			bzero((void *)e, *(uint32_t *)f);
		}
		return (d & 0x20) || m->length < (size_t)c ? (long)m->length : c;
	}
	case 73:
		return answered_poll((struct poll_fd *)a, b, (const int64_t *)c);
	case 29: {                      /* ioctl() of an input device */
		const unsigned number = b & 0xff, size = (b >> 16) & 0x3fff;

		if (((b >> 8) & 0xff) != 'E' || (b >> 30) != 2) {
			return -25;
		}
		if (ioctl_error != 0 || at->closed) {
			return ioctl_error != 0 ? -ioctl_error : -19;
		}
		if (number == 0x18) {
			memcpy((void *)c, keys_down, size < sizeof(keys_down) ? size : sizeof(keys_down));
			return size;
		}
		if (number == 0x0a) {
			int32_t *v = (int32_t *)c;
			const int32_t *of = v[0] == 0x39 ? slot_ids : v[0] == 0x35 ? slot_x : v[0] == 0x36 ? slot_y : NULL;

			if (of == NULL) {
				return -22;
			}
			for (unsigned i = 0; i < 10 && (i + 2) * 4 <= size; i++) {
				v[1 + i] = of[i];
			}
			return 0;
		}
		if (number == 0x40 + 0x2f && size == 24) {
			*(int32_t *)c = slot_now;
			return 0;
		}
		return -22;
	}
	case 67: case 68: {             /* pread64(), pwrite64() */
		const struct iov one = { (uint8_t *)b, (size_t)c };

		return transfer(at, nr == 68, &one, 1, (size_t)d);
	}
	case 69: case 70:               /* preadv(), pwritev() */
		return transfer(at, nr == 70, (const struct iov *)b, c, (size_t)d);
	case 83:                        /* fdatasync() */
		at->flushes++;
		if (at->flush_error != 0) {
			return -at->flush_error;
		}
		memcpy(at->medium, at->cache, at->size);
		return 0;
	case 198:                       /* socket(): one of packets */
		opened(++last_socket, PACKETS);
		return last_socket;
	case 24: case 57: case 135: case 200: case 208:
		return 0;
	case 222:
		return (long)pictures;
	default:
		return -38;
	}
}

long
gsi_linux_syscall(long nr, long a, long b, long c, long d, long e, long f)
{
	long r;

	if (nr == 101) {                /* nanosleep() */
		usleep((useconds_t)(((const int64_t *)a)[1] / 1000));
		return 0;
	}
	pthread_mutex_lock(&linux_lock);
	r = answered(nr, a, b, c, d, e, f);
	pthread_mutex_unlock(&linux_lock);
	return r;
}

struct start { void (*fn)(void *); void *arg; };

static void *
linux_thread(void *p)
{
	const struct start s = *(struct start *)p;

	s.fn(s.arg);
	return NULL;
}

long
gsi_clone_thread(void *stack, void (*fn)(void *), void *arg)
{
	static struct start s;
	pthread_t thread;

	CHECK(((uintptr_t)stack & 15) == 0, "a stack Linux takes");
	s = (struct start){ fn, arg };
	return pthread_create(&thread, NULL, linux_thread, &s) == 0 ? 100 : -11;
}

void gsi_input_irq(void);
void gsi_wifi_irq(void);
void gsi_modem_irq(void);

void
gsi_cpu_raise_master(uint32_t bits)
{
	if (bits & 0x4) {
		gsi_input_irq();
	}
	if (bits & 0x10) {
		gsi_wifi_irq();
	}
	if (bits & 0x40) {
		gsi_modem_irq();
	}
}

/* ---- the launcher's device tree ---- */

static struct property { char path[40]; const char *name; uint8_t value[64]; unsigned size; } tree[40];
static unsigned tree_count;

static void
given(const char *path, const char *name, const void *value, unsigned size)
{
	struct property *p = &tree[tree_count++];

	strlcpy(p->path, path, sizeof(p->path));
	p->name = name;
	memcpy(p->value, value, size);
	p->size = size;
}

static void
given_number(const char *path, const char *name, uint32_t value)
{
	given(path, name, &value, sizeof(value));
}

int
SecureDTLookupEntry(const DTEntry search, const char *path, DTEntry *entry)
{
	(void)search;
	for (unsigned i = 0; i < tree_count; i++) {
		if (strcmp(tree[i].path, path) == 0) {
			*entry = tree[i].path;
			return kSuccess;
		}
	}
	return kError;
}

int
SecureDTGetProperty(const DTEntry entry, const char *name, void const **value, unsigned int *size)
{
	for (unsigned i = 0; i < tree_count; i++) {
		if (strcmp(tree[i].path, (const char *)entry) == 0 && strcmp(tree[i].name, name) == 0) {
			*value = tree[i].value;
			*size = tree[i].size;
			return kSuccess;
		}
	}
	return kError;
}

/* ---- the rest of the kernel, as the drivers call it ---- */

static struct touch { uint32_t type, finger, x, y; } touches[1024];
static volatile unsigned touch_count;
static darwin_audio_sink_t sink;
static uint32_t volume_generation;
static uint32_t motion_wanted;
static volatile bool lit;
static const struct darwin_gnss_source *gnss;
static const struct darwin_net_link *net;
static const struct darwin_sta_ops *volatile sta;
static volatile bool link_is_up;
static volatile unsigned lost_said, frames_said;
static struct darwin_sta_join standing;

void darwin_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;

	pthread_mutex_lock(&one);
	if (touch_count < 1024) {
		touches[touch_count] = (struct touch){ type, finger, x, y };
		touch_count++;
	}
	pthread_mutex_unlock(&one);
}
void darwin_audio_set_sink(const char *name, darwin_audio_sink_t s) { (void)name; sink = s; }
bool darwin_audio_volume(uint32_t *below, bool *muted, uint32_t *generation)
{
	*below = 24;
	*muted = false;
	*generation = volume_generation;
	return volume_generation != 0;
}
void darwin_motion_found(unsigned s, uint32_t rates) { (void)s; (void)rates; }
void darwin_motion_streaming(unsigned s, bool on) { (void)s; (void)on; }
void darwin_motion_input(unsigned s, const uint32_t v[3], int32_t accuracy) { (void)s; (void)v; (void)accuracy; }
uint32_t darwin_motion_wanted(void) { return motion_wanted; }
bool darwin_backlight_lit(void) { return lit; }
void darwin_gnss_set_source(const struct darwin_gnss_source *source) { gnss = source; }
bool darwin_net_attach(const struct darwin_net_link *link) { net = link; return true; }
void darwin_net_input(const uint8_t *frame, size_t length) { (void)frame; (void)length; frames_said++; }
void darwin_net_link_state(bool up) { link_is_up = up; }
void darwin_sta_attach(const struct darwin_sta_ops *ops) { sta = ops; }
void darwin_sta_lost(int error) { (void)error; lost_said++; }
int darwin_sta_ask_join_standing(const struct darwin_sta_join *what) { standing = *what; return 0; }

/* Cellular mocks shared with gsi_modem.c */
static struct {
	bool up, registered, sim_ready, airplane, data_active, attached, session_up;
	uint8_t bars, radio;
	int32_t dbm;
	uint16_t mcc, mnc;
	uint32_t mtu, ip, mask, gw, dns1, dns2, delivered;
	char op[40], imei[24], iccid[24], number[24];
	darwin_cell_tx_fn tx;
	int (*ctrl)(const char *);
} fake_cell;

void darwin_cell_set_transport(darwin_cell_tx_fn tx) { fake_cell.tx = tx; }
void darwin_cell_attach_unit(void) { fake_cell.attached = true; }
void darwin_cell_session(bool up, uint32_t addr, uint32_t mask, uint32_t gw, uint32_t d1, uint32_t d2, uint32_t mtu)
{
	fake_cell.session_up = up; fake_cell.ip = addr; fake_cell.mask = mask;
	fake_cell.gw = gw; fake_cell.dns1 = d1; fake_cell.dns2 = d2; fake_cell.mtu = mtu;
}
void darwin_cell_deliver(const uint8_t *p, size_t len, bool is_eth)
{
	(void)p; (void)len; (void)is_eth;
	fake_cell.delivered++;
}
void darwin_cellular_publish_radio(bool up, bool reg, bool sim, bool ap, uint8_t bars, int32_t dbm,
    uint8_t radio, uint16_t mcc, uint16_t mnc, const char *op)
{
	fake_cell.up = up; fake_cell.registered = reg; fake_cell.sim_ready = sim; fake_cell.airplane = ap;
	fake_cell.bars = bars; fake_cell.dbm = dbm; fake_cell.radio = radio; fake_cell.mcc = mcc; fake_cell.mnc = mnc;
	strlcpy(fake_cell.op, op ? op : "", sizeof(fake_cell.op));
}
void darwin_cellular_publish_identity(const char *imei, const char *iccid, const char *num)
{
	if (imei) strlcpy(fake_cell.imei, imei, sizeof(fake_cell.imei));
	if (iccid) strlcpy(fake_cell.iccid, iccid, sizeof(fake_cell.iccid));
	if (num) strlcpy(fake_cell.number, num, sizeof(fake_cell.number));
}
void darwin_cellular_publish_data(bool active, uint32_t mtu, uint32_t ip, uint32_t gw, uint32_t d1, uint32_t d2)
{
	fake_cell.data_active = active; fake_cell.mtu = mtu; fake_cell.ip = ip;
	fake_cell.gw = gw; fake_cell.dns1 = d1; fake_cell.dns2 = d2;
}
void darwin_cellular_set_control(int (*handler)(const char *)) { fake_cell.ctrl = handler; }
int
mbuf_copydata(mbuf_t m, size_t offset, size_t length, void *to)
{
	memcpy(to, (const uint8_t *)m + offset, length);
	return 0;
}

/* a page number stands for a page of this memory, but for the last, which has no address in the kernel */
static uint8_t memory[8][PAGE_SIZE] __attribute__((aligned(PAGE_SIZE)));
void *
gsi_phys_page_kva(ppnum_t pn)
{
	return pn >= 1 && pn <= 7 ? memory[pn - 1] : NULL;
}

/* ---- the disks ---- */

#define DISK_BYTES      (3u << 20)
#define DISK_FD         5

void darwin_gsi_disk_init(void);

static void
a_disk(uint32_t writable, uint64_t size)
{
	opened(DISK_FD, DISK);
	ends[DISK_FD].size = size;
	ends[DISK_FD].cache = calloc(1, size);
	ends[DISK_FD].medium = calloc(1, size);
	given("/gsi-disks/disk0", "disk-name", "data:disk7", 11);
	given_number("/gsi-disks/disk0", "fd", DISK_FD);
	given("/gsi-disks/disk0", "size", &size, sizeof(size));
	given_number("/gsi-disks/disk0", "writable", writable);
	darwin_gsi_disk_init();
}

static void
disk(void)
{
	static uint8_t bytes[DISK_BYTES + 512], back[DISK_BYTES + 512];
	struct end *e = &ends[DISK_FD];
	uint64_t count = 0;
	uint32_t number = 0;
	size_t left;

	for (size_t i = 0; i < sizeof(bytes); i++) {
		bytes[i] = (uint8_t)(i * 31 + (i >> 9));
	}
	a_disk(1, DISK_BYTES);
	/* moved in parts, and interrupted */
	e->most = 100000;
	e->interrupted = 2;
	CHECK(fake_disk_write("gsi_data", 3, bytes, 1 << 20, &left) == 0 && left == 0, "written, %zu left", left);
	CHECK(memcmp(e->cache + 1536, bytes, 1 << 20) == 0, "what was written");
	CHECK(fake_disk_read("disk7", 3, back, 1 << 20, &left) == 0 && left == 0 && memcmp(back, bytes, 1 << 20) == 0,
	    "read back by its other name");
	/* the end: cut there, nothing at it, refused past it */
	CHECK(fake_disk_read("gsi_data", DISK_BYTES / 512 - 1, back, 1024, &left) == 0 && left == 512, "%zu left", left);
	CHECK(fake_disk_read("gsi_data", DISK_BYTES / 512, back, 512, &left) == 0 && left == 512, "at the end, %zu left", left);
	CHECK(fake_disk_read("gsi_data", DISK_BYTES / 512 + 1, back, 512, &left) == EINVAL, "past the end");
	CHECK(fake_disk_ioctl("gsi_data", DKIOCGETBLOCKCOUNT, &count) == 0 && count == DISK_BYTES / 512, "%llu blocks", count);
	number = 4096;
	CHECK(fake_disk_ioctl("gsi_data", DKIOCSETBLOCKSIZE, &number) == 0, "a file system's block");
	CHECK(fake_disk_ioctl("gsi_data", DKIOCGETBLOCKCOUNT, &count) == 0 && count == DISK_BYTES / 4096, "%llu blocks", count);
	number = 1000;
	CHECK(fake_disk_ioctl("gsi_data", DKIOCSETBLOCKSIZE, &number) == EINVAL, "no block");
	/* the raw device */
	size_t done = 0;
	CHECK(fake_dev_pwrite("rum_data", bytes, DISK_BYTES, 0, &done) == 0 && done == DISK_BYTES, "%zu", done);
	CHECK(fake_dev_pread("rum_data", back, DISK_BYTES + 512, 0, &done) == 0 && done == DISK_BYTES &&
	    memcmp(back, bytes, DISK_BYTES) == 0, "%zu", done);
	CHECK(fake_dev_pread("rum_data", back, 100, 0, &done) == EINVAL, "no whole block");
}

/* the pages of a page cache: one after another in memory, apart, and one the kernel has no address of */
static void
disk_pages(void)
{
	static uint8_t apart[4 * PAGE_SIZE];
	struct fake_upl upl = { .data_offset = 512, .pages = { 2, 3, 6, 1 } };
	struct buf request = { .flags = B_CLUSTER | B_READ, .count = 3 * PAGE_SIZE, .data = apart, .upl = &upl, .upl_offset = 1024 };
	struct end *e = &ends[DISK_FD];

	a_disk(1, DISK_BYTES);
	for (size_t i = 0; i < DISK_BYTES; i++) {
		e->cache[i] = (uint8_t)(i * 7 + (i >> 8));
	}
	e->most = PAGE_SIZE + 700;
	request.blkno = 4;
	CHECK(fake_disk_request("gsi_data", &request) == 0 && request.resid == 0, "%d, %u left", request.error, request.resid);
	for (size_t i = 0, at = 1536; i < request.count; i++, at++) {
		if (memory[upl.pages[at / PAGE_SIZE] - 1][at % PAGE_SIZE] != e->cache[2048 + i]) {
			CHECK(false, "byte %zu of the request", i);
			break;
		}
	}
	upl.pages[1] = 8;
	request.done = false;
	CHECK(fake_disk_request("gsi_data", &request) == 0 && memcmp(apart, e->cache + 2048, request.count) == 0, "mapped instead");
}

/* a write that is to be on the medium when it is over (B_FUA), as the disk says it can do (DKIOCGETFEATURES) */
static void
disk_through(void)
{
	static uint8_t bytes[8192];
	struct buf request = { .flags = B_FUA, .blkno = 16, .count = sizeof(bytes), .data = bytes };
	struct end *e = &ends[DISK_FD];
	uint32_t features = 0;

	memset(bytes, 0x5a, sizeof(bytes));
	a_disk(1, DISK_BYTES);
	CHECK(fake_disk_ioctl("gsi_data", DKIOCGETFEATURES, &features) == 0 && features == DK_FEATURE_FORCE_UNIT_ACCESS, "0x%x", features);
	CHECK(fake_disk_write("gsi_data", 100, bytes, sizeof(bytes), NULL) == 0 && e->flushes == 0, "an ordinary write waits for none");
	e->interrupted = 0;
	CHECK(fake_disk_request("gsi_data", &request) == 0 && request.resid == 0, "%d", request.error);
	CHECK(memcmp(e->medium + 16 * 512, bytes, sizeof(bytes)) == 0, "the power goes now: is it there?");
	e->flush_error = 5;
	request.done = false;
	CHECK(fake_disk_request("gsi_data", &request) == EIO && request.resid == request.count, "%d: not on the medium, and said so",
	    request.error);
	CHECK(fake_disk_ioctl("gsi_data", DKIOCSYNCHRONIZECACHE, NULL) == EIO, "nor is a flush");
	/* a flush a signal interrupted is not one that failed */
	e->flush_error = 0;
	e->interrupted = 1;
	CHECK(fake_disk_ioctl("gsi_data", DKIOCSYNCHRONIZECACHE, NULL) == 0, "interrupted, and done again");
}

static void
disk_read_only(void)
{
	static uint8_t bytes[512];
	uint32_t features = 1;
	size_t left;

	a_disk(0, DISK_BYTES);
	CHECK(fake_disk_open("gsi_data", FWRITE) == EROFS && fake_disk_open("gsi_data", FREAD) == 0, "opened");
	CHECK(fake_disk_write("gsi_data", 0, bytes, sizeof(bytes), &left) == EROFS && left == sizeof(bytes), "%zu left", left);
	CHECK(fake_dev_pwrite("rum_data", bytes, sizeof(bytes), 0, NULL) == EROFS, "raw");
	CHECK(fake_disk_ioctl("gsi_data", DKIOCGETFEATURES, &features) == 0 && features == 0, "0x%x", features);
	CHECK(fake_disk_ioctl("gsi_data", DKIOCSYNCHRONIZECACHE, NULL) == 0 && ends[DISK_FD].flushes == 0, "nothing to flush");
}

/* ---- the touch screen and the keys ---- */

#define TOUCH_FD        6
#define KEYS_FD         7

struct event { int64_t sec, usec; uint16_t type, code; int32_t value; };
_Static_assert(sizeof(struct event) == EVENT_BYTES, "Linux's struct input_event");
#define ABS             3
#define KEY             1
#define SLOT            0x2f
#define PLACE_X         0x35
#define PLACE_Y         0x36
#define ID              0x39
#define REPORT          { 0, 0, 0, 0, 0 }
#define DROPPED         { 0, 0, 0, 3, 0 }

void darwin_gsi_input_init(void);

static void
input_devices(void)
{
	opened(TOUCH_FD, EVENTS);
	opened(KEYS_FD, EVENTS);
	for (unsigned i = 0; i < 10; i++) {
		slot_ids[i] = -1;
	}
	given_number("/gsi-input/input0", "fd", TOUCH_FD);
	given_number("/gsi-input/input0", "kind", 1);
	given_number("/gsi-input/input0", "x-max", 1000);
	given_number("/gsi-input/input0", "y-max", 2000);
	given_number("/gsi-input/input1", "fd", KEYS_FD);
	given_number("/gsi-input/input1", "kind", 2);
	darwin_gsi_input_init();
}

static void
events(int fd, const struct event *e, size_t size)
{
	say(fd, e, size);
	WAIT_FOR(unread(fd) == 0, 2000);
}
#define EVENTS(fd, ...) do { const struct event e_[] = { __VA_ARGS__ }; events(fd, e_, sizeof(e_)); } while (0)

/* what was posted since the last look is exactly these */
static unsigned touches_seen;
static void
posted_(int line, const struct touch *t, unsigned n)
{
	WAIT_FOR(touch_count >= touches_seen + n, 2000);
	usleep(3000);
	if (touch_count != touches_seen + n || memcmp(&touches[touches_seen], t, n * sizeof(*t)) != 0) {
		failures++;
		fprintf(stderr, "FAIL line %d: posted, for %u:", line, n);
		for (unsigned i = touches_seen; i < touch_count && i < touches_seen + 12; i++) {
			fprintf(stderr, " %u(%u: %u,%u)", touches[i].type, touches[i].finger, touches[i].x, touches[i].y);
		}
		fprintf(stderr, "\n");
	}
	touches_seen = touch_count;
}
#define POSTED(...) do { const struct touch t_[] = { __VA_ARGS__ }; posted_(__LINE__, t_, sizeof(t_) / sizeof(t_[0])); } while (0)
#define NOTHING_POSTED() posted_(__LINE__, NULL, 0)
#define DOWN            DARWIN_TOUCH_DOWN
#define MOVE            DARWIN_TOUCH_MOVE
#define UP              DARWIN_TOUCH_UP

static void
touch(void)
{
	input_devices();
	EVENTS(TOUCH_FD, { .type = ABS, .code = SLOT, .value = 0 }, { .type = ABS, .code = ID, .value = 7 },
	    { .type = ABS, .code = PLACE_X, .value = 0 }, { .type = ABS, .code = PLACE_Y, .value = 2000 },
	    { .type = ABS, .code = SLOT, .value = 3 }, { .type = ABS, .code = ID, .value = 8 },
	    { .type = ABS, .code = PLACE_X, .value = 1000 }, { .type = ABS, .code = PLACE_Y, .value = 1000 }, REPORT);
	POSTED({ DOWN, 0, 0, 65535 }, { DOWN, 3, 65535, 32767 });
	EVENTS(TOUCH_FD, { .type = ABS, .code = PLACE_Y, .value = 0 }, REPORT);
	POSTED({ MOVE, 3, 65535, 0 });
	EVENTS(TOUCH_FD, { .type = ABS, .code = ID, .value = -1 }, { .type = ABS, .code = SLOT, .value = 12 },
	    { .type = ABS, .code = ID, .value = 9 }, REPORT);
	POSTED({ UP, 3, 65535, 0 });
	/* a finger lifted, and the next one landed in its place, in one report */
	EVENTS(TOUCH_FD, { .type = ABS, .code = SLOT, .value = 0 }, { .type = ABS, .code = ID, .value = -1 },
	    { .type = ABS, .code = ID, .value = 10 }, { .type = ABS, .code = PLACE_X, .value = 1000 }, REPORT);
	POSTED({ UP, 0, 0, 65535 }, { DOWN, 0, 65535, 65535 });
	EVENTS(TOUCH_FD, { .type = ABS, .code = ID, .value = -1 }, REPORT);
	POSTED({ UP, 0, 65535, 65535 });
	/* the keys: a repeat says nothing */
	EVENTS(KEYS_FD, { .type = KEY, .code = 116, .value = 1 }, REPORT, { .type = KEY, .code = 116, .value = 2 }, REPORT,
	    { .type = KEY, .code = 116, .value = 0 }, { .type = KEY, .code = 30, .value = 1 }, REPORT);
	POSTED({ DARWIN_BUTTON_DOWN, DARWIN_BUTTON_LOCK, 0, 0 }, { DARWIN_BUTTON_UP, DARWIN_BUTTON_LOCK, 0, 0 });
}

/* Linux had no room for the events: what was lost is asked of the device */
static void
touch_dropped(void)
{
	input_devices();
	EVENTS(TOUCH_FD, { .type = ABS, .code = SLOT, .value = 0 }, { .type = ABS, .code = ID, .value = 1 },
	    { .type = ABS, .code = PLACE_X, .value = 0 }, { .type = ABS, .code = SLOT, .value = 1 },
	    { .type = ABS, .code = ID, .value = 2 }, REPORT);
	POSTED({ DOWN, 0, 0, 0 }, { DOWN, 1, 0, 0 });
	/* finger 1 stays, finger 2 has gone, finger 3 has come in slot 2, which the next events are of */
	slot_ids[0] = 1;
	slot_ids[2] = 3;
	slot_x[2] = 1000;
	slot_now = 2;
	EVENTS(TOUCH_FD, DROPPED, { .type = ABS, .code = PLACE_X, .value = 500 }, REPORT);
	POSTED({ MOVE, 0, 0, 0 }, { UP, 1, 0, 0 }, { DOWN, 2, 65535, 0 });
	EVENTS(TOUCH_FD, { .type = ABS, .code = PLACE_Y, .value = 2000 }, REPORT);
	POSTED({ MOVE, 2, 65535, 65535 });
	/* a device that cannot be asked: lifted */
	ioctl_error = 22;
	EVENTS(TOUCH_FD, DROPPED, REPORT);
	POSTED({ UP, 0, 0, 0 }, { UP, 2, 65535, 65535 });
	ioctl_error = 0;
	/* the power key's release among what was lost */
	EVENTS(KEYS_FD, { .type = KEY, .code = 116, .value = 1 }, REPORT);
	POSTED({ DARWIN_BUTTON_DOWN, DARWIN_BUTTON_LOCK, 0, 0 });
	keys_down[115 / 8] |= 1 << (115 % 8);
	EVENTS(KEYS_FD, DROPPED, REPORT);
	POSTED({ DARWIN_BUTTON_UP, DARWIN_BUTTON_LOCK, 0, 0 }, { DARWIN_BUTTON_DOWN, DARWIN_BUTTON_VOLUME_UP, 0, 0 });
}

/* a device that goes: what it had down is let go, and no processor waits for it at full speed */
static void
input_gone(void)
{
	unsigned before;

	input_devices();
	EVENTS(KEYS_FD, { .type = KEY, .code = 114, .value = 1 }, REPORT);
	POSTED({ DARWIN_BUTTON_DOWN, DARWIN_BUTTON_VOLUME_DOWN, 0, 0 });
	hang_up(KEYS_FD);
	POSTED({ DARWIN_BUTTON_UP, DARWIN_BUTTON_VOLUME_DOWN, 0, 0 });
	before = polls;
	usleep(50000);
	CHECK(polls - before < 5, "%u calls of ppoll() in 50 ms", polls - before);
	EVENTS(TOUCH_FD, { .type = ABS, .code = ID, .value = 1 }, REPORT);
	POSTED({ DOWN, 0, 0, 0 });
}

/* ---- the sound ---- */

#define AUDIO_FD        8

void darwin_gsi_audio_init(void);

static void
audio_device(void)
{
	opened(AUDIO_FD, SOCKET);
	given_number("/gsi-audio", "fd", AUDIO_FD);
	given_number("/gsi-audio", "can", GSI_AUDIO_CAN_PLAY | GSI_AUDIO_CAN_LISTEN);
	darwin_gsi_audio_init();
}

/* the messages of kind OP since the last look, the others let go */
static unsigned
asked(int fd, uint32_t op, uint32_t *a0)
{
	static uint8_t m[MOST];
	unsigned n = 0;

	while (heard(fd, m, sizeof(m)) != 0) {
		if (((uint32_t *)(void *)m)[1] == op) {
			n++;
			if (a0 != NULL) {
				*a0 = ((uint32_t *)(void *)m)[2];
			}
		}
	}
	return n;
}

static void
heard_sound(unsigned messages, int16_t from)
{
	struct { struct gsi_audio_msg m; int16_t samples[GSI_AUDIO_HEARD_MOST]; } s = {
		.m = { .magic = GSI_AUDIO_MAGIC, .op = GSI_AUDIO_HEARD, .a = { GSI_AUDIO_HEARD_MOST } },
	};

	for (unsigned i = 0; i < messages; i++) {
		for (unsigned k = 0; k < GSI_AUDIO_HEARD_MOST; k++) {
			s.samples[k] = (int16_t)(from + (int16_t)(i * GSI_AUDIO_HEARD_MOST + k));
		}
		say(AUDIO_FD, &s, sizeof(s));
	}
}

static void
sound(void)
{
	static int16_t frames[3000 * 2], back[2000];
	unsigned n = 0;

	volume_generation = 1;
	audio_device();
	CHECK(sink(frames, 3000) == 3000, "played");
	WAIT_FOR(ends[AUDIO_FD].out_tail == 4, 2000);
	CHECK(asked(AUDIO_FD, GSI_AUDIO_VOLUME, &n) == 1 && n == 24, "Darwin's volume, %u", n);
	CHECK(fake_dev_open("darwin-mic", FREAD) == 0 && asked(AUDIO_FD, GSI_AUDIO_LISTEN, NULL) == 1, "listening");
	heard_sound(3, 0);
	CHECK(fake_dev_read("darwin-mic", back, sizeof(back)) == 0 && back[0] == 0 && back[1999] == 1999, "%d %d", back[0], back[1999]);
	/* a reader that was away: what is oldest is skipped */
	heard_sound(8, 5000);
	CHECK(fake_dev_read("darwin-mic", back, 200) == 0 && back[0] == 5000 + 6 * GSI_AUDIO_HEARD_MOST, "%d", back[0]);
	fake_dev_close("darwin-mic");
	CHECK(asked(AUDIO_FD, GSI_AUDIO_DEAF, NULL) == 1, "stopped");
}

/* the microphone opened, and closed, while the socket is full of what is played */
static void
microphone_told(void)
{
	static int16_t frames[1024 * 2], back[64];

	audio_device();
	takes(AUDIO_FD, 2);
	CHECK(sink(frames, 1024) == 1024 && sink(frames, 1024) == 1024 && sink(frames, 1024) == 0, "full");
	CHECK(fake_dev_open("darwin-mic", FREAD) == 0, "opened");
	CHECK(asked(AUDIO_FD, GSI_AUDIO_LISTEN, NULL) == 0, "no room for it");
	fake_dev_read("darwin-mic", back, sizeof(back));
	WAIT_FOR(ends[AUDIO_FD].out_tail != ends[AUDIO_FD].out_head, 500);
	CHECK(asked(AUDIO_FD, GSI_AUDIO_LISTEN, NULL) == 1, "darwin-audiod was never told to listen");
	usleep(150000);
	CHECK(sink(frames, 1024) == 1024 && sink(frames, 1024) == 1024 && sink(frames, 1024) == 0, "full again");
	fake_dev_close("darwin-mic");
	CHECK(asked(AUDIO_FD, GSI_AUDIO_DEAF, NULL) == 0, "no room for that");
	WAIT_FOR(ends[AUDIO_FD].out_tail != ends[AUDIO_FD].out_head, 500);
	CHECK(asked(AUDIO_FD, GSI_AUDIO_DEAF, NULL) == 1, "darwin-audiod listens for ever");
}

/* ---- the sensors, the flashlight ---- */

#define SENSOR_FD       9

void darwin_gsi_sensors_init(void);

/* what Darwin wants, and the flashlight, reach darwin-sensord though its socket was full when they changed */
static void
sensors(void)
{
	struct gsi_sensor_msg m = { .magic = GSI_SENSOR_MAGIC, .op = GSI_SENSOR_HELLO, .a = { 1, GSI_SENSOR_HAS_TORCH } };
	uint32_t level = 700, got = 0;

	fake_delay_divisor = 50;
	opened(SENSOR_FD, SOCKET);
	given_number("/gsi-sensors", "fd", SENSOR_FD);
	say(SENSOR_FD, &m, sizeof(m));
	darwin_gsi_sensors_init();
	WAIT_FOR(ends[SENSOR_FD].out_tail != 0 && unread(SENSOR_FD) == 0, 2000);
	WAIT_FOR(logged("the flashlight is"), 2000);
	CHECK(asked(SENSOR_FD, GSI_SENSOR_WANT, &got) == 1 && got == 0, "0x%x", got);
	takes(SENSOR_FD, 0);
	motion_wanted = 1u << DARWIN_MOTION_ACCEL;
	CHECK(fake_dev_write("darwin-torch", &level, sizeof(level)) == 0, "the flashlight on");
	usleep(30000);
	takes(SENSOR_FD, QUEUE);
	usleep(50000);
	struct gsi_sensor_msg said[4];
	unsigned n = 0, want = 0, torch = 0;
	while (n < 4 && heard(SENSOR_FD, &said[n], sizeof(said[n])) != 0) {
		want += said[n].op == GSI_SENSOR_WANT && said[n].a[0] == motion_wanted;
		torch += said[n].op == GSI_SENSOR_TORCH && said[n].a[0] == 700;
		n++;
	}
	CHECK(want == 1, "the accelerometer was asked for %u times", want);
	CHECK(torch == 1, "the flashlight was set %u times", torch);
	CHECK(n == 2, "%u messages", n);
	CHECK(fake_dev_read("darwin-torch", &got, sizeof(got)) == 0 && got == 700, "%u", got);
}

/* ---- the cameras ---- */

#define CAMERA_FD       10

void darwin_gsi_camera_init(void);

static void
picture(unsigned place, uint64_t sequence, uint32_t camera, uint8_t pixel)
{
	struct gsi_camera_slot *s = (struct gsi_camera_slot *)(void *)(pictures + (size_t)place * GSI_CAMERA_SLOT_BYTES);

	s->seq_begin = sequence;
	s->camera = camera;
	s->width = 64;
	s->height = 32;
	s->stride = 64;
	memset((uint8_t *)s + GSI_CAMERA_SLOT_HEAD, pixel, 64 * 32 * 3 / 2);
	s->seq_end = sequence;
}

static void *
camera_reads(void *p)
{
	*(int *)p = fake_dev_read("darwin-camera", (uint8_t *)p + 8, 120 + 64 * 32 * 3 / 2);
	return NULL;
}

/* a camera's start and stop reach darwin-camerad though its socket was full when they were asked for */
static void
camera(void)
{
	static struct { int error, unused; struct darwin_camera_frame f; uint8_t pixels[64 * 32 * 3 / 2]; } got = { .error = -1 };
	struct gsi_camera_msg m = { .magic = GSI_CAMERA_MAGIC, .op = GSI_CAMERA_CAMERAS, .a = { 2, 1, 0, 0x2 } };
	uint32_t which = 9;
	pthread_t reader;

	pictures = calloc(1, GSI_CAMERA_MEM_BYTES);
	opened(CAMERA_FD, SOCKET);
	given_number("/gsi-camera", "fd", CAMERA_FD);
	given_number("/gsi-camera", "mem-fd", 11);
	darwin_gsi_camera_init();
	say(CAMERA_FD, &m, sizeof(m));
	takes(CAMERA_FD, 0);
	CHECK(fake_dev_open("darwin-camera", FREAD) == 0, "opened");
	pthread_create(&reader, NULL, camera_reads, &got);
	usleep(20000);
	takes(CAMERA_FD, QUEUE);
	WAIT_FOR(ends[CAMERA_FD].out_tail != ends[CAMERA_FD].out_head, 500);
	CHECK(asked(CAMERA_FD, GSI_CAMERA_START, &which) == 1 && which == 1, "the back camera was never started (%u)", which);
	picture(0, 5, 0, 1);            /* (another camera's) */
	picture(1, 7, 1, 2);
	picture(2, 6, 1, 3);
	pthread_join(reader, NULL);
	CHECK(got.error == 0 && got.f.sequence == 7 && got.f.width == 64 && got.f.upside_down == 1 && got.pixels[3071] == 2,
	    "%d, picture %llu", got.error, got.f.sequence);
	takes(CAMERA_FD, 0);
	pthread_t closer;
	pthread_create(&closer, NULL, (void *(*)(void *))(uintptr_t)fake_dev_close, (void *)(uintptr_t)"darwin-camera");
	usleep(20000);
	takes(CAMERA_FD, QUEUE);
	pthread_join(closer, NULL);
	CHECK(asked(CAMERA_FD, GSI_CAMERA_STOP, NULL) == 1, "the camera runs for ever");
}

/* ---- the receiver of positions ---- */

#define GNSS_FD         12

void darwin_gsi_gnss_init(void);

static void
position(double lat)
{
	struct gsi_gnss_msg m = { .magic = GSI_GNSS_MAGIC, .op = GSI_GNSS_FIX };

	memcpy(&m.lat, &lat, sizeof(lat));
	say(GNSS_FD, &m, sizeof(m));
}

static void
gnss_device(void)
{
	opened(GNSS_FD, SOCKET);
	given_number("/gsi-gnss", "fd", GNSS_FD);
	darwin_gsi_gnss_init();
}

/* the session's last fixes, which nobody read, are not the next session's first */
static void
positions(void)
{
	struct darwin_gnss_fix fix = { 0 };
	const double there = 50.5;
	uint32_t on = 9;

	gnss_device();
	gnss->run(1);
	CHECK(asked(GNSS_FD, GSI_GNSS_RUN, &on) == 1 && on == 1, "started");
	position(48.0);
	CHECK(gnss->fix(&fix) == 0 && fix.valid == 1, "a fix");
	gnss->run(0);
	CHECK(asked(GNSS_FD, GSI_GNSS_RUN, &on) == 1 && on == 0, "stopped");
	position(49.0);                 /* (on its way as the session ended) */
	usleep(5000);
	gnss->run(1);
	CHECK(gnss->fix(&fix) == 0 && fix.valid == 0, "the last session's position, given for a new one");
	position(there);
	CHECK(gnss->fix(&fix) == 0 && fix.valid == 1 && memcmp(&fix.lat, &there, 8) == 0, "a new one");
	hang_up(GNSS_FD);
	CHECK(gnss->fix(&fix) == ENODEV, "darwin-gnssd gone");
}

/* a stop there was no room for: the receiver would run on, and the battery with it */
static void
receiver_told(void)
{
	uint32_t on = 9;
	struct darwin_gnss_fix fix = { 0 };

	gnss_device();
	takes(GNSS_FD, 0);
	gnss->run(1);
	takes(GNSS_FD, QUEUE);
	(void)gnss->fix(&fix);
	CHECK(asked(GNSS_FD, GSI_GNSS_RUN, &on) == 1 && on == 1, "the receiver was never started");
	takes(GNSS_FD, 0);
	pthread_t stopper;
	pthread_create(&stopper, NULL, (void *(*)(void *))(uintptr_t)gnss->run, NULL);
	usleep(20000);
	takes(GNSS_FD, QUEUE);
	pthread_join(stopper, NULL);
	CHECK(asked(GNSS_FD, GSI_GNSS_RUN, &on) == 1 && on == 0, "the receiver runs for ever");
}

/* ---- the Wi-Fi ---- */

#define WIFI_FD         13

void darwin_gsi_wifi_init(void);

static void
wifid_says(uint32_t op, uint32_t seq, int32_t a0, const void *body, uint32_t length)
{
	struct { struct gsi_wifi_msg m; uint8_t body[GSI_WIFI_BODY_MOST]; } n = {
		.m = { .magic = GSI_WIFI_MAGIC, .op = op, .seq = seq, .length = length, .a = { a0 } },
	};

	memcpy(n.body, body, length);
	say(WIFI_FD, &n, sizeof(n.m) + length);
}

static void
radio(void)
{
	struct gsi_wifi_ready r = { .name = "wlan0", .index = 4, .address = { 2, 1, 2, 3, 4, 5 }, .country = "UA", .channel_count = 1 };

	opened(WIFI_FD, SOCKET);
	given_number("/gsi-wifi", "fd", WIFI_FD);
	darwin_gsi_wifi_init();
	wifid_says(GSI_WIFI_READY, 0, 0, &r, sizeof(r));
	WAIT_FOR(sta != NULL, 2000);
	CHECK(sta != NULL && net != NULL && memcmp(net->address, r.address, 6) == 0, "en0");
}

/* the kernel's next request, waited for */
static struct { struct gsi_wifi_msg m; uint8_t body[GSI_WIFI_BODY_MOST]; } request;
static void
request_is(uint32_t op)
{
	size_t length = 0;

	WAIT_FOR((length = heard(WIFI_FD, &request, sizeof(request))) != 0, 2000);
	CHECK(length >= sizeof(request.m) && request.m.op == op, "%zu bytes, %u", length, request.m.op);
}

static struct darwin_sta_join network = {
	.ssid = "a network", .ssid_length = 9, .security = DARWIN_STA_WPA2_PSK, .passphrase = "correct horse", .passphrase_length = 13,
};
static volatile int join_result = -1;
static void *
joins(void *p)
{
	(void)p;
	join_result = sta->join(&network);
	return NULL;
}

static void
joined_to(uint32_t seq)
{
	struct gsi_wifi_joined j = { .bss = { .ssid = "a network", .ssid_length = 9, .rssi = -50 } };

	wifid_says(GSI_WIFI_JOINED, seq, 0, &j, sizeof(j));
}

static void
wifi(void)
{
	struct darwin_sta_state state;
	uint8_t frame[60] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, [12] = 8 };
	pthread_t joiner;

	radio();
	pthread_create(&joiner, NULL, joins, NULL);
	request_is(GSI_WIFI_JOIN);
	const struct gsi_wifi_join *j = (const struct gsi_wifi_join *)(const void *)request.body;
	CHECK(j->ssid_length == 9 && j->passphrase_length == 13 && memcmp(j->passphrase, "correct horse", 13) == 0, "the network");
	/* (what the network before it has to say is no word on this one) */
	wifid_says(GSI_WIFI_LOST, 0, GSI_WIFI_E_RESET, NULL, 0);
	joined_to(request.m.seq);
	wifid_says(GSI_WIFI_DONE, request.m.seq, GSI_WIFI_E_OK, NULL, 0);
	pthread_join(joiner, NULL);
	sta->state(&state);
	CHECK(join_result == 0 && link_is_up && state.phase == DARWIN_STA_JOINED && state.bss.ssid_length == 9, "%d", join_result);
	say(last_socket, frame, sizeof(frame));
	EVENTUALLY(frames_said == 1, 2000, "%u frames", frames_said);
	CHECK(net->transmit((mbuf_t)(void *)frame, sizeof(frame)) && heard(last_socket, frame, sizeof(frame)) == 60, "sent");
	wifid_says(GSI_WIFI_LOST, 0, GSI_WIFI_E_RESET, NULL, 0);
	EVENTUALLY(lost_said == 1 && !link_is_up, 2000, "%u", lost_said);
	wifid_says(GSI_WIFI_BSS, 99, 0, "short", 5);
	hang_up(WIFI_FD);
	EVENTUALLY(sta == NULL, 2000, "darwin-wifid gone");
}

/* the interface goes down: the packet socket has an error, which is read away */
static void
wifi_down(void)
{
	unsigned before;

	radio();
	usleep(5000);
	pthread_mutex_lock(&linux_lock);
	ends[last_socket].error = 100;  /* ENETDOWN */
	before = polls;
	pthread_cond_broadcast(&linux_said);
	pthread_mutex_unlock(&linux_lock);
	usleep(50000);
	CHECK(polls - before < 5, "%u calls of ppoll() in 50 ms", polls - before);
	CHECK(ends[last_socket].error == 0, "the error is still there");
}

/* a network lost as soon as it is joined, before the join's own thread has had its turn */
static void
wifi_lost_at_once(void)
{
	struct darwin_sta_state state;
	pthread_t joiner;

	radio();
	pthread_create(&joiner, NULL, joins, NULL);
	request_is(GSI_WIFI_JOIN);
	joined_to(request.m.seq);
	wifid_says(GSI_WIFI_LOST, 0, GSI_WIFI_E_RESET, NULL, 0);
	WAIT_FOR(unread(WIFI_FD) == 0, 2000);
	wifid_says(GSI_WIFI_DONE, request.m.seq, GSI_WIFI_E_OK, NULL, 0);
	pthread_join(joiner, NULL);
	usleep(5000);
	sta->state(&state);
	CHECK(join_result == ECONNRESET && !link_is_up && state.phase != DARWIN_STA_JOINED, "a join: %d, the link %d, phase %d",
	    join_result, link_is_up, state.phase);
}

/* (the rings and the stack of the driver, looked through for the passphrase) */
static struct { uint8_t *at; size_t size; } kept[8];
static unsigned kept_count;
void *
kept_calloc(size_t size)
{
	uint8_t *p = calloc(1, size);

	if (kept_count < 8) {
		kept[kept_count].at = p;
		kept[kept_count++].size = size;
	}
	return p;
}

static void
wifi_passphrase(void)
{
	struct gsi_wifi_join j = { .ssid = "a network", .ssid_length = 9, .security = GSI_WIFI_PSK, .passphrase = "correct horse",
		.passphrase_length = 13 };
	unsigned found = 0;

	radio();
	wifid_says(GSI_WIFI_STANDING, 0, 0, &j, sizeof(j));
	EVENTUALLY(standing.passphrase_length == 13, 2000, "the network to stand by");
	usleep(20000);
	for (unsigned i = 0; i < kept_count; i++) {
		found += memmem(kept[i].at, kept[i].size, "correct horse", 13) != NULL;
	}
	CHECK(kept_count >= 3, "%u", kept_count);
	CHECK(found == 0, "the passphrase stays in the kernel's memory");
}

/* ---- cellular modem (bsd/dev/gsi/gsi_modem.c) ----------------------------------------------------------------------- */

#define MODEM_FD        14
void darwin_gsi_modem_init(void);

static void
modemd_says(uint32_t op, uint32_t seq, int32_t a0, const void *body, uint32_t len)
{
	struct { struct gsi_modem_msg m; uint8_t body[GSI_MODEM_BODY_MOST]; } n = {
		.m = { .magic = GSI_MODEM_MAGIC, .op = op, .seq = seq, .length = len, .a = { a0 } },
	};
	if (len > 0 && body != NULL) {
		memcpy(n.body, body, len);
	}
	say(MODEM_FD, &n, sizeof(n.m) + len);
}

static uint32_t
hbo_to_nbo_u32(uint32_t h)
{
	uint32_t out;
	uint8_t *b = (uint8_t *)&out;
	b[0] = (uint8_t)(h >> 24); b[1] = (uint8_t)(h >> 16); b[2] = (uint8_t)(h >> 8); b[3] = (uint8_t)h;
	return out;
}

static void
modem_data(void)
{
	struct gsi_modem_state st = {
		.up = 1, .registered = 1, .sim_ready = 1, .data_active = 1, .bars = 4, .radio = 12, .raw_ip = 1,
		.dbm = -82, .mcc = 255, .mnc = 3, .mtu = 1420, .ifindex = 7,
		.ipv4 = hbo_to_nbo_u32(0x0a400105u), .netmask = hbo_to_nbo_u32(0xffffff00u),
		.gateway = hbo_to_nbo_u32(0x0a400101u), .dns1 = hbo_to_nbo_u32(0x01010101u),
		.ifname = "rmnet_data0", .operator_name = "Kyivstar", .imei = "351111222233334",
	};
	uint8_t eth_pkt[60] = { [12] = 0x08, [13] = 0x00, [14] = 0x45 };
	uint8_t rx_pkt[40] = { 0x45 };

	opened(MODEM_FD, SOCKET);
	given_number("/gsi-modem", "fd", MODEM_FD);
	darwin_gsi_modem_init();
	modemd_says(GSI_MODEM_READY, 0, 0, &st, sizeof(st));
	WAIT_FOR(fake_cell.session_up, 2000);
	CHECK(fake_cell.up && fake_cell.registered && fake_cell.sim_ready && fake_cell.bars == 4 && fake_cell.radio == 12,
	    "modem telemetry published");
	CHECK(fake_cell.attached && fake_cell.ip == 0x0a400105u && fake_cell.mtu == 1420 && strcmp(fake_cell.op, "Kyivstar") == 0,
	    "en1 session IP=0x%x op=%s", fake_cell.ip, fake_cell.op);
	/* Raw IPv4 TX (strips 14B Ethernet header) and RX delivery */
	CHECK(fake_cell.tx != NULL && fake_cell.tx(eth_pkt, sizeof(eth_pkt), true), "raw IP tx");
	CHECK(heard(last_socket, rx_pkt, sizeof(eth_pkt) - 14) == sizeof(eth_pkt) - 14, "raw packet sent on AF_PACKET");
	say(last_socket, rx_pkt, sizeof(rx_pkt));
	EVENTUALLY(fake_cell.delivered == 1, 2000, "rx packet delivered %u", fake_cell.delivered);
	hang_up(MODEM_FD);
	EVENTUALLY(!fake_cell.up && !fake_cell.session_up, 2000, "modem offline on hangup");
}

static struct { int res; } modem_ctrl_out;
static void *
modem_ctrl_caller(void *cmd)
{
	modem_ctrl_out.res = fake_cell.ctrl((const char *)cmd);
	return NULL;
}

static void
modem_ctrl(void)
{
	struct gsi_modem_state st = { .up = 1, .registered = 1, .sim_ready = 1, .bars = 3, .radio = 8 };
	struct gsi_modem_msg req;
	size_t n = 0;
	pthread_t thr;

	opened(MODEM_FD, SOCKET);
	given_number("/gsi-modem", "fd", MODEM_FD);
	darwin_gsi_modem_init();
	modemd_says(GSI_MODEM_READY, 0, 0, &st, sizeof(st));
	WAIT_FOR(fake_cell.up && fake_cell.ctrl != NULL, 2000);
	modem_ctrl_out.res = -1;
	pthread_create(&thr, NULL, modem_ctrl_caller, (void *)"airplane=1");
	WAIT_FOR((n = heard(MODEM_FD, &req, sizeof(req))) != 0, 2000);
	CHECK(n == sizeof(req) && req.op == GSI_MODEM_SET_AIRPLANE && req.a[0] == 1, "airplane ctrl sent");
	modemd_says(GSI_MODEM_DONE, req.seq, 0, NULL, 0);
	pthread_join(thr, NULL);
	CHECK(modem_ctrl_out.res == 0, "ctrl done: %d", modem_ctrl_out.res);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "disk", disk }, { "disk_pages", disk_pages }, { "disk_through", disk_through }, { "disk_read_only", disk_read_only },
		{ "touch", touch }, { "touch_dropped", touch_dropped }, { "input_gone", input_gone }, { "sound", sound },
		{ "microphone_told", microphone_told }, { "sensors", sensors }, { "camera", camera }, { "positions", positions },
		{ "receiver_told", receiver_told }, { "wifi", wifi }, { "wifi_down", wifi_down },
		{ "wifi_lost_at_once", wifi_lost_at_once }, { "wifi_passphrase", wifi_passphrase },
		{ "modem_data", modem_data }, { "modem_ctrl", modem_ctrl },
	};

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
			_exit(failures ? 1 : 0);        /* (the drivers' threads wait on) */
		}
	}
	return argc < 2 ? 0 : 2;
}
