/*
 * This processor's data path through the IPA (bsd/dev/board/modem/ipa.c), unchanged, against a model of the GSI: channels and
 * event rings with their states, rings read and written in memory as the hardware does it, doorbells. The model holds
 * what is sent until a scenario lets it go on, so that rings fill and wrap.
 *
 *   ipa_driver_test SCENARIO
 */
#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define KERNEL 1
#define DARWIN_MMIO_TEST 1
#undef kalloc_type
#define kalloc_type(type, count, flags) ((type *)calloc((count), sizeof(type)))
#include "board/board.h"

#define IPA_AT          0x01e40000ul
#define GSI_AT          0x01e04000ul

static struct darwin_board the_board = { .ipa = { .registers = IPA_AT, .gsi = GSI_AT } };
const struct darwin_board *darwin_board(void) { return &the_board; }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
uint64_t kvtophys(vm_offset_t va) { return va; }

static char said[1 << 16];
static int __printflike(1, 2)
note(const char *format, ...)
{
	const size_t at = strlen(said);
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(said + at, sizeof(said) - at, format, list);
	va_end(list);
	return length;
}
#define printf note
#include "board/ipa.c"
#undef printf

/* ---- the GSI ------------------------------------------------------------------------------------------------------ */

#define CHANNELS 32
#define RINGS 8

static uint32_t ipa_words[IPA_REGS_SIZE / 4], gsi_words[GSI_SIZE / 4];
static uint32_t stuck_channel = ~0u;            /* its commands change nothing */
static bool clock_off, deaf;                    /* deaf: immediate commands are not answered */

static struct model_ring { uint32_t read, written; } rings[RINGS];      /* events, counted up */
static struct model_channel {
	uint32_t        read, doorbell;         /* TREs, counted up, and as an index in the ring */
	unsigned        started;
} model[CHANNELS];
static struct { uint8_t opcode; uint8_t payload[24]; } commands[16];
static unsigned commands_seen;

static uint32_t *gsi_word(uint32_t offset) { return &gsi_words[(offset - GSI_FROM) / 4]; }
static uint64_t context_address(uint32_t offset) { return *gsi_word(offset) | (uint64_t)*gsi_word(offset + 4) << 32; }
static uint32_t channel_ring(uint32_t c) { return (*gsi_word(CH_CNTXT(c, 0)) >> 14) & 0x1f; }
static uint32_t channel_slots(uint32_t c) { return *gsi_word(CH_CNTXT(c, 1)) / ELEMENT_SIZE; }

/* an event as the hardware writes one: into the ring, then the write pointer */
static void
event_put(uint32_t e, uint64_t xfer, uint16_t length, uint8_t code)
{
	const uint32_t slots = *gsi_word(EV_CNTXT(e, 1)) / ELEMENT_SIZE;
	const uint64_t base = context_address(EV_CNTXT(e, 2));
	struct event *at = (struct event *)(uintptr_t)(base + rings[e].written % slots * ELEMENT_SIZE);

	CHECK(rings[e].written - rings[e].read < slots, "event ring %u runs over", e);
	*at = (struct event){ .xfer = xfer, .len = length, .code = code };
	rings[e].written++;
	*gsi_word(EV_CNTXT(e, 4)) = (uint32_t)(base + rings[e].written % slots * ELEMENT_SIZE);
}

/* the channel's next element, and its address; NULL: the ring is empty */
static struct tre *
element_next(uint32_t c, uint64_t *address)
{
	if (model[c].read % channel_slots(c) == model[c].doorbell) {
		return NULL;
	}
	*address = context_address(CH_CNTXT(c, 2)) + model[c].read++ % channel_slots(c) * ELEMENT_SIZE;
	return (struct tre *)(uintptr_t)*address;
}

/* N elements of a sending channel done; how many there were */
static unsigned
hardware_sends(uint32_t c, unsigned n, void (*look)(const struct tre *))
{
	unsigned done = 0;
	struct tre *t;
	uint64_t at;

	while (done < n && (t = element_next(c, &at)) != NULL) {
		if (look != NULL) {
			look(t);
		}
		event_put(channel_ring(c), at, t->len_opcode, 1);
		done++;
	}
	return done;
}

