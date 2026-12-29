/*
 * QMI messages read and written by hand (bsd/dev/board/soc/qmi_message.h): the bytes a known message is made of, what is written read
 * back, every way a length can lead out of a message, and a buffer too small by each number of bytes.
 *
 *   qmi_message_test
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "board/qmi_message.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* An answer with a result, a number, a pair and a list. In exactly `room' bytes of memory, so that one too many is found by the
 * checks of the compiler that has them, and by the byte behind here. */
static size_t
made(uint8_t *to, size_t room)
{
	struct qmi_writer w;

	qmi_write_begin(&w, to, room, QMI_RESPONSE, 0x1234, 0x0021);
	qmi_write_result(&w, QMI_RESULT_FAILURE, QMI_ERR_MALFORMED);
	qmi_write_tlv(&w, 0x10, 0xabcd, 2);
	qmi_write_tlv_pair(&w, 0x11, 0x01020304, 0x05060708);
	qmi_write_open(&w, 0x12);
	qmi_write_number(&w, 3, 1);
	qmi_write_bytes(&w, "xyz", 3);
	qmi_write_close(&w);
	return qmi_write_end(&w);
}

static const uint8_t known[] = { 2, 0x34, 0x12, 0x21, 0, 30, 0, 2, 4, 0, 1, 0, 2, 0, 0x10, 2, 0, 0xcd, 0xab,
	0x11, 8, 0, 4, 3, 2, 1, 8, 7, 6, 5, 0x12, 4, 0, 3, 'x', 'y', 'z' };

static void
written(void)
{
	uint8_t to[sizeof(known) + 1];

	for (size_t room = QMI_HEADER_SIZE; room <= sizeof(known); room++) {
		size_t n;

		memset(to, 0xee, sizeof(to));
		n = made(to, room);
		CHECK(n == (room == sizeof(known) ? sizeof(known) : 0), "%zu bytes of room: %zu", room, n);
		for (size_t i = room; i < sizeof(to); i++) {
			CHECK(to[i] == 0xee, "%zu bytes of room: byte %zu written", room, i);
		}
	}
	CHECK(memcmp(to, known, sizeof(known)) == 0, "the bytes as Linux's encoder has them");
	/* a value longer than its length can say */
	{
		static uint8_t big[70000], from[66000];
		struct qmi_writer w;

		qmi_write_begin(&w, big, sizeof(big), QMI_REQUEST, 1, 1);
		qmi_write_open(&w, 1);
		qmi_write_bytes(&w, from, sizeof(from));
		qmi_write_close(&w);
		CHECK(qmi_write_end(&w) == 0, "66000 bytes are not a TLV");
	}
}

static void
read_back(void)
{
	struct qmi_message m;
	uint16_t size = 0, result = 9, error = 9;
	uint64_t number = 7;
	uint32_t word = 7;
	const uint8_t *value;

	CHECK(qmi_message_read(&m, known, sizeof(known)) && m.kind == QMI_RESPONSE && m.transaction == 0x1234 && m.id == 0x21, "its header");
	CHECK(qmi_message_result(&m, &result, &error) && result == 1 && error == 2, "its result: %u, %u", result, error);
	CHECK(qmi_message_number(&m, 0x10, 2, &number) && number == 0xabcd, "a number: %#llx", (unsigned long long)number);
	CHECK(qmi_message_number(&m, 0x11, 8, &number) && number == 0x0506070801020304ull, "one of eight bytes");
	CHECK(qmi_message_u32(&m, 0x11, &word) && word == 0x01020304, "the first of the pair");
	word = 7;
	CHECK(!qmi_message_u32(&m, 0x10, &word) && word == 7, "two bytes are not a number of four");
	CHECK(!qmi_message_u32(&m, 0x13, &word) && word == 7, "nor is what is not there");
	value = qmi_message_tlv(&m, 0x12, &size);
	CHECK(value != NULL && size == 4 && memcmp(value, "\3xyz", 4) == 0, "the last one");
}

/* cut at every place, each length in it made too long: never read past its end, in memory of just that size */
static void
cut(void)
{
	static const size_t lengths[] = { 5, 8, 15, 20, 31 };

	for (size_t n = 0; n < sizeof(known); n++) {
		uint8_t *copy = malloc(n ? n : 1);
		struct qmi_message m;

		memcpy(copy, known, n);
		CHECK(!qmi_message_read(&m, copy, n), "cut at %zu: not a whole one", n);
		free(copy);
	}
	for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
		uint8_t *copy = malloc(sizeof(known));
		struct qmi_message m;
		uint16_t size;

		memcpy(copy, known, sizeof(known));
		copy[lengths[i]] = 0xff;
		copy[lengths[i] + 1] = 0xff;
		CHECK(qmi_message_read(&m, copy, sizeof(known)) == (i != 0), "the length at %zu", lengths[i]);
		if (i != 0) {
			CHECK(qmi_message_tlv(&m, 0x12, &size) == NULL, "nothing behind a length that leads out");
			CHECK((qmi_message_tlv(&m, 2, &size) == NULL) == (i == 1), "what is before it is there");
		}
		free(copy);
	}
	/* bytes behind the message belong to nobody */
	{
		uint8_t copy[sizeof(known) + 7];
		struct qmi_message m;
		uint16_t size;

		memcpy(copy, known, sizeof(known));
		memcpy(copy + sizeof(known), "\x13\4\0abcd", 7);
		CHECK(qmi_message_read(&m, copy, sizeof(copy)) && qmi_message_tlv(&m, 0x13, &size) == NULL, "behind its end");
	}
}

int
main(void)
{
	written();
	read_back();
	cut();
	fprintf(stderr, "qmi_message_test: %d failed\n", failures);
	return failures != 0;
}
