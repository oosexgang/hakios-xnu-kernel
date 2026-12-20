/*
 * minicrypto: SHA-1, SHA-256 and SHA-512 (FIPS 180-4) in arm64's instructions for them.
 *
 * Four rounds (two for SHA-512) to an instruction or a pair, and the message's next words from another pair. The message is
 * kept in a ring of its last sixteen words: w[i] there is the group the rounds come to next, and once used it is replaced by
 * the group sixteen words on.
 */
#include "mc_sha.h"

#if MC_ARM64
#include <arm_neon.h>

/* The rounds laid out one after the other: the ring then lives in registers instead of memory, which is half the speed. */
#if defined(__clang__)
#define UNROLL  _Pragma("clang loop unroll(full)")
#else
#define UNROLL  _Pragma("GCC unroll 40")
#endif

/* ---------------------------------------------------------------- SHA-1 --- */

MC_TARGET_SHA2
void
mc_sha1_arm(uint32_t state[5], const uint8_t *in, size_t nblocks)
{
	static const uint32_t k[4] = { 0x5a827999, 0x6ed9eba1, 0x8f1bbcdc, 0xca62c1d6 };
	uint32x4_t abcd = vld1q_u32(state);
	uint32_t e = state[4];

	for (; nblocks > 0; nblocks--, in += 64) {
		uint32x4_t w[4], abcd_before = abcd;
		uint32_t e_before = e;

		UNROLL
		for (int i = 0; i < 4; i++) {
			w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(in + 16 * i)));
		}
		UNROLL
		for (int i = 0; i < 20; i++) {                  /* four rounds each */
			uint32x4_t wk = vaddq_u32(w[i % 4], vdupq_n_u32(k[i / 5]));
			uint32_t next_e = vsha1h_u32(vgetq_lane_u32(abcd, 0));

			if (i < 5) {
				abcd = vsha1cq_u32(abcd, e, wk);        /* the choice */
			} else if (i >= 10 && i < 15) {
				abcd = vsha1mq_u32(abcd, e, wk);        /* the majority */
			} else {
				abcd = vsha1pq_u32(abcd, e, wk);        /* the parity */
			}
			e = next_e;
			w[i % 4] = vsha1su1q_u32(vsha1su0q_u32(w[i % 4], w[(i + 1) % 4], w[(i + 2) % 4]), w[(i + 3) % 4]);
		}
		abcd = vaddq_u32(abcd, abcd_before);
		e += e_before;
	}
	vst1q_u32(state, abcd);
	state[4] = e;
}

/* -------------------------------------------------------------- SHA-256 --- */

MC_TARGET_SHA2
void
mc_sha256_arm(uint32_t state[8], const uint8_t *in, size_t nblocks)
{
	uint32x4_t abcd = vld1q_u32(state), efgh = vld1q_u32(state + 4);

	for (; nblocks > 0; nblocks--, in += 64) {
		uint32x4_t w[4], abcd_before = abcd, efgh_before = efgh;

		UNROLL
		for (int i = 0; i < 4; i++) {
			w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(in + 16 * i)));
		}
		UNROLL
		for (int i = 0; i < 16; i++) {                  /* four rounds each */
			uint32x4_t wk = vaddq_u32(w[i % 4], vld1q_u32(ccsha256_K + 4 * i)), abcd_was = abcd;

			abcd = vsha256hq_u32(abcd, efgh, wk);
			efgh = vsha256h2q_u32(efgh, abcd_was, wk);
			w[i % 4] = vsha256su1q_u32(vsha256su0q_u32(w[i % 4], w[(i + 1) % 4]), w[(i + 2) % 4], w[(i + 3) % 4]);
		}
		abcd = vaddq_u32(abcd, abcd_before);
		efgh = vaddq_u32(efgh, efgh_before);
	}
	vst1q_u32(state, abcd);
	vst1q_u32(state + 4, efgh);
}

/* -------------------------------------------------------------- SHA-512 --- */

MC_TARGET_SHA3
void
mc_sha512_arm(uint64_t state[8], const uint8_t *in, size_t nblocks)
{
	uint64x2_t ab = vld1q_u64(state), cd = vld1q_u64(state + 2), ef = vld1q_u64(state + 4), gh = vld1q_u64(state + 6);

	for (; nblocks > 0; nblocks--, in += 128) {
		uint64x2_t w[8], ab0 = ab, cd0 = cd, ef0 = ef, gh0 = gh;

		UNROLL
		for (int i = 0; i < 8; i++) {
			w[i] = vreinterpretq_u64_u8(vrev64q_u8(vld1q_u8(in + 16 * i)));
		}
		UNROLL
		for (int i = 0; i < 40; i++) {                  /* two rounds each */
			uint64x2_t wk = vaddq_u64(w[i % 8], vld1q_u64(mc_sha512_k + 2 * i));
			uint64x2_t sum = vaddq_u64(vextq_u64(wk, wk, 1), gh);
			uint64x2_t t = vsha512hq_u64(sum, vextq_u64(ef, gh, 1), vextq_u64(cd, ef, 1));

			gh = ef;
			ef = vaddq_u64(cd, t);
			t = vsha512h2q_u64(t, cd, ab);
			cd = ab;
			ab = t;
			w[i % 8] = vsha512su1q_u64(vsha512su0q_u64(w[i % 8], w[(i + 1) % 8]), w[(i + 7) % 8],
			    vextq_u64(w[(i + 4) % 8], w[(i + 5) % 8], 1));
		}
		ab = vaddq_u64(ab, ab0);
		cd = vaddq_u64(cd, cd0);
		ef = vaddq_u64(ef, ef0);
		gh = vaddq_u64(gh, gh0);
	}
	vst1q_u64(state, ab);
	vst1q_u64(state + 2, cd);
	vst1q_u64(state + 4, ef);
	vst1q_u64(state + 6, gh);
}

#endif /* MC_ARM64 */