/* LENGTH bytes put in the next buffer of a receiving channel; false: it has none */
static bool
hardware_receives(uint32_t c, const void *bytes, size_t length)
{
	uint64_t at;
	struct tre *t = element_next(c, &at);

	if (t == NULL) {
		return false;
	}
	CHECK(length <= t->len_opcode, "the buffer is %u bytes", t->len_opcode);
	memcpy((void *)(uintptr_t)t->addr, bytes, length);
	event_put(channel_ring(c), at, (uint16_t)length, 1);
	return true;
}

static void
command_look(const struct tre *t)
{
	CHECK((t->flags & TRE_TYPE_COMMAND) == TRE_TYPE_COMMAND && (t->flags & TRE_IEOT), "flags %#x", t->flags);
	if (commands_seen < 16) {
		commands[commands_seen].opcode = (uint8_t)t->len_opcode;
		memcpy(commands[commands_seen].payload, (void *)(uintptr_t)t->addr, 24);
	}
	commands_seen++;
}

static void
state_set(uint32_t offset, uint32_t state)
{
	*gsi_word(offset) = (*gsi_word(offset) & ~(0xfu << 20)) | state << 20;
}

uint32_t
darwin_test_rd(vm_offset_t address)
{
	CHECK(!clock_off, "%#lx read with the IPA's clock off", (unsigned long)address);
	if (address >= GSI_AT + GSI_FROM && address < GSI_AT + GSI_FROM + GSI_SIZE) {
		return gsi_words[(address - GSI_AT - GSI_FROM) / 4];
	}
	CHECK(address >= IPA_AT && address < IPA_AT + IPA_REGS_SIZE, "nothing at %#lx", (unsigned long)address);
	return ipa_words[(address - IPA_AT) / 4];
}

void
darwin_test_wr(vm_offset_t address, uint32_t value)
{
	uint32_t offset = (uint32_t)(address - GSI_AT), number = value & 0xff, opcode = value >> 24;

	CHECK(!clock_off, "%#lx written with the IPA's clock off", (unsigned long)address);
	if (address >= IPA_AT && address < IPA_AT + IPA_REGS_SIZE) {
		ipa_words[(address - IPA_AT) / 4] = value;
		return;
	}
	CHECK(address >= GSI_AT + GSI_FROM && address < GSI_AT + GSI_FROM + GSI_SIZE, "nothing at %#lx", (unsigned long)address);
	if (offset >= CH_CNTXT(0, 0) && offset < CH_CNTXT(CHANNELS, 0) && ((offset - CH_CNTXT(0, 0)) & 0x7f) == 0) {
		value = (value & ~(0xfu << 20)) | (*gsi_word(offset) & (0xfu << 20));   /* (the state is the hardware's) */
	}
	if (offset >= EV_CNTXT(0, 0) && offset < EV_CNTXT(RINGS, 0) && ((offset - EV_CNTXT(0, 0)) & 0x7f) == 0) {
		value = (value & ~(0xfu << 20)) | (*gsi_word(offset) & (0xfu << 20));
	}
	*gsi_word(offset) = value;
	if (offset == EV_CH_CMD) {
		CHECK(opcode == GSI_EVT_ALLOCATE && number < RINGS, "event ring command %#x", value);
		state_set(EV_CNTXT(number, 0), EV_STATE_ALLOCATED);
	} else if (offset == CH_CMD && number != stuck_channel) {
		CHECK(opcode == GSI_CH_ALLOCATE || opcode == GSI_CH_START, "channel command %#x", value);
		if (opcode == GSI_CH_START) {
			CHECK(((*gsi_word(CH_CNTXT(number, 0)) >> 20) & 0xf) == CH_STATE_ALLOCATED, "channel %u started unallocated", number);
			model[number].started++;
		}
		state_set(CH_CNTXT(number, 0), opcode == GSI_CH_START ? CH_STATE_STARTED : CH_STATE_ALLOCATED);
	} else if (offset >= EV_CNTXT(0, 2) && offset < EV_CNTXT(RINGS, 0) && ((offset - EV_CNTXT(0, 2)) & 0x7f) == 0) {
		*gsi_word(offset + 8) = value;          /* the write pointer begins at the ring's start */
	} else if (offset >= EV_DOORBELL(0) && offset < EV_DOORBELL(RINGS)) {
		const uint32_t e = (offset - EV_DOORBELL(0)) / 8, slots = *gsi_word(EV_CNTXT(e, 1)) / ELEMENT_SIZE;
		const uint32_t last = (value - *gsi_word(EV_CNTXT(e, 2))) / ELEMENT_SIZE;

		CHECK(last < slots, "event ring %u: doorbell %#x", e, value);
		if (rings[e].written != 0) {
			while ((rings[e].read + slots - 1) % slots != last) {
				rings[e].read++;
				CHECK(rings[e].read <= rings[e].written, "event ring %u: read past what was written", e);
				if (failures) {
					break;
				}
			}
		}
	} else if (offset >= CH_DOORBELL(0) && offset < CH_DOORBELL(CHANNELS)) {
		const uint32_t c = (offset - CH_DOORBELL(0)) / 8;

		model[c].doorbell = (value - *gsi_word(CH_CNTXT(c, 2))) / ELEMENT_SIZE;
		CHECK(model[c].doorbell < channel_slots(c) && model[c].started == 1, "channel %u: doorbell %#x", c, value);
		if (c == command.id && !deaf) {
			hardware_sends(c, 1, command_look);
		}
	}
}

