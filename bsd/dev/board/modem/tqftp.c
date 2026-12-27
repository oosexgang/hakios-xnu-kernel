/*
 * TFTP over QRTR: the modem's files of configuration.
 *
 * Besides its file systems (bsd/dev/board/modem/rmtfs.c), the modem reads files of its firmware partition -- the carrier configurations
 * (mcfg), shared objects -- through TFTP carried in QRTR datagrams, from a service numbered 4096 that Linux's tqftpserv and Android's
 * provide; until it has them it stays offline ("device not ready" to every request to go online). Here the partition's directory
 * image/ is in the system image under /fw/image (the image's build: fw-modem/image, pulled from the phone's
 * /vendor/firmware_mnt/image), and served read-only: a read request names a file as /readonly/firmware/image/..., its options
 * (RFC 2347: blksize, tsize, timeoutms; Qualcomm's wsize, a window of blocks sent without waiting, rsize, how much of the file, and
 * seek, from where) are answered in an OACK, and the blocks go from a port of ours opened for the transfer, as TFTP wants.
 *
 * What the modem writes (/readwrite/...) is kept in memory, for it reads some of it back; it is gone with the run, and the storage is
 * never written.
 *
 * Nothing the modem sends is believed: a name is a name only when its zero is inside the datagram, "..", a write outside /readwrite/
 * and a name too long to be kept whole are refused, and every size is held to one of ours before it is used.
 */
#include <sys/param.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include "kernel.h"
#include "mpss.h"
#include "text.h"
#include "time.h"

#define TQFTP_SERVICE           4096
#define TQFTP_INSTANCE          1               /* version 1, instance 0 */

/* a datagram's first 16 bits, big endian as all of TFTP is (RFC 1350) */
#define TFTP_RRQ                1
#define TFTP_WRQ                2
#define TFTP_DATA               3
#define TFTP_ACK                4
#define TFTP_ERROR              5
#define TFTP_OACK               6
/* ... and an error's next 16 */
#define TFTP_ENOENT             1
#define TFTP_EACCESS            2
#define TFTP_ENOSPACE           3
#define TFTP_EBADOP             4
#define TFTP_END_OF_TRANSFER    9               /* Qualcomm's: the modem has what it wanted, and says so as an error */

#define TFTP_HEADER             4               /* before a block's bytes: what it is, and its number */
#define TFTP_MIN_BLOCK          8               /* (RFC 2348) */
#define TFTP_MAX_BLOCK          8000            /* a datagram of ours holds 8192; the modem's intents 0x4400 */
#define TFTP_MAX_WINDOW         4
#define TFTP_WRITE_MAX          (1u << 20)      /* the most one file the modem writes may hold */
#define TFTP_READ_MAX           (64u << 20)     /* ... and one of the firmware's that it reads */
#define TFTP_IDLE_US            (10ull * 1000000)      /* a transfer the modem has said nothing on for this long is over */
#define TFTP_TOLD               40              /* reads said in the log one by one; after them only what goes wrong is */

struct tftp_transfer {
	struct darwin_qrtr_port *port;          /* NULL: the slot is free */
	uint32_t node, peer;
	struct darwin_firmware file;            /* a read: the file, whole; none: an empty one */
	uint32_t blksize, wsize, rsize, seek;
	uint32_t sent;                          /* blocks sent so far */
	uint32_t last;                          /* the block shorter than the others (perhaps empty) that ends a read; 0: not sent */
	uint64_t active_us;                     /* when the modem was last heard on it (a transfer it gave up on is taken back) */
	bool done, writing;
	uint8_t *written;                       /* a write: what has come, up to TFTP_WRITE_MAX */
	uint32_t written_size, expected;
	char name[96];
};

/* A request as it was read out of its datagram, its options held to what is served here. */
struct tftp_request {
	uint32_t node, port;                    /* who asks */
	const char *name;                       /* in the datagram, ended inside it */
	char shown[96];                         /* ... and as it may be put into the log */
	bool writing;
	bool options;                           /* it has some: they are answered in an OACK */
	bool tsize;                             /* ... and the file's size is one of them */
	uint32_t blksize, wsize, rsize, seek;
};

static LCK_GRP_DECLARE(tftp_lock_group, "darwin-tqftp");
static LCK_MTX_DECLARE(tftp_lock, &tftp_lock_group);    /* a transfer's `done': who ends it */

