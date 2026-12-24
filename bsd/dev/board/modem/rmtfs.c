/*
 * The modem's file systems: RMTFS, a service of ours on QRTR.
 *
 * The modem keeps its own files -- its settings, its calibration, what it has learnt of the networks -- on four partitions of the
 * phone's storage, which it cannot reach itself: the application processor reads and writes them for it, through QMI service 14,
 * "RMTFS" (Linux: github.com/linux-msm/rmtfs, which this follows). Until that service is there the modem offers nothing beyond SSCTL
 * and its service registry (service 43 and 66: what the first run saw), and waits. The modem opens a file by path (/boot/modem_fs1 and
 * so on), asks for a buffer (2.5 MB of memory both can reach: dt qcom,rmtfs_sharedmem@0; TrustZone is asked to let the modem into it,
 * as Linux's rmtfs_mem and Android's sharedmem do, and out again when it is shut down), and then reads and writes sectors of 512 bytes
 * through that buffer.
 *
 * Here the four partitions are read whole into memory of ours when the steps begin (the phone's storage through the loader,
 * bsd/dev/board/storage/ufs.c: ufs=2, which the ordinary run has), the modem is served out of that, and what it writes goes into that memory
 * and no
 * further: the storage is not written. The modem is content with that for a run; what it would have saved is lost when the run ends, as
 * the next run reads the partitions afresh.
 *
 *   modem_buffer=A           the buffer for its files at another address than the board file's
 *   modem_share_test=1       a word written into it and read back once the modem has it
 *   modem_no_nav=1           the buffer given to the modem alone, without its navigation side
 *   modem_rmtfs_delay=S      its first request for a file waits S seconds before it is served
 *   modem_rmtfs_rw_off=1     every read and write of a file refused
 *   modem_rmtfs_rw_fake=1    every read and write of a file done, and refused all the same
 */
#include <sys/param.h>
#include <sys/errno.h>
#include <kern/kalloc.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include "board.h"
#include "cache.h"
#include "kernel.h"
#include "mpss.h"
#include "option.h"
#include "qmi_message.h"
#include <sys/board/storage.h>
#include "scm.h"
#include "text.h"
#include "time.h"

#define RMTFS_SERVICE           14
#define RMTFS_INSTANCE          1               /* version 1, instance 0 */
#define RMTFS_SECTOR            512u
#define RMTFS_BUFFER_SIZE       0x280000u       /* dt: reg of qcom,rmtfs_sharedmem@0 */

#define RMTFS_OPEN              1
#define RMTFS_CLOSE             2
#define RMTFS_RW_IOVEC          3
#define RMTFS_ALLOC_BUFF        4
#define RMTFS_GET_DEV_ERROR     5

#define RMTFS_TLV_ANSWER        0x10            /* what an answer says beside its result */
#define RMTFS_PIECE             12              /* a piece of a transfer: sector, address, how many sectors; four bytes each */
#define RMTFS_TOLD              12              /* reads and writes said in both logs; after them only what goes wrong is */

/* TrustZone's call that gives memory from some of the phone's processors to others (Linux's qcom_scm_assign_mem()) */
#define SCM_MP_ASSIGN           SCM_CALL(0xc, 0x16)
#define SCM_ASSIGN_ARGUMENTS    0x1117          /* seven: a buffer, a value, a buffer, a value, a buffer, two values */
#define VMID_HLOS               3               /* this one */
#define VMID_MSS_MSA            15              /* the modem */
#define VMID_NAV                0x2b            /* the modem's navigation side; dt: qcom,vm-nav-path of qcom,rmtfs_sharedmem@0 */
#define VM_PERM_RW              6

