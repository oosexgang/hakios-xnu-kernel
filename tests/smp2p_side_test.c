/*
 * Our half of an SMP2P conversation (bsd/dev/board/soc/smp2p_side.h), with the other half played here: a processor that looks at
 * our item only when its doorbell is rung, believes it only when its version is there, as Linux's and the firmwares' code
 * does, and answers -- or gives up, or says nothing.
 *
 *   smp2p_side_test SCENARIO
 */
#include "fakekernel.h"

#define SIZE            0x10000u
#define PARTITION       0x1000u
#define DOORBELLS       0x00408000u
#define CLIENT          8u
#define DSP             2u

static _Alignas(8) uint8_t bytes[SIZE];

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static unsigned rings;
static void rung(void);

static uint32_t
rd(vm_offset_t address)
{
	uint32_t value;

	memcpy(&value, (void *)address, 4);
	return value;
}

static void
wr(vm_offset_t address, uint32_t value)
{
	if (address == DOORBELLS + 0x0c) {
		CHECK(value == (CLIENT << 16 | 2), "another's doorbell: %#x", value);
		rings++;
		rung();
		return;
	}
	CHECK(address >= (vm_offset_t)bytes && address + 4 <= (vm_offset_t)bytes + SIZE && !(address & 3), "a write elsewhere");
	if (failures == 0) {
		memcpy((void *)address, &value, 4);
	}
}

#include "board/smp2p_side.h"

static struct smp2p_side side;
static uint32_t ours_at, theirs_at;
static enum { STOPS, DIES, SILENT } when_asked;
static unsigned asked, taken_back;
static struct smp2p seen;                       /* our item as they last believed it */

static struct smp2p *
theirs(void)
{
	return (struct smp2p *)(void *)(bytes + theirs_at);
}

/* bit 0 of our word by its name, as they look for it */
static bool
asks(const struct smp2p *ours)
{
	const int entry = smp2p_entry(ours, "master-kernel");

	return entry >= 0 && (ours->entry[entry].value & 1);
}

static void
rung(void)
{
	struct smp2p now;
	const bool was = asks(&seen);

	memcpy(&now, bytes + ours_at, sizeof(now));
	if (now.magic != SMP2P_MAGIC || (now.version & 0xff) != 1) {
		return;
	}
	seen = now;
	if (asks(&seen) && !was) {
		asked++;
		if (when_asked == STOPS) {
			theirs()->entry[1].value |= DSP_STOP_ACK;
		} else if (when_asked == DIES) {
			theirs()->entry[1].value |= DSP_FATAL;
		}
	}
	taken_back += !asks(&seen) && was;
}

static uint32_t
item(uint16_t number, uint32_t size)
{
	struct smem_partition header;
	struct smem_entry entry = { .canary = SMEM_CANARY, .item = number, .size = (size + 7) & ~7u };
	uint32_t at;

	entry.padding_data = (uint16_t)(entry.size - size);
	memcpy(&header, bytes + PARTITION, sizeof(header));
	at = PARTITION + header.free_uncached;
	memcpy(bytes + at, &entry, sizeof(entry));
	header.free_uncached += (uint32_t)sizeof(entry) + entry.size;
	memcpy(bytes + PARTITION, &header, sizeof(header));
	return at + (uint32_t)sizeof(entry);
}