static struct darwin_qrtr_router *tftp_router;
static struct darwin_qrtr_port *tftp_port;              /* the service's: requests come here, and the refusals go from here */
static struct tftp_transfer tftp_transfers[4];
static struct darwin_tqftp_counts tftp_counts;

/* What the modem has written, kept for the run. */
static struct {
	char name[96];
	uint8_t *data;                          /* (an empty file is kept in a byte) */
	uint32_t size;
} tftp_files[8];

/* ---- what is sent ------------------------------------------------------------------------------------------ */

static void
tftp_word(uint8_t *at, uint32_t value)
{
	at[0] = (uint8_t)(value >> 8);
	at[1] = (uint8_t)value;
}

static void
tftp_error(struct darwin_qrtr_port *from, uint32_t node, uint32_t port, uint16_t code, const char *text)
{
	uint8_t packet[64];
	size_t n = strlen(text) + 1;

	if (n > sizeof(packet) - TFTP_HEADER) {
		n = sizeof(packet) - TFTP_HEADER;
	}
	tftp_word(packet, TFTP_ERROR);
	tftp_word(packet + 2, code);
	memcpy(packet + TFTP_HEADER, text, n);
	packet[TFTP_HEADER + n - 1] = 0;
	darwin_qrtr_send(from, node, port, packet, TFTP_HEADER + n);
}

static void
tftp_acknowledge(const struct tftp_transfer *t, uint32_t block)
{
	uint8_t packet[TFTP_HEADER];

	tftp_word(packet, TFTP_ACK);
	tftp_word(packet + 2, block);
	darwin_qrtr_send(t->port, t->node, t->peer, packet, sizeof(packet));
}

/* A request that is not served: why, for the log and for the modem. */
static void
tftp_refuse(const struct tftp_request *r, uint16_t code, const char *text)
{
	darwin_mpss_say("mpss: tftp: the modem %s \"%s\": REFUSED: %s\n", r->writing ? "writes" : "reads", r->shown, text);
	tftp_error(tftp_port, r->node, r->port, code, text);
	tftp_counts.refused++;
}

/* Blocks `from' + 1 onward, a window of them: TFTP's blocks are numbered from 1. */
static void
tftp_send_window(struct tftp_transfer *t, uint32_t from)
{
	const size_t room = t->blksize + TFTP_HEADER;
	uint8_t *packet = kalloc_data(room, Z_WAITOK);

	if (packet == NULL) {
		return;
	}
	for (uint32_t w = 0; w < t->wsize; w++) {
		const uint32_t block = from + 1 + w;
		const uint64_t before = (uint64_t)(block - 1) * t->blksize;     /* what the blocks before it hold */
		const uint64_t offset = t->seek + before;
		uint64_t n = offset >= t->file.size ? 0 : t->file.size - offset;

		if (t->rsize != 0) {
			if (before >= t->rsize) {
				break;                  /* (as much as was asked for has gone) */
			}
			n = MIN(n, t->rsize - before);  /* (as much as was asked for, and no more than the file has) */
		}
		n = MIN(n, t->blksize);
		tftp_word(packet, TFTP_DATA);
		tftp_word(packet + 2, block);
		if (n != 0) {
			memcpy(packet + TFTP_HEADER, t->file.data + offset, (size_t)n);
		}
		if (darwin_qrtr_send(t->port, t->node, t->peer, packet, TFTP_HEADER + (size_t)n) != 0) {
			break;
		}
		t->sent = block;
		if (n < t->blksize) {
			t->last = block;                /* the last block: shorter, or empty after a file of whole blocks */
			break;
		}
	}
	kfree_data(packet, room);
}

/* One option of an OACK: its name and its value, each ended by a zero. */
static size_t
tftp_option(uint8_t *packet, size_t size, size_t at, const char *name, uint64_t value)
{
	at += (size_t)scnprintf((char *)packet + at, size - at, "%s", name) + 1;
	at += (size_t)scnprintf((char *)packet + at, size - at, "%llu", value) + 1;
	return at;
}

