/*
 * minicrypto: is an RSA signature right (RFC 8017, RSASSA-PKCS1-v1_5), in the two calls the kernel's crypto interface has
 * for it. Verifying alone: there is no private key here, nothing that signs and nothing that decrypts. So nothing in this
 * file is a secret, and its time may depend on what it is given, unlike that of the rest of osfmk/minicrypto/.
 *
 * A signature is raised to the public exponent modulo the key's modulus and must be, byte for byte, the one encoding of the
 * digest there is. That encoding is built and compared, not taken apart: reading the padding and the ASN.1 out of what a
 * stranger sent is where verifiers have been fooled (Bleichenbacher's forgery of 2006, CVE-2006-4339).
 */
#include <corecrypto/cc.h>
#include <corecrypto/cc_error.h>
#include <corecrypto/cc_priv.h>
#include <corecrypto/ccdigest.h>
#include <corecrypto/ccrsa.h>
#include <stdbool.h>
#include <string.h>

#include "minicrypto.h"

#define RSA_MAX_BITS    4096            /* RSA_MAX_KEY_BITSIZE of libkern/crypto/rsa.h */
#define RSA_MIN_BITS    1024            /* SP 800-131A: shorter ones prove nothing, not even in old signatures */
#define RSA_MAX_N       (RSA_MAX_BITS / 64)
#define RSA_MAX_BYTES   (RSA_MAX_BITS / 8)

_Static_assert(sizeof(cc_unit) == 8, "the arithmetic is on 64-bit words");

/*
 * What struct ccrsa_pub_ctx holds behind its header, by ccrsa.h: the modulus m, -1/m modulo 2^64, R^2 modulo m (R is
 * 2^(64 n)) and the exponent, n words each but the second, the least significant word first.
 */
struct rsa_key {
	const cc_unit *m, *r2, *e;
	cc_unit m0inv;
	size_t n;
};

static struct rsa_key
rsa_key(const struct ccrsa_pub_ctx *ctx)
{
	const size_t n = ctx->pb_n;

	return (struct rsa_key){ .m = ctx->pb_ccn, .m0inv = ctx->pb_ccn[n], .r2 = ctx->pb_ccn + n + 1,
		                 .e = ctx->pb_ccn + 2 * n + 1, .n = n };
}

/* ------------------------------------------------- numbers of n words --- */

static void
load(cc_unit *r, size_t n, const uint8_t *bytes, size_t nbytes)
{
	memset(r, 0, n * sizeof(*r));
	for (size_t i = 0; i < nbytes; i++) {
		r[i / 8] |= (cc_unit)bytes[nbytes - 1 - i] << (i % 8 * 8);
	}
}

static void
store(uint8_t *bytes, size_t nbytes, const cc_unit *a)
{
	for (size_t i = 0; i < nbytes; i++) {
		bytes[nbytes - 1 - i] = (uint8_t)(a[i / 8] >> (i % 8 * 8));
	}
}

static size_t
bits_of(const cc_unit *a, size_t n)
{
	while (n > 0 && a[n - 1] == 0) {
		n--;
	}
	return n == 0 ? 0 : 64 * n - (size_t)__builtin_clzll(a[n - 1]);
}

static bool
below(const cc_unit *a, const cc_unit *b, size_t n)
{
	while (n-- > 0) {
		if (a[n] != b[n]) {
			return a[n] < b[n];
		}
	}
	return false;
}

/* r = a - b, and what it borrowed is dropped */
static void
subtract(cc_unit *r, const cc_unit *a, const cc_unit *b, size_t n)
{
	cc_unit borrow = 0;

	for (size_t i = 0; i < n; i++) {
		unsigned __int128 d = (unsigned __int128)a[i] - b[i] - borrow;

		r[i] = (cc_unit)d;
		borrow = (cc_unit)(d >> 64) & 1;
	}
}

/* r = 2 r modulo m; r is below m */
static void
twice(cc_unit *r, const cc_unit *m, size_t n)
{
	cc_unit carry = 0;

	for (size_t i = 0; i < n; i++) {
		cc_unit top = r[i] >> 63;

		r[i] = r[i] << 1 | carry;
		carry = top;
	}
	if (carry != 0 || !below(r, m, n)) {
		subtract(r, r, m, n);
	}
}