static struct {
	const char *path, *partition;
	uint8_t *data;                          /* NULL: not read */
	uint64_t size;
	bool open;
} rmtfs_files[4] = {
	{ "/boot/modem_fs1", "modemst1" }, { "/boot/modem_fs2", "modemst2" }, { "/boot/modem_fsc", "fsc" },
	{ "/boot/modem_fsg", "fsg" },
};
static struct darwin_qrtr_port *rmtfs_port;
static volatile uint8_t *rmtfs_window;          /* the buffer, as this kernel sees it; NULL: none yet */
static uint64_t rmtfs_buffer;                   /* ... and where it is in memory */
static bool rmtfs_shared;                       /* the modem has been let into it */
static struct darwin_rmtfs_counts rmtfs_counts;

/* ---- the partitions ---------------------------------------------------------------------------------------------- */

/* One of them, whole. False: not read, and said so. */
static bool
rmtfs_load_file(unsigned f)
{
	const char *const partition = rmtfs_files[f].partition;
	uint64_t size = 0;
	int error = darwin_ufs_read_partition(partition, 0, NULL, 0, &size);

	if (error != 0 || size == 0 || size > (64u << 20)) {
		darwin_mpss_say("mpss: rmtfs: the partition %s: %s (%d)\n", partition, error == ENXIO ?
		    "no storage to read it from (the loader was not asked for ufs=2)" : "not read", error);
		return false;
	}
	if (rmtfs_files[f].data == NULL || rmtfs_files[f].size != size) {
		if (rmtfs_files[f].data != NULL) {
			kfree_data(rmtfs_files[f].data, rmtfs_files[f].size);
		}
		rmtfs_files[f].data = kalloc_data(size, Z_WAITOK | Z_ZERO);
		rmtfs_files[f].size = rmtfs_files[f].data == NULL ? 0 : size;
	}
	if (rmtfs_files[f].data == NULL) {
		darwin_mpss_say("mpss: rmtfs: no memory for %s (%llu bytes)\n", partition, size);
		return false;
	}
	error = darwin_ufs_read_partition(partition, 0, rmtfs_files[f].data, size, NULL);
	if (error != 0) {
		/* (a file half read is none: the modem would take it for a damaged one, and make a new one) */
		darwin_mpss_say("mpss: rmtfs: the partition %s: read error %d\n", partition, error);
		kfree_data(rmtfs_files[f].data, size);
		rmtfs_files[f].data = NULL;
		rmtfs_files[f].size = 0;
		return false;
	}
	darwin_mpss_say("mpss: rmtfs: the partition %s (%s): %llu bytes read into memory of ours\n", partition, rmtfs_files[f].path, size);
	return true;
}

unsigned
darwin_rmtfs_load(void)
{
	unsigned loaded = 0;

	for (unsigned f = 0; f < countof(rmtfs_files); f++) {
		loaded += rmtfs_load_file(f);
	}
	return loaded;
}

/* ---- the buffer ---------------------------------------------------------------------------------------------------- */

/*
 * The buffer, once. The modem's requests carry addresses of 32 bits, so it has to be below 4 GB, and the kernel's free memory there is
 * not to be had in one piece of 2.5 MB; so it is the first 2.5 MB of the memory reserved for the compute DSP (the board file's
 * modem { } buffer: cdsp@9c700000, 30 MB, no-map: nothing of ours uses it, and the CDSP is never started here), through an uncached
 * window, as the modem reads it.
 */
static bool
rmtfs_buffer_make(void)
{
	if (rmtfs_window != NULL) {
		return true;
	}
	rmtfs_buffer = darwin_board()->modem.buffer;
	PE_parse_boot_argn("modem_buffer", &rmtfs_buffer, sizeof(rmtfs_buffer));
	rmtfs_window = (volatile uint8_t *)ml_io_map_unmappable((vm_offset_t)rmtfs_buffer, RMTFS_BUFFER_SIZE, VM_WIMG_WCOMB);
	if (rmtfs_window == NULL) {
		darwin_mpss_say("mpss: rmtfs: the modem's buffer at %#llx cannot be mapped\n", rmtfs_buffer);
		return false;
	}
	for (uint32_t i = 0; i < RMTFS_BUFFER_SIZE; i += 8) {
		*(volatile uint64_t *)(rmtfs_window + i) = 0;
	}
	darwin_barrier();
	darwin_mpss_say("mpss: rmtfs: the modem's buffer: %u bytes at %#llx (the compute DSP's memory, unused here)\n", RMTFS_BUFFER_SIZE,
	    rmtfs_buffer);
	return true;
}

