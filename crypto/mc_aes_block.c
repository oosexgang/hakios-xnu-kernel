/*
 * minicrypto: the AES block cipher (FIPS 197), in time that does not depend on the key or the data.
 *
 * The textbook form looks its S-box up in memory at places the key decides, and a program that shares a cache with the
 * kernel can read the key out of how long that took (Bernstein 2005, and many since). So none of the three forms here
 * indexes memory by a secret:
 *
 *   the processor's own AES instructions, where it has them (every phone this runs on): several blocks at once;
 *   NEON's table lookup, for an arm64 without them (a Raspberry Pi): the whole S-box sits in sixteen registers (Linux's
 *   aes-neon.S goes the same way);
 *   plain C that reads all 256 entries for every byte, for a host that is not arm64 (the tests).
 *
 * All three take the same key schedule. The one for decrypting is FIPS 197's equivalent inverse cipher (5.3.5): the round
 * keys in the order they are used, those in between through InvMixColumns, which is how AESD and AESIMC want them.
 */
#include <corecrypto/cc.h>
#include <corecrypto/cc_error.h>
#include <string.h>

#include "mc_aes.h"
#include "mc_cpu.h"

#if MC_ARM64
#include <arm_neon.h>
#endif

static const uint8_t aes_sbox[256] = {
	0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
	0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
	0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
	0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
	0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
	0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
	0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
	0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
	0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
	0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
	0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
	0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
	0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
	0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
	0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
	0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static const uint8_t aes_inv_sbox[256] = {
	0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb,
	0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb,
	0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
	0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25,
	0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92,
	0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
	0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06,
	0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b,
	0x3a, 0x91, 0x11, 0x41, 0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
	0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e,
	0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b,
	0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
	0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f,
	0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef,
	0xa0, 0xe0, 0x3b, 0x4d, 0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
	0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d,
};

static inline uint8_t
xtime(uint8_t x)
{
	return (uint8_t)((x << 1) ^ ((x >> 7) * 0x1b));
}

/* ------------------------------------------------------------------ NEON --- */
#if MC_ARM64

/* one S-box as vqtbl4q wants it: four registers of 64 entries each */
struct neon_sbox {
	uint8x16x4_t quarter[4];
};

static inline struct neon_sbox
neon_load(const uint8_t *box)
{
	struct neon_sbox s;

	for (int i = 0; i < 4; i++) {
		s.quarter[i] = vld1q_u8_x4(box + 64 * i);
	}
	return s;
}

/* box[x] for each byte: a lookup gives 0 (vqtbl4q) or leaves the byte (vqtbx4q) where the index is past its 64 entries */
static inline uint8x16_t
neon_sub(const struct neon_sbox *s, uint8x16_t x)
{
	const uint8x16_t step = vdupq_n_u8(64);
	uint8x16_t r = vqtbl4q_u8(s->quarter[0], x);

	for (int i = 1; i < 4; i++) {
		x = vsubq_u8(x, step);
		r = vqtbx4q_u8(r, s->quarter[i], x);
	}
	return r;
}

static inline uint8x16_t
neon_xtime(uint8x16_t x)
{
	/* the top bit spread over the byte picks the reduction: no branch, no table */
	uint8x16_t top = vreinterpretq_u8_s8(vshrq_n_s8(vreinterpretq_s8_u8(x), 7));

	return veorq_u8(vshlq_n_u8(x, 1), vandq_u8(top, vdupq_n_u8(0x1b)));
}

/* bytes of each column moved up by one and by two rows */
static const uint8_t neon_rot1[16] = { 1, 2, 3, 0, 5, 6, 7, 4, 9, 10, 11, 8, 13, 14, 15, 12 };
/* ShiftRows and InvShiftRows as moves of the state's bytes (column-major: byte 4 * column + row) */
static const uint8_t neon_shift[16] = { 0, 5, 10, 15, 4, 9, 14, 3, 8, 13, 2, 7, 12, 1, 6, 11 };
static const uint8_t neon_unshift[16] = { 0, 13, 10, 7, 4, 1, 14, 11, 8, 5, 2, 15, 12, 9, 6, 3 };

/* MixColumns: 2a + 3(a, a row on) + (two rows on) + (three rows on) */
static inline uint8x16_t
neon_mix(uint8x16_t a)
{
	uint8x16_t b = vqtbl1q_u8(a, vld1q_u8(neon_rot1));              /* a row on */
	uint8x16_t ab = veorq_u8(a, b);                                 /* a + b */
	uint8x16_t cd = vreinterpretq_u8_u16(vrev32q_u16(vreinterpretq_u16_u8(ab)));     /* ... two rows on: c + d */

	return veorq_u8(veorq_u8(neon_xtime(ab), b), cd);
}

/* InvMixColumns is MixColumns after each column has had 4(a + c) added to a and c, 4(b + d) to b and d */
static inline uint8x16_t
neon_unmix(uint8x16_t a)
{
	uint8x16_t ac = veorq_u8(a, vreinterpretq_u8_u16(vrev32q_u16(vreinterpretq_u16_u8(a))));

	return neon_mix(veorq_u8(a, neon_xtime(neon_xtime(ac))));
}

static void
neon_encrypt(const struct mc_aes_key *k, const uint8_t *in, uint8_t *out, size_t n)
{
	const struct neon_sbox s = neon_load(aes_sbox);
	const uint8x16_t shift = vld1q_u8(neon_shift);

	for (; n > 0; n--, in += 16, out += 16) {
		uint8x16_t x = veorq_u8(vld1q_u8(in), vld1q_u8(k->rk));

		for (uint32_t r = 1; r < k->rounds; r++) {
			x = neon_mix(vqtbl1q_u8(neon_sub(&s, x), shift));
			x = veorq_u8(x, vld1q_u8(k->rk + 16 * r));
		}
		x = vqtbl1q_u8(neon_sub(&s, x), shift);
		vst1q_u8(out, veorq_u8(x, vld1q_u8(k->rk + 16 * k->rounds)));
	}
}

static void
neon_decrypt(const struct mc_aes_key *k, const uint8_t *in, uint8_t *out, size_t n)
{
	const struct neon_sbox s = neon_load(aes_inv_sbox);
	const uint8x16_t unshift = vld1q_u8(neon_unshift);

	for (; n > 0; n--, in += 16, out += 16) {
		uint8x16_t x = veorq_u8(vld1q_u8(in), vld1q_u8(k->rk));

		for (uint32_t r = 1; r < k->rounds; r++) {
			x = neon_unmix(vqtbl1q_u8(neon_sub(&s, x), unshift));
			x = veorq_u8(x, vld1q_u8(k->rk + 16 * r));
		}
		x = vqtbl1q_u8(neon_sub(&s, x), unshift);
		vst1q_u8(out, veorq_u8(x, vld1q_u8(k->rk + 16 * k->rounds)));
	}
}

static inline uint32_t
sub_word(uint32_t w)
{
	const struct neon_sbox s = neon_load(aes_sbox);

	return vgetq_lane_u32(vreinterpretq_u32_u8(neon_sub(&s, vreinterpretq_u8_u32(vdupq_n_u32(w)))), 0);
}

static inline void
unmix_key(uint8_t rk[16])
{
	vst1q_u8(rk, neon_unmix(vld1q_u8(rk)));
}

/* -------------------------------------------------- the AES instructions --- */

/*
 * AESE adds the round key, then does SubBytes and ShiftRows; AESMC is MixColumns. The two in a row are one operation to
 * the cores that have them, and each takes a few cycles to come back: eight blocks side by side keep them busy.
 */
#define CE_WIDE 8

MC_TARGET_AES
static void
ce_encrypt(const struct mc_aes_key *k, const uint8_t *in, uint8_t *out, size_t n)
{
	const uint32_t rounds = k->rounds;
	uint8x16_t rk[15];

	for (uint32_t r = 0; r <= rounds; r++) {
		rk[r] = vld1q_u8(k->rk + 16 * r);
	}
	for (; n >= CE_WIDE; n -= CE_WIDE, in += 16 * CE_WIDE, out += 16 * CE_WIDE) {
		uint8x16_t x[CE_WIDE];

		for (int b = 0; b < CE_WIDE; b++) {
			x[b] = vld1q_u8(in + 16 * b);
		}
		for (uint32_t r = 0; r < rounds - 1; r++) {
			for (int b = 0; b < CE_WIDE; b++) {
				x[b] = vaesmcq_u8(vaeseq_u8(x[b], rk[r]));
			}
		}
		for (int b = 0; b < CE_WIDE; b++) {
			vst1q_u8(out + 16 * b, veorq_u8(vaeseq_u8(x[b], rk[rounds - 1]), rk[rounds]));
		}
	}
	for (; n > 0; n--, in += 16, out += 16) {
		uint8x16_t x = vld1q_u8(in);

		for (uint32_t r = 0; r < rounds - 1; r++) {
			x = vaesmcq_u8(vaeseq_u8(x, rk[r]));
		}
		vst1q_u8(out, veorq_u8(vaeseq_u8(x, rk[rounds - 1]), rk[rounds]));
	}
}

MC_TARGET_AES
static void
ce_decrypt(const struct mc_aes_key *k, const uint8_t *in, uint8_t *out, size_t n)
{
	const uint32_t rounds = k->rounds;
	uint8x16_t rk[15];

	for (uint32_t r = 0; r <= rounds; r++) {
		rk[r] = vld1q_u8(k->rk + 16 * r);
	}
	for (; n >= CE_WIDE; n -= CE_WIDE, in += 16 * CE_WIDE, out += 16 * CE_WIDE) {
		uint8x16_t x[CE_WIDE];

		for (int b = 0; b < CE_WIDE; b++) {
			x[b] = vld1q_u8(in + 16 * b);
		}
		for (uint32_t r = 0; r < rounds - 1; r++) {
			for (int b = 0; b < CE_WIDE; b++) {
				x[b] = vaesimcq_u8(vaesdq_u8(x[b], rk[r]));
			}
		}
		for (int b = 0; b < CE_WIDE; b++) {
			vst1q_u8(out + 16 * b, veorq_u8(vaesdq_u8(x[b], rk[rounds - 1]), rk[rounds]));
		}
	}
	for (; n > 0; n--, in += 16, out += 16) {
		uint8x16_t x = vld1q_u8(in);

		for (uint32_t r = 0; r < rounds - 1; r++) {
			x = vaesimcq_u8(vaesdq_u8(x, rk[r]));
		}
		vst1q_u8(out, veorq_u8(vaesdq_u8(x, rk[rounds - 1]), rk[rounds]));
	}
}

#define HAVE_CE         (mc_cpu.aes)
#define plain_encrypt   neon_encrypt
#define plain_decrypt   neon_decrypt

#else /* MC_ARM64 */

/* ------------------------------------------------------------- plain C --- */

/* box[x], every entry read: which of them is kept shows in no address and no branch */
static uint8_t
scan(const uint8_t *box, uint8_t x)
{
	uint32_t r = 0;

	for (uint32_t i = 0; i < 256; i++) {
		/* all ones where i is x: (d - 1) borrows out of bit 8 only for d = 0 */
		uint32_t d = i ^ x;

		r |= box[i] & ((d - 1) >> 8);
	}
	return (uint8_t)r;
}

static void
mix_column(uint8_t *p)
{
	uint8_t a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3], all = a0 ^ a1 ^ a2 ^ a3;

	p[0] = (uint8_t)(a0 ^ all ^ xtime(a0 ^ a1));
	p[1] = (uint8_t)(a1 ^ all ^ xtime(a1 ^ a2));
	p[2] = (uint8_t)(a2 ^ all ^ xtime(a2 ^ a3));
	p[3] = (uint8_t)(a3 ^ all ^ xtime(a3 ^ a0));
}