/* an area with the partition of the two and their item in it; ours if asked for, with something in it from before */
static void
phone(bool with_ours)
{
	const struct smem_table table = { .magic = "$TOC", .version = 1, .count = 1 };
	const struct smem_table_entry line = { .offset = PARTITION, .size = 0x2000, .host0 = 0, .host1 = DSP, .cacheline = 64 };
	const struct smem_partition header = { .magic = "$PRT", .host0 = 0, .host1 = DSP, .size = 0x2000,
		                               .free_uncached = sizeof(header), .free_cached = 0x2000 };

	memset(bytes, 0, SIZE);
	memcpy(bytes + SIZE - 0x1000, &table, sizeof(table));
	memcpy(bytes + SIZE - 0x1000 + sizeof(table), &line, sizeof(line));
	memcpy(bytes + PARTITION, &header, sizeof(header));
	theirs_at = item(443, sizeof(struct smp2p));
	*theirs() = (struct smp2p){ .magic = SMP2P_MAGIC, .version = 1 | 1 << 8, .local = DSP, .remote = 0, .total = 16, .valid = 2,
		                    .entry = { { "master-kernel", 0 }, { "slave-kernel", DSP_READY | DSP_HANDOVER } } };
	if (with_ours) {
		ours_at = item(429, sizeof(struct smp2p));
		memset(bytes + ours_at, 0x55, sizeof(struct smp2p));
	}
	memset(&seen, 0, sizeof(seen));
	rings = asked = taken_back = 0;
	when_asked = STOPS;
	side = (struct smp2p_side){ .area = { bytes, SIZE }, .us = 0, .them = DSP, .our_item = 429, .their_item = 443,
		                    .doorbells = DOORBELLS, .client = CLIENT };
}

static const struct smp2p_word words[] = { { "master-kernel", 0 }, { "ipa", 3 } };

static void
filled(void)
{
	char line[640];
	struct smp2p back;

	phone(false);
	CHECK(smp2p_find_ours(&side) == 0 && !smp2p_fill(&side, words, 2) && rings == 0, "no item of ours: nothing is written");
	phone(true);
	CHECK(smp2p_find_ours(&side) == ours_at, "found at %#x", side.ours);
	CHECK(smp2p_fill(&side, words, 2) && rings == 1, "filled, and rung once: %u", rings);
	CHECK(seen.valid == 2 && seen.total == 16 && seen.local == 0 && seen.remote == DSP && seen.version == (1 | 1 << 8) && seen.flags == 0 &&
	    strcmp(seen.entry[0].name, "master-kernel") == 0 && strcmp(seen.entry[1].name, "ipa") == 0 && seen.entry[1].value == 3,
	    "they read \"%s\"", smp2p_text(&seen, line, sizeof(line)));
	CHECK(seen.entry[2].name[0] == 0 && seen.entry[15].value == 0, "what was there before is gone");
	CHECK(smp2p_ours(&side, &back) && memcmp(&back, &seen, sizeof(back)) == 0, "and we read the same");
	CHECK(!smp2p_fill(&side, words, 17), "no more than sixteen");
}

static void
restarts(void)
{
	struct smp2p now;

	phone(true);
	smp2p_find_ours(&side);
	smp2p_fill(&side, words, 2);
	rings = 0;
	CHECK(smp2p_theirs(&side, &now) && smp2p_listen(&side, &now) == SMP2P_DID_AGREE && rings == 0, "agreed, with nothing to answer");
	CHECK(smp2p_listen(&side, &now) == 0, "once");
	for (unsigned i = 1; i <= 3; i++) {
		theirs()->flags ^= SMP2P_RESTART_DONE;
		smp2p_theirs(&side, &now);
		CHECK(smp2p_listen(&side, &now) == SMP2P_DID_ACK_RESTART && rings == i, "restart %u: answered", i);
		CHECK(((seen.flags & SMP2P_RESTART_ACK) != 0) == (i & 1), "restart %u: our flags %#x", i, seen.flags);
		CHECK(smp2p_listen(&side, &now) == 0, "restart %u: once", i);
	}
}