/* r = a b / R modulo m, Montgomery's product, one word of b at a time; a and b are below m, and r may be either */
static void
product(cc_unit *r, const cc_unit *a, const cc_unit *b, const struct rsa_key *k)
{
	const size_t n = k->n;
	cc_unit t[RSA_MAX_N + 1] = { 0 };       /* below 2 m between the rounds */

	for (size_t i = 0; i < n; i++) {
		unsigned __int128 x = (unsigned __int128)a[0] * b[i] + t[0];
		const cc_unit q = (cc_unit)x * k->m0inv;        /* what makes the lowest word zero */
		unsigned __int128 y = (unsigned __int128)q * k->m[0] + (cc_unit)x;

		for (size_t j = 1; j < n; j++) {
			x = (unsigned __int128)a[j] * b[i] + t[j] + (cc_unit)(x >> 64);
			y = (unsigned __int128)q * k->m[j] + (cc_unit)x + (cc_unit)(y >> 64);
			t[j - 1] = (cc_unit)y;
		}
		x = (unsigned __int128)t[n] + (cc_unit)(x >> 64) + (cc_unit)(y >> 64);
		t[n - 1] = (cc_unit)x;
		t[n] = (cc_unit)(x >> 64);
	}
	if (t[n] != 0 || !below(t, k->m, n)) {
		subtract(r, t, k->m, n);
	} else {
		memcpy(r, t, n * sizeof(*r));
	}
}

/* s = s^e modulo m, from the exponent's highest bit down */
static void
power(cc_unit *s, const struct rsa_key *k)
{
	static const cc_unit one[RSA_MAX_N] = { 1 };
	cc_unit base[RSA_MAX_N], r[RSA_MAX_N];

	product(base, s, k->r2, k);
	memcpy(r, base, k->n * sizeof(*r));
	for (size_t bit = bits_of(k->e, k->n) - 1; bit-- > 0;) {
		product(r, r, r, k);
		if (k->e[bit / 64] >> (bit % 64) & 1) {
			product(r, r, base, k);
		}
	}
	product(s, r, one, k);
}

/* ------------------------------------------------------- the two calls --- */

/*
 * A key from its numbers, both big-endian. The context's n says on the way in how many words there is room for, and
 * afterwards how many the modulus has: 0 when the key was refused, which the other call then refuses too.
 */
int
mc_rsa_make_pub(ccrsa_pub_ctx_t pubk, size_t exp_nbytes, const uint8_t *exp, size_t mod_nbytes, const uint8_t *mod)
{
	const size_t room = pubk->pb_n < RSA_MAX_N ? pubk->pb_n : RSA_MAX_N;
	cc_unit *m = pubk->pb_ccn, *r2, *e, inverse;
	size_t n, bits;

	pubk->pb_n = 0;
	pubk->pb_bitlen = 0;
	pubk->pb_funcs = NULL;
	for (; mod_nbytes > 0 && mod[0] == 0; mod_nbytes--) {
		mod++;
	}
	for (; exp_nbytes > 0 && exp[0] == 0; exp_nbytes--) {
		exp++;
	}
	n = (mod_nbytes + 7) / 8;
	if (n == 0 || n > room || exp_nbytes == 0 || exp_nbytes > mod_nbytes) {
		return CCRSA_KEY_ERROR;
	}
	r2 = m + n + 1;
	e = m + 2 * n + 1;
	load(m, n, mod, mod_nbytes);
	load(e, n, exp, exp_nbytes);
	bits = bits_of(m, n);
	/* (an even modulus is no product of two odd primes, an even exponent has no inverse, and 1 lets every text sign itself) */
	if (bits < RSA_MIN_BITS || (m[0] & 1) == 0 || (e[0] & 1) == 0 || bits_of(e, n) < 2 || !below(e, m, n)) {
		return CCRSA_KEY_ERROR;
	}

	/* 1/m modulo 2^64 by Newton: an odd number is its own inverse in three bits, and each step doubles them */
	inverse = m[0];
	for (int i = 0; i < 5; i++) {
		inverse *= 2 - m[0] * inverse;
	}
	m[n] = 0 - inverse;

	/* R^2 is 2^(128 n): from the highest power of two below m, doubled the rest of the way */
	memset(r2, 0, n * sizeof(*r2));
	r2[(bits - 1) / 64] = (cc_unit)1 << ((bits - 1) % 64);
	for (size_t i = bits - 1; i < 128 * n; i++) {
		twice(r2, m, n);
	}
	pubk->pb_bitlen = bits;
	pubk->pb_n = n;
	return 0;
}

