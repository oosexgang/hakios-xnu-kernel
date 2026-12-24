/*
 * What a command of OpenGL ES may have the phone's driver read and write (arch/um/gpud/gles_wire.h), compiled as darwin-gpud does.
 * The test writes the commands as the library does (userland/userland/src/gl_gpud.c), and as it would not.
 */
#include <stdio.h>

#include "gles_wire.h"

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

using namespace gles_wire;

#define TRIANGLES       4

/* a command being written; the vector is as long as the command, so that the sanitizer sees a read past it */
struct command {
	std::vector<uint32_t> words;

	explicit command(std::vector<uint32_t> w) : words({ 0, 0 }) { words.insert(words.end(), w.begin(), w.end()); }
	uint32_t bytes() const { return (uint32_t)words.size() * 4; }
	void
	array(uint32_t index, uint32_t size, uint32_t type, uint32_t offset)
	{
		for (uint32_t w : { index, size, type, 0u, offset, 0u })
			words.push_back(w);
	}
	bool
	read(bool elements, draw *d, uint32_t less = 0) const
	{
		const std::vector<uint8_t> exact((const uint8_t *)words.data(), (const uint8_t *)words.data() + bytes() - less);

		return read_draw(exact.data(), (uint32_t)exact.size(), elements, d);
	}
};

static uint32_t
random_word()
{
	static uint32_t r = 7;

	r = r * 1664525 + 1013904223;
	return r >> 8;
}