/* What TrustZone is asked with, each part of it on the alignment the call wants. */
struct rmtfs_assignment {
	uint64_t address, size;                         /* +0: the memory */
	uint64_t pad0[6];
	uint32_t sources[3];                            /* +64: who has it */
	uint32_t pad1[13];
	struct {                                        /* +128: who is to have it */
		uint32_t vmid, permission;
		uint64_t context;
		uint32_t context_size, unused;
	} destinations[3];
	uint8_t pad2[40];
	uint64_t more[7];                               /* +240: the arguments beyond the registers */
};
_Static_assert(__builtin_offsetof(struct rmtfs_assignment, sources) == 64, "the sources");
_Static_assert(__builtin_offsetof(struct rmtfs_assignment, destinations) == 128, "the destinations");
_Static_assert(__builtin_offsetof(struct rmtfs_assignment, more) == 240, "the arguments");

bool
darwin_rmtfs_share(bool in)
{
	static const uint32_t owners[] = { VMID_HLOS, VMID_MSS_MSA, VMID_NAV };
	const unsigned all = darwin_boot_option("modem_no_nav") ? 2 : 3, before = in ? 1 : all, after = in ? all : 1;
	struct rmtfs_assignment *page;
	vm_offset_t memory = 0;
	uint64_t answer = ~0ull, pa;
	int32_t result;

	if (in && !rmtfs_buffer_make()) {
		return false;
	}
	if (rmtfs_window == NULL || rmtfs_shared == in) {
		return rmtfs_window != NULL;
	}
	if (kmem_alloc(kernel_map, &memory, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	page = (struct rmtfs_assignment *)memory;
	page->address = rmtfs_buffer;
	page->size = RMTFS_BUFFER_SIZE;
	for (unsigned i = 0; i < before; i++) {
		page->sources[i] = owners[i];
	}
	for (unsigned i = 0; i < after; i++) {
		page->destinations[i].vmid = owners[i];
		page->destinations[i].permission = VM_PERM_RW;
	}
	pa = kvtophys(memory);
	page->more[0] = before * sizeof(page->sources[0]);              /* argument 3: the size of the sources */
	page->more[1] = pa + __builtin_offsetof(struct rmtfs_assignment, destinations);         /* 4: the destinations */
	page->more[2] = after * sizeof(page->destinations[0]);          /* 5: their size; 6, the last, is spare */
	darwin_cache_flush(memory, memory + PAGE_SIZE);
	darwin_barrier();
	result = darwin_mpss_trustzone(in ? "to let the modem into our buffer for its files, both reading and writing" :
	    "to take the buffer back from the modem", SCM_MP_ASSIGN, SCM_ASSIGN_ARGUMENTS, pa, 16,
	    pa + __builtin_offsetof(struct rmtfs_assignment, sources), pa + __builtin_offsetof(struct rmtfs_assignment, more), &answer);
	kmem_free(kernel_map, memory, PAGE_SIZE);
	if (result != 0 || answer != 0) {
		darwin_mpss_say("mpss: rmtfs: TRUSTZONE DOES NOT %s: the call returns %d, its answer is %#llx\n", in ? "SHARE THE BUFFER" :
		    "TAKE THE BUFFER BACK", result, answer);
		return false;
	}
	rmtfs_shared = in;
	darwin_mpss_say("mpss: rmtfs: %s\n", in ? "THE MODEM MAY USE THE BUFFER" : "the buffer is ours alone again");
	if (in && darwin_boot_option("modem_share_test")) {
		volatile uint32_t *const word = (volatile uint32_t *)(rmtfs_window + 0x200);

		/* (an experiment: is the buffer still ours to write, now that it is shared? said aloud before and after) */
		darwin_mpss_tell("mpss: rmtfs: about to write a word into the shared buffer at %#llx, and read it back\n", rmtfs_buffer + 0x200);
		*word = 0x52545346;
		darwin_barrier();
		darwin_mpss_tell("mpss: rmtfs: the shared buffer takes our write: it reads %#x\n", *word);
	}
	return true;
}

/* Between a file's memory and the window, by eight bytes where both lie on them: the window is not cached. */
static void
rmtfs_copy(volatile uint8_t *to, const volatile uint8_t *from, uint64_t bytes)
{
	uint64_t i = 0;

	if ((((uintptr_t)to | (uintptr_t)from) & 7) == 0) {
		for (; i + 8 <= bytes; i += 8) {
			*(volatile uint64_t *)(to + i) = *(const volatile uint64_t *)(from + i);
		}
	}
	for (; i < bytes; i++) {
		to[i] = from[i];
	}
}

/* ---- requests ------------------------------------------------------------------------------------------------------- */

/* A request with its answer, which each of the functions below adds to; what they return is the error (QMI_ERR_NONE: served). */
struct rmtfs_request {
	struct qmi_message m;
	struct qmi_writer answer;
};

/* The file that a caller's id names (the number plus one that RMTFS_OPEN gave it), or as many as there are. */
static unsigned
rmtfs_file_of(const struct qmi_message *m)
{
	uint32_t caller;

	return qmi_message_u32(m, 1, &caller) && caller >= 1 && caller <= countof(rmtfs_files) ? caller - 1 : countof(rmtfs_files);
}

static uint16_t
rmtfs_open(struct rmtfs_request *r)
{
	uint16_t size = 0;
	/* (the path: the TLV's value is the string itself, with no length in front -- the modem sends it so) */
	const uint8_t *path = qmi_message_tlv(&r->m, 1, &size);
	char shown[65];

	for (unsigned f = 0; path != NULL && f < countof(rmtfs_files); f++) {
		if (rmtfs_files[f].data != NULL && size == strlen(rmtfs_files[f].path) && memcmp(path, rmtfs_files[f].path, size) == 0) {
			rmtfs_files[f].open = true;
			darwin_mpss_say("mpss: rmtfs: the modem opens %s (%s, %llu bytes): caller %u\n", rmtfs_files[f].path,
			    rmtfs_files[f].partition, rmtfs_files[f].size, f + 1);
			qmi_write_tlv(&r->answer, RMTFS_TLV_ANSWER, f + 1, 4);
			return QMI_ERR_NONE;
		}
	}
	darwin_mpss_say("mpss: rmtfs: the modem opens \"%s\": NOT HERE\n", darwin_printable(shown, sizeof(shown), path != NULL ?
	    (const void *)path : "", path != NULL ? size : 0));
	return QMI_ERR_INTERNAL;
}

static uint16_t
rmtfs_close(struct rmtfs_request *r)
{
	const unsigned f = rmtfs_file_of(&r->m);

	if (f < countof(rmtfs_files)) {
		rmtfs_files[f].open = false;
		darwin_mpss_say("mpss: rmtfs: the modem closes %s\n", rmtfs_files[f].path);
	}
	return QMI_ERR_NONE;
}

static uint16_t
rmtfs_give_buffer(struct rmtfs_request *r)
{
	uint32_t wanted = 0;

	if (!qmi_message_u32(&r->m, 2, &wanted) || wanted > RMTFS_BUFFER_SIZE || !rmtfs_shared) {
		darwin_mpss_say("mpss: rmtfs: the modem asks for a buffer of %u bytes: NOT GIVEN (ours is %u, %s)\n", wanted, RMTFS_BUFFER_SIZE,
		    rmtfs_shared ? "shared" : "NOT SHARED");
		return QMI_ERR_INTERNAL;
	}
	darwin_mpss_tell("mpss: rmtfs: the modem asks for a buffer of %u bytes: given ours at %#llx\n", wanted, rmtfs_buffer);
	qmi_write_tlv(&r->answer, RMTFS_TLV_ANSWER, rmtfs_buffer, 8);
	return QMI_ERR_NONE;
}

/* (an experiment: the first request waited on, said aloud before and after, for the log to catch what follows) */
static void
rmtfs_wait_once(const char *what, const char *partition, const uint8_t *pieces, unsigned count)
{
	static bool first = true;
	uint32_t seconds = 0;

	/* (what is said of it is its first piece's: a request of no pieces has none, and its bytes are past the TLV) */
	if (first && count != 0 && PE_parse_boot_argn("modem_rmtfs_delay", &seconds, sizeof(seconds)) && seconds != 0) {
		darwin_mpss_tell("mpss: rmtfs: the modem's first request (%s %u pieces of %s, from sector %u, %u sectors, to %#x): waiting %u s "
		    "before it is served\n", what, count, partition, (uint32_t)qmi_number(pieces, 4), (uint32_t)qmi_number(pieces + 8, 4),
		    (uint32_t)qmi_number(pieces + 4, 4), seconds);
		for (uint32_t ms = 0; ms < seconds * 1000; ms++) {
			sleep_ms(1);
		}
		darwin_mpss_tell("mpss: rmtfs: serving it now\n");
	}
	first = false;
}

/* One piece: so many sectors of the file, at an address in the buffer. False: outside of one of them. */
static bool
rmtfs_piece(unsigned f, bool write, const uint8_t *piece)
{
	const uint64_t sector = qmi_number(piece, 4), physical = qmi_number(piece + 4, 4), sectors = qmi_number(piece + 8, 4);
	const uint64_t bytes = sectors * RMTFS_SECTOR, offset = sector * RMTFS_SECTOR, at = physical - rmtfs_buffer;

	if (physical < rmtfs_buffer || at + bytes > RMTFS_BUFFER_SIZE || offset + bytes > rmtfs_files[f].size) {
		darwin_mpss_say("mpss: rmtfs: %s %llu sectors from %llu of %s at %#llx: OUTSIDE THE FILE OR THE BUFFER\n", write ? "write" :
		    "read", sectors, sector, rmtfs_files[f].partition, physical);
		return false;
	}
	if (write) {
		rmtfs_copy(rmtfs_files[f].data + offset, rmtfs_window + at, bytes);
		rmtfs_counts.sectors_written += (uint32_t)sectors;
	} else {
		rmtfs_copy(rmtfs_window + at, rmtfs_files[f].data + offset, bytes);
		rmtfs_counts.sectors_read += (uint32_t)sectors;
	}
	return true;
}

static uint16_t
rmtfs_transfer(struct rmtfs_request *r)
{
	const unsigned f = rmtfs_file_of(&r->m);
	uint16_t size = 0;
	const uint8_t *pieces = qmi_message_tlv(&r->m, 3, &size);
	uint64_t direction;
	const char *what;
	unsigned count;
	bool write;

	if (f == countof(rmtfs_files) || !rmtfs_files[f].open || !qmi_message_number(&r->m, 2, 1, &direction) || pieces == NULL ||
	    size < 1 || size != 1 + RMTFS_PIECE * pieces[0] || rmtfs_window == NULL) {
		return QMI_ERR_MALFORMED;
	}
	write = direction != 0;
	what = write ? "writes" : "reads";
	count = *pieces++;
	rmtfs_wait_once(write ? "write" : "read", rmtfs_files[f].partition, pieces, count);
	if (darwin_boot_option("modem_rmtfs_rw_off")) {
		/* (an experiment: the modem is told no, and the buffer is not touched from here) */
		darwin_mpss_say("mpss: rmtfs: the modem %s %u pieces of %s: REFUSED (modem_rmtfs_rw_off)\n", what, count,
		    rmtfs_files[f].partition);
		return QMI_ERR_INTERNAL;
	}
	for (unsigned i = 0; i < count; i++) {
		if (!rmtfs_piece(f, write, pieces + RMTFS_PIECE * i)) {
			return QMI_ERR_MALFORMED;
		}
	}
	darwin_barrier();
	if (darwin_boot_option("modem_rmtfs_rw_fake")) {
		/* (an experiment: the buffer is filled as asked, but the modem is told no: does the filling alone end the run?) */
		darwin_mpss_tell("mpss: rmtfs: the modem %s %u pieces of %s: done, and it is told NO (modem_rmtfs_rw_fake)\n", what, count,
		    rmtfs_files[f].partition);
		return QMI_ERR_INTERNAL;
	}
	rmtfs_counts.reads += !write;
	rmtfs_counts.writes += write;
	if (rmtfs_counts.reads + rmtfs_counts.writes <= RMTFS_TOLD) {
		darwin_mpss_tell("mpss: rmtfs: the modem %s %u pieces of %s%s: served\n", what, count, rmtfs_files[f].partition,
		    write ? " (kept in memory, not on the storage)" : "");
	}
	return QMI_ERR_NONE;
}

/* The modem's request for its files, answered. From the link's thread. */
static void
rmtfs_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	struct rmtfs_request r;
	uint8_t packet[64];
	uint16_t error;
	int problem;

	if (!qmi_message_read(&r.m, data, length) || r.m.kind != QMI_REQUEST) {
		return;
	}
	rmtfs_counts.requests++;
	qmi_write_begin(&r.answer, packet, sizeof(packet), QMI_RESPONSE, r.m.transaction, r.m.id);
	qmi_write_result(&r.answer, QMI_RESULT_SUCCESS, QMI_ERR_NONE);          /* (written over below if it is not one) */
	switch (r.m.id) {
	case RMTFS_OPEN:
		error = rmtfs_open(&r);
		break;
	case RMTFS_CLOSE:
		error = rmtfs_close(&r);
		break;
	case RMTFS_ALLOC_BUFF:
		error = rmtfs_give_buffer(&r);
		break;
	case RMTFS_RW_IOVEC:
		error = rmtfs_transfer(&r);
		break;
	case RMTFS_GET_DEV_ERROR:
		qmi_write_tlv(&r.answer, RMTFS_TLV_ANSWER, 0, 1);       /* the device's error status: none */
		error = QMI_ERR_NONE;
		break;
	default:
		darwin_mpss_say("mpss: rmtfs: a request this does not know (%#x, %zu bytes)\n", r.m.id, length);
		error = QMI_ERR_MALFORMED;
		break;
	}
	if (error != QMI_ERR_NONE) {
		rmtfs_counts.refused++;
		qmi_write_begin(&r.answer, packet, sizeof(packet), QMI_RESPONSE, r.m.transaction, r.m.id);
		qmi_write_result(&r.answer, QMI_RESULT_FAILURE, error);
	}
	problem = rmtfs_port == NULL ? 0 : darwin_qrtr_send(rmtfs_port, node, port, packet, qmi_write_end(&r.answer));
	if (problem != 0) {
		darwin_mpss_say("mpss: rmtfs: the answer to %#x is NOT SENT (%d)\n", r.m.id, problem);
	}
}

/* ---- the service ------------------------------------------------------------------------------------------------------ */

bool
darwin_rmtfs_start(struct darwin_qrtr_router *router)
{
	if (rmtfs_port == NULL) {
		rmtfs_port = darwin_qrtr_open(&router->ops, rmtfs_receive, NULL, NULL);
	}
	return rmtfs_port != NULL && darwin_qrtr_offer(rmtfs_port, RMTFS_SERVICE, RMTFS_INSTANCE);
}

void
darwin_rmtfs_stop(void)
{
	if (rmtfs_port != NULL) {
		darwin_qrtr_close(rmtfs_port);
		rmtfs_port = NULL;
	}
	for (unsigned f = 0; f < countof(rmtfs_files); f++) {
		rmtfs_files[f].open = false;
	}
}

struct darwin_rmtfs_counts
darwin_rmtfs_counts(void)
{
	return rmtfs_counts;
}