static void
unmix_column(uint8_t *p)
{
	uint8_t u = xtime(xtime(p[0] ^ p[2])), v = xtime(xtime(p[1] ^ p[3]));

	p[0] ^= u;
	p[1] ^= v;
	p[2] ^= u;
	p[3] ^= v;
	mix_column(p);
}

static inline void
unmix_key(uint8_t rk[16])
{
	for (int c = 0; c < 4; c++) {
		unmix_column(rk + 4 * c);
	}
}

static uint32_t
sub_word(uint32_t w)
{
	return (uint32_t)scan(aes_sbox, w & 0xff) | (uint32_t)scan(aes_sbox, (w >> 8) & 0xff) << 8 |
	       (uint32_t)scan(aes_sbox, (w >> 16) & 0xff) << 16 | (uint32_t)scan(aes_sbox, w >> 24) << 24;
}

static void
plain_crypt(const struct mc_aes_key *k, const uint8_t *in, uint8_t *out, size_t n, const uint8_t *box, int turn,
    void (*mix)(uint8_t *))
{
	uint8_t s[16], t[16];

	for (; n > 0; n--, in += 16, out += 16) {
		for (int i = 0; i < 16; i++) {
			s[i] = in[i] ^ k->rk[i];
		}
		for (uint32_t r = 1; r <= k->rounds; r++) {
			for (int c = 0; c < 4; c++) {
				for (int row = 0; row < 4; row++) {
					t[4 * c + row] = scan(box, s[4 * ((c + turn * row) & 3) + row]);
				}
				if (r != k->rounds) {
					mix(t + 4 * c);
				}
			}
			for (int i = 0; i < 16; i++) {
				s[i] = t[i] ^ k->rk[16 * r + i];
			}
		}
		memcpy(out, s, 16);
	}
	/* t and the output are the last round key apart, from which the whole key follows */
	cc_clear(sizeof(t), t);
	cc_clear(sizeof(s), s);
}

