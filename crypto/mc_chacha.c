/*
 * minicrypto: the ChaCha20 block function (RFC 8439, section 2.3), for the kernel PRNG's per-CPU generators
 * (mc_provider.c) as Linux's random.c has it. Written from the RFC; the 32-bit block counter and 96-bit nonce
 * of its section 2.3, little-endian words. Checked at boot against the RFC's vectors (mc_chacha_selftest).
 * mc_chachapoly.c makes a cipher of it.
 */
#include <corecrypto/cc.h>
#include <string.h>

#include "minicrypto.h"

#define ROTL32(v, n)    (((v) << (n)) | ((v) >> (32 - (n))))

#define QUARTER(a, b, c, d) do { \
	a += b; d ^= a; d = ROTL32(d, 16); \
	c += d; b ^= c; b = ROTL32(b, 12); \
	a += b; d ^= a; d = ROTL32(d, 8); \
	c += d; b ^= c; b = ROTL32(b, 7); \
} while (0)

static inline uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline void
put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

/* The twenty rounds over x[16], whose elements are words, or vectors with a word of each of four blocks. */
#define ROUNDS(x) do { \
	for (int round = 0; round < 10; round++) { \
		QUARTER(x[0], x[4], x[8], x[12]);       /* columns */ \
		QUARTER(x[1], x[5], x[9], x[13]); \
		QUARTER(x[2], x[6], x[10], x[14]); \
		QUARTER(x[3], x[7], x[11], x[15]); \
		QUARTER(x[0], x[5], x[10], x[15]);      /* diagonals */ \
		QUARTER(x[1], x[6], x[11], x[12]); \
		QUARTER(x[2], x[7], x[8], x[13]); \
		QUARTER(x[3], x[4], x[9], x[14]); \
	} \
} while (0)

/* Four words in one register. The compiler makes it of whatever the machine has: NEON, SSE2, or four plain words. */
typedef uint32_t words4 __attribute__((vector_size(16)));

#define WIDE    4

/* WIDE blocks from in[12] on */
static void
chacha20_wide(const uint32_t in[16], uint8_t *out)
{
	words4 x[16], start[16];

	for (int i = 0; i < 16; i++) {
		start[i] = (words4){ in[i], in[i], in[i], in[i] };
	}
	start[12] += (words4){ 0, 1, 2, 3 };
	memcpy(x, start, sizeof(x));
	ROUNDS(x);
	for (int i = 0; i < 16; i++) {
		x[i] += start[i];
	}
	for (int block = 0; block < WIDE; block++) {
		for (int i = 0; i < 16; i++) {
			put_le32(out + 64 * block + 4 * i, x[i][block]);
		}
	}
	cc_clear(sizeof(x), x);
	cc_clear(sizeof(start), start);
}

void
mc_chacha20_blocks(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t *out, size_t blocks)
{
	uint32_t in[16], x[16];

	in[0] = 0x61707865;     /* "expand 32-byte k" */
	in[1] = 0x3320646e;
	in[2] = 0x79622d32;
	in[3] = 0x6b206574;
	for (int i = 0; i < 8; i++) {
		in[4 + i] = le32(key + 4 * i);
	}
	in[12] = counter;
	for (int i = 0; i < 3; i++) {
		in[13 + i] = le32(nonce + 4 * i);
	}
	for (; blocks >= WIDE; blocks -= WIDE, out += 64 * WIDE) {
		chacha20_wide(in, out);
		in[12] += WIDE;
	}
	for (; blocks > 0; blocks--, out += 64) {
		memcpy(x, in, sizeof(x));
		ROUNDS(x);
		for (int i = 0; i < 16; i++) {
			put_le32(out + 4 * i, x[i] + in[i]);
		}
		in[12]++;
	}
	cc_clear(sizeof(x), x);
	cc_clear(sizeof(in), in);
}

/* RFC 8439 2.3.2 (one block) and A.1 #1 (the zero key, two blocks: the counter carried into the second) */
const char *
mc_chacha_selftest(void)
{
	static const uint8_t nonce_232[12] = { 0, 0, 0, 0x09, 0, 0, 0, 0x4a, 0, 0, 0, 0 };
	static const uint8_t block_232[64] = {
		0x10, 0xf1, 0xe7, 0xe4, 0xd1, 0x3b, 0x59, 0x15, 0x50, 0x0f, 0xdd, 0x1f, 0xa3, 0x20, 0x71, 0xc4,
		0xc7, 0xd1, 0xf4, 0xc7, 0x33, 0xc0, 0x68, 0x03, 0x04, 0x22, 0xaa, 0x9a, 0xc3, 0xd4, 0x6c, 0x4e,
		0xd2, 0x82, 0x64, 0x46, 0x07, 0x9f, 0xaa, 0x09, 0x14, 0xc2, 0xd7, 0x05, 0xd9, 0x8b, 0x02, 0xa2,
		0xb5, 0x12, 0x9c, 0xd1, 0xde, 0x16, 0x4e, 0xb9, 0xcb, 0xd0, 0x83, 0xe8, 0xa2, 0x50, 0x3c, 0x4e,
	};
	static const uint8_t zero_a11[16] = {
		0x76, 0xb8, 0xe0, 0xad, 0xa0, 0xf1, 0x3d, 0x90, 0x40, 0x5d, 0x6a, 0xe5, 0x53, 0x86, 0xbd, 0x28,
	};
	static const uint8_t zero_a11_second[16] = {
		0x9f, 0x07, 0xe7, 0xbe, 0x55, 0x51, 0x38, 0x7a, 0x98, 0xba, 0x97, 0x7c, 0x73, 0x2d, 0x08, 0x0d,
	};
	uint8_t key[32], zero[32] = { 0 }, out[128];

	for (int i = 0; i < 32; i++) {
		key[i] = (uint8_t)i;
	}
	mc_chacha20_blocks(key, 1, nonce_232, out, 1);
	if (memcmp(out, block_232, sizeof(block_232)) != 0) {
		return "chacha20 (RFC 8439 2.3.2)";
	}
	mc_chacha20_blocks(zero, 0, zero, out, 2);
	if (memcmp(out, zero_a11, sizeof(zero_a11)) != 0 || memcmp(out + 64, zero_a11_second, sizeof(zero_a11_second)) != 0) {
		return "chacha20 (RFC 8439 A.1)";
	}
	return NULL;
}
