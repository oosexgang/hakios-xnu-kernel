/*
 * The GLINK engine (bsd/dev/board/soc/glink.c) by itself, with the other processor played here against the same two queues in
 * a shared memory: what it opens, promises and sends reaches the driver's side whole and in order, what we send goes into an
 * intent that fits, and nothing it writes -- marks, lengths, numbers, names -- does more than end the reading of its queue.
 * The last scenario has it write at random.
 *
 *   glink_test SCENARIO
 */
#include <unistd.h>
#include "fakekernel.h"

extern char log_text[];

#define SIZE            0x20000u
#define PARTITION       0x1000u
#define DOORBELLS       0x00408000u
#define CLIENT          3u
#define OURS_SIZE       0x1000u
#define THEIRS_SIZE     0x2000u

static _Alignas(8) uint8_t bytes[SIZE];
static unsigned rings;

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

uint32_t
darwin_test_rd(vm_offset_t address)
{
	uint32_t value;

	if (address < (vm_offset_t)bytes || address + 4 > (vm_offset_t)bytes + SIZE) {
		CHECK(false, "a read outside the shared memory: %#lx", (unsigned long)address);
		return 0;
	}
	memcpy(&value, (void *)address, 4);
	return value;
}

void
darwin_test_wr(vm_offset_t address, uint32_t value)
{
	if (address == DOORBELLS + 0x0c) {
		CHECK(value == CLIENT << 16, "another's doorbell: %#x", value);
		rings++;
	} else if (address < (vm_offset_t)bytes || address + 4 > (vm_offset_t)bytes + SIZE) {
		CHECK(false, "a write outside the shared memory: %#lx", (unsigned long)address);
	} else {
		memcpy((void *)address, &value, 4);
	}
}

#define KERNEL 1
#define DARWIN_MMIO_TEST 1
#include "board/glink.c"

/* ---- the link, and the other side ------------------------------------------------------------------------- */

