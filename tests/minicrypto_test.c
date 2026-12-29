/*
 * Host tests of minicrypto, the kernel's stand-in for corecrypto (osfmk/minicrypto/mc_aes.c and mc_digests.c, at
 * osfmk/minicrypto in the kernel): tests/run.sh builds them as the kernel has them, with the parts of
 * XNU's own corecrypto they rest on (digest and HMAC framing, cc_clear, cc_cmp_safe) from the kernel tree.
 *
 * The published vectors, through the descriptors the kernel calls (FIPS 197, SP 800-38A, RFC 1321,
 * FIPS 180-4, RFC 2202, RFC 4231, RFC 8439, IEEE 1619, the GCM submission); and a context that holds no key. Not every caller looks at what a key
 * schedule returned (ESP's does not), so a key of a length AES does not take must leave nothing usable
 * behind, and a context that was never keyed -- zeroed memory, or garbage -- must be refused by every
 * mode rather than run zero rounds and give the plaintext back as the ciphertext.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <corecrypto/ccdigest.h>
#include <corecrypto/cchmac.h>
#include <corecrypto/ccmode.h>

#include <corecrypto/cc_priv.h>

#include "mc_aes.h"
#include "mc_chachapoly.h"
#include "mc_cpu.h"
#include "mc_ghash.h"
#include "mc_poly1305.h"
#include "minicrypto.h"

#if defined(__linux__) && defined(__aarch64__)
#include <sys/auxv.h>
#endif

/* what mc_cpu.c reads from a register no program may read: every test here runs without any of it and with all */
struct mc_cpu mc_cpu;

static struct mc_cpu
host_cpu(void)
{
	struct mc_cpu c = { 0 };

#if defined(__APPLE__) && defined(__aarch64__)
	c = (struct mc_cpu){ .aes = true, .pmull = true, .sha1 = true, .sha256 = true, .sha512 = true };
#elif defined(__linux__) && defined(__aarch64__)
	unsigned long caps = getauxval(AT_HWCAP);               /* (arch/arm64/include/uapi/asm/hwcap.h) */

	c.aes = caps >> 3 & 1;
	c.pmull = caps >> 4 & 1;
	c.sha1 = caps >> 5 & 1;
	c.sha256 = caps >> 6 & 1;
	c.sha512 = caps >> 21 & 1;
#endif
	return c;
}

static int failures, checks;
static const char *form = "";           /* which form of the code a failure is of */

#define CHECK(cond, ...) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		printf("FAIL %s:%d (%s): %s: ", __FILE__, __LINE__, form, #cond); \
		printf(__VA_ARGS__); \
		printf("\n"); \
	} \
} while (0)

static size_t
unhex(const char *hex, uint8_t *out)
{
	size_t n = 0;

	for (; hex[0] != '\0' && hex[1] != '\0'; hex += 2) {
		unsigned int byte;

		sscanf(hex, "%2x", &byte);
		out[n++] = (uint8_t)byte;
	}
	return n;
}

/* got matches the hex string want (as many bytes as want has) */
static void
check_hex(const char *name, const uint8_t *got, const char *want)
{
	uint8_t expected[128];
	size_t n = unhex(want, expected);

	CHECK(memcmp(got, expected, n) == 0, "%s", name);
}

static bool
all_zero(const void *p, size_t n)
{
	const uint8_t *b = p;

	for (size_t i = 0; i < n; i++) {
		if (b[i] != 0) {
			return false;
		}
	}
	return true;
}

static void
test_selftests(void)
{
	const char *failed = mc_digest_selftest();

	CHECK(failed == NULL, "the digests' boot self-test: %s", failed);
	failed = mc_aes_selftest();
	CHECK(failed == NULL, "AES's boot self-test: %s", failed);
	failed = mc_aes_xts_selftest();
	CHECK(failed == NULL, "XTS's boot self-test: %s", failed);
	failed = mc_aes_gcm_selftest();
	CHECK(failed == NULL, "GCM's boot self-test: %s", failed);
	failed = mc_chachapoly_selftest();
	CHECK(failed == NULL, "ChaCha20-Poly1305's boot self-test: %s", failed);
	failed = mc_chacha_selftest();
	CHECK(failed == NULL, "ChaCha20's boot self-test: %s", failed);
	failed = mc_cts_selftest();
	CHECK(failed == NULL, "CTS's boot self-test: %s", failed);
	failed = mc_rsa_selftest();
	CHECK(failed == NULL, "RSA's boot self-test: %s", failed);
}

/* RFC 8439 2.4.2: its sunscreen text under the keystream from counter 1, and blocks made in one call the same as
 * made one at a time (the counter carried from one to the next) */
static void
test_chacha_vectors(void)
{
	static const char text[] = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the "
	    "future, sunscreen would be it.";
	static const uint8_t nonce[12] = { 0, 0, 0, 0, 0, 0, 0, 0x4a, 0, 0, 0, 0 };
	uint8_t key[32], stream[128], one[128];

	for (int i = 0; i < 32; i++) {
		key[i] = (uint8_t)i;
	}
	mc_chacha20_blocks(key, 1, nonce, stream, 2);
	for (size_t i = 0; i < sizeof(text) - 1; i++) {
		stream[i] ^= (uint8_t)text[i];
	}
	check_hex("chacha20: RFC 8439 2.4.2, first 64 bytes", stream,
	    "6e2e359a2568f98041ba0728dd0d6981e97e7aec1d4360c20a27afccfd9fae0b"
	    "f91b65c5524733ab8f593dabcd62b3571639d624e65152ab8f530c359f0861d8");
	check_hex("chacha20: RFC 8439 2.4.2, the rest", stream + 64,
	    "07ca0dbf500d6a6156a38e088a22b65e52bc514d16ccf806818ce91ab7793736"
	    "5af90bbf74a35be6b40b8eedf2785e42874d");
	mc_chacha20_blocks(key, 7, nonce, stream, 2);
	mc_chacha20_blocks(key, 7, nonce, one, 1);
	mc_chacha20_blocks(key, 8, nonce, one + 64, 1);
	CHECK(memcmp(stream, one, sizeof(one)) == 0, "chacha20: two blocks in one call are not the two made one by one");
}

