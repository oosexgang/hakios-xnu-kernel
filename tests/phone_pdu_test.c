/*
 * Text messages read and written (modem-engine/ios/phone/phone_pdu.h): TPDUs as 3GPP TS 23.040 has them.
 *
 *   phone_pdu_test SCENARIO
 */
#include <stdio.h>
#include <stdlib.h>
#include "../modem-engine/ios/phone/phone_pdu.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static size_t
bytes(const char *hex, uint8_t *to)
{
	size_t n = 0;

	for (; hex[0] != 0 && hex[1] != 0; hex += 2) {
		const char pair[] = { hex[0], hex[1], 0 };

		to[n++] = (uint8_t)strtoul(pair, NULL, 16);
	}
	return n;
}

static bool
same(const uint16_t *text, size_t length, const char *ascii)
{
	if (length != strlen(ascii)) {
		return false;
	}
	for (size_t i = 0; i < length; i++) {
		if (text[i] != (uint8_t)ascii[i]) {
			return false;
		}
	}
	return true;
}

/* the message every description of the format begins with: "hellohello" from +46708251358 */
static void
known(void)
{
	uint8_t tpdu[200];
	size_t n = bytes("040B916407281553F800009930925161958003C16010", tpdu);
	struct phone_sms sms;

	CHECK(phone_sms_read(tpdu, n, &sms) && same(sms.sender, sms.sender_length, "+46708251358"), "the sender: %u", sms.sender_length);
	CHECK(sms.year == 2099 && sms.month == 3 && sms.day == 29 && sms.hour == 15 && sms.minute == 16 && sms.second == 59 &&
	    sms.quarters == 8, "%d-%d-%d %d:%d:%d %d", sms.year, sms.month, sms.day, sms.hour, sms.minute, sms.second, sms.quarters);
	CHECK(sms.text_length == 3 && sms.text[0] == 'A' && sms.text[1] == 'A' && sms.text[2] == 'A', "%u: %x", sms.text_length, sms.text[0]);
	n = bytes("000B916407281553F80000993092516195800AE8329BFD4697D9EC37", tpdu);
	CHECK(phone_sms_read(tpdu, n, &sms) && same(sms.text, sms.text_length, "hellohello") && sms.parts == 1 && !sms.binary, "%u",
	    sms.text_length);
	for (size_t cut = 0; cut < n; cut++) {
		CHECK(!phone_sms_read(tpdu, cut, &sms), "cut at %zu", cut);
	}
}

/* a bank's: a name for a sender, UCS-2, and west of Greenwich */
static void
named(void)
{
	/* "Monobank" in septets, 14 half bytes; the text: U+041A U+043E U+0434 */
	uint8_t tpdu[200], name[8] = { 0 };
	struct phone_sms sms;
	size_t n;

	for (unsigned i = 0; i < 8; i++) {
		phone_put_septet(name, i, (uint8_t)"Monobank"[i]);
	}
	n = bytes("000ED0", tpdu);
	memcpy(tpdu + n, name, 7);
	n += 7;
	n += bytes("000862210332958429" "06041A043E0434", tpdu + n);
	CHECK(phone_sms_read(tpdu, n, &sms) && same(sms.sender, sms.sender_length, "Monobank"), "%u", sms.sender_length);
	CHECK(sms.text_length == 3 && sms.text[0] == 0x41a && sms.text[1] == 0x43e && sms.text[2] == 0x434, "%u", sms.text_length);
	CHECK(sms.year == 2026 && sms.month == 12 && sms.day == 30 && sms.hour == 23 && sms.minute == 59 && sms.second == 48 &&
	    sms.quarters == -12, "%d-%d-%d, %d", sms.year, sms.month, sms.day, sms.quarters);
}

/* what is written is read again as a DELIVER would be: the same user data, parts in order, nothing cut in two */
static unsigned
there_and_back(const uint16_t *text, size_t length, const char *number)
{
	struct phone_split split;
	uint8_t tpdu[PHONE_TPDU_MAX], deliver[220];
	uint16_t whole[2000];
	size_t have = 0, n;
	unsigned parts = 0;

	CHECK(phone_split_begin(&split, text, length, 0x5a), "%zu units", length);
	while ((n = phone_sms_write(&split, number, tpdu)) != 0) {
		const size_t address = 4 + (tpdu[2] + 1u) / 2;
		struct phone_sms sms;
		size_t at = 0;

		CHECK(n <= 164 && (tpdu[0] & 3) == 1, "%zu bytes", n);
		deliver[at++] = tpdu[0] & 0x40;
		memcpy(deliver + at, tpdu + 2, address - 2);
		at += address - 2;
		memcpy(deliver + at, tpdu + address, 2);
		at += 2;
		at += bytes("62210332958480", deliver + at);
		memcpy(deliver + at, tpdu + address + 2, n - address - 2);
		at += n - address - 2;
		CHECK(phone_sms_read(deliver, at, &sms) && same(sms.sender, sms.sender_length, number), "read again");
		parts++;
		CHECK(sms.part == parts && sms.parts == split.parts && (split.parts == 1 || sms.reference == 0x5a), "part %u of %u", sms.part, sms.parts);
		CHECK(sms.text_length == 0 || (sms.text[0] & 0xfc00) != 0xdc00, "half a character");
		memcpy(whole + have, sms.text, sms.text_length * 2);
		have += sms.text_length;
	}
	CHECK(parts == split.parts && have == length && memcmp(whole, text, length * 2) == 0, "%u parts, %zu of %zu units", parts, have, length);
	return parts;
}