/* OACK: the options as they were taken, as tqftpserv answers them. */
static void
tftp_accept(const struct tftp_transfer *t, const struct tftp_request *r)
{
	uint8_t packet[160];
	size_t at = 2;

	tftp_word(packet, TFTP_OACK);
	at = tftp_option(packet, sizeof(packet), at, "blksize", t->blksize);
	at = tftp_option(packet, sizeof(packet), at, "timeoutms", 1000);
	if (r->tsize && !t->writing) {
		at = tftp_option(packet, sizeof(packet), at, "tsize", t->file.size);
	}
	at = tftp_option(packet, sizeof(packet), at, "wsize", t->wsize);
	if (r->rsize != 0) {
		at = tftp_option(packet, sizeof(packet), at, "rsize", r->rsize);
	}
	if (r->seek != 0) {
		at = tftp_option(packet, sizeof(packet), at, "seek", r->seek);
	}
	darwin_qrtr_send(t->port, t->node, t->peer, packet, at);
}

/* ---- transfers --------------------------------------------------------------------------------------------- */

/*
 * A transfer ended, by the link's thread (its last block, an error, a slot taken back) or by the run's end (darwin_tqftp_stop()),
 * once: whichever marks it done first ends it, under tftp_lock. Its port is closed before its memory goes: from outside the link's
 * thread darwin_qrtr_close() waits for a callback that is running, and that callback may still be sending from the file or taking a
 * block into what has been written.
 */
static void
tftp_transfer_end(struct tftp_transfer *t)
{
	lck_mtx_lock(&tftp_lock);
	if (t->done) {
		lck_mtx_unlock(&tftp_lock);
		return;
	}
	t->done = true;
	lck_mtx_unlock(&tftp_lock);
	if (t->port != NULL) {
		darwin_qrtr_close(t->port);
	}
	darwin_firmware_release(&t->file);
	if (t->written != NULL) {
		kfree_data(t->written, TFTP_WRITE_MAX);
	}
	t->port = NULL;                         /* (last of all: it is what says that the slot is free) */
}

static void tftp_transfer_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length);

/* A slot for a request, with a port of its own: a free one, or one whose modem has not spoken for long. NULL: refused, and said so. */
static struct tftp_transfer *
tftp_transfer_begin(const struct tftp_request *r)
{
	struct tftp_transfer *t = NULL;

	for (unsigned i = 0; i < countof(tftp_transfers) && t == NULL; i++) {
		if (tftp_transfers[i].port == NULL) {
			t = &tftp_transfers[i];
		}
	}
	for (unsigned i = 0; i < countof(tftp_transfers) && t == NULL; i++) {
		if (now_us() - tftp_transfers[i].active_us > TFTP_IDLE_US) {
			char given_up[sizeof(tftp_transfers[i].name)];

			t = &tftp_transfers[i];
			darwin_mpss_say("mpss: tftp: \"%s\" given up after %u s without a word from the modem\n",
			    darwin_printable(given_up, sizeof(given_up), t->name, sizeof(t->name)), (unsigned)(TFTP_IDLE_US / 1000000));
			tftp_transfer_end(t);
		}
	}
	if (t == NULL) {
		tftp_refuse(r, TFTP_ENOENT, "busy");
		return NULL;
	}
	bzero(t, sizeof(*t));
	t->port = darwin_qrtr_open(&tftp_router->ops, tftp_transfer_receive, NULL, t);
	if (t->port == NULL) {
		tftp_refuse(r, TFTP_ENOENT, "no port");
		return NULL;
	}
	t->node = r->node;
	t->peer = r->port;
	t->active_us = now_us();
	t->writing = r->writing;
	t->blksize = r->blksize;
	t->wsize = r->wsize;
	strlcpy(t->name, r->name, sizeof(t->name));
	return t;
}

/* ---- what the modem writes --------------------------------------------------------------------------------- */

/* Where the file of that name is kept, or else a free place; -1: neither. */
static int
tftp_kept(const char *name, bool or_free)
{
	int place = -1;

	for (unsigned f = 0; f < countof(tftp_files); f++) {
		if (tftp_files[f].data == NULL) {
			place = or_free && place < 0 ? (int)f : place;
		} else if (strcmp(tftp_files[f].name, name) == 0) {
			return (int)f;
		}
	}
	return place;
}