static void
test_aes_vectors(void)
{
	const struct ccmode_ecb *ee = &mc_aes_ecb_encrypt, *ed = &mc_aes_ecb_decrypt;
	const struct ccmode_cbc *ce = &mc_aes_cbc_encrypt, *cd = &mc_aes_cbc_decrypt;
	const struct ccmode_ctr *cr = &mc_aes_ctr_crypt;
	ccecb_ctx_decl(ee->size, e);
	ccecb_ctx_decl(ed->size, d);
	cccbc_ctx_decl(ce->size, c);
	cccbc_ctx_decl(cd->size, cdec);
	ccctr_ctx_decl(cr->size, r);
	uint8_t k[32], p[64], iv[16], o[64];
	/* FIPS 197 appendix C: AES-128, -192 and -256 on the same block, the key 00 01 02 ... */
	static const char *fips197[3] = {
		"69c4e0d86a7b0430d8cdb78070b4c55a", "dda97ca4864cdfe06eaf70a0ec0d7191", "8ea2b7ca516745bfeafc49904b496089",
	};

	unhex("00112233445566778899aabbccddeeff", p);
	unhex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", k);
	for (int i = 0; i < 3; i++) {
		size_t key_len = 16 + 8 * (size_t)i;

		CHECK(ee->init(ee, e, key_len, k) == 0, "a %zu-byte key", key_len);
		CHECK(ee->ecb(e, 1, p, o) == 0, "encrypt");
		check_hex("FIPS 197 C encrypt", o, fips197[i]);
		CHECK(ed->init(ed, d, key_len, k) == 0, "a %zu-byte key", key_len);
		CHECK(ed->ecb(d, 1, o, o) == 0, "decrypt");
		check_hex("FIPS 197 C decrypt (in place)", o, "00112233445566778899aabbccddeeff");
	}

	/* SP 800-38A F.2.1 / F.2.2: CBC-AES128, two calls to see the IV carried over */
	unhex("2b7e151628aed2a6abf7158809cf4f3c", k);
	unhex("000102030405060708090a0b0c0d0e0f", iv);
	unhex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51", p);
	CHECK(ce->init(ce, c, 16, k) == 0, "CBC key");
	CHECK(ce->cbc(c, (cccbc_iv *)iv, 1, p, o) == 0 && ce->cbc(c, (cccbc_iv *)iv, 1, p + 16, o + 16) == 0, "CBC encrypt");
	check_hex("SP 800-38A F.2.1", o, "7649abac8119b246cee98e9b12e9197d5086cb9b507219ee95db113a917678b2");
	unhex("000102030405060708090a0b0c0d0e0f", iv);
	CHECK(cd->init(cd, cdec, 16, k) == 0, "CBC key");
	CHECK(cd->cbc(cdec, (cccbc_iv *)iv, 2, o, o) == 0, "CBC decrypt");
	check_hex("SP 800-38A F.2.2 (in place)", o, "6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51");

	/* SP 800-38A F.5.1 and F.5.5: CTR-AES128 and CTR-AES256, the 128-bit counter f0f1...ff */
	unhex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff", iv);
	CHECK(cr->init(cr, r, 16, k, iv) == 0, "CTR key");
	CHECK(cr->ctr(r, 5, p, o) == 0 && cr->ctr(r, 27, p + 5, o + 5) == 0, "CTR in uneven pieces");
	check_hex("SP 800-38A F.5.1", o, "874d6191b620e3261bef6864990db6ce9806f66b7970fdff8617187bb9fffdff");
	unhex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4", k);
	CHECK(cr->init(cr, r, 32, k, iv) == 0, "CTR key");
	CHECK(cr->ctr(r, 16, p, o) == 0, "CTR");
	check_hex("SP 800-38A F.5.5", o, "601ec313775789a5b7a7f504bbf3d228");
}