static void
written(void)
{
	uint16_t text[1200];
	struct phone_split split;
	uint8_t tpdu[PHONE_TPDU_MAX], as_it_should[64];
	uint16_t hello[10];
	size_t n;

	for (unsigned i = 0; i < 10; i++) {
		hello[i] = (uint8_t)"hellohello"[i];
	}
	CHECK(phone_split_begin(&split, hello, 10, 0), "one");
	n = phone_sms_write(&split, "+46708251358", tpdu);
	CHECK(n == bytes("01000B916407281553F800000AE8329BFD4697D9EC37", as_it_should) && memcmp(tpdu, as_it_should, n) == 0, "%zu bytes", n);
	CHECK(phone_sms_write(&split, "+46708251358", tpdu) == 0, "no more");
	for (unsigned i = 0; i < 1200; i++) {
		text[i] = (uint16_t)('a' + i % 26);
	}
	CHECK(there_and_back(text, 0, "112") == 1 && there_and_back(text, 160, "+380441234567") == 1 && there_and_back(text, 161, "0441234567") == 2 &&
	    there_and_back(text, 306, "1") == 2 && there_and_back(text, 307, "1") == 3, "how many go into one");
	for (unsigned i = 0; i < 1200; i += 3) {
		text[i] = 0x20ac;               /* two septets each */
	}
	for (size_t length = 100; length < 500; length++) {
		there_and_back(text, length, "*100#");
	}
	for (unsigned i = 0; i < 1200; i += 2) {
		text[i] = 0xd83d;               /* a character of two units */
		text[i + 1] = 0xde00;
	}
	CHECK(there_and_back(text, 70, "1") == 1 && there_and_back(text, 72, "1") == 2, "wide");
	for (size_t length = 2; length < 600; length += 2) {
		there_and_back(text, length, "+1");
	}
	CHECK(phone_split_begin(&split, hello, 10, 0) && phone_sms_write(&split, "Monobank", tpdu) == 0, "a name is no number");
	CHECK(phone_split_begin(&split, hello, 10, 0) && phone_sms_write(&split, "+", tpdu) == 0, "nor is a plus");
}

/* a part of one, one for a program's port, and anything at all */
static void
odd(void)
{
	uint8_t tpdu[200];
	struct phone_sms sms;
	size_t n;

	n = bytes("440B916407281553F8000099309251619580" "0C" "060804ABCD0302" "C8329BFD06", tpdu);
	CHECK(phone_sms_read(tpdu, n, &sms) && sms.reference == 0xabcd && sms.parts == 3 && sms.part == 2, "%x %u/%u", sms.reference, sms.part, sms.parts);
	n = bytes("440B916407281553F8000499309251619580" "09" "0605040B8423F0" "0102", tpdu);
	CHECK(phone_sms_read(tpdu, n, &sms) && sms.binary && sms.text_length == 0, "for a port");
	n = bytes("440B916407281553F8000099309251619580" "0C" "050003AB0304" "C8329BFD06", tpdu);
	CHECK(phone_sms_read(tpdu, n, &sms) && sms.parts == 1, "part 4 of 3 is none");
	srand(1);
	for (unsigned round = 0; round < 300000; round++) {
		uint8_t *exact;

		n = (size_t)rand() % 177;
		exact = malloc(n + !n);
		for (size_t i = 0; i < n; i++) {
			exact[i] = (uint8_t)rand();
		}
		if (n > 2) {
			exact[0] &= 0x40;
			exact[1] %= 22;
		}
		if (phone_sms_read(exact, n, &sms)) {
			CHECK(sms.sender_length <= PHONE_SENDER_MAX && sms.text_length <= PHONE_TEXT_MAX && sms.part >= 1 && sms.part <= sms.parts,
			    "%u %u", sms.sender_length, sms.text_length);
		}
		free(exact);
	}
}

static void
numbers(void)
{
	char keys[16];

	CHECK(phone_number_keys("+380 (44) 123-45-67", keys, sizeof(keys)) && strcmp(keys, "+380441234567") == 0, "%s", keys);
	CHECK(phone_number_keys("tel:*100#", keys, sizeof(keys)) && strcmp(keys, "*100#") == 0, "%s", keys);
	CHECK(phone_number_keys("\xe2\x80\xaa+49\xc2\xa0" "30\xe2\x80\xac", keys, sizeof(keys)) && strcmp(keys, "+4930") == 0, "%s", keys);
	CHECK(!phone_number_keys("me@example.com", keys, sizeof(keys)) && !phone_number_keys("", keys, sizeof(keys)) &&
	    !phone_number_keys("+", keys, sizeof(keys)) && !phone_number_keys("1234567890123456", keys, sizeof(keys)), "none of these");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "known", known }, { "named", named }, { "written", written }, { "odd", odd }, { "numbers", numbers },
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
