/*
 * The modem's file systems (drivers/board/rmtfs.c): the phone's partitions, TrustZone and the modem are this test.
 *
 *   rmtfs_test SCENARIO
 */
#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#include "modem_service_model.h"
#include "board/board.h"

#define BUFFER_AT       0x9c700000u
static struct darwin_board the_board = { .modem = { .buffer = BUFFER_AT } };
const struct darwin_board *darwin_board(void) { return &the_board; }
uint64_t kvtophys(vm_offset_t va) { return va; }
void FlushPoC_DcacheRegion(vm_offset_t va __unused, size_t length __unused) { }
uint8_t *darwin_mpss_file(const char *name __unused, uint64_t *size __unused) { return NULL; }
#define VM_WIMG_WCOMB   3
#include "board/rmtfs.c"

/* the buffer, with bytes behind it that nobody may touch */
static uint8_t window[RMTFS_BUFFER_SIZE + 64] __attribute__((aligned(4096)));
static unsigned maps;

vm_offset_t
ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int flags __unused)
{
	maps++;
	CHECK(phys == BUFFER_AT && size == RMTFS_BUFFER_SIZE, "%#lx", (unsigned long)phys);
	memset(window, 0xee, sizeof(window));
	return (vm_offset_t)window;
}

/* ---- the phone's storage: three of the four partitions, of which one can be read only in part ----------------------- */

#define PARTITION       (8u * RMTFS_SECTOR)
static uint8_t storage[4][PARTITION];
static const char *damaged = "";

int
darwin_ufs_read_partition(const char *name, uint64_t offset, uint8_t *to, uint64_t size, uint64_t *whole)
{
	static const char *const names[] = { "modemst1", "modemst2", "fsg", "fsc" };

	for (unsigned p = 0; p < 3; p++) {
		if (strcmp(name, names[p]) != 0) {
			continue;
		}
		if (whole != NULL) {
			*whole = PARTITION;
		}
		if (to != NULL) {
			CHECK(offset == 0 && size == PARTITION, "whole: %llu bytes", (unsigned long long)size);
			memcpy(to, storage[p], size / 2);
			if (strcmp(name, damaged) == 0) {
				return EIO;
			}
			memcpy(to, storage[p], size);
		}
		return 0;
	}
	return ENXIO;
}

/* ---- TrustZone: who has the buffer ------------------------------------------------------------------------------------ */

static uint32_t owners[3] = { VMID_HLOS };
static bool trustzone_refuses;
static unsigned trustzone_asked;

int32_t
darwin_mpss_trustzone(const char *what __unused, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third,
    uint64_t fourth, uint64_t *answer)
{
	const uint64_t *const memory = (const uint64_t *)(uintptr_t)first, *const more = (const uint64_t *)(uintptr_t)fourth;
	const uint32_t *const sources = (const uint32_t *)(uintptr_t)third;
	const struct { uint32_t vmid, permission; uint64_t context; uint32_t size, unused; } *to = (const void *)(uintptr_t)more[1];
	unsigned n = 0;

	trustzone_asked++;
	CHECK(function == SCM_CALL(0xc, 0x16) && arguments == 0x1117 && second == 16, "the call, and the size of one piece of memory");
	CHECK(memory[0] == BUFFER_AT && memory[1] == RMTFS_BUFFER_SIZE, "the memory");
	while (n < 3 && owners[n] != 0) {
		n++;
	}
	CHECK(more[0] == 4 * n && memcmp(sources, owners, 4 * n) == 0, "who has it now, all of them: %u", n);
	CHECK(more[2] % sizeof(*to) == 0 && more[2] <= 3 * sizeof(*to), "who is to have it: %llu bytes", (unsigned long long)more[2]);
	if (trustzone_refuses) {
		*answer = 13;
		return 0;
	}
	memset(owners, 0, sizeof(owners));
	for (unsigned i = 0; i < more[2] / sizeof(*to); i++) {
		CHECK(to[i].permission == 6, "reading and writing");
		owners[i] = to[i].vmid;
	}
	*answer = 0;
	return 0;
}

/* ---- the modem ------------------------------------------------------------------------------------------------------------ */

static struct qmi_message reply;