static void
test_digest_vectors(void)
{
	static const char m448[] = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
	static const char m896[] = "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu";
	static const char m80[] = "12345678901234567890123456789012345678901234567890123456789012345678901234567890";
	static const char jefe[] = "what do ya want for nothing?";
	static const char tc6[] = "Test Using Larger Than Block-Size Key - Hash Key First";
	uint8_t o[64], big_key[131];

	mc_digest(&mc_md5_di, strlen(m80), m80, o);
	check_hex("RFC 1321 MD5", o, "57edf4a22be3c955ac49da2e2107b67a");
	mc_digest(&mc_sha1_di, strlen(m448), m448, o);
	check_hex("FIPS 180 SHA-1 448 bits", o, "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
	mc_digest(&mc_sha256_di, strlen(m448), m448, o);
	check_hex("FIPS 180 SHA-256 448 bits", o, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
	mc_digest(&mc_sha384_di, strlen(m896), m896, o);
	check_hex("FIPS 180 SHA-384 896 bits", o, "09330c33f71147e83d192fc782cd1b4753111b173b3b05d22fa08086e3b0f712fcc7c71a557e2db966c3e9fa91746039");
	mc_digest(&mc_sha512_di, strlen(m896), m896, o);
	check_hex("FIPS 180 SHA-512 896 bits", o,
	    "8e959b75dae313da8cf4f72814fc143f8f7779c6eb9f7fa17299aeadb6889018501d289e4900f7e4331b99dec4b5433ac7d329eeb6dd26545e96e55b874be909");

	cchmac(&mc_md5_di, 4, "Jefe", strlen(jefe), jefe, o);
	check_hex("RFC 2202 HMAC-MD5 2", o, "750c783e6ab0b503eaa86e310a5db738");
	cchmac(&mc_sha1_di, 4, "Jefe", strlen(jefe), jefe, o);
	check_hex("RFC 2202 HMAC-SHA-1 2", o, "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79");
	cchmac(&mc_sha256_di, 4, "Jefe", strlen(jefe), jefe, o);
	check_hex("RFC 4231 HMAC-SHA-256 2", o, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
	cchmac(&mc_sha384_di, 4, "Jefe", strlen(jefe), jefe, o);
	check_hex("RFC 4231 HMAC-SHA-384 2", o, "af45d2e376484031617f78d2b58a6b1b9c7ef464f5a01b47e42ec3736322445e8e2240ca5e69e2c78b3239ecfab21649");
	cchmac(&mc_sha512_di, 4, "Jefe", strlen(jefe), jefe, o);
	check_hex("RFC 4231 HMAC-SHA-512 2", o,
	    "164b7a7bfcf819e2e395fbe73b56e0a387bd64222e831fd610270cd7ea2505549758bf75c05a994a6d034f65f8f0e6fdcaeab1a34d4a6b4b636e070a38bce737");
	memset(big_key, 0xaa, sizeof(big_key));
	cchmac(&mc_sha384_di, sizeof(big_key), big_key, strlen(tc6), tc6, o);
	check_hex("RFC 4231 HMAC-SHA-384 6", o, "4ece084485813e9088d2c63a041bc5b44f9ef1012a2b588f3cd11f05033ac4c60c2ef6ab4030fe8296248df163f44952");
	cchmac(&mc_sha512_di, sizeof(big_key), big_key, strlen(tc6), tc6, o);
	check_hex("RFC 4231 HMAC-SHA-512 6", o,
	    "80b24263c7c1a3ebb71493c1dd7be8b49b46d1f41b4aeec1121b013783f8f3526b56d037e05f2598bd0fd2215d6a1e5295e64f73f63f0aec8b915a985d786598");
}

/* ------------------------------------------------- a context with no key --- */

static const uint8_t good_key[32] = {
	0x60, 0x3d, 0xeb, 0x10, 0x15, 0xca, 0x71, 0xbe, 0x2b, 0x73, 0xae, 0xf0, 0x85, 0x7d, 0x77, 0x81,
	0x1f, 0x35, 0x2c, 0x07, 0x3b, 0x61, 0x08, 0xd7, 0x2d, 0x98, 0x10, 0xa3, 0x09, 0x14, 0xdf, 0xf4,
};
static const uint8_t plain[32] = "attack at dawn, secret payload!";

/* key lengths AES does not take: none, a DES key, 160 bits (within ESP's 128..256), one past 256 */
static const size_t bad_lengths[] = { 0, 8, 20, 33 };

/*
 * What a mode does with ctx: it must fail and must not give back the plaintext; what it writes
 * instead is zeros, also over the plaintext when it works in place.
 */
static void
check_refused(const char *mode, const char *how, int rc, const uint8_t *out, size_t n)
{
	CHECK(rc != 0, "%s on %s: returned 0", mode, how);
	CHECK(memcmp(out, plain, n) != 0, "%s on %s: the plaintext came out as the ciphertext", mode, how);
	CHECK(all_zero(out, n), "%s on %s: the output is not zeroed", mode, how);
}

static int
run_ecb(const struct ccmode_ecb *mode, const void *ctx, uint8_t *out)
{
	memcpy(out, plain, sizeof(plain));
	return mode->ecb(ctx, 2, out, out);
}

static int
run_cbc(const struct ccmode_cbc *mode, const void *ctx, uint8_t *out)
{
	uint8_t iv[16] = { 0 };

	memcpy(out, plain, sizeof(plain));
	return mode->cbc(ctx, (cccbc_iv *)iv, 2, out, out);
}

static int
run_ctr(const struct ccmode_ctr *mode, void *ctx, uint8_t *out)
{
	memcpy(out, plain, sizeof(plain));
	return mode->ctr(ctx, sizeof(plain), out, out);
}

static void
test_bad_key_ecb(const char *name, const struct ccmode_ecb *mode)
{
	uint8_t *ctx = malloc(mode->size), out[32];
	char how[64];

	for (size_t i = 0; i < sizeof(bad_lengths) / sizeof(bad_lengths[0]); i++) {
		snprintf(how, sizeof(how), "a %zu-byte key after a good one", bad_lengths[i]);
		CHECK(mode->init(mode, (ccecb_ctx *)ctx, 32, good_key) == 0, "%s: a good key", name);
		CHECK(mode->init(mode, (ccecb_ctx *)ctx, bad_lengths[i], good_key) != 0, "%s: %s accepted", name, how);
		CHECK(all_zero(ctx, mode->size), "%s: %s: the context is not cleared", name, how);
		check_refused(name, how, run_ecb(mode, ctx, out), out, sizeof(out));
	}
	memset(ctx, 0, mode->size);
	check_refused(name, "a zeroed context", run_ecb(mode, ctx, out), out, sizeof(out));
	fflush(stdout);
	/* (with no check of the round count this reads far past the key) */
	memset(ctx, 0xa5, mode->size);
	check_refused(name, "a context of garbage", run_ecb(mode, ctx, out), out, sizeof(out));
	free(ctx);
}

static void
test_bad_key_cbc(const char *name, const struct ccmode_cbc *mode)
{
	uint8_t *ctx = malloc(mode->size), out[32];
	char how[64];

	for (size_t i = 0; i < sizeof(bad_lengths) / sizeof(bad_lengths[0]); i++) {
		snprintf(how, sizeof(how), "a %zu-byte key after a good one", bad_lengths[i]);
		CHECK(mode->init(mode, (cccbc_ctx *)ctx, 32, good_key) == 0, "%s: a good key", name);
		CHECK(mode->init(mode, (cccbc_ctx *)ctx, bad_lengths[i], good_key) != 0, "%s: %s accepted", name, how);
		CHECK(all_zero(ctx, mode->size), "%s: %s: the context is not cleared", name, how);
		check_refused(name, how, run_cbc(mode, ctx, out), out, sizeof(out));
	}
	memset(ctx, 0, mode->size);
	check_refused(name, "a zeroed context", run_cbc(mode, ctx, out), out, sizeof(out));
	fflush(stdout);
	memset(ctx, 0xa5, mode->size);
	check_refused(name, "a context of garbage", run_cbc(mode, ctx, out), out, sizeof(out));
	free(ctx);
}

static void
test_bad_key_ctr(void)
{
	const struct ccmode_ctr *mode = &mc_aes_ctr_crypt;
	uint8_t *ctx = malloc(mode->size), out[32], iv[16] = { 0 };
	char how[64];

	for (size_t i = 0; i < sizeof(bad_lengths) / sizeof(bad_lengths[0]); i++) {
		snprintf(how, sizeof(how), "a %zu-byte key after a good one", bad_lengths[i]);
		CHECK(mode->init(mode, (ccctr_ctx *)ctx, 32, good_key, iv) == 0, "ctr: a good key");
		CHECK(run_ctr(mode, ctx, out) == 0, "ctr: a good key encrypts");    /* leaves keystream behind */
		CHECK(mode->init(mode, (ccctr_ctx *)ctx, bad_lengths[i], good_key, iv) != 0, "ctr: %s accepted", how);
		CHECK(all_zero(ctx, mode->size), "ctr: %s: the context (key, counter, keystream) is not cleared", how);
		check_refused("ctr", how, run_ctr(mode, ctx, out), out, sizeof(out));
	}
	memset(ctx, 0, mode->size);
	check_refused("ctr", "a zeroed context", run_ctr(mode, ctx, out), out, sizeof(out));
	free(ctx);
}

static void
test_bad_key(void)
{
	test_bad_key_ecb("ecb encrypt", &mc_aes_ecb_encrypt);
	test_bad_key_ecb("ecb decrypt", &mc_aes_ecb_decrypt);
	test_bad_key_cbc("cbc encrypt", &mc_aes_cbc_encrypt);
	test_bad_key_cbc("cbc decrypt", &mc_aes_cbc_decrypt);
	test_bad_key_ctr();
}

/* a small generator, the same numbers every time */
static uint32_t
next(void)
{
	static uint64_t x = 88172645463325252ull;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return (uint32_t)(x >> 16);
}

static void
fill(void *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		((uint8_t *)p)[i] = (uint8_t)next();
	}
}

/* The block cipher with the processor's instructions and without, on the same keys and blocks: the same key schedule,
 * the same blocks out, in place or not, whatever number of them, and decrypting undoes encrypting. */
static void
test_aes_forms(struct mc_cpu all)
{
	static const struct mc_cpu none;
	uint8_t key[32], in[16 * 40], a[16 * 40], b[16 * 40];

	for (int i = 0; i < 600; i++) {
		struct mc_aes_key ea, eb, da, db;
		size_t key_len = 16 + 8 * (next() % 3), n = next() % 41;

		fill(key, sizeof(key));
		fill(in, sizeof(in));
		mc_cpu = none;
		mc_aes_encrypt_key(&ea, key_len, key);
		mc_aes_decrypt_key(&da, key_len, key);
		mc_aes_encrypt_blocks(&ea, in, a, n);
		mc_cpu = all;
		mc_aes_encrypt_key(&eb, key_len, key);
		mc_aes_decrypt_key(&db, key_len, key);
		memcpy(b, in, 16 * n);
		mc_aes_encrypt_blocks(&eb, b, b, n);
		CHECK(memcmp(a, b, 16 * n) == 0, "%zu blocks, a %zu-byte key", n, key_len);
		CHECK(memcmp(da.rk, db.rk, 16 * (da.rounds + 1)) == 0 && ea.rounds == eb.rounds, "a %zu-byte key", key_len);
		mc_aes_decrypt_blocks(&db, b, b, n);
		CHECK(memcmp(b, in, 16 * n) == 0, "%zu blocks back, with the instructions", n);
		mc_cpu = none;
		mc_aes_decrypt_blocks(&da, a, a, n);
		CHECK(memcmp(a, in, 16 * n) == 0, "%zu blocks back, without", n);
	}
}

/* CBC and CTR a block or a byte at a time, as the standard says them, over the block cipher: what the modes must give
 * however the caller cuts the text up, in place or not, and with a counter that carries through all 128 bits. */
static void
test_aes_modes(void)
{
	const struct ccmode_cbc *ce = &mc_aes_cbc_encrypt, *cd = &mc_aes_cbc_decrypt;
	const struct ccmode_ctr *cr = &mc_aes_ctr_crypt;
	cccbc_ctx_decl(ce->size, c);
	cccbc_ctx_decl(cd->size, d);
	ccctr_ctx_decl(cr->size, r);
	uint8_t key[32], text[700], want[700], got[700], iv[16], chain[16], counter[16], s[16];

	for (int i = 0; i < 300; i++) {
		struct mc_aes_key k;
		size_t key_len = 16 + 8 * (next() % 3), n = next() % (sizeof(text) / 16 + 1), bytes = next() % sizeof(text), at;

		fill(key, sizeof(key));
		fill(text, sizeof(text));
		fill(iv, sizeof(iv));
		mc_aes_encrypt_key(&k, key_len, key);

		memcpy(chain, iv, 16);
		for (size_t b = 0; b < n; b++) {
			mc_xor(chain, chain, text + 16 * b, 16);
			mc_aes_encrypt_blocks(&k, chain, chain, 1);
			memcpy(want + 16 * b, chain, 16);
		}
		ce->init(ce, c, key_len, key);
		cd->init(cd, d, key_len, key);
		memcpy(chain, iv, 16);
		memcpy(got, text, sizeof(got));
		for (at = 0; at < n;) {
			size_t part = 1 + next() % (n - at);

			ce->cbc(c, (cccbc_iv *)chain, part, got + 16 * at, got + 16 * at);
			at += part;
		}
		CHECK(memcmp(got, want, 16 * n) == 0, "cbc encrypt, %zu blocks", n);
		memcpy(chain, iv, 16);
		for (at = 0; at < n;) {
			size_t part = 1 + next() % (n - at);

			cd->cbc(d, (cccbc_iv *)chain, part, i % 2 ? want + 16 * at : got + 16 * at, got + 16 * at);
			at += part;
		}
		CHECK(memcmp(got, text, 16 * n) == 0, "cbc decrypt, %zu blocks", n);

		if (i % 3 == 0) {
			memset(iv + next() % 16, 0xff, 1);
			memset(iv + 8, 0xff, 8);                /* the carry into the upper half */
			iv[15] = (uint8_t)(0xff - next() % 20);
		}
		memcpy(counter, iv, 16);
		for (at = 0; at < bytes; at++) {
			if (at % 16 == 0) {
				mc_aes_encrypt_blocks(&k, counter, s, 1);
				for (int b = 15; b >= 0 && ++counter[b] == 0; b--) {
				}
			}
			want[at] = text[at] ^ s[at % 16];
		}
		cr->init(cr, r, key_len, key, iv);
		memcpy(got, text, sizeof(got));
		for (at = 0; at < bytes;) {
			size_t part = 1 + next() % (bytes - at);

			cr->ctr(r, part, got + at, got + at);
			at += part;
		}
		CHECK(memcmp(got, want, bytes) == 0 && memcmp(got + bytes, text + bytes, sizeof(text) - bytes) == 0,
		    "ctr, %zu bytes", bytes);
	}
}

/* IEEE 1619 annex B, and XTS as the standard says it, a block at a time with the tweak doubled byte by byte */
static void
test_xts(void)
{
	const struct ccmode_xts *xe = &mc_aes_xts_encrypt, *xd = &mc_aes_xts_decrypt;
	ccxts_ctx_decl(xe->size, e);
	ccxts_ctx_decl(xd->size, d);
	ccxts_tweak_decl(xe->tweak_size, tw);
	uint8_t k1[32], k2[32], iv[16] = { 0 }, text[16 * 50], want[16 * 50], got[16 * 50], t[16];

	/* vector 2: the keys 11.. and 22.., sector 0x3333333333, the text 44.. */
	memset(k1, 0x11, 16);
	memset(k2, 0x22, 16);
	memset(iv, 0x33, 5);
	memset(text, 0x44, 32);
	CHECK(xe->init(xe, e, 16, k1, k2) == 0 && xe->set_tweak(e, tw, iv) == 0, "a key");
	CHECK(xe->xts(e, tw, 2, text, got) != NULL, "encrypt");
	check_hex("IEEE 1619 vector 2", got, "c454185e6a16936e39334038acef838bfb186fff7480adc4289382ecd6d394f0");
	/* vector 10: AES-256, sector 0xff, 512 bytes; its first two blocks and its last */
	unhex("2718281828459045235360287471352662497757247093699959574966967627", k1);
	unhex("3141592653589793238462643383279502884197169399375105820974944592", k2);
	memset(iv, 0, 16);
	iv[0] = 0xff;
	for (int i = 0; i < 512; i++) {
		text[i] = (uint8_t)i;
	}
	CHECK(xe->init(xe, e, 32, k1, k2) == 0 && xe->set_tweak(e, tw, iv) == 0, "a key");
	CHECK(xe->xts(e, tw, 32, text, got) != NULL, "encrypt");
	check_hex("IEEE 1619 vector 10", got, "1c3b3a102f770386e4836c99e370cf9bea00803f5e482357a4ae12d414a3e63b");
	check_hex("IEEE 1619 vector 10, its end", got + 496, "c4f36ffda9fcea70b9c6e693e148c151");

	for (int i = 0; i < 300; i++) {
		size_t key_len = i % 2 ? 16 : 32, n = next() % 51, at;
		struct mc_aes_key a, b;

		fill(k1, 32);
		fill(k2, 32);
		fill(iv, 16);
		fill(text, sizeof(text));
		mc_aes_encrypt_key(&a, key_len, k1);
		mc_aes_encrypt_key(&b, key_len, k2);
		mc_aes_encrypt_blocks(&b, iv, t, 1);
		for (size_t j = 0; j < n; j++) {
			uint8_t top = t[15] >> 7;

			mc_xor(want + 16 * j, text + 16 * j, t, 16);
			mc_aes_encrypt_blocks(&a, want + 16 * j, want + 16 * j, 1);
			mc_xor(want + 16 * j, want + 16 * j, t, 16);
			for (int c = 15; c > 0; c--) {
				t[c] = (uint8_t)(t[c] << 1 | t[c - 1] >> 7);
			}
			t[0] = (uint8_t)(t[0] << 1) ^ (top ? 0x87 : 0);
		}
		xe->init(xe, e, key_len, k1, k2);
		xd->init(xd, d, key_len, k1, k2);
		xe->set_tweak(e, tw, iv);
		memcpy(got, text, sizeof(got));
		for (at = 0; at < n;) {
			size_t part = 1 + next() % (n - at);

			CHECK(xe->xts(e, tw, part, got + 16 * at, got + 16 * at) != NULL, "a part");
			at += part;
		}
		CHECK(memcmp(got, want, 16 * n) == 0, "xts encrypt, %zu blocks", n);
		xd->set_tweak(d, tw, iv);
		CHECK(xd->xts(d, tw, n, want, got) != NULL && memcmp(got, text, 16 * n) == 0, "xts decrypt, %zu blocks", n);
	}

	/* what must be refused: the same key twice, a length that is not XTS's, no tweak, more than 2^20 blocks under one */
	CHECK(xe->init(xe, e, 16, k1, k1) != 0 && all_zero(e, xe->size), "one key for both");
	CHECK(xe->init(xe, e, 24, k1, k2) != 0 && all_zero(e, xe->size), "AES-192");
	CHECK(xe->set_tweak(e, tw, iv) != 0, "a tweak without a key");
	memset(got, 0x5a, 32);
	CHECK(xe->xts(e, tw, 2, text, got) == NULL && all_zero(got, 32), "no key: zeros, not the text");
	CHECK(xe->init(xe, e, 16, k1, k2) == 0, "a key");
	memset(tw, 0xa5, xe->tweak_size);
	CHECK(xe->xts(e, tw, 2, text, got) == NULL && all_zero(got, 32), "a tweak never set");
	{
		const size_t most = 1u << 20;
		uint8_t *big = calloc(most, 16);

		CHECK(xe->set_tweak(e, tw, iv) == 0 && xe->xts(e, tw, most, big, big) != NULL, "2^20 blocks are allowed");
		CHECK(xe->xts(e, tw, 1, text, got) == NULL, "one more is not");
		free(big);
	}
}

/* The GCM submission's test cases (McGrew and Viega), the text and the tag: IVs of 12, 8 and 60 bytes, nothing at all */
static void
test_gcm_vectors(void)
{
	static const struct {
		const char *key, *iv, *aad, *text, *cipher, *tag;
	} v[] = {
		{ "00000000000000000000000000000000", "000000000000000000000000", "", "", "",
		  "58e2fccefa7e3061367f1d57a4e7455a" },
		{ "00000000000000000000000000000000", "000000000000000000000000", "", "00000000000000000000000000000000",
		  "0388dace60b6a392f328c2b971b2fe78", "ab6e47d42cec13bdf53a67b21257bddf" },
		{ "feffe9928665731c6d6a8f9467308308", "cafebabefacedbad", "feedfacedeadbeeffeedfacedeadbeefabaddad2",
		  "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
		  "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39", NULL, "3612d2e79e3b0785561be14aaca2fccb" },
		{ "feffe9928665731c6d6a8f9467308308",
		  "9313225df88406e555909c5aff5269aa6a7a9538534f7da1e4c303d2a318a728c3c0c951"
		  "56809539fcf0e2429a6b525416aedbf5a0de6a57a637b39b", "feedfacedeadbeeffeedfacedeadbeefabaddad2",
		  "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
		  "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39", NULL, "619cc5aefffe0bfa462af43c1699d050" },
		{ "feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308", "cafebabefacedbaddecaf888",
		  "feedfacedeadbeeffeedfacedeadbeefabaddad2",
		  "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
		  "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39", NULL, "76fc6ece0f4e1768cddf8853bb2d551b" },
	};
	const struct ccmode_gcm *e = &mc_aes_gcm_encrypt, *d = &mc_aes_gcm_decrypt;
	ccgcm_ctx_decl(e->size, c);
	uint8_t key[32], iv[64], aad[64], text[64], out[64], tag[16];

	for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
		size_t key_len = unhex(v[i].key, key), iv_len = unhex(v[i].iv, iv), aad_len = unhex(v[i].aad, aad);
		size_t n = unhex(v[i].text, text);

		CHECK(e->init(e, c, key_len, key) == 0 && e->set_iv(c, iv_len, iv) == 0, "case %zu", i);
		CHECK(e->gmac(c, aad_len, aad) == 0 && e->gcm(c, n, text, out) == 0, "case %zu", i);
		CHECK(e->finalize(c, 16, tag) == 0, "case %zu", i);
		check_hex("gcm: the tag", tag, v[i].tag);
		if (v[i].cipher != NULL) {
			check_hex("gcm: the cipher text", out, v[i].cipher);
		}
		CHECK(d->init(d, c, key_len, key) == 0 && d->set_iv(c, iv_len, iv) == 0, "case %zu", i);
		CHECK(d->gmac(c, aad_len, aad) == 0 && d->gcm(c, n, out, out) == 0, "case %zu", i);
		CHECK(d->finalize(c, 16, tag) == 0 && memcmp(out, text, n) == 0, "case %zu back", i);
	}
}

/* What GCM must refuse: calls out of their order, an IV used twice, a tag that is too short, one that is wrong */
static void
test_gcm_refuses(void)
{
	const struct ccmode_gcm *e = &mc_aes_gcm_encrypt, *d = &mc_aes_gcm_decrypt;
	ccgcm_ctx_decl(e->size, c);
	uint8_t key[16], iv[12], next_iv[12], text[48], out[48], again[48], tag[16], bad[16];

	fill(key, sizeof(key));
	fill(iv, sizeof(iv));
	fill(text, sizeof(text));

	memset(c, 0, e->size);
	memset(out, 0x5a, sizeof(out));
	CHECK(e->set_iv(c, 12, iv) != 0 && e->gmac(c, 4, text) != 0 && e->reset(c) != 0, "no key");
	CHECK(e->gcm(c, 48, text, out) != 0 && all_zero(out, 48), "no key: zeros, not the text");
	CHECK(e->init(e, c, 15, key) != 0 && all_zero(c, e->size), "a key of 15 bytes");

	CHECK(e->init(e, c, 16, key) == 0, "a key");
	CHECK(e->gcm(c, 48, text, out) != 0 && e->finalize(c, 16, tag) != 0, "no IV");
	CHECK(e->set_iv(c, 0, iv) != 0, "an empty IV");
	CHECK(e->set_iv(c, 12, iv) == 0 && e->set_iv(c, 12, iv) != 0, "a second IV");
	CHECK(e->gcm(c, 48, text, out) == 0 && e->gmac(c, 4, text) != 0, "additional data after the text");
	CHECK(e->finalize(c, 17, tag) != 0 && e->finalize(c, 11, tag) != 0 && e->finalize(c, 0, tag) != 0, "tags of no length");
	CHECK(e->finalize(c, 16, tag) == 0, "the tag");
	CHECK(e->finalize(c, 16, bad) != 0 && e->gcm(c, 48, text, again) != 0, "more after the end: the IV is spent");
	CHECK(e->set_iv(c, 12, iv) != 0 && e->reset(c) == 0 && e->set_iv(c, 12, iv) == 0, "a new IV wants a reset");
	CHECK(e->gcm(c, 48, text, again) == 0 && memcmp(out, again, 48) == 0, "the same again after a reset");

	/* every bit of the tag counts, and one of the text, and a short tag is compared for its length */
	for (int bit = 0; bit < 128 + 8; bit++) {
		CHECK(d->init(d, c, 16, key) == 0 && d->set_iv(c, 12, iv) == 0, "a key");
		memcpy(bad, tag, 16);
		memcpy(again, out, 48);
		if (bit < 128) {
			bad[bit / 8] ^= 1 << bit % 8;
		} else {
			again[bit % 48] ^= 1;
		}
		CHECK(d->gcm(c, 48, again, again) == 0 && d->finalize(c, 16, bad) != 0, "forged, bit %d", bit);
	}
	CHECK(d->init(d, c, 16, key) == 0 && d->set_iv(c, 12, iv) == 0 && d->gcm(c, 48, out, again) == 0 &&
	    d->finalize(c, 12, tag) == 0, "a tag of 12 bytes");

	/* a context that counts its own IVs: each the one before plus one, and nobody sets another */
	memset(iv + 4, 0xff, 8);
	iv[4] = 0;
	CHECK(mc_aes_gcm_init_with_iv(e, c, 16, key, iv) == 0, "its own IVs");
	CHECK(mc_aes_gcm_inc_iv(e, c, next_iv) != 0, "the first is not over");
	CHECK(e->gcm(c, 48, text, out) == 0 && e->finalize(c, 16, tag) == 0 && e->reset(c) == 0, "the first");
	CHECK(e->set_iv(c, 12, iv) != 0, "an IV from outside");
	CHECK(mc_aes_gcm_inc_iv(e, c, next_iv) == 0 && memcmp(next_iv, iv, 4) == 0 && next_iv[4] == 1 &&
	    all_zero(next_iv + 5, 7), "the next one");
	CHECK(e->gcm(c, 48, text, out) == 0 && e->finalize(c, 16, tag) == 0, "the second");
	CHECK(d->init(d, c, 16, key) == 0 && d->set_iv(c, 12, next_iv) == 0 && d->gcm(c, 48, out, again) == 0 &&
	    d->finalize(c, 16, tag) == 0 && memcmp(again, text, 48) == 0, "the second, read with the IV that was sent");
	CHECK(e->init(e, c, 16, key) == 0 && mc_aes_gcm_inc_iv(e, c, next_iv) != 0, "counting without init_with_iv");
}

/* GHASH by its definition (SP 800-38D 6.3: bit by bit) against both forms, over runs of any length */
static void
test_ghash_forms(struct mc_cpu all)
{
	static const struct mc_cpu none;
	uint8_t h[16], in[16 * 30], want[16], got[16];

	for (int i = 0; i < 200; i++) {
		struct mc_ghash_key k;
		struct mc_ghash_el a = { 0 }, b = { 0 };
		uint64_t yh = 0, yl = 0, hh, hl;
		size_t n = next() % 31;

		fill(h, sizeof(h));
		fill(in, sizeof(in));
		hh = cc_load64_be(h);
		hl = cc_load64_be(h + 8);
		for (size_t j = 0; j < n; j++) {
			uint64_t xh = yh ^ cc_load64_be(in + 16 * j), xl = yl ^ cc_load64_be(in + 16 * j + 8);
			uint64_t vh = hh, vl = hl;

			yh = yl = 0;
			for (int bit = 0; bit < 128; bit++) {
				uint64_t low = vl & 1;

				if ((bit < 64 ? xh >> (63 - bit) : xl >> (127 - bit)) & 1) {
					yh ^= vh;
					yl ^= vl;
				}
				vl = vl >> 1 | vh << 63;
				vh = vh >> 1 ^ (low ? 0xe1ull << 56 : 0);
			}
		}
		cc_store64_be(yh, want);
		cc_store64_be(yl, want + 8);
		mc_cpu = none;
		mc_ghash_init(&k, h);
		mc_ghash_blocks(&k, &a, in, n);
		mc_ghash_out(&a, got);
		CHECK(memcmp(got, want, 16) == 0, "ghash in C, %zu blocks", n);
		mc_cpu = all;
		mc_ghash_blocks(&k, &b, in, n);
		mc_ghash_out(&b, got);
		CHECK(memcmp(got, want, 16) == 0, "ghash with the instructions, %zu blocks", n);
	}
}

/* ChaCha20 four blocks at once against one at a time, the counter carried over 2^32 too */
static void
test_chacha_wide(void)
{
	uint8_t key[32], nonce[12], a[64 * 11], b[64 * 11];

	for (int i = 0; i < 100; i++) {
		uint32_t counter = i % 4 ? next() : 0u - next() % 12;
		size_t n = next() % 12;

		fill(key, sizeof(key));
		fill(nonce, sizeof(nonce));
		mc_chacha20_blocks(key, counter, nonce, a, n);
		for (size_t j = 0; j < n; j++) {
			mc_chacha20_blocks(key, counter + (uint32_t)j, nonce, b + 64 * j, 1);
		}
		CHECK(memcmp(a, b, 64 * n) == 0, "chacha20, %zu blocks", n);
	}
}

/* Poly1305: RFC 8439's 2.5.2 and the cases of A.3 made to catch a wrong carry or a missing last reduction */
static void
test_poly1305(void)
{
	static const struct {
		const char *key, *text, *tag;
	} v[] = {
		{ "85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b",
		  "43727970746f6772617068696320466f72756d2052657365617263682047726f7570", "a8061dc1305136c6c22b8baf0c0127a9" },
		{ "0200000000000000000000000000000000000000000000000000000000000000",     /* #7: h = 2^130 - 5 + 3 */
		  "ffffffffffffffffffffffffffffffff", "03000000000000000000000000000000" },
		{ "02000000000000000000000000000000ffffffffffffffffffffffffffffffff",     /* #8: the pad's carry out */
		  "02000000000000000000000000000000", "03000000000000000000000000000000" },
		{ "0100000000000000000000000000000000000000000000000000000000000000",     /* #9 */
		  "fffffffffffffffffffffffffffffffff0ffffffffffffffffffffffffffffff11000000000000000000000000000000",
		  "05000000000000000000000000000000" },
		{ "0100000000000000000000000000000000000000000000000000000000000000",     /* #10 */
		  "fffffffffffffffffffffffffffffffffbfefefefefefefefefefefefefefefe01010101010101010101010101010101",
		  "00000000000000000000000000000000" },
		{ "0200000000000000000000000000000000000000000000000000000000000000",     /* #11 */
		  "fdffffffffffffffffffffffffffffff", "faffffffffffffffffffffffffffffff" },
	};
	uint8_t key[32], text[64], tag[16];

	for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
		size_t n = unhex(v[i].text, text);

		unhex(v[i].key, key);
		for (size_t cut = 0; cut <= n; cut++) {
			struct mc_poly1305 p;

			mc_poly1305_init(&p, key);
			mc_poly1305_update(&p, text, cut);
			mc_poly1305_update(&p, text + cut, n - cut);
			mc_poly1305_final(&p, tag);
			check_hex("poly1305", tag, v[i].tag);
			CHECK(all_zero(&p, sizeof(p)), "the key left behind");
		}
	}
}