/* A file come whole: kept under its name for the run, in place of the one before it. False: there is no room. */
static bool
tftp_keep(const struct tftp_transfer *t)
{
	const int f = tftp_kept(t->name, true);
	uint8_t *data;

	if (f < 0 || (data = kalloc_data(t->written_size ? t->written_size : 1, Z_WAITOK)) == NULL) {
		return false;
	}
	memcpy(data, t->written, t->written_size);
	if (tftp_files[f].data != NULL) {
		kfree_data(tftp_files[f].data, tftp_files[f].size ? tftp_files[f].size : 1);
	}
	tftp_files[f].data = data;
	tftp_files[f].size = t->written_size;
	strlcpy(tftp_files[f].name, t->name, sizeof(tftp_files[f].name));
	return true;
}

/* One block of it. */
static void
tftp_take_block(struct tftp_transfer *t, uint16_t block, const uint8_t *data, uint32_t n)
{
	char shown[sizeof(t->name)];
	bool kept;

	if (block != (uint16_t)t->expected) {
		tftp_error(t->port, t->node, t->peer, TFTP_EBADOP, "block out of sequence");
		tftp_transfer_end(t);
		return;
	}
	if (n > TFTP_WRITE_MAX - t->written_size) {
		tftp_error(t->port, t->node, t->peer, TFTP_ENOSPACE, "too much");
		tftp_transfer_end(t);
		return;
	}
	memcpy(t->written + t->written_size, data, n);
	t->written_size += n;
	t->active_us = now_us();
	if (t->expected % t->wsize == 0 || n < t->blksize) {
		tftp_acknowledge(t, block);
	}
	t->expected++;
	if (n >= t->blksize) {
		return;
	}
	kept = tftp_keep(t);
	darwin_mpss_say("mpss: tftp: the modem has written \"%s\": %u bytes, kept%s\n",
	    darwin_printable(shown, sizeof(shown), t->name, sizeof(t->name)), t->written_size, kept ? "" : " NOWHERE (no room)");
	tftp_counts.served++;
	tftp_transfer_end(t);
}

static void
tftp_write(const struct tftp_request *r)
{
	struct tftp_transfer *t;

	if (strncmp(r->name, "/readwrite/", 11) != 0) {
		/* (a write anywhere else would stand, for the rest of the run, in front of the firmware of that name) */
		tftp_refuse(r, TFTP_EACCESS, "read-only");
		return;
	}
	t = tftp_transfer_begin(r);
	if (t == NULL) {
		return;
	}
	t->expected = 1;
	t->written = kalloc_data(TFTP_WRITE_MAX, Z_WAITOK);
	if (t->written == NULL) {
		tftp_refuse(r, TFTP_ENOSPACE, "no memory");
		tftp_transfer_end(t);
		return;
	}
	darwin_mpss_say("mpss: tftp: the modem writes \"%s\": blocks of %u, window %u; taken into memory\n", r->shown, t->blksize, t->wsize);
	if (r->options) {
		tftp_accept(t, r);
	} else {
		tftp_acknowledge(t, 0);
	}
}

/* ---- what the modem reads ---------------------------------------------------------------------------------- */

/* The file of /fw/image that a path of the modem's names; NULL: not one that is served here. */
static const char *
tftp_file_of(const char *path)
{
	static const char *const prefixes[] = { "/readonly/firmware/image/", "/readonly/vendor/firmware_mnt/image/",
		"/readonly/vendor/firmware/", "/readonly/firmware/" };

	for (unsigned i = 0; i < countof(prefixes); i++) {
		size_t n = strlen(prefixes[i]);

		if (strncmp(path, prefixes[i], n) == 0 && strnstr(path + n, "..", strlen(path + n)) == NULL) {
			return path + n;
		}
	}
	return NULL;
}

/*
 * What a read gets, in memory that is the transfer's own: what the modem wrote earlier under that name, else the firmware partition's
 * file. Of what it wrote, a copy: a write of the same name finishing meanwhile frees the kept one. False: refused, and said so.
 */