enum { A, B, CHANNELS };
static struct glink_channel channels[CHANNELS] = {
	[A] = { .name = "IPCRTR", .ours = 1, .intents = { { 0x100, 3 }, { 0x400, 1 } } },
	[B] = { .name = "second", .ours = 2, .intents = { { 0x40, 2 } } },
};
static struct fake_lock lock = { PTHREAD_MUTEX_INITIALIZER };
/* the log, as a driver keeps it */
static int __printflike(1, 2)
say(const char *format, ...)
{
	char text[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(text, sizeof(text), format, list);
	va_end(list);
	for (const char *c = text; *c != 0; c++) {
		loader_log_putc(*c);
	}
	return length;
}

static struct glink_link line = { .who = "test", .say = say, .us = 0, .them = 2, .client = CLIENT, .lock = &lock, .channel = channels,
	                          .channels = CHANNELS, .doorbells = DOORBELLS };
static uint32_t descriptor_at, ours_at, theirs_at;

static uint32_t
word(uint32_t at)
{
	uint32_t value;

	memcpy(&value, bytes + at, 4);
	return value;
}

static void
word_set(uint32_t at, uint32_t value)
{
	memcpy(bytes + at, &value, 4);
}

static uint32_t
item(uint16_t number, uint32_t size)
{
	struct smem_partition header;
	struct smem_entry entry = { .canary = SMEM_CANARY, .item = number, .size = size };
	uint32_t at;

	memcpy(&header, bytes + PARTITION, sizeof(header));
	at = PARTITION + header.free_uncached;
	memcpy(bytes + at, &entry, sizeof(entry));
	header.free_uncached += (uint32_t)sizeof(entry) + size;
	memcpy(bytes + PARTITION, &header, sizeof(header));
	return at + (uint32_t)sizeof(entry);
}

static void
phone(void)
{
	const struct smem_table table = { .magic = "$TOC", .version = 1, .count = 1 };
	const struct smem_table_entry entry = { .offset = PARTITION, .size = 0x8000, .host0 = 0, .host1 = 2, .cacheline = 64 };
	const struct smem_partition header = { .magic = "$PRT", .host0 = 0, .host1 = 2, .size = 0x8000, .free_uncached = sizeof(header),
		                               .free_cached = 0x8000 };

	memset(bytes, 0, SIZE);
	memcpy(bytes + SIZE - 0x1000, &table, sizeof(table));
	memcpy(bytes + SIZE - 0x1000 + sizeof(table), &entry, sizeof(entry));
	memcpy(bytes + PARTITION, &header, sizeof(header));
	descriptor_at = item(GLINK_ITEM_DESCRIPTOR, 32);
	ours_at = item(GLINK_ITEM_OUR_QUEUE, OURS_SIZE);
	theirs_at = item(GLINK_ITEM_THEIR_QUEUE, THEIRS_SIZE);
	line.area = (struct darwin_smem){ bytes, SIZE };
	fake_delay_divisor = 1000;
	rings = 0;
}

static void
says(uint16_t command, uint16_t param1, uint32_t param2, const void *more, uint32_t length)
{
	const struct glink_message message = { command, param1, param2 };
	uint32_t head = word(descriptor_at + GLINK_THEIR_HEAD);

	CHECK(glink_queue_room(head, word(descriptor_at + GLINK_THEIR_TAIL), THEIRS_SIZE) >= ((sizeof(message) + length + 7) & ~7u),
	    "(the test's queue is full)");
	head += glink_queue_put(bytes + theirs_at, THEIRS_SIZE, head, &message, sizeof(message), more, length);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	word_set(descriptor_at + GLINK_THEIR_HEAD, head % THEIRS_SIZE);
}

static void
opens(uint16_t number, const char *name)
{
	char padded[64] = { 0 };

	strlcpy(padded, name, sizeof(padded));
	says(GLINK_OPEN, number, (uint32_t)strlen(name) + 1, padded, ((uint32_t)strlen(name) + 8) & ~7u);
}

static void
promises(uint16_t number, uint32_t size, uint32_t id)
{
	says(GLINK_INTENT, number, 1, (const uint32_t[]){ size, id }, 8);
}

static void
sends(uint16_t number, uint32_t intent, const void *data, uint32_t length, uint32_t left)
{
	uint8_t more[0x800] = { 0 };

	memcpy(more, (const uint32_t[]){ length, left }, 8);
	memcpy(more + 8, data, length);
	says(left ? GLINK_DATA_MORE : GLINK_DATA, number, intent, more, 8 + length);
}

/* our messages taken out of our queue: how many of each command, the last of each, and the last data */
static unsigned counts[16];
static struct glink_message last_of[16];
static uint8_t data_heard[0x1000];
static uint32_t data_length;

static void
reads(void)
{
	uint32_t tail = word(descriptor_at + GLINK_OUR_TAIL);

	memset(counts, 0, sizeof(counts));
	while (tail != word(descriptor_at + GLINK_OUR_HEAD)) {
		struct glink_message message;
		uint32_t piece[2] = { 0, 0 };

		glink_queue_peek(bytes + ours_at, OURS_SIZE, tail, 0, &message, sizeof(message));
		if (message.command == GLINK_DATA) {
			glink_queue_peek(bytes + ours_at, OURS_SIZE, tail, 8, piece, sizeof(piece));
			data_length = piece[0];
			glink_queue_peek(bytes + ours_at, OURS_SIZE, tail, 16, data_heard, piece[0]);
		}
		counts[message.command & 15]++;
		last_of[message.command & 15] = message;
		tail = glink_queue_after(tail, (uint32_t)glink_message_length(&message, piece[0]), OURS_SIZE);
	}
	word_set(descriptor_at + GLINK_OUR_TAIL, tail);
}

/* everything taken in; a packet that is not expected is a failure */
static void
pumped(void)
{
	unsigned from;

	CHECK(darwin_glink_receive(&line, &from) == NULL, "a packet out of nowhere");
}

static void
packet_is(unsigned from, const void *data, uint32_t length)
{
	unsigned channel = CHANNELS;
	struct glink_packet *packet = darwin_glink_receive(&line, &channel);

	CHECK(packet != NULL && channel == from && packet->length == length && memcmp(packet->data, data, length) == 0,
	    "a packet of %u bytes on channel %u: %u on %u", length, from, packet ? packet->length : 0, channel);
	if (packet != NULL) {
		darwin_glink_free(packet);
	}
}

/* the versions, and both channels open: theirs are 7 and 1, so that 1 is one thing on our side and another on theirs */
static void
linked(void)
{
	phone();
	CHECK(darwin_glink_reset(&line) && darwin_glink_find(&line), "the items");
	darwin_glink_start(&line);
	says(GLINK_VERSION, 1, 1, NULL, 0);
	says(GLINK_VERSION_ACK, 1, 1, NULL, 0);
	opens(7, "IPCRTR");
	opens(1, "second");
	pumped();
	reads();
	CHECK(line.agreed && counts[GLINK_VERSION] == 1 && counts[GLINK_VERSION_ACK] == 1, "the versions");
	CHECK(counts[GLINK_OPEN] == 2 && counts[GLINK_OPEN_ACK] == 2 && counts[GLINK_INTENT] == 0, "opened from our side, no intents yet");
	says(GLINK_OPEN_ACK, 1, 0, NULL, 0);
	says(GLINK_OPEN_ACK, 2, 0, NULL, 0);
	pumped();
	reads();
	CHECK(channels[A].open && channels[B].open && counts[GLINK_INTENT] == 6, "open, our six intents told: %u", counts[GLINK_INTENT]);
}

/* ---- scenarios --------------------------------------------------------------------------------------------- */

static void
both_ways(void)
{
	uint8_t data[0x200];

	for (unsigned i = 0; i < sizeof(data); i++) {
		data[i] = (uint8_t)(i * 7);
	}
	linked();
	opens(9, "glink_ssr");
	pumped();
	CHECK(strcmp(line.others[0], "glink_ssr") == 0, "one nobody here speaks: kept for the log");
	for (unsigned round = 0; round < 200; round++) {        /* (round the ends of both queues many times) */
		const uint32_t length = 1 + (round * 37) % 0x100;

		sends(7, 1 + round % 3, data, length, 0);
		packet_is(A, data, length);
		promises(7, 0x100, 5);
		CHECK(darwin_glink_send(&line, A, data, length) == 0, "round %u: sent", round);
		reads();
		CHECK(counts[GLINK_DATA] == 1 && last_of[GLINK_DATA].param1 == 1 && last_of[GLINK_DATA].param2 == 5 &&
		    data_length == length && memcmp(data_heard, data, length) == 0, "round %u: what we sent", round);
		CHECK(counts[GLINK_DONE_REUSE] == 1 && last_of[GLINK_DONE_REUSE].param2 == 1 + round % 3, "round %u: the intent back", round);
		if (failures) {
			return;
		}
	}
	/* three pieces, with another channel's packet in between */
	sends(7, 4, data, 0x80, 0x180);
	sends(1, 1, data + 5, 0x20, 0);
	sends(7, 4, data + 0x80, 0x80, 0x100);
	sends(7, 4, data + 0x100, 0x100, 0);
	packet_is(A, data, 0x200);
	packet_is(B, data + 5, 0x20);
	says(GLINK_READ_NOTIFY, 0, 0, NULL, 0);
	rings = 0;
	pumped();
	CHECK(rings == 1, "a ring when asked for one");
}

/* what we send goes into the smallest of their intents that fits; a full one is not used before it is given back */
static void
intents_chosen(void)
{
	static const uint8_t data[0x400];

	linked();
	promises(7, 0x400, 10);
	promises(7, 0x80, 11);
	promises(7, 0x100, 12);
	CHECK(darwin_glink_send(&line, A, data, 0x90) == 0, "sent");
	reads();
	CHECK(last_of[GLINK_DATA].param2 == 12, "the smallest that fits: %u", last_of[GLINK_DATA].param2);
	CHECK(darwin_glink_send(&line, A, data, 0x90) == 0, "sent");
	reads();
	CHECK(last_of[GLINK_DATA].param2 == 10, "the next one free: %u", last_of[GLINK_DATA].param2);
	says(GLINK_DONE_REUSE, 7, 12, NULL, 0);
	CHECK(darwin_glink_send(&line, A, data, 0x90) == 0, "sent");
	reads();
	CHECK(last_of[GLINK_DATA].param2 == 12, "one given back: %u", last_of[GLINK_DATA].param2);
	/* taken back for good, and a refusal of another */
	says(GLINK_DONE, 7, 12, NULL, 0);
	says(GLINK_DONE, 7, 10, NULL, 0);
	says(GLINK_INTENT_REQUEST_ACK, 7, 0, NULL, 0);
	pumped();
	CHECK(darwin_glink_send(&line, A, data, OURS_SIZE) == EMSGSIZE, "never, if it cannot fit our queue");
}

/* an intent told again has one place, wherever a free one is */
static void
intent_told_again(void)
{
	unsigned known = 0, size = 0;

	linked();
	promises(7, 0x100, 5);
	promises(7, 0x100, 6);
	says(GLINK_DONE, 7, 5, NULL, 0);
	promises(7, 0x40, 6);
	pumped();
	for (unsigned n = 0; n < countof(channels[A].their_intents); n++) {
		if (channels[A].their_intents[n].there) {
			known++;
			size = channels[A].their_intents[n].size;
		}
	}
	CHECK(known == 1 && size == 0x40, "known %u times, at %#x", known, size);
}

/* more than fits an intent: let go of to its end, the intent given back, and the next packet is whole */
static void
too_much(void)
{
	uint8_t data[0x200] = { 1, 2, 3 };

	linked();
	sends(7, 1, data, 0x80, 0x180);
	sends(7, 1, data, 0x100, 0x80);
	sends(7, 1, data, 0x80, 0);
	pumped();
	reads();
	CHECK(counts[GLINK_DONE_REUSE] == 1 && last_of[GLINK_DONE_REUSE].param2 == 1, "given back, once, at its end");
	sends(7, 1, data, 3, 0);
	packet_is(A, data, 3);
	sends(7, 5, data, 3, 0);                        /* (we have promised four there) */
	sends(3, 1, data, 3, 0);
	pumped();
	CHECK(!line.broken, "one for nobody is dropped, and the reading goes on");
}

/* our queue full: the answers wait, in order, and go before anything else once there is room */
static void
no_room(void)
{
	uint8_t data[4] = { 1 };

	linked();
	word_set(descriptor_at + GLINK_OUR_TAIL, glink_queue_after(word(descriptor_at + GLINK_OUR_HEAD), 24, OURS_SIZE));
	for (unsigned i = 0; i < 4; i++) {
		sends(1, 1 + i % 2, data, 4, 0);
		packet_is(B, data, 4);
	}
	CHECK(line.pending_count == 3 && line.pending_lost == 0, "one fits, three wait: %u", line.pending_count);
	word_set(descriptor_at + GLINK_OUR_TAIL, word(descriptor_at + GLINK_OUR_HEAD));
	pumped();
	reads();
	CHECK(counts[GLINK_DONE_REUSE] == 3 && line.pending_count == 0 && last_of[GLINK_DONE_REUSE].param2 == 2, "and then go: %u",
	    counts[GLINK_DONE_REUSE]);
}

/* closed and opened again by them: a new session, with its own intents, in the same buffers */
static void
reopened(void)
{
	const uint8_t *buffer;

	linked();
	buffer = channels[A].our_intents[0].data;
	promises(7, 0x100, 5);
	for (unsigned session = 2; session < 5; session++) {
		says(GLINK_CLOSE, 7, 0, NULL, 0);
		pumped();
		reads();
		CHECK(!channels[A].open && counts[GLINK_CLOSE] == 1 && counts[GLINK_CLOSE_ACK] == 1, "closed both ways");
		CHECK(darwin_glink_send(&line, A, "x", 1) == ENOTCONN, "nothing is sent into it");
		opens((uint16_t)(7 + session), "IPCRTR");
		says(GLINK_OPEN_ACK, 1, 0, NULL, 0);
		pumped();
		reads();
		CHECK(channels[A].open && channels[A].openings == session && counts[GLINK_INTENT] == 4, "session %u: our intents told again: %u",
		    session, counts[GLINK_INTENT]);
		CHECK(channels[A].our_intents[0].data == buffer && !channels[A].their_intents[0].there, "our buffers kept, their promises not");
		promises((uint16_t)(7 + session), 0x100, 1);
		CHECK(darwin_glink_send(&line, A, "x", 1) == 0, "session %u: sent", session);
		word_set(descriptor_at + GLINK_OUR_TAIL, word(descriptor_at + GLINK_OUR_HEAD));
		says(GLINK_OPEN, (uint16_t)(7 + session), 0, NULL, 0);    /* (a channel without a name: nobody's) */
		pumped();
		says(GLINK_CLOSE, 99, 0, NULL, 0);
		pumped();
		reads();
		/* for the next round: their number is 7 again */
		channels[A].theirs = 7;
	}
}

static void *
sender(void *parameter)
{
	*(int *)parameter = darwin_glink_send(&line, A, "waiting", 8);
	return NULL;
}

/* whoever waits for an intent returns at once when the other side has died, and a link that is down stays silent */
static void
given_up(void)
{
	pthread_t thread;
	uint8_t data[4] = { 0 };
	int error = -1;

	linked();
	fake_delay_divisor = 1;
	pthread_create(&thread, NULL, sender, &error);
	usleep(30000);
	CHECK(error == -1, "it waits");
	darwin_glink_give_up(&line);
	pthread_join(thread, NULL);
	CHECK(error == ENOTCONN, "and returns: %d", error);
	sends(7, 1, data, 4, 0);
	sends(7, 2, data, 4, 0);
	packet_is(A, data, 4);                          /* (what it said last is still read) */
	darwin_glink_down(&line);
	CHECK(channels[A].first == NULL && !channels[A].open && darwin_glink_room(&line) == 0, "nothing is left");
	says(GLINK_VERSION, 1, 1, NULL, 0);
	reads();
	pumped();
	reads();
	CHECK(counts[GLINK_VERSION_ACK] == 0, "a link that is down answers nothing");
}

/* messages that cannot be: each ends the reading, and nothing else */
static void
not_believed(void)
{
	static const struct { uint16_t command; uint32_t param2; } wrong[] = {
		{ GLINK_OPEN, 0xfffffff8 }, { GLINK_INTENT, 0x20000000 }, { GLINK_INTENT, THEIRS_SIZE / 8 }, { 10, 0 }, { 16, 0 }, { 0xffff, 1 },
	};

	for (unsigned i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
		linked();
		says(wrong[i].command, 7, wrong[i].param2, NULL, 0);
		pumped();
		CHECK(line.broken, "message %u: believed", i);
		CHECK(darwin_glink_send(&line, A, "x", 1) == ENOTCONN, "message %u: and nothing is sent", i);
	}
	linked();
	says(GLINK_DATA, 7, 1, (const uint32_t[]){ 0xfffffff0, 0 }, 8);
	pumped();
	CHECK(line.broken, "a piece of 4 GB");
	/* marks outside the queue: nothing to read, no room to write */
	linked();
	word_set(descriptor_at + GLINK_THEIR_HEAD, THEIRS_SIZE);
	pumped();
	word_set(descriptor_at + GLINK_OUR_TAIL, 0xfffffff0);
	CHECK(darwin_glink_room(&line) == 0, "no room in a queue without a tail");
	/* items that are not there, or too small */
	phone();
	memset(bytes + ours_at - 16, 0, 16);
	CHECK(!darwin_glink_find(&line), "a queue that is missing");
	memset(bytes + PARTITION, 0, 64);
	CHECK(!darwin_glink_reset(&line) && !darwin_glink_find(&line), "no partition at all");
}

/* names that are not text do not reach the log as they are */
static void
names(void)
{
	linked();
	opens(20, "\033[2J\007evil");
	opens(21, "a name longer than the thirty-two there are");
	pumped();
	for (const char *c = log_text; *c != 0; c++) {
		if (*c != '\n' && (*c < 0x20 || *c > 0x7e)) {
			CHECK(false, "a byte %#x in the log", (uint8_t)*c);
			break;
		}
	}
	CHECK(strlen(line.others[1]) == GLINK_NAME_MAX, "cut: \"%s\"", line.others[1]);
}

static uint32_t seed = 12345;

static uint32_t
any(uint32_t below)
{
	seed = seed * 1103515245 + 12345;
	return (seed >> 8) % below;
}

/* the other side writes at random: whole messages with any numbers in them, half ones, and its marks moved */
static void
at_random(void)
{
	unsigned from, broken = 0;

	for (unsigned round = 0; round < 400 && failures == 0; round++) {
		linked();
		line.trace = 0;
		for (unsigned i = 0; i < 60; i++) {
			uint8_t more[0x180];
			struct glink_packet *packet;
			uint16_t command = (uint16_t)any(16);
			uint32_t length = any(sizeof(more) / 8) * 8, param2 = any(12);

			for (unsigned b = 0; b < sizeof(more); b++) {
				more[b] = (uint8_t)any(256);
			}
			if (command == 10) {
				command = GLINK_DATA;
			}
			if (command == GLINK_INTENT) {
				length = param2 * 8;
			} else if (command == GLINK_OPEN) {
				length = (param2 + 7) & ~7u;
			} else if (command == GLINK_DATA || command == GLINK_DATA_MORE) {
				memcpy(more, (const uint32_t[]){ length < 8 ? 0 : length - 8, any(2) }, 8);
				length = length < 8 ? 8 : length;
			} else {
				length = 0;
			}
			if (any(200) == 0) {
				param2 = seed;                  /* (a count that is not what follows) */
			}
			if (glink_queue_room(word(descriptor_at + GLINK_THEIR_HEAD), word(descriptor_at + GLINK_THEIR_TAIL), THEIRS_SIZE) >
			    length + 32) {
				says(command, (uint16_t)(any(2) ? 7 : any(9)), param2, more, length);
			}
			if (any(300) == 0) {
				word_set(descriptor_at + (any(2) ? GLINK_THEIR_HEAD : GLINK_OUR_TAIL), any(THEIRS_SIZE + 64));
			}
			while ((packet = darwin_glink_receive(&line, &from)) != NULL) {
				CHECK(from < CHANNELS && packet->length <= GLINK_INTENT_MOST, "a packet of %u bytes on %u", packet->length, from);
				darwin_glink_free(packet);
			}
			word_set(descriptor_at + GLINK_OUR_TAIL, word(descriptor_at + GLINK_OUR_HEAD));
		}
		broken += line.broken;
		darwin_glink_down(&line);
	}
	CHECK(broken > 0 && broken < 400, "some of them end it: %u of 400", broken);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "both_ways", both_ways }, { "intents_chosen", intents_chosen }, { "intent_told_again", intent_told_again },
		{ "too_much", too_much }, { "no_room", no_room }, { "reopened", reopened }, { "given_up", given_up },
		{ "not_believed", not_believed }, { "names", names }, { "at_random", at_random },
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
			fprintf(stderr, "%-18s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