/* Poly1305 two blocks at a time (a long piece) against one (pieces of 16 bytes), with the largest numbers there are too */
static void
test_poly1305_pairs(void)
{
	uint8_t key[32], text[16 * 40], whole[16], single[16];

	for (int i = 0; i < 2000; i++) {
		size_t n = next() % (sizeof(text) + 1);
		struct mc_poly1305 p;

		fill(key, sizeof(key));
		fill(text, sizeof(text));
		if (i % 4 == 0) {
			memset(key, 0xff, sizeof(key));
		}
		if (i % 3 == 0) {
			memset(text, 0xff, sizeof(text));
		}
		mc_poly1305_init(&p, key);
		mc_poly1305_update(&p, text, n);
		mc_poly1305_final(&p, whole);
		mc_poly1305_init(&p, key);
		for (size_t at = 0; at < n; at += 16) {
			mc_poly1305_update(&p, text + at, n - at < 16 ? n - at : 16);
		}
		mc_poly1305_final(&p, single);
		CHECK(memcmp(whole, single, 16) == 0, "poly1305, %zu bytes at once", n);
	}
}

/* ChaCha20-Poly1305: RFC 8439's A.5 to decrypt, and what must be refused */
static void
test_chachapoly(void)
{
	ccchacha20poly1305_ctx c;
	uint8_t key[32], nonce[12], aad[12], text[300], out[300], again[300], tag[16], bad[16];
	size_t n;

	/* 2.8.2 is the boot's self-test; A.5, the first 64 bytes of the text and the tag of all of it */
	unhex("1c9240a5eb55d38af333888604f6b5f0473917c1402b80099dca5cbc207075c0", key);
	unhex("000000000102030405060708", nonce);
	unhex("f33388860000000000004e91", aad);
	n = unhex("64a0861575861af460f062c79be643bd5e805cfd345cf389f108670ac76c8cb24c6cfc18755d43eea09ee94e382d26b0"
	    "bdb7b73c321b0100d4f03b7f355894cf332f830e710b97ce98c8a84abd0b948114ad176e008d33bd60f982b1ff37c855"
	    "9797a06ef4f0ef61c186324e2b3506383606907b6a7c02b0f9f6157b53c867e4b9166c767b804d46a59b5216cde7a4e9"
	    "9040c5a40433225ee282a1b0a06c523eaf4534d7f83fa1155b0047718cbc546a0d072b04b3564eea1b422273f548271a"
	    "0bb2316053fa76991955ebd63159434ecebb4e466dae5a1073a6727627097a1049e617d91d361094fa68f0ff77987130"
	    "305beaba2eda04df997b714d6c6f2c29a6ad5cb4022b02709b", text);
	unhex("eead9d67890cbb22392336fea1851f38", tag);
	CHECK(mc_ccp_init(NULL, &c, key) == 0 && mc_ccp_setnonce(NULL, &c, nonce) == 0, "a key");
	CHECK(mc_ccp_aad(NULL, &c, sizeof(aad), aad) == 0 && mc_ccp_decrypt(NULL, &c, n, text, out) == 0, "decrypt");
	CHECK(mc_ccp_verify(NULL, &c, tag) == 0, "RFC 8439 A.5: the tag");
	CHECK(memcmp(out, "Internet-Drafts are draft documents valid for a maximum of six months", 69) == 0, "RFC 8439 A.5");

	memset(&c, 0, sizeof(c));
	memset(out, 0x5a, sizeof(out));
	CHECK(mc_ccp_setnonce(NULL, &c, nonce) != 0 && mc_ccp_aad(NULL, &c, 4, aad) != 0 && mc_ccp_reset(NULL, &c) != 0, "no key");
	CHECK(mc_ccp_encrypt(NULL, &c, 300, text, out) != 0 && all_zero(out, 300), "no key: zeros, not the text");
	fill(key, sizeof(key));
	fill(nonce, sizeof(nonce));
	fill(text, sizeof(text));
	mc_ccp_init(NULL, &c, key);
	CHECK(mc_ccp_encrypt(NULL, &c, 300, text, out) != 0 && mc_ccp_finalize(NULL, &c, tag) != 0, "no nonce");
	CHECK(mc_ccp_setnonce(NULL, &c, nonce) == 0 && mc_ccp_setnonce(NULL, &c, nonce) != 0, "a second nonce");
	CHECK(mc_ccp_encrypt(NULL, &c, 300, text, out) == 0 && mc_ccp_aad(NULL, &c, 4, aad) != 0, "additional data after the text");
	CHECK(mc_ccp_decrypt(NULL, &c, 300, text, again) != 0 && mc_ccp_verify(NULL, &c, tag) != 0, "both ways in one message");
	CHECK(mc_ccp_finalize(NULL, &c, tag) == 0 && mc_ccp_finalize(NULL, &c, bad) != 0, "the tag, once");
	CHECK(mc_ccp_encrypt(NULL, &c, 300, text, again) != 0 && mc_ccp_setnonce(NULL, &c, nonce) != 0, "the nonce is spent");
	for (int bit = 0; bit <= 128; bit++) {
		memcpy(bad, tag, 16);
		if (bit < 128) {
			bad[bit / 8] ^= 1 << bit % 8;
		}
		CHECK(mc_ccp_reset(NULL, &c) == 0 && mc_ccp_setnonce(NULL, &c, nonce) == 0, "a reset");
		memcpy(again, out, sizeof(out));
		CHECK(mc_ccp_decrypt(NULL, &c, 300, again, again) == 0 && (mc_ccp_verify(NULL, &c, bad) == 0) == (bit == 128),
		    "forged, bit %d", bit);
	}
	CHECK(memcmp(again, text, sizeof(text)) == 0, "the text back");
}