static void
plain_encrypt(const struct mc_aes_key *k, const uint8_t *in, uint8_t *out, size_t n)
{
	plain_crypt(k, in, out, n, aes_sbox, 1, mix_column);
}

static void
plain_decrypt(const struct mc_aes_key *k, const uint8_t *in, uint8_t *out, size_t n)
{
	plain_crypt(k, in, out, n, aes_inv_sbox, 3, unmix_column);      /* (3: three columns on is one back) */
}

#define HAVE_CE         false
#define ce_encrypt      plain_encrypt
#define ce_decrypt      plain_decrypt

#endif /* MC_ARM64 */

/* -------------------------------------------------------- the key schedule --- */

int
mc_aes_encrypt_key(struct mc_aes_key *k, size_t key_len, const uint8_t *key)
{
	const uint32_t nk = (uint32_t)key_len / 4;
	uint32_t w;
	uint8_t rcon = 1;

	if (key_len != 16 && key_len != 24 && key_len != 32) {
		/* whatever key the context held before must not stay usable */
		cc_clear(sizeof(*k), k);
		return CCERR_PARAMETER;
	}
	k->rounds = nk + 6;
	memcpy(k->rk, key, key_len);
	memcpy(&w, k->rk + 4 * (nk - 1), 4);
	for (uint32_t i = nk; i < 4 * (k->rounds + 1); i++) {
		uint32_t before;

		/* (words as the machine loads them, little-endian: RotWord is a turn to the right) */
		if (i % nk == 0) {
			w = sub_word(w >> 8 | w << 24) ^ rcon;
			rcon = xtime(rcon);
		} else if (nk > 6 && i % nk == 4) {
			w = sub_word(w);
		}
		memcpy(&before, k->rk + 4 * (i - nk), 4);
		w ^= before;
		memcpy(k->rk + 4 * i, &w, 4);
	}
	cc_clear(sizeof(w), &w);
	return 0;
}