/* they have no such feature: taken out of our version word, and their flags mean nothing; or another version: nothing at all */
static void
features(void)
{
	struct smp2p now;

	phone(true);
	theirs()->version = 1;
	theirs()->flags = SMP2P_RESTART_DONE;
	smp2p_find_ours(&side);
	smp2p_fill(&side, words, 1);
	smp2p_theirs(&side, &now);
	CHECK(smp2p_listen(&side, &now) == SMP2P_DID_AGREE && rings == 1, "no answer they would not understand");
	CHECK(smp2p_ours(&side, &now) && now.version == 1, "our version word: %#x", now.version);
	phone(true);
	theirs()->version = 2 | 1 << 8;
	smp2p_find_ours(&side);
	smp2p_fill(&side, words, 1);
	smp2p_theirs(&side, &now);
	CHECK(smp2p_listen(&side, &now) == 0 && !side.agreed, "another version is not agreed with");
}

static enum smp2p_stop
ask(uint32_t *state)
{
	uint64_t took;

	return smp2p_ask_to_stop(&side, 40, state, &took);
}

static void
stops(void)
{
	uint32_t state;

	for (unsigned i = 0; i < 3; i++) {
		phone(true);
		smp2p_find_ours(&side);
		smp2p_fill(&side, words, 2);
		side.ours = 0;                          /* (as when a kernel before this one made it) */
		when_asked = i;
		CHECK(ask(&state) == (i == STOPS ? SMP2P_STOP_ACKNOWLEDGED : SMP2P_STOP_SILENT), "way %u, their word %#x", i, state);
		CHECK(asked == 1 && taken_back == 1 && seen.entry[1].value == 3, "way %u: asked %u, taken back %u", i, asked, taken_back);
		CHECK(!(state & DSP_FATAL) == (i != DIES), "way %u: their word %#x", i, state);
	}
	phone(true);
	smp2p_find_ours(&side);
	smp2p_fill(&side, words, 2);
	CHECK(smp2p_stopped(ask(&state)) && ask(&state) == SMP2P_STOP_WAS && asked == 1, "asked once only");
}

static void
not_asked(void)
{
	uint32_t state;

	phone(false);
	CHECK(ask(&state) == SMP2P_STOP_NO_ITEM, "no item of ours");
	phone(true);
	CHECK(ask(&state) == SMP2P_STOP_NO_ITEM, "one that nobody filled in");
	smp2p_find_ours(&side);
	smp2p_fill(&side, &words[1], 1);
	CHECK(ask(&state) == SMP2P_STOP_NO_ITEM, "one without that word");
	smp2p_fill(&side, words, 1);
	theirs()->entry[1].value = 0;
	CHECK(ask(&state) == SMP2P_STOP_NOT_UP, "not up");
	theirs()->entry[1].value = DSP_READY | DSP_FATAL;
	CHECK(ask(&state) == SMP2P_STOP_NOT_UP && state == (DSP_READY | DSP_FATAL), "it has given up");
	theirs()->valid = 1;
	CHECK(ask(&state) == SMP2P_STOP_NO_STATE, "no word to answer in");
	theirs()->magic = 0;
	CHECK(ask(&state) == SMP2P_STOP_NO_STATE, "nothing of theirs");
	CHECK(asked == 0, "asked %u times", asked);
	for (int how = SMP2P_STOP_NO_ITEM; how <= SMP2P_STOP_SILENT; how++) {
		CHECK(strlen(smp2p_stop_text(how)) > 10, "outcome %d has words", how);
	}
}

/* what they wrote is not trusted in the log either: a count past sixteen, names without an end or of other letters */
static void
text(void)
{
	char line[640], small[8];
	struct smp2p now;

	phone(false);
	memset(theirs()->entry, 0x1b, sizeof(theirs()->entry));
	theirs()->valid = 0xffff;
	CHECK(smp2p_theirs(&side, &now), "read");
	smp2p_text(&now, line, sizeof(line));
	CHECK(strchr(line, 0x1b) == NULL && strlen(line) < sizeof(line), "\"%s\"", line);
	smp2p_text(&now, small, sizeof(small));
	CHECK(strlen(small) == 7, "a short line is ended");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "filled", filled }, { "restarts", restarts }, { "features", features }, { "stops", stops }, { "not_asked", not_asked },
		{ "text", text },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-12s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