/* Every digest with the processor's instructions and without, over any length and cut, the two taking turns within one */
static void
test_digest_forms(struct mc_cpu all)
{
	static const struct mc_cpu none;
	static const struct ccdigest_info *const digests[] = { &mc_md5_di, &mc_sha1_di, &mc_sha256_di, &mc_sha384_di, &mc_sha512_di };
	uint8_t text[1500], a[64], b[64];

	for (int i = 0; i < 1000; i++) {
		const struct ccdigest_info *di = digests[i % 5];
		size_t n = next() % sizeof(text);

		fill(text, sizeof(text));
		mc_cpu = none;
		mc_digest(di, n, text, a);
		ccdigest_di_decl(di, c);
		ccdigest_init(di, c);
		for (size_t at = 0; at < n;) {
			size_t part = 1 + next() % (n - at);

			mc_cpu = next() % 3 ? all : none;
			ccdigest_update(di, c, part, text + at);
			at += part;
		}
		mc_cpu = all;
		di->final(di, c, b);
		CHECK(memcmp(a, b, di->output_size) == 0, "%zu-byte digest of %zu bytes", di->output_size, n);
	}
}

/* RFC 3962 appendix B's lengths there and back, in place and not, in one call and after whole blocks in another; and what
 * is refused: a text of a block or less, a mode with other blocks, a context without a key */