static bool
tftp_find(const struct tftp_request *r, struct darwin_firmware *found)
{
	const int kept = strncmp(r->name, "/readwrite/", 11) == 0 ? tftp_kept(r->name, false) : -1;
	const char *file;
	char path[160];

	*found = (struct darwin_firmware){ 0 };
	if (kept >= 0) {
		uint8_t *copy;

		if (tftp_files[kept].size == 0) {
			return true;                    /* (an empty file: nothing to give back) */
		}
		copy = kalloc_data(tftp_files[kept].size, Z_WAITOK);
		if (copy == NULL) {
			tftp_refuse(r, TFTP_ENOENT, "no memory");
			return false;
		}
		memcpy(copy, tftp_files[kept].data, tftp_files[kept].size);
		*found = (struct darwin_firmware){ .data = copy, .size = tftp_files[kept].size, .ours = true };
		return true;
	}
	file = tftp_file_of(r->name);
	if (file != NULL) {
		snprintf(path, sizeof(path), "image/%s", file);
	}
	if (file == NULL || !darwin_firmware_read(found, "fw", path, TFTP_READ_MAX)) {
		tftp_refuse(r, TFTP_ENOENT, file == NULL ? "not a path served here" : "file not found");
		return false;
	}
	return true;
}

static void
tftp_read(const struct tftp_request *r)
{
	struct tftp_transfer *t;
	struct darwin_firmware file;

	if (!tftp_find(r, &file)) {
		return;
	}
	t = tftp_transfer_begin(r);
	if (t == NULL) {
		darwin_firmware_release(&file);
		return;
	}
	t->file = file;
	t->rsize = r->rsize;
	t->seek = r->seek;
	if (tftp_counts.requests <= TFTP_TOLD) {
		darwin_mpss_say("mpss: tftp: the modem reads \"%s\": %llu bytes; blocks of %u, window %u, %u asked for, from %u%s\n", r->shown,
		    file.size, t->blksize, t->wsize, t->rsize, t->seek, r->options ? "" : " (no options)");
	}
	if (r->options) {
		tftp_accept(t, r);
	} else {
		tftp_send_window(t, 0);
	}
}

/*
 * The block an acknowledgement means: its number has 16 bits, and a file of more blocks than that goes on counting from 0. Of the
 * blocks with that number it is the last one that was sent.
 */
static uint32_t
tftp_block_meant(const struct tftp_transfer *t, uint16_t number)
{
	const uint32_t back = (uint16_t)(t->sent - number);

	return back <= t->sent ? t->sent - back : number;
}

/* What the modem says to a transfer's port: a block, an acknowledgement, or an error that ends it. From the link's thread. */
static void
tftp_transfer_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	struct tftp_transfer *t = context;
	const uint8_t *m = data;
	uint16_t opcode, number;
	uint32_t block;

	if (t->done || node != t->node || port != t->peer || length < TFTP_HEADER) {
		return;
	}
	opcode = (uint16_t)(m[0] << 8 | m[1]);
	number = (uint16_t)(m[2] << 8 | m[3]);
	if (opcode == TFTP_DATA && t->writing) {
		tftp_take_block(t, number, m + TFTP_HEADER, (uint32_t)(length - TFTP_HEADER));
		return;
	}
	if (opcode == TFTP_ERROR) {
		if (number != TFTP_END_OF_TRANSFER) {
			char shown[sizeof(t->name)], text[64];

			darwin_mpss_say("mpss: tftp: %s: the modem ends the transfer with error %u \"%s\"\n",
			    darwin_printable(shown, sizeof(shown), t->name, sizeof(t->name)), number,
			    darwin_printable(text, sizeof(text), m + TFTP_HEADER, length - TFTP_HEADER));
		}
		tftp_transfer_end(t);
		return;
	}
	if (opcode != TFTP_ACK) {
		tftp_error(t->port, node, port, TFTP_EBADOP, t->writing ? "expected DATA" : "expected ACK");
		tftp_transfer_end(t);
		return;
	}
	t->active_us = now_us();
	if (t->writing) {
		return;                                 /* (our OACK acknowledged: its blocks come next) */
	}
	block = tftp_block_meant(t, number);
	/*
	 * Over when the block acknowledged was the short one that ends a read (TFTP: a file of whole blocks ends with an empty one, so
	 * the modem does not wait for more), or as much as it asked for has gone.
	 */
	if ((t->last != 0 && block >= t->last) || (t->rsize != 0 && (uint64_t)block * t->blksize >= t->rsize)) {
		tftp_counts.served++;
		tftp_transfer_end(t);
		return;
	}
	tftp_send_window(t, block);
}