/* ---- the scenarios ------------------------------------------------------------------------------------------------ */

#define SHARED_OFFSET 0x50u                     /* the local memory begins 0x50 into the shared one */

static bool
set_up(void)
{
	*gsi_word(GSI_STATUS) = 1;
	ipa_words[IPA_SHARED_MEM_SIZE / 4] = (SHARED_OFFSET / 8) << 16;
	return darwin_ipa_data_setup();
}

static struct { uint8_t mux; size_t length; uint8_t first; } got[4096];
static unsigned got_count;

static void
take(uint8_t mux, const uint8_t *packet, size_t length)
{
	got[got_count % 4096].mux = mux;
	got[got_count % 4096].length = length;
	got[got_count++ % 4096].first = length > 0 ? packet[0] : 0;
}

static uint64_t
field(const uint8_t *from)
{
	uint64_t v;

	memcpy(&v, from, 8);
	return v;
}

/* the rings as the channels were told of them, the receive rings one short of full, the tables where they belong */
static void
made(void)
{
	static const struct { uint8_t opcode; uint32_t hashed, plain; unsigned entries; } tables[] = {
		{ IPA_CMD_IP_V4_ROUTING_INIT, IPA_MEM_V4_ROUTE_HASHED, IPA_MEM_V4_ROUTE, 15 },
		{ IPA_CMD_IP_V6_ROUTING_INIT, IPA_MEM_V6_ROUTE_HASHED, IPA_MEM_V6_ROUTE, 15 },
		{ IPA_CMD_IP_V4_FILTER_INIT, IPA_MEM_V4_FILTER_HASHED, IPA_MEM_V4_FILTER, 4 },
		{ IPA_CMD_IP_V6_FILTER_INIT, IPA_MEM_V6_FILTER_HASHED, IPA_MEM_V6_FILTER, 4 },
	};
	uint32_t to_modem, from_modem;
	char line[256];

	CHECK(!darwin_ipa_transmit(0, "x", 1) && darwin_ipa_poll(take) == 0 && !darwin_ipa_data_ready(), "nothing before it is up");
	CHECK(set_up() && darwin_ipa_data_ready(), "%s", said);
	CHECK(set_up() && commands_seen == 5, "again: it is up already, %u commands", commands_seen);
	for (unsigned n = 0; n < 4; n++) {
		const uint8_t *p = commands[n].payload;
		const uint64_t flags = field(p + 8), source = field(p), size = tables[n].entries * 8;
		const uint64_t *table_of = (const uint64_t *)(uintptr_t)source, *rule;

		CHECK(commands[n].opcode == tables[n].opcode && field(p + 16) == source, "table %u", n);
		CHECK((flags & 0xfff) == size && ((flags >> 28) & 0xfff) == size && ((flags >> 12) & 0xffff) == SHARED_OFFSET + tables[n].hashed &&
		    ((flags >> 40) & 0xffff) == SHARED_OFFSET + tables[n].plain, "table %u: %#llx", n, flags);
		if (tables[n].entries == 4) {
			CHECK(table_of[0] == (1ull << 3 | 1ull << 6 | 1ull << 9), "the endpoints that filter: %#llx", table_of[0]);
		}
		for (unsigned i = tables[n].entries == 4; i < tables[n].entries; i++) {
			rule = (const uint64_t *)(uintptr_t)table_of[i];
			CHECK(rule != NULL && *rule == 0 && ((uintptr_t)rule & 127) == 0, "table %u entry %u: the zero rule", n, i);
		}
	}
	CHECK(commands[4].opcode == IPA_CMD_HDR_INIT_LOCAL && (field(commands[4].payload + 8) & 0xfff) == IPA_MEM_HEADERS_SIZE, "the headers");
	CHECK(model[modem_rx.id].doorbell == modem_rx.slots - 1 && model[lan_rx.id].doorbell == lan_rx.slots - 1, "one short of full");
	CHECK(gsi_rd(CNTXT_SRC_IEOB_IRQ_MSK) == 0 && gsi_rd(CNTXT_GLOB_IRQ_EN) == 0, "no interrupt: the rings are polled");
	darwin_ipa_modem_endpoints(&to_modem, &from_modem);
	CHECK(to_modem == 2 && from_modem == 16, "endpoints %u and %u", to_modem, from_modem);
	darwin_ipa_status(line, sizeof(line));
	CHECK(strstr(line, "channels 2/2/2/2") != NULL, "%s", line);
}