int
mc_aes_decrypt_key(struct mc_aes_key *k, size_t key_len, const uint8_t *key)
{
	int rc = mc_aes_encrypt_key(k, key_len, key);
	uint8_t t[16];

	if (rc != 0) {
		return rc;
	}
	for (uint32_t a = 0, b = k->rounds; a < b; a++, b--) {
		memcpy(t, k->rk + 16 * a, 16);
		memcpy(k->rk + 16 * a, k->rk + 16 * b, 16);
		memcpy(k->rk + 16 * b, t, 16);
	}
	cc_clear(sizeof(t), t);
	for (uint32_t r = 1; r < k->rounds; r++) {
		unmix_key(k->rk + 16 * r);
	}
	return 0;
}

/* ------------------------------------------------------------- the blocks --- */

void
mc_aes_encrypt_blocks(const struct mc_aes_key *k, const uint8_t *in, uint8_t *out, size_t n)
{
	if (HAVE_CE) {
		ce_encrypt(k, in, out, n);
	} else {
		plain_encrypt(k, in, out, n);
	}
}

void
mc_aes_decrypt_blocks(const struct mc_aes_key *k, const uint8_t *in, uint8_t *out, size_t n)
{
	if (HAVE_CE) {
		ce_decrypt(k, in, out, n);
	} else {
		plain_decrypt(k, in, out, n);
	}
}
