/*
 * The way to the always-on processor the drivers share (bsd/dev/board/soc/aop_mailbox.h), by itself, against a model of that
 * processor: it looks at the message memory when its doorbell is rung, as the real one does, and acknowledges what it
 * finds there -- or not, at each place where it can fall silent.
 *
 *   aop_mailbox_test SCENARIO
 */
#include "fakekernel.h"

#define AT              0x0c300000u
#define SIZE            0x400u
#define DOORBELLS       0x00408000u
#define BOX             0x100u

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static uint32_t memory[SIZE / 4];
static unsigned rings, taken, elsewhere;
static char heard[4][64];
static enum { ANSWERS, NO_LINK, NO_CHANNEL, CHANNEL_UNSEEN, TAKES_NOTHING } silent;

#define WORD(offset)    memory[(offset) / 4]
#define UP              0x0000ffffu
#define DOWN            0xffff0000u

/* the doorbell is rung: the always-on processor looks */
static void
rung(void)
{
	rings++;
	if (WORD(0x24) == UP && silent != NO_LINK) {
		WORD(0x28) = UP;                /* our link, acknowledged */
	}
	if (WORD(0x2c) == UP && silent != NO_CHANNEL) {
		WORD(0x14) = UP;                /* its channel, raised when ours is */
		if (silent != CHANNEL_UNSEEN) {
			WORD(0x30) = UP;
		}
	}
	if (WORD(BOX) != 0 && silent != TAKES_NOTHING && taken < 4) {
		memcpy(heard[taken++], &memory[BOX / 4 + 1], 64);
		WORD(BOX) = 0;
	}
}

static uint32_t
rd(vm_offset_t address)
{
	if (address >= AT && address < AT + SIZE && !(address & 3)) {
		return WORD(address - AT);
	}
	elsewhere++;
	return 0;
}

static void
wr(vm_offset_t address, uint32_t value)
{
	if (address == DOORBELLS + 0x0c && value == 0) {
		rung();
	} else if (address >= AT + 0x10 && address < AT + SIZE && !(address & 3)) {
		WORD(address - AT) = value;
	} else {
		elsewhere++;
	}
}

#include "board/aop_mailbox.h"

static struct aop_mailbox mailbox;

/* the memory as the boot chain leaves it: described, their link up, nothing of ours */
static void
phone(void)
{
	WORD(0x00) = 0x4d41494c;
	WORD(0x04) = 1;
	WORD(0x0c) = UP;
	WORD(0x24) = WORD(0x2c) = DOWN;
	WORD(0x34) = 0x80;
	WORD(0x38) = BOX;
	mailbox = (struct aop_mailbox){ .at = AT, .size = SIZE, .doorbells = DOORBELLS };
	fake_delay_divisor = 1000;
}

static void
open_and_send(void)
{
	const char *on = "{class: image, res: load_state, name: adsp, val: on}";
	bool was = true;

	phone();
	CHECK(aop_send(&mailbox, on) != NULL && rings == 0, "nothing is sent into a mailbox that is not open");
	CHECK(aop_open(&mailbox, &was) == NULL && !was && mailbox.box == BOX, "opened");
	CHECK(WORD(0x10) == UP && WORD(0x18) == UP && rings == 3, "their link and channel acknowledged, three rings: %u", rings);
	CHECK(aop_send(&mailbox, on) == NULL && taken == 1 && strcmp(heard[0], on) == 0, "the message arrives as it was: \"%s\"", heard[0]);
	rings = 0;
	mailbox.box = 0;
	CHECK(aop_open(&mailbox, &was) == NULL && was && mailbox.box == BOX && rings == 0, "found open, and left so");
	CHECK(elsewhere == 0, "%u accesses where nothing is", elsewhere);
}

/* at each place where the other side can fall silent: said, and what was ours taken down again */
static void
silences(void)
{
	static const struct { int kind; const char *says; } at[] = {
		{ NO_LINK, AOP_SAYS_NO_LINK }, { NO_CHANNEL, AOP_SAYS_NO_CHANNEL }, { CHANNEL_UNSEEN, AOP_SAYS_CHANNEL_UNSEEN },
	};

	for (unsigned i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
		const char *says;
		bool was;

		memset(memory, 0, sizeof(memory));
		phone();
		silent = at[i].kind;
		says = aop_open(&mailbox, &was);
		CHECK(says != NULL && strcmp(says, at[i].says) == 0, "silence %u: %s", i, says ? says : "opened");
		CHECK(WORD(0x24) == DOWN && WORD(0x2c) == DOWN && mailbox.box == 0, "silence %u: our link %#x, channel %#x", i, WORD(0x24),
		    WORD(0x2c));
	}
	/* and once it answers again, the same mailbox opens */
	memset(memory, 0, sizeof(memory));
	phone();
	silent = ANSWERS;
	CHECK(aop_open(&mailbox, &(bool){ false }) == NULL, "opened after all");
}

static void
not_taken(void)
{
	const char *says;

	phone();
	CHECK(aop_open(&mailbox, &(bool){ false }) == NULL, "opened");
	silent = TAKES_NOTHING;
	says = aop_send(&mailbox, "{a}");
	CHECK(says != NULL && strcmp(says, AOP_SAYS_NOT_TAKEN) == 0 && WORD(BOX) == 0, "nobody took it: taken back");
	WORD(BOX) = 64;                         /* (another's message is in the box) */
	rings = 0;
	says = aop_send(&mailbox, "{b}");
	CHECK(says != NULL && strcmp(says, AOP_SAYS_FULL) == 0 && rings == 0 && WORD(BOX) == 64, "not written over");
}

static void
descriptions(void)
{
	static const struct { uint32_t offset, value; } wrong[] = {
		{ 0x00, 0 }, { 0x04, 2 }, { 0x38, 0 }, { 0x38, 0x3a }, { 0x38, 0x400 }, { 0x38, 0xfffffffc }, { 0x34, 0x40 },
		{ 0x34, 0xffffffff }, { 0x34, 0x301 },
	};

	for (unsigned i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
		bool was;

		memset(memory, 0, sizeof(memory));
		phone();
		WORD(wrong[i].offset) = wrong[i].value;
		CHECK(aop_open(&mailbox, &was) != NULL && rings == 0 && WORD(0x24) == DOWN, "word %#x = %#x: believed", wrong[i].offset,
		    wrong[i].value);
	}
}

/* a message is 63 letters and a zero at most */
static void
long_text(void)
{
	char text[200];

	phone();
	memset(text, 'a', sizeof(text) - 1);
	text[sizeof(text) - 1] = 0;
	WORD(BOX + 4 + 64) = 0x5a5a5a5a;
	CHECK(aop_open(&mailbox, &(bool){ false }) == NULL && aop_send(&mailbox, text) == NULL, "sent");
	CHECK(strnlen(heard[0], 64) == 63 && WORD(BOX + 4 + 64) == 0x5a5a5a5a, "cut, ended, and nothing written behind it");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "open_and_send", open_and_send }, { "silences", silences }, { "not_taken", not_taken }, { "descriptions", descriptions },
		{ "long_text", long_text },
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
			fprintf(stderr, "%-16s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