static void
test_cts(void)
{
	static const uint8_t key[16] = "chicken teriyaki";
	static const char text[] = "I would like the General Gau's Chicken, please, and wonton soup.";
	static const struct {
		size_t n;
		const char *want, *next;        /* next: what the following text would be chained to */
	} vectors[] = {
		{ 17, "c6353568f2bf8cb4d8a580362da7ff7f97", "c6353568f2bf8cb4d8a580362da7ff7f" },
		{ 31, "fc00783e0efdb2c1d445d4c8eff7ed2297687268d6ecccc0c07b25e25ecfe5", "fc00783e0efdb2c1d445d4c8eff7ed22" },
		{ 32, "39312523a78662d5be7fcbcc98ebf5a897687268d6ecccc0c07b25e25ecfe584", "39312523a78662d5be7fcbcc98ebf5a8" },
		{ 47, "97687268d6ecccc0c07b25e25ecfe584b3fffd940c16a18c1b5549d2f838029e39312523a78662d5be7fcbcc98ebf5",
		  "b3fffd940c16a18c1b5549d2f838029e" },
		{ 64, "97687268d6ecccc0c07b25e25ecfe58439312523a78662d5be7fcbcc98ebf5a84807efe836ee89a526730dbc2f7bc840"
		      "9dad8bbb96c4cdc03bc103e1a194bbd8", "4807efe836ee89a526730dbc2f7bc840" },
	};
	const struct ccmode_cbc *enc = &mc_aes_cbc_encrypt, *dec = &mc_aes_cbc_decrypt;
	struct ccmode_cbc odd = mc_aes_cbc_encrypt;
	cccbc_ctx_decl(enc->size, e);
	cccbc_ctx_decl(dec->size, d);

	enc->init(enc, e, 16, key);
	dec->init(dec, d, 16, key);
	for (size_t v = 0; v < sizeof(vectors) / sizeof(vectors[0]); v++) {
		const size_t n = vectors[v].n;
		uint8_t want[64], next[16], iv[16] = { 0 }, out[65], back[65];

		unhex(vectors[v].want, want);
		unhex(vectors[v].next, next);
		memset(out, 0x55, sizeof(out));
		memset(back, 0x55, sizeof(back));
		CHECK(mc_cts3_encrypt(enc, e, (cccbc_iv *)iv, n, text, out) == n && memcmp(out, want, n) == 0, "%zu bytes", n);
		CHECK(out[n] == 0x55 && memcmp(iv, next, 16) == 0, "%zu bytes: past the end, or the next chain", n);
		memset(iv, 0, 16);
		CHECK(mc_cts3_decrypt(dec, d, (cccbc_iv *)iv, n, out, back) == n && memcmp(back, text, n) == 0, "%zu bytes back", n);
		CHECK(back[n] == 0x55 && memcmp(iv, next, 16) == 0, "%zu bytes back: past the end, or the next chain", n);
		memset(iv, 0, 16);
		CHECK(mc_cts3_decrypt(dec, d, (cccbc_iv *)iv, n, out, out) == n && memcmp(out, text, n) == 0, "%zu in place", n);
	}
	/* as Kerberos in the kernel calls it: whole blocks by CBC first, the rest by this with the chain CBC left */
	{
		uint8_t want[64], iv[16] = { 0 }, out[47];

		unhex(vectors[3].want, want);
		enc->cbc(e, (cccbc_iv *)iv, 1, text, out);
		CHECK(mc_cts3_encrypt(enc, e, (cccbc_iv *)iv, 31, text + 16, out + 16) == 31 && memcmp(out, want, 47) == 0, "in two");
	}
	for (size_t n = 0; n <= 16; n++) {
		uint8_t iv[16] = { 0 }, out[17], none[17] = { 0 };

		memset(out, 0x55, sizeof(out));
		CHECK(mc_cts3_encrypt(enc, e, (cccbc_iv *)iv, n, text, out) == 0 && memcmp(out, none, n) == 0 && out[n] == 0x55,
		    "%zu bytes, not more than a block", n);
		memset(out, 0x55, sizeof(out));
		CHECK(mc_cts3_decrypt(dec, d, (cccbc_iv *)iv, n, text, out) == 0 && memcmp(out, none, n) == 0 && out[n] == 0x55,
		    "%zu bytes back, not more than a block", n);
	}
	{
		uint8_t iv[16] = { 0 }, out[40], none[40] = { 0 };

		memset(out, 0x55, sizeof(out));
		odd.block_size = 1;
		CHECK(mc_cts3_encrypt(&odd, e, (cccbc_iv *)iv, 40, text, out) == 0 && memcmp(out, none, 40) == 0, "blocks of one byte");
		memset(e, 0, enc->size);
		memset(d, 0, dec->size);
		memset(out, 0x55, sizeof(out));
		CHECK(mc_cts3_encrypt(enc, e, (cccbc_iv *)iv, 40, text, out) == 0 && memcmp(out, none, 40) == 0, "no key");
		memset(out, 0x55, sizeof(out));
		CHECK(mc_cts3_decrypt(dec, d, (cccbc_iv *)iv, 40, text, out) == 0 && memcmp(out, none, 40) == 0, "no key, back");
	}
}