/* sent packets behind their QMAP header; a full ring drops, and room comes back; many times round */
static uint8_t expect_first;
static void
sent_look(const struct tre *t)
{
	const uint8_t *b = (const uint8_t *)(uintptr_t)t->addr;

	CHECK(b[0] == 0 && b[1] == 1 && (b[2] << 8 | b[3]) == t->len_opcode - 4 && b[4] == expect_first, "packet %u: %02x %02x %02x %02x %02x, %u",
	    expect_first, b[0], b[1], b[2], b[3], b[4], t->len_opcode);
	expect_first++;
}

static void
sending(void)
{
	uint8_t packet[2048] = { 0 };
	unsigned took = 0;

	CHECK(set_up(), "%s", said);
	CHECK(!darwin_ipa_transmit(1, packet, 0) && !darwin_ipa_transmit(1, packet, 2045), "nothing, and a byte too many");
	for (unsigned i = 0; i < 100; i++) {
		packet[0] = (uint8_t)took;
		took += darwin_ipa_transmit(1, packet, 2044 - i);
	}
	CHECK(took == modem_tx.slots - 1 && modem_tx.dropped == 100 - took, "%u taken, %llu dropped", took, modem_tx.dropped);
	for (unsigned round = 0; round < 5000 && failures == 0; round++) {
		took -= hardware_sends(modem_tx.id, round % 7, sent_look);
		for (unsigned i = 0; i < 1 + round % 11; i++) {
			packet[0] = (uint8_t)(expect_first + took);
			took += darwin_ipa_transmit(1, packet, 20 + round % 1500);
		}
		CHECK(took == modem_tx.next - modem_tx.done && took < modem_tx.slots, "round %u: %u under way", round, took);
	}
	CHECK(modem_tx.errors == 0, "%llu errors: %s", modem_tx.errors, said);
}