/*
 * What a right signature of this digest is under the key (RFC 8017 9.2, EMSA-PKCS1-v1_5), nbytes of it: 0, 1, a run of
 * 0xff, 0, and the DER of which digest it is and its value. Without an oid the digest stands there alone, which is TLS
 * 1.1's MD5 and SHA-1 one after the other (RFC 4346 7.4.3) and nothing else. False for what has no encoding.
 */
static bool
encode(uint8_t *em, size_t nbytes, const uint8_t *oid, size_t digest_len, const uint8_t *digest)
{
	uint8_t head[32];
	size_t used = 0, oid_len;

	if (oid == NULL) {
		if (digest_len != 36) {
			return false;
		}
	} else {
		if (oid[0] != 0x06 || oid[1] == 0 || oid[1] > 16 || digest_len == 0 || digest_len > MAX_DIGEST_OUTPUT_SIZE) {
			return false;
		}
		oid_len = 2 + (size_t)oid[1];
		head[used++] = 0x30;                                    /* DigestInfo ::= SEQUENCE { */
		head[used++] = (uint8_t)(2 + oid_len + 2 + 2 + digest_len);
		head[used++] = 0x30;                                    /*   AlgorithmIdentifier: SEQUENCE { */
		head[used++] = (uint8_t)(oid_len + 2);
		memcpy(head + used, oid, oid_len);                      /*     the digest's name, */
		used += oid_len;
		head[used++] = 0x05;                                    /*     NULL } */
		head[used++] = 0x00;
		head[used++] = 0x04;                                    /*   OCTET STRING } */
		head[used++] = (uint8_t)digest_len;
	}
	if (nbytes < 3 + 8 + used + digest_len) {
		return false;
	}
	memset(em, 0xff, nbytes);
	em[0] = 0;
	em[1] = 1;
	em[nbytes - digest_len - used - 1] = 0;
	memcpy(em + nbytes - digest_len - used, head, used);
	memcpy(em + nbytes - digest_len, digest, digest_len);
	return true;
}

/* 0 and *valid when the signature is right; 0 and not *valid when it is wrong; an error, and not *valid, for what is none */
int
mc_rsa_verify_pkcs1v15(ccrsa_pub_ctx_t pubk, const uint8_t *oid, size_t digest_len, const uint8_t *digest, size_t sig_len,
    const uint8_t *sig, bool *valid)
{
	uint8_t want[RSA_MAX_BYTES], got[RSA_MAX_BYTES];
	const size_t nbytes = (pubk->pb_bitlen + 7) / 8;
	cc_unit s[RSA_MAX_N];
	struct rsa_key k;

	*valid = false;
	if (pubk->pb_n == 0 || pubk->pb_n > RSA_MAX_N || nbytes <= 8 * (pubk->pb_n - 1) || nbytes > 8 * pubk->pb_n) {
		return CCRSA_KEY_ERROR;
	}
	k = rsa_key(pubk);
	if (sig_len != nbytes) {
		return CCRSA_INVALID_INPUT;
	}
	load(s, k.n, sig, sig_len);
	/* (one above the modulus would be a second signature of the same text) */
	if (!below(s, k.m, k.n)) {
		return CCRSA_INVALID_INPUT;
	}
	if (!encode(want, nbytes, oid, digest_len, digest)) {
		return CCRSA_ENCODING_ERROR;
	}
	power(s, &k);
	store(got, nbytes, s);
	*valid = memcmp(got, want, nbytes) == 0;
	return 0;
}