/* a request with up to three TLVs, in memory of exactly its size; the error it is answered with */
static uint16_t
ask(uint16_t id, const void *one, size_t one_size, const void *two, size_t two_size, const void *three, size_t three_size)
{
	const void *const values[] = { one, two, three };
	const size_t sizes[] = { one_size, two_size, three_size };
	uint8_t packet[512], *exact;
	uint16_t result = 9, error = 9;
	struct qmi_writer w;
	size_t length;

	qmi_write_begin(&w, packet, sizeof(packet), QMI_REQUEST, 0x77, id);
	for (unsigned i = 0; i < 3; i++) {
		if (values[i] != NULL) {
			qmi_write_open(&w, (uint8_t)(i + 1));
			qmi_write_bytes(&w, values[i], sizes[i]);
			qmi_write_close(&w);
		}
	}
	length = qmi_write_end(&w);
	exact = malloc(length);
	memcpy(exact, packet, length);
	sent_count = 0;
	rmtfs_receive(NULL, NODE, MODEM_PORT, exact, length);
	free(exact);
	CHECK(sent_count == 1 && qmi_message_read(&reply, sent[0].data, sent[0].length) && reply.kind == QMI_RESPONSE &&
	    reply.transaction == 0x77 && reply.id == id && qmi_message_result(&reply, &result, &error), "answered");
	CHECK((result == 0) == (error == 0), "result %u, error %u", result, error);
	return error;
}

static uint32_t
opened(const char *path)
{
	uint32_t caller = 0;

	return ask(RMTFS_OPEN, path, strlen(path), NULL, 0, NULL, 0) == 0 && qmi_message_u32(&reply, 0x10, &caller) ? caller : 0;
}

/* reads or writes of up to four pieces; `said' is how many the list says there are */
static uint16_t
transfer(uint32_t caller, bool write, unsigned said, unsigned pieces, const uint32_t (*piece)[3])
{
	uint8_t list[1 + 4 * 12], direction = write;

	list[0] = (uint8_t)said;
	if (pieces != 0) {
		memcpy(list + 1, piece, 12 * pieces);
	}
	return ask(RMTFS_RW_IOVEC, &caller, 4, &direction, 1, list, 1 + 12 * pieces);
}

static void
begin(void)
{
	for (unsigned p = 0; p < 4; p++) {
		for (unsigned i = 0; i < PARTITION; i++) {
			storage[p][i] = (uint8_t)(i * 13 + (i >> 8) + p);
		}
	}
	CHECK(darwin_rmtfs_load() == 3 && held == 3, "three partitions of four");
	CHECK(darwin_rmtfs_share(true) && maps == 1 && owners[1] == VMID_MSS_MSA && owners[2] == VMID_NAV, "the modem is let in");
	CHECK(darwin_rmtfs_start(&router) && offered_service == 14 && offered_instance == 1, "the service is offered");
}

static void
end(void)
{
	static uint8_t behind[64];

	darwin_rmtfs_stop();
	CHECK(ports_open() == 0, "the port is closed");
	CHECK(darwin_rmtfs_share(false) && owners[0] == VMID_HLOS && owners[1] == 0, "the buffer is ours alone again");
	memset(behind, 0xee, sizeof(behind));
	CHECK(memcmp(window + RMTFS_BUFFER_SIZE, behind, sizeof(behind)) == 0, "nothing behind the buffer is touched");
}