/* packets of a buffer one by one, the pad off their ends; a buffer cut short; many times round */
static void
receiving(void)
{
	uint8_t buffer[600] = { 0 };
	unsigned before;

	CHECK(set_up(), "%s", said);
	/* 5 bytes and 3 of pad on mux 1, a command, 40 bytes on mux 2 */
	memcpy(buffer, (uint8_t[]){ 3, 1, 0, 8, 0x45 }, 5);
	memcpy(buffer + 12, (uint8_t[]){ 0x80, 0, 0, 4, 9, 9, 9, 9 }, 8);
	memcpy(buffer + 20, (uint8_t[]){ 0, 2, 0, 40, 0x60 }, 5);
	CHECK(hardware_receives(modem_rx.id, buffer, 64) && darwin_ipa_poll(take) == 2 && got_count == 2, "%u", got_count);
	CHECK(got[0].mux == 1 && got[0].length == 5 && got[0].first == 0x45 && got[1].mux == 2 && got[1].length == 40 && got[1].first == 0x60,
	    "%u bytes on %u, %u on %u", (unsigned)got[0].length, got[0].mux, (unsigned)got[1].length, got[1].mux);
	/* a packet said to go past the buffer's end, one with more pad than packet, and one of pad alone: none is one */
	before = got_count;
	CHECK(hardware_receives(modem_rx.id, (uint8_t[]){ 0, 1, 0, 9, 0x45, 0, 0, 0 }, 8) &&
	    hardware_receives(modem_rx.id, (uint8_t[]){ 5, 1, 0, 4, 0x45, 0, 0, 0 }, 8) &&
	    hardware_receives(modem_rx.id, (uint8_t[]){ 4, 1, 0, 4, 0x45, 0, 0, 0 }, 8) &&
	    hardware_receives(modem_rx.id, (uint8_t[]){ 0, 1, 0 }, 3), "taken by the model");
	CHECK(darwin_ipa_poll(take) == 0 && got_count == before, "%u", got_count - before);
	/* what goes to the LAN endpoint is dropped, and its ring kept full */
	CHECK(hardware_receives(lan_rx.id, buffer, 64) && darwin_ipa_poll(take) == 0 && lan_rx.packets == 1, "%llu", lan_rx.packets);
	/* bursts, up to all the buffers there are: none lost, in order */
	before = got_count = 0;
	for (unsigned round = 0; round < 2000 && failures == 0; round++) {
		unsigned burst = 0;

		while (burst < round % 70 && hardware_receives(modem_rx.id, (uint8_t[]){ 0, 1, 0, 1, (uint8_t)(before + burst) }, 5)) {
			burst++;
		}
		CHECK(burst == (round % 70 < 63 ? round % 70 : 63), "round %u: only %u buffers", round, burst);
		got_count = 0;
		CHECK(darwin_ipa_poll(take) == burst, "round %u", round);
		for (unsigned i = 0; i < burst; i++) {
			CHECK(got[i].first == (uint8_t)(before + i), "round %u, packet %u of %u: out of order", round, i, burst);
		}
		before += burst;
	}
	CHECK(modem_rx.errors == 0 && lan_rx.errors == 0, "%s", said);
}