/* ---- requests ---------------------------------------------------------------------------------------------- */

/* The text that begins at *at, ended by a zero before `end', and *at put behind it; NULL: it does not end there. */
static const char *
tftp_text(const uint8_t **at, const uint8_t *end)
{
	const uint8_t *text = *at;

	for (const uint8_t *p = text; p < end; p++) {
		if (*p == 0) {
			*at = p + 1;
			return (const char *)text;
		}
	}
	return NULL;
}

static uint32_t
tftp_between(uint32_t value, uint32_t least, uint32_t most)
{
	return value < least ? least : value > most ? most : value;
}

/* What a request's datagram says, the two bytes of what it is aside: a name, a mode, and options, each a name and a value. */
static bool
tftp_parse(struct tftp_request *r, const uint8_t *at, const uint8_t *end)
{
	const char *option, *value;

	r->name = tftp_text(&at, end);
	if (r->name == NULL || tftp_text(&at, end) == NULL) {
		return false;
	}
	darwin_printable(r->shown, sizeof(r->shown), r->name, strlen(r->name));
	r->blksize = 512;
	r->wsize = 1;
	while ((option = tftp_text(&at, end)) != NULL && (value = tftp_text(&at, end)) != NULL) {
		const uint32_t number = (uint32_t)strtoul(value, NULL, 10);

		r->options = true;
		if (strcmp(option, "blksize") == 0) {
			r->blksize = number;
		} else if (strcmp(option, "wsize") == 0) {
			r->wsize = number;
		} else if (strcmp(option, "rsize") == 0) {
			r->rsize = number;
		} else if (strcmp(option, "seek") == 0) {
			r->seek = number;
		} else if (strcmp(option, "tsize") == 0) {
			r->tsize = true;
		}
	}
	r->blksize = tftp_between(r->blksize, TFTP_MIN_BLOCK, TFTP_MAX_BLOCK);
	r->wsize = tftp_between(r->wsize, 1, TFTP_MAX_WINDOW);
	return true;
}

/* A request to the service's port: a transfer begun on a port of its own, or refused. From the link's thread. */
static void
tftp_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	struct tftp_request r = { .node = node, .port = port };
	const uint8_t *m = data;
	uint32_t opcode;

	if (length < 4) {
		return;
	}
	tftp_counts.requests++;
	opcode = (uint32_t)(m[0] << 8 | m[1]);
	if (opcode != TFTP_RRQ && opcode != TFTP_WRQ) {
		darwin_mpss_say("mpss: tftp: the modem's request %u: not a read nor a write, refused\n", opcode);
		tftp_error(tftp_port, node, port, TFTP_EBADOP, "not a read nor a write");
		tftp_counts.refused++;
		return;
	}
	r.writing = opcode == TFTP_WRQ;
	if (!tftp_parse(&r, m + 2, m + length)) {
		return;
	}
	if (strlen(r.name) >= sizeof(tftp_transfers[0].name)) {
		/* (kept cut, it would be another name's: a shorter one that is its beginning) */
		tftp_refuse(&r, TFTP_ENOENT, "name too long");
	} else if (r.writing) {
		tftp_write(&r);
	} else {
		tftp_read(&r);
	}
}

/* ---- the service ------------------------------------------------------------------------------------------- */

bool
darwin_tqftp_start(struct darwin_qrtr_router *router)
{
	tftp_router = router;
	if (tftp_port == NULL) {
		tftp_port = darwin_qrtr_open(&router->ops, tftp_receive, NULL, NULL);
	}
	if (tftp_port == NULL) {
		return false;
	}
	darwin_qrtr_offer(tftp_port, TQFTP_SERVICE, TQFTP_INSTANCE);
	return true;
}

void
darwin_tqftp_stop(void)
{
	if (tftp_port != NULL) {
		darwin_qrtr_close(tftp_port);           /* (first: no transfer begins after this) */
		tftp_port = NULL;
	}
	for (unsigned i = 0; i < countof(tftp_transfers); i++) {
		if (tftp_transfers[i].port != NULL) {
			tftp_transfer_end(&tftp_transfers[i]);
		}
	}
}

struct darwin_tqftp_counts
darwin_tqftp_counts(void)
{
	return tftp_counts;
}