/* a file opened, its buffer, sectors read and written back, and what is outside */
static void
files(void)
{
	const uint32_t pieces[][3] = { { 2, BUFFER_AT + 0x1000, 3 }, { 0, BUFFER_AT + 0x3001, 1 } };        /* (one not aligned) */
	const uint32_t outside[][3] = { { 6, BUFFER_AT, 3 }, { 0, BUFFER_AT + RMTFS_BUFFER_SIZE - 511, 1 }, { 0, BUFFER_AT - 512, 1 },
		{ 0xffffffff, BUFFER_AT, 1 }, { 0, BUFFER_AT, 0xffffffff } };
	uint32_t caller, size = RMTFS_BUFFER_SIZE, more = RMTFS_BUFFER_SIZE + 1;
	uint64_t at = 0;

	begin();
	CHECK(transfer(1, false, 1, 1, pieces) == QMI_ERR_MALFORMED, "a file that is not open");
	caller = opened("/boot/modem_fs2");
	CHECK(caller == 2, "the second: %u", caller);
	CHECK(opened("/boot/modem_fsc") == 0 && opened("/boot/modem_fs") == 0 && opened("/boot/modem_fs11") == 0, "not here");
	CHECK(ask(RMTFS_ALLOC_BUFF, NULL, 0, &size, 4, NULL, 0) == 0 && qmi_message_number(&reply, 0x10, 8, &at) && at == BUFFER_AT, "the buffer");
	CHECK(ask(RMTFS_ALLOC_BUFF, NULL, 0, &more, 4, NULL, 0) == QMI_ERR_INTERNAL, "not one larger");
	CHECK(transfer(caller, false, 2, 2, pieces) == 0, "read");
	CHECK(memcmp(window + 0x1000, storage[1] + 1024, 1536) == 0 && memcmp(window + 0x3001, storage[1], 512) == 0, "its sectors");
	CHECK(window[0x1000 + 1536] == 0 && window[0x3000] == 0 && window[0x3001 + 512] == 0, "and nothing beside them");
	memset(window + 0x1000, 0x5a, 1536);
	CHECK(transfer(caller, true, 1, 1, pieces) == 0, "written");
	CHECK(transfer(caller, false, 1, 1, (const uint32_t[][3]){ { 0, BUFFER_AT, 8 } }) == 0, "read again");
	CHECK(window[1023] == storage[1][1023] && window[1024] == 0x5a && window[2559] == 0x5a && window[2560] == storage[1][2560], "kept");
	CHECK(storage[1][1024] != 0x5a, "and the storage is as it was");
	for (unsigned i = 0; i < sizeof(outside) / sizeof(outside[0]); i++) {
		CHECK(transfer(caller, i & 1, 1, 1, outside + i) == QMI_ERR_MALFORMED, "outside, %u", i);
	}
	CHECK(transfer(caller, false, 3, 2, pieces) == QMI_ERR_MALFORMED, "fewer pieces than it says");
	CHECK(transfer(5, false, 1, 1, pieces) == QMI_ERR_MALFORMED && transfer(0, false, 1, 1, pieces) == QMI_ERR_MALFORMED, "nobody's number");
	CHECK(ask(RMTFS_CLOSE, &caller, 4, NULL, 0, NULL, 0) == 0 && transfer(caller, false, 1, 1, pieces) == QMI_ERR_MALFORMED, "closed");
	CHECK(ask(RMTFS_GET_DEV_ERROR, NULL, 0, NULL, 0, NULL, 0) == 0 && ask(0x99, NULL, 0, NULL, 0, NULL, 0) == QMI_ERR_MALFORMED, "the others");
	CHECK(darwin_rmtfs_counts().sectors_read == 3 + 1 + 8 && darwin_rmtfs_counts().sectors_written == 3, "%u read, %u written",
	    darwin_rmtfs_counts().sectors_read, darwin_rmtfs_counts().sectors_written);
	end();
}

/*
 * A list of no pieces (a count of 0, the TLV one byte, the last of the datagram): with modem_rmtfs_delay=1 the first request is said aloud
 * before it is served, and what is said of it comes from its first piece -- of which there is none, its bytes past the datagram.
 */
static void
no_pieces(void)
{
	begin();
	boot_args = "modem_rmtfs_delay=1";
	CHECK(opened("/boot/modem_fs1") == 1, "the first");
	CHECK(transfer(1, false, 0, 0, NULL) == 0 && darwin_rmtfs_counts().reads == 1, "served, and nothing read past it");
	CHECK(strstr(told, "waiting 1 s") == NULL, "nothing said of a piece that is not there");
	boot_args = "modem_rmtfs_rw_off=1";
	CHECK(transfer(1, false, 0, 0, NULL) == QMI_ERR_INTERNAL, "switched off");
	boot_args = "modem_rmtfs_rw_fake=1";
	CHECK(transfer(1, true, 0, 0, NULL) == QMI_ERR_INTERNAL && darwin_rmtfs_counts().writes == 0, "done, and refused");
	end();
}

/* what goes wrong before the modem asks for anything */
static void
not_there(void)
{
	uint32_t size = 4096;

	damaged = "modemst2";
	CHECK(darwin_rmtfs_load() == 2 && held == 2, "one that fails half way is not kept: %u", held);
	trustzone_refuses = true;
	CHECK(!darwin_rmtfs_share(true) && trustzone_asked == 1, "TrustZone says no");
	CHECK(darwin_rmtfs_start(&router), "the service is there all the same");
	CHECK(opened("/boot/modem_fs2") == 0 && opened("/boot/modem_fs1") == 1, "the one that is whole opens");
	CHECK(ask(RMTFS_ALLOC_BUFF, NULL, 0, &size, 4, NULL, 0) == QMI_ERR_INTERNAL, "a buffer the modem cannot reach is not given");
	CHECK(darwin_rmtfs_share(false) && trustzone_asked == 1, "what was not given is not taken back");
	trustzone_refuses = false;
	boot_args = "modem_no_nav=1";
	CHECK(darwin_rmtfs_share(true) && owners[1] == VMID_MSS_MSA && owners[2] == 0, "the modem alone");
	CHECK(darwin_rmtfs_share(true) && trustzone_asked == 2 && maps == 1, "once is enough");
	/* read again: the size is the same, so is the memory */
	damaged = "";
	CHECK(darwin_rmtfs_load() == 3 && held == 3, "all three: %u", held);
	end();
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "files", files }, { "no_pieces", no_pieces }, { "not_there", not_there },
	};

	boot_args = "";
	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-18s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