/* RFC 7515 A.2: a key of 2048 bits, SHA-256 of its text, and the signature; then the same of another digest */
const char *
mc_rsa_selftest(void)
{
	static const uint8_t exponent[3] = { 0x01, 0x00, 0x01 };
	static const uint8_t modulus[256] = {
		0xa1, 0xf8, 0x16, 0x0a, 0xe2, 0xe3, 0xc9, 0xb4, 0x65, 0xce, 0x8d, 0x2d, 0x65, 0x62, 0x63, 0x36,
		0x2b, 0x92, 0x7d, 0xbe, 0x29, 0xe1, 0xf0, 0x24, 0x77, 0xfc, 0x16, 0x25, 0xcc, 0x90, 0xa1, 0x36,
		0xe3, 0x8b, 0xd9, 0x34, 0x97, 0xc5, 0xb6, 0xea, 0x63, 0xdd, 0x77, 0x11, 0xe6, 0x7c, 0x74, 0x29,
		0xf9, 0x56, 0xb0, 0xfb, 0x8a, 0x8f, 0x08, 0x9a, 0xdc, 0x4b, 0x69, 0x89, 0x3c, 0xc1, 0x33, 0x3f,
		0x53, 0xed, 0xd0, 0x19, 0xb8, 0x77, 0x84, 0x25, 0x2f, 0xec, 0x91, 0x4f, 0xe4, 0x85, 0x77, 0x69,
		0x59, 0x4b, 0xea, 0x42, 0x80, 0xd3, 0x2c, 0x0f, 0x55, 0xbf, 0x62, 0x94, 0x4f, 0x13, 0x03, 0x96,
		0xbc, 0x6e, 0x9b, 0xdf, 0x6e, 0xbd, 0xd2, 0xbd, 0xa3, 0x67, 0x8e, 0xec, 0xa0, 0xc6, 0x68, 0xf7,
		0x01, 0xb3, 0x8d, 0xbf, 0xfb, 0x38, 0xc8, 0x34, 0x2c, 0xe2, 0xfe, 0x6d, 0x27, 0xfa, 0xde, 0x4a,
		0x5a, 0x48, 0x74, 0x97, 0x9d, 0xd4, 0xb9, 0xcf, 0x9a, 0xde, 0xc4, 0xc7, 0x5b, 0x05, 0x85, 0x2c,
		0x2c, 0x0f, 0x5e, 0xf8, 0xa5, 0xc1, 0x75, 0x03, 0x92, 0xf9, 0x44, 0xe8, 0xed, 0x64, 0xc1, 0x10,
		0xc6, 0xb6, 0x47, 0x60, 0x9a, 0xa4, 0x78, 0x3a, 0xeb, 0x9c, 0x6c, 0x9a, 0xd7, 0x55, 0x31, 0x30,
		0x50, 0x63, 0x8b, 0x83, 0x66, 0x5c, 0x6f, 0x6f, 0x7a, 0x82, 0xa3, 0x96, 0x70, 0x2a, 0x1f, 0x64,
		0x1b, 0x82, 0xd3, 0xeb, 0xf2, 0x39, 0x22, 0x19, 0x49, 0x1f, 0xb6, 0x86, 0x87, 0x2c, 0x57, 0x16,
		0xf5, 0x0a, 0xf8, 0x35, 0x8d, 0x9a, 0x8b, 0x9d, 0x17, 0xc3, 0x40, 0x72, 0x8f, 0x7f, 0x87, 0xd8,
		0x9a, 0x18, 0xd8, 0xfc, 0xab, 0x67, 0xad, 0x84, 0x59, 0x0c, 0x2e, 0xcf, 0x75, 0x93, 0x39, 0x36,
		0x3c, 0x07, 0x03, 0x4d, 0x6f, 0x60, 0x6f, 0x9e, 0x21, 0xe0, 0x54, 0x56, 0xca, 0xe5, 0xe9, 0xa1,
	};
	static const uint8_t signature[256] = {
		0x70, 0x2e, 0x21, 0x89, 0x43, 0xe8, 0x8f, 0xd1, 0x1e, 0xb5, 0xd8, 0x2d, 0xbf, 0x78, 0x45, 0xf3,
		0x41, 0x06, 0xae, 0x1b, 0x81, 0xff, 0xf7, 0x73, 0x11, 0x16, 0xad, 0xd1, 0x71, 0x7d, 0x83, 0x65,
		0x6d, 0x42, 0x0a, 0xfd, 0x3c, 0x96, 0xee, 0xdd, 0x73, 0xa2, 0x66, 0x3e, 0x51, 0x66, 0x68, 0x7b,
		0x00, 0x0b, 0x87, 0x22, 0x6e, 0x01, 0x87, 0xed, 0x10, 0x73, 0xf9, 0x45, 0xe5, 0x82, 0xad, 0xfc,
		0xef, 0x16, 0xd8, 0x5a, 0x79, 0x8e, 0xe8, 0xc6, 0x6d, 0xdb, 0x3d, 0xb8, 0x97, 0x5b, 0x17, 0xd0,
		0x94, 0x02, 0xbe, 0xed, 0xd5, 0xd9, 0xd9, 0x70, 0x07, 0x10, 0x8d, 0xb2, 0x81, 0x60, 0xd5, 0xf8,
		0x04, 0x0c, 0xa7, 0x44, 0x57, 0x62, 0xb8, 0x1f, 0xbe, 0x7f, 0xf9, 0xd9, 0x2e, 0x0a, 0xe7, 0x6f,
		0x24, 0xf2, 0x5b, 0x33, 0xbb, 0xe6, 0xf4, 0x4a, 0xe6, 0x1e, 0xb1, 0x04, 0x0a, 0xcb, 0x20, 0x04,
		0x4d, 0x3e, 0xf9, 0x12, 0x8e, 0xd4, 0x01, 0x30, 0x79, 0x5b, 0xd4, 0xbd, 0x3b, 0x41, 0xee, 0xca,
		0xd0, 0x66, 0xab, 0x65, 0x19, 0x81, 0xfd, 0xe4, 0x8d, 0xf7, 0x7f, 0x37, 0x2d, 0xc3, 0x8b, 0x9f,
		0xaf, 0xdd, 0x3b, 0xef, 0xb1, 0x8b, 0x5d, 0xa3, 0xcc, 0x3c, 0x2e, 0xb0, 0x2f, 0x9e, 0x3a, 0x41,
		0xd6, 0x12, 0xca, 0xad, 0x15, 0x91, 0x12, 0x73, 0xa0, 0x5f, 0x23, 0xb9, 0xe8, 0x38, 0xfa, 0xaf,
		0x84, 0x9d, 0x69, 0x84, 0x29, 0xef, 0x5a, 0x1e, 0x88, 0x79, 0x82, 0x36, 0xc3, 0xd4, 0x0e, 0x60,
		0x45, 0x22, 0xa5, 0x44, 0xc8, 0xf2, 0x7a, 0x7a, 0x2d, 0xb8, 0x06, 0x63, 0xd1, 0x6c, 0xf7, 0xca,
		0xea, 0x56, 0xde, 0x40, 0x5c, 0xb2, 0x21, 0x5a, 0x45, 0xb2, 0xc2, 0x55, 0x66, 0xb5, 0x5a, 0xc1,
		0xa7, 0x48, 0xa0, 0x70, 0xdf, 0xc8, 0xa3, 0x2a, 0x46, 0x95, 0x43, 0xd0, 0x19, 0xee, 0xfb, 0x47,
	};
	static const uint8_t digest[32] = {
		0xc8, 0x8a, 0x34, 0x84, 0x7b, 0x4f, 0xfb, 0x12, 0xa9, 0x32, 0x6e, 0x54, 0x0f, 0x14, 0x4b, 0x3d,
		0xcc, 0x4d, 0x55, 0x15, 0xf1, 0x87, 0x01, 0xe7, 0xd6, 0xe0, 0xee, 0x78, 0x66, 0xc9, 0xc7, 0x05,
	};
	ccrsa_pub_ctx_decl_nbits(2048, key);
	uint8_t other[32];
	bool valid;

	ccrsa_ctx_n(key) = ccn_nof(2048);
	if (mc_rsa_make_pub(key, sizeof(exponent), exponent, sizeof(modulus), modulus) != 0) {
		return "rsa-2048 key";
	}
	if (mc_rsa_verify_pkcs1v15(key, CC_DIGEST_OID_SHA256, 32, digest, sizeof(signature), signature, &valid) != 0 || !valid) {
		return "rsa-2048 verify";
	}
	memcpy(other, digest, sizeof(other));
	other[31] ^= 1;
	if (mc_rsa_verify_pkcs1v15(key, CC_DIGEST_OID_SHA256, 32, other, sizeof(signature), signature, &valid) != 0 || valid) {
		return "rsa-2048 verify, another text's signature";
	}
	return NULL;
}