int
main()
{
	draw d;

	/* three vertices, two arrays: places (three floats) and colours (four bytes) */
	{
		command k({ TRIANGLES, 0, 3, 2 });
		k.array(0, 3, FLOAT, 72);
		k.array(5, 4, UNSIGNED_BYTE, 72 + 36);
		CHECK(k.bytes() == 72, "%u", k.bytes());
		k.words.resize(k.words.size() + 9 + 3);
		CHECK(k.read(false, &d) && d.count == 3 && d.given == (1u | 1u << 5) && d.arrays == 2, "as the library writes it");
		CHECK(!k.read(false, &d, 1), "the last colour not whole");
		k.words[4]++;
		CHECK(!k.read(false, &d), "four vertices of three");
		k.words[4] = 0x80000000;
		CHECK(!k.read(false, &d), "a count below 0");
		k.words[4] = 0;
		CHECK(k.read(false, &d), "none");
		k.words[4] = 3;
		k.words[5] = 17;
		CHECK(!k.read(false, &d), "17 arrays");
		k.words[5] = 0x10000001;
		CHECK(!k.read(false, &d), "arrays past 4 GB");
		k.words[5] = 0;
		CHECK(k.read(false, &d) && d.given == 0, "no arrays: a shader may make its vertices itself");
	}
	/* an array the driver refuses would leave the one before it, whose vertices are who knows how many */
	{
		const struct {
			uint32_t index, size, type;
			bool good;
		} arrays[] = {
			{ 0, 4, FLOAT, true }, { 15, 1, BYTE, true }, { 16, 1, BYTE, false }, { 0, 0, FLOAT, false }, { 0, 5, BYTE, false },
			{ 0, 4, 0x1407, false }, { 0, 4, UNSIGNED_INT_2_10_10_10_REV, true }, { 0, 3, UNSIGNED_INT_2_10_10_10_REV, false },
			{ 0, 2, FIXED, true }, { 0, 0x40000001, FLOAT, false },
		};
		for (const auto &a : arrays) {
			command k({ TRIANGLES, 0, 1, 1 });
			k.array(a.index, a.size, a.type, 48);
			k.words.resize(k.words.size() + 4);
			CHECK(k.read(false, &d) == a.good, "index %u, %u of %#x", a.index, a.size, a.type);
		}
	}
	/* indices: the highest says how many vertices there are to be */
	for (uint32_t type : { UNSIGNED_BYTE, UNSIGNED_SHORT, UNSIGNED_INT }) {
		const uint32_t size = type == UNSIGNED_BYTE ? 1 : type == UNSIGNED_SHORT ? 2 : 4, room = (3 * size + 3) / 4;
		command k({ TRIANGLES, 3, type, 1 });

		k.array(1, 2, FLOAT, 48 + 4 * room);
		k.words.resize(k.words.size() + room + 2 * 6);
		uint8_t *index = (uint8_t *)&k.words[12];
		index[0] = 1;
		index[size] = 5;
		CHECK(k.read(true, &d) && d.count == 3 && memcmp(d.indices.data(), index, 3 * size) == 0, "type %#x", type);
		index[2 * size] = 6;
		CHECK(!k.read(true, &d), "the seventh vertex of six, type %#x", type);
		index[2 * size] = 0;
		k.words[3] = 0x7fffffff;
		CHECK(!k.read(true, &d), "indices past the command");
		k.words[3] = 3;
		k.words[4] = FLOAT;
		CHECK(!k.read(true, &d), "indices of floats");
	}
	{
		command k({ TRIANGLES, 1, UNSIGNED_INT, 1 });
		k.array(0, 4, FLOAT, 52);
		k.words.push_back(0xffffffff);
		k.words.resize(k.words.size() + 4);
		CHECK(!k.read(true, &d), "the last index there is: its vertices would wrap to none");
	}
	/* what is changed after the check is not what is drawn */
	{
		command k({ TRIANGLES, 3, UNSIGNED_BYTE, 1 });
		k.array(0, 1, BYTE, 52);
		k.words.resize(k.words.size() + 2);
		CHECK(read_draw((const uint8_t *)k.words.data(), k.bytes(), true, &d), "three of one vertex");
		memset(k.words.data(), 0xff, k.bytes());
		CHECK(d.count == 3 && d.array[0].offset == 52 && d.indices[0] == 0, "the copy changed");
	}
	/* pictures */
	CHECK(picture_bytes(2, 3, 0x1908, UNSIGNED_BYTE) == 24, "RGBA");
	CHECK(picture_bytes(2, 3, 0x1907, 0x8363) == 12, "RGB 5_6_5");
	CHECK(picture_bytes(1, 1, 0x8227, UNSIGNED_BYTE) == 2, "RG");
	CHECK(picture_bytes(1, 1, 0x8d99, UNSIGNED_INT) == 16, "RGBA_INTEGER");
	CHECK(picture_bytes(1, 1, 0x1908, HALF_FLOAT) == 8, "RGBA of halves");
	CHECK(picture_bytes(1, 1, 0x84f9, 0x8dad) == 8, "a depth of 32 bits and a stencil");
	CHECK(picture_bytes(0, 5, 0x1908, UNSIGNED_BYTE) == 0, "empty");
	CHECK(picture_bytes(0xffffffff, 1, 0x1908, UNSIGNED_BYTE) == UNKNOWN, "a width below 0");
	CHECK(picture_bytes(0x7fffffff, 0x7fffffff, 0x1908, FLOAT) == UNKNOWN, "too large to count");
	CHECK(picture_bytes(1, 1, 0x1908, 0x1234) == UNKNOWN && picture_bytes(1, 1, 0x1234, UNSIGNED_BYTE) == UNKNOWN, "not known");
	/* anything at all: what is taken stays in the command */
	unsigned taken = 0;
	for (int n = 0; n < 300000 && !failures; n++) {
		const bool elements = random_word() % 2;
		const uint32_t arrays = random_word() % 3, count = random_word() % 8;
		command k({ TRIANGLES, elements ? count : 0, elements ? UNSIGNED_BYTE + 2 * (random_word() % 3) : count, arrays });

		for (uint32_t i = 0; i < arrays; i++)
			k.array(random_word() % 17, random_word() % 6, BYTE + random_word() % 13, random_word() % 160);
		for (uint32_t i = random_word() % 24; i; i--)
			k.words.push_back(random_word() & 0x03010203);
		if (!k.read(elements, &d))
			continue;
		taken++;
		uint64_t highest = d.count;
		if (elements) {
			highest = 0;
			for (uint32_t i = 0; i < d.count; i++) {
				const uint8_t *at = (const uint8_t *)d.indices.data();
				const uint64_t v = d.type == UNSIGNED_BYTE ? at[i] : d.type == UNSIGNED_SHORT ? at[2 * i] | at[2 * i + 1] << 8 :
				    d.indices[i];
				highest = v + 1 > highest ? v + 1 : highest;
			}
		}
		for (uint32_t i = 0; i < d.arrays; i++)
			CHECK(d.array[i].offset + highest * vertex_bytes(d.array[i].size, d.array[i].type) <= k.bytes(), "step %d", n);
	}
	CHECK(taken > 10000, "only %u commands taken", taken);
	fprintf(stderr, "gles_wire_test: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