/* events that are none of what was asked for: said, and the path goes on */
static void
stray_events(void)
{
	uint8_t packet[64] = { 0x45 };
	const uint32_t e = modem_tx.ring_id;

	CHECK(set_up(), "%s", said);
	event_put(e, 0x1000, 0, 1);                                     /* far below the ring */
	event_put(e, modem_tx.tre_ring.phys + 64 * ELEMENT_SIZE, 0, 1); /* the first past it */
	event_put(e, modem_tx.tre_ring.phys + 5 * ELEMENT_SIZE, 0, 1);  /* inside it, never handed over */
	darwin_ipa_poll(take);
	CHECK(modem_tx.errors == 3 && modem_tx.done == 0, "%llu errors, %u done", modem_tx.errors, modem_tx.done);
	for (unsigned i = 0; i < 200; i++) {
		CHECK(darwin_ipa_transmit(1, packet, sizeof(packet)), "packet %u after the strays", i);
		CHECK(hardware_sends(modem_tx.id, 1, NULL) == 1, "packet %u", i);
	}
	/* one event lost: the next one says that both are done */
	for (unsigned i = 0; i < 3; i++) {
		CHECK(darwin_ipa_transmit(1, packet, sizeof(packet)), "packet %u", i);
	}
	event_put(e, modem_tx.tre_ring.phys + (modem_tx.next - 1) % modem_tx.slots * ELEMENT_SIZE, 0, 1);
	model[modem_tx.id].read += 3;
	darwin_ipa_poll(take);
	CHECK(modem_tx.next == modem_tx.done, "%u still under way", modem_tx.next - modem_tx.done);
	event_put(modem_rx.ring_id, 0x1000, 8, 1);
	CHECK(darwin_ipa_poll(take) == 0 && modem_rx.errors == 1, "%llu", modem_rx.errors);
	CHECK(hardware_receives(modem_rx.id, (uint8_t[]){ 0, 1, 0, 1, 7 }, 5) && darwin_ipa_poll(take) == 1, "received after it");
	/* two receive events lost: the third has their buffers posted again too */
	model[modem_rx.id].read += 2;
	CHECK(hardware_receives(modem_rx.id, (uint8_t[]){ 0, 1, 0, 1, 8 }, 5) && darwin_ipa_poll(take) == 1, "received after the gap");
	CHECK(modem_rx.next - modem_rx.done == modem_rx.slots - 1 && modem_rx.errors == 2, "%u buffers posted", modem_rx.next - modem_rx.done);
	*gsi_word(EV_CNTXT(modem_rx.ring_id, 4)) = 0;                   /* (a register that reads as nothing) */
	CHECK(darwin_ipa_poll(take) == 0 && modem_rx.errors == 3, "%s", said);
}

/* stopped: the clock goes off after it, and no register is looked at again */
static void
stopped(void)
{
	char line[256], tiny[8];

	CHECK(set_up(), "%s", said);
	darwin_ipa_data_stop(false);
	clock_off = true;
	CHECK(!darwin_ipa_data_ready() && !darwin_ipa_transmit(1, "x", 1) && darwin_ipa_poll(take) == 0, "nothing after it");
	darwin_ipa_status(line, sizeof(line));
	CHECK(strstr(line, "the data path is stopped") != NULL, "%s", line);
	darwin_ipa_status(tiny, sizeof(tiny));
	CHECK(strcmp(tiny, "to the ") == 0, "%s", tiny);
	darwin_ipa_data_stop(false);
}

/* stopped on a panic's way out, the lock held by whoever the panic stopped */
static void
stopped_leaving(void)
{
	CHECK(set_up(), "%s", said);
	lck_mtx_lock(&ipa_lock);
	darwin_ipa_data_stop(true);
	CHECK(!darwin_ipa_data_ready(), "stopped without the lock");
}

static void
refused(const char *words)
{
	CHECK(!set_up() && !darwin_ipa_data_ready() && strstr(said, words) != NULL, "%s", said);
	CHECK(!darwin_ipa_transmit(1, "x", 1), "nothing is sent on it");
}

static void turned_off(void) { boot_args = "modem_ipa_data_off=1"; refused("modem_ipa_data_off"); }
static void not_described(void) { the_board.ipa.registers = 0; refused("ipa { }"); }
static void channel_stuck(void) { stuck_channel = modem_rx.id; refused("command 0 on channel 7 leaves it in state 0, not 1"); }
static void not_answered(void) { deaf = true; refused("not answered in 200 ms"); }

static void
not_enabled(void)
{
	CHECK(!darwin_ipa_data_setup() && strstr(said, "the GSI is not enabled") != NULL, "%s", said);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "made", made }, { "sending", sending }, { "receiving", receiving }, { "stray_events", stray_events }, { "stopped", stopped },
		{ "stopped_leaving", stopped_leaving }, { "turned_off", turned_off }, { "not_described", not_described },
		{ "not_enabled", not_enabled }, { "channel_stuck", channel_stuck }, { "not_answered", not_answered },
	};

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-18s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	return argc < 2 ? 0 : 2;
}