/* What no RSA key and no signature is. (That the arithmetic is right, crypto_vectors.py holds against OpenSSL, with keys
 * of every length; here the self-test's 2048 bits have to do.) */
static void
test_rsa_refuses(void)
{
	static const uint8_t f4[3] = { 1, 0, 1 }, two[1] = { 2 }, one[1] = { 1 }, none[1] = { 0 }, three[2] = { 0, 3 };
	uint8_t m[513], sig[256] = { 0 }, digest[64] = { 0 };
	bool valid = true;
	ccrsa_pub_ctx_decl_nbits(4096, key);

#define MAKE(e, elen, mod, mlen) (ccrsa_ctx_n(key) = ccn_nof(4096), mc_rsa_make_pub(key, elen, e, mlen, mod))
	memset(m, 0xff, sizeof(m));
	CHECK(MAKE(f4, 3, m, 256) == 0 && ccrsa_ctx_n(key) == 32 && key->pb_bitlen == 2048, "2048 bits");
	CHECK(MAKE(three, 2, m, 512) == 0 && ccrsa_ctx_n(key) == 64, "4096 bits, an exponent with a zero before it");
	CHECK(MAKE(f4, 3, m, 513) != 0, "4104 bits");
	CHECK(MAKE(f4, 3, m, 127) != 0, "1016 bits");
	CHECK(MAKE(f4, 3, m, 0) != 0, "no modulus");
	CHECK(MAKE(f4, 0, m, 256) != 0, "no exponent");
	CHECK(MAKE(none, 1, m, 256) != 0 && MAKE(one, 1, m, 256) != 0 && MAKE(two, 1, m, 256) != 0, "the exponents 0, 1 and 2");
	CHECK(MAKE(m, 256, m, 256) != 0, "an exponent as large as the modulus");
	ccrsa_ctx_n(key) = 16;
	CHECK(mc_rsa_make_pub(key, 3, f4, 256, m) != 0, "a modulus larger than the context");
	CHECK(mc_rsa_verify_pkcs1v15(key, CC_DIGEST_OID_SHA256, 32, digest, 256, sig, &valid) != 0 && !valid, "a refused key used");
	m[255] = 0xfe;
	CHECK(MAKE(f4, 3, m, 256) != 0, "an even modulus");
	m[255] = 0xff;
	memset(m, 0, 2);
	CHECK(MAKE(f4, 3, m, 256) == 0 && key->pb_bitlen == 2032, "zeros before the modulus");
	m[0] = m[1] = 0xff;

	CHECK(MAKE(f4, 3, m, 256) == 0, "the key again");
#define VERIFY(oid, dlen, slen, s) (valid = true, mc_rsa_verify_pkcs1v15(key, oid, dlen, digest, slen, s, &valid))
	CHECK(VERIFY(CC_DIGEST_OID_SHA256, 32, 256, sig) == 0 && !valid, "a signature of zeros is a wrong one");
	CHECK(VERIFY(CC_DIGEST_OID_SHA256, 32, 255, sig) != 0 && !valid, "a byte short");
	CHECK(VERIFY(CC_DIGEST_OID_SHA256, 32, 0, sig) != 0 && !valid, "no signature");
	CHECK(VERIFY(CC_DIGEST_OID_SHA256, 32, 256, m) != 0 && !valid, "as large as the modulus");
	CHECK(VERIFY(CC_DIGEST_OID_SHA256, 0, 256, sig) != 0 && !valid, "no digest");
	CHECK(VERIFY(CC_DIGEST_OID_SHA256, 65, 256, sig) != 0 && !valid, "a digest longer than any");
	CHECK(VERIFY(NULL, 32, 256, sig) != 0 && !valid, "a digest with no name");
	CHECK(VERIFY(NULL, 36, 256, sig) == 0 && !valid, "TLS 1.1's, which has none");
	CHECK(VERIFY((const uint8_t *)"\x04\x05", 32, 256, sig) != 0 && !valid, "a name that is no OID");
#undef VERIFY
#undef MAKE
}

static void
run(const char *name, struct mc_cpu cpu)
{
	form = name;
	mc_cpu = cpu;
	test_selftests();
	test_aes_vectors();
	test_aes_modes();
	test_xts();
	test_gcm_vectors();
	test_gcm_refuses();
	test_digest_vectors();
	test_chacha_vectors();
	test_chacha_wide();
	test_poly1305();
	test_poly1305_pairs();
	test_chachapoly();
	test_cts();
	test_rsa_refuses();
	fflush(stdout);
	test_bad_key();
}

int
main(void)
{
	struct mc_cpu none = { 0 }, all = host_cpu();

	run("portable", none);
	if (all.aes || all.sha256) {
		run("with the processor's instructions", all);
	}
	form = "both";
	test_aes_forms(all);
	test_ghash_forms(all);
	test_digest_forms(all);
	printf("minicrypto_test: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
