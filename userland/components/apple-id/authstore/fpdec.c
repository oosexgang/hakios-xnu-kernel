/*
 * HackiOS FairPlay Stream Decryptor & Offline Code Signer
 * Copyright (c) 2026 hacki-oss-distributions. All rights reserved.
 */
#include "fpdec.h"
#include "authstore_policy.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(HACKIOS_USE_MBEDTLS) || !defined(__APPLE__)
#include <mbedtls/aes.h>
#include <mbedtls/md5.h>
#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>
#else
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#endif

extern char **environ;

static inline uint16_t rd_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline uint64_t rd_be64(const uint8_t *p)
{
	return ((uint64_t)rd_be32(p) << 32) | (uint64_t)rd_be32(p + 4);
}

static inline uint32_t rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void wr_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void wr_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)((v >> 8) & 0xffu);
	p[1] = (uint8_t)(v & 0xffu);
}

static inline void wr_be64(uint8_t *p, uint64_t v)
{
	p[0] = (uint8_t)((v >> 56) & 0xffu);
	p[1] = (uint8_t)((v >> 48) & 0xffu);
	p[2] = (uint8_t)((v >> 40) & 0xffu);
	p[3] = (uint8_t)((v >> 32) & 0xffu);
	p[4] = (uint8_t)((v >> 24) & 0xffu);
	p[5] = (uint8_t)((v >> 16) & 0xffu);
	p[6] = (uint8_t)((v >> 8) & 0xffu);
	p[7] = (uint8_t)(v & 0xffu);
}

void
hk_fpdec_secure_zero(void *ptr, size_t len)
{
	if (ptr == NULL || len == 0) return;
	volatile uint8_t *vp = (volatile uint8_t *)ptr;
	for (size_t i = 0; i < len; i++) vp[i] = 0;
}

const char *
hk_fpdec_err_str(hk_fpdec_err_t err)
{
	switch (err) {
	case HK_FPDEC_OK:                return "ok";
	case HK_FPDEC_ERR_INVALID_ARG:   return "invalid_arg";
	case HK_FPDEC_ERR_IO:            return "io_error";
	case HK_FPDEC_ERR_FORMAT:        return "bad_format";
	case HK_FPDEC_ERR_BOUNDS:        return "bounds_error";
	case HK_FPDEC_ERR_NO_ENCRYPTED:  return "not_encrypted";
	case HK_FPDEC_ERR_KEY_MISMATCH:  return "key_mismatch";
	case HK_FPDEC_ERR_SUPF_MISMATCH: return "supf_mismatch";
	case HK_FPDEC_ERR_SIG_BINDING:   return "sig_binding_mismatch";
	case HK_FPDEC_ERR_CRYPTO:        return "crypto_error";
	case HK_FPDEC_ERR_RESIGN:        return "resign_error";
	case HK_FPDEC_ERR_OOM:           return "out_of_memory";
	default:                         return "unknown";
	}
}

const char *
hk_fpdec_cred_kind_str(hk_fpdec_cred_kind_t kind)
{
	switch (kind) {
	case HK_FPDEC_CRED_RAW16:   return "raw16";
	case HK_FPDEC_CRED_HEX32:   return "hex32";
	case HK_FPDEC_CRED_FPSENR1: return "fpsenr1";
	case HK_FPDEC_CRED_FPSENR2: return "fpsenr2";
	default:                    return "none";
	}
}

int
hk_fpdec_aes128_ecb_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
#if defined(HACKIOS_USE_MBEDTLS) || !defined(__APPLE__)
	mbedtls_aes_context ctx;
	mbedtls_aes_init(&ctx);
	int rc = mbedtls_aes_setkey_enc(&ctx, key, 128);
	if (rc == 0) rc = mbedtls_aes_crypt_ecb(&ctx, MBEDTLS_AES_ENCRYPT, in, out);
	mbedtls_aes_free(&ctx);
	return rc == 0 ? 0 : -1;
#else
	size_t moved = 0;
	CCCryptorStatus st = CCCrypt(kCCEncrypt, kCCAlgorithmAES128, kCCOptionECBMode,
	    key, 16, NULL, in, 16, out, 16, &moved);
	return (st == kCCSuccess && moved == 16) ? 0 : -1;
#endif
}

int
hk_fpdec_aes128_cbc_decrypt(const uint8_t key[16], const uint8_t iv[16],
    const uint8_t *in, uint8_t *out, size_t len)
{
	if (len == 0 || (len % 16u) != 0) return -1;
#if defined(HACKIOS_USE_MBEDTLS) || !defined(__APPLE__)
	uint8_t iv_copy[16];
	memcpy(iv_copy, iv, 16);
	mbedtls_aes_context ctx;
	mbedtls_aes_init(&ctx);
	int rc = mbedtls_aes_setkey_dec(&ctx, key, 128);
	if (rc == 0) rc = mbedtls_aes_crypt_cbc(&ctx, MBEDTLS_AES_DECRYPT, len, iv_copy, in, out);
	mbedtls_aes_free(&ctx);
	hk_fpdec_secure_zero(iv_copy, sizeof(iv_copy));
	return rc == 0 ? 0 : -1;
#else
	size_t moved = 0;
	CCCryptorStatus st = CCCrypt(kCCDecrypt, kCCAlgorithmAES128, 0,
	    key, 16, iv, in, len, out, len, &moved);
	return (st == kCCSuccess && moved == len) ? 0 : -1;
#endif
}

void
hk_fpdec_md5(const uint8_t *in, size_t len, uint8_t out[16])
{
#if defined(HACKIOS_USE_MBEDTLS) || !defined(__APPLE__)
	(void)mbedtls_md5(in, len, out);
#else
	CC_MD5(in, (CC_LONG)len, out);
#endif
}

void
hk_fpdec_sha1(const uint8_t *in, size_t len, uint8_t out[20])
{
#if defined(HACKIOS_USE_MBEDTLS) || !defined(__APPLE__)
	(void)mbedtls_sha1(in, len, out);
#else
	CC_SHA1(in, (CC_LONG)len, out);
#endif
}

void
hk_fpdec_sha256(const uint8_t *in, size_t len, uint8_t out[32])
{
#if defined(HACKIOS_USE_MBEDTLS) || !defined(__APPLE__)
	(void)mbedtls_sha256(in, len, out, 0);
#else
	CC_SHA256(in, (CC_LONG)len, out);
#endif
}

static void
init_identity_decode(uint8_t tbl[16 * 256])
{
	for (unsigned p = 0; p < 16; p++) {
		for (unsigned v = 0; v < 256; v++) {
			tbl[p * 256 + v] = (uint8_t)v;
		}
	}
}

static bool
validate_byte_permutations(const uint8_t tbl[16 * 256], bool *is_id_out)
{
	bool is_id = true;
	for (unsigned p = 0; p < 16; p++) {
		uint8_t seen[256] = {0};
		const uint8_t *row = tbl + p * 256;
		for (unsigned v = 0; v < 256; v++) {
			uint8_t mapped = row[v];
			if (seen[mapped] != 0) return false;
			seen[mapped] = 1;
			if (mapped != (uint8_t)v) is_id = false;
		}
	}
	if (is_id_out != NULL) *is_id_out = is_id;
	return true;
}

static int
hex_nibble(uint8_t ch)
{
	if (ch >= '0' && ch <= '9') return ch - '0';
	if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
	if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
	return -1;
}

hk_fpdec_err_t
hk_fpdec_parse_cred(const uint8_t *buf, size_t len, hk_fpdec_cred_t *out)
{
	if (buf == NULL || out == NULL || len == 0 || len > HK_FPDEC_MAX_CRED_BYTES) {
		return HK_FPDEC_ERR_INVALID_ARG;
	}
	hk_fpdec_secure_zero(out, sizeof(*out));

	if (len == HK_FPDEC_MODEL_V2_BYTES && memcmp(buf, "FPSENR2\0", 8) == 0) {
		if (rd_le32(buf + 8) != 2u || rd_le32(buf + 12) != HK_FPDEC_MODEL_V2_BYTES) {
			return HK_FPDEC_ERR_FORMAT;
		}
		bool is_id = true;
		if (!validate_byte_permutations(buf + 88, &is_id)) return HK_FPDEC_ERR_FORMAT;
		out->kind = HK_FPDEC_CRED_FPSENR2;
		out->has_selector = true;
		out->user_id = rd_le32(buf + 48);
		out->key_id = rd_le32(buf + 52);
		memcpy(out->aes_key, buf + 56, 16);
		memcpy(out->whitening, buf + 72, 16);
		memcpy(out->input_decode, buf + 88, 16 * 256);
		bool white_zero = true;
		for (unsigned i = 0; i < 16; i++) {
			if (out->whitening[i] != 0) { white_zero = false; break; }
		}
		out->has_custom_decode = (!white_zero) || (!is_id);
		return HK_FPDEC_OK;
	}

	if (len == HK_FPDEC_MODEL_V1_BYTES &&
	    (memcmp(buf, "FPSENR1\0", 8) == 0 || memcmp(buf, "FPS26A4\0", 8) == 0)) {
		if (rd_le32(buf + 8) != 1u || rd_le32(buf + 12) != HK_FPDEC_MODEL_V1_BYTES) {
			return HK_FPDEC_ERR_FORMAT;
		}
		bool is_id = true;
		if (!validate_byte_permutations(buf + 80, &is_id)) return HK_FPDEC_ERR_FORMAT;
		out->kind = HK_FPDEC_CRED_FPSENR1;
		memcpy(out->aes_key, buf + 48, 16);
		memcpy(out->whitening, buf + 64, 16);
		memcpy(out->input_decode, buf + 80, 16 * 256);
		bool white_zero = true;
		for (unsigned i = 0; i < 16; i++) {
			if (out->whitening[i] != 0) { white_zero = false; break; }
		}
		out->has_custom_decode = (!white_zero) || (!is_id);
		return HK_FPDEC_OK;
	}

	if (len == 16) {
		out->kind = HK_FPDEC_CRED_RAW16;
		for (unsigned i = 0; i < 16; i++) out->aes_key[i] = (uint8_t)(buf[i] ^ 0x30u);
		init_identity_decode(out->input_decode);
		return HK_FPDEC_OK;
	}

	if (len <= 128) {
		size_t s = 0, e = len;
		while (s < e && (buf[s] == ' ' || buf[s] == '\t' || buf[s] == '\r' || buf[s] == '\n')) s++;
		while (e > s && (buf[e - 1] == ' ' || buf[e - 1] == '\t' || buf[e - 1] == '\r' || buf[e - 1] == '\n')) e--;
		if (e - s == 32) {
			uint8_t raw[16];
			for (unsigned i = 0; i < 16; i++) {
				int hi = hex_nibble(buf[s + i * 2]);
				int lo = hex_nibble(buf[s + i * 2 + 1]);
				if (hi < 0 || lo < 0) return HK_FPDEC_ERR_FORMAT;
				raw[i] = (uint8_t)((hi << 4) | lo);
			}
			out->kind = HK_FPDEC_CRED_HEX32;
			for (unsigned i = 0; i < 16; i++) out->aes_key[i] = (uint8_t)(raw[i] ^ 0x30u);
			hk_fpdec_secure_zero(raw, sizeof(raw));
			init_identity_decode(out->input_decode);
			return HK_FPDEC_OK;
		}
	}
	return HK_FPDEC_ERR_FORMAT;
}

bool
hk_fpdec_parse_selector_str(const char *s, uint32_t *user_out, uint32_t *key_out)
{
	if (s == NULL || s[0] == '\0') return false;
	const char *sep = strchr(s, '_');
	if (sep == NULL) sep = strchr(s, ':');
	if (sep == NULL || sep == s || sep[1] == '\0') return false;
	char left[32], right[32];
	size_t ll = (size_t)(sep - s);
	size_t rl = strlen(sep + 1);
	if (ll >= sizeof(left) || rl >= sizeof(right)) return false;
	memcpy(left, s, ll);
	left[ll] = '\0';
	memcpy(right, sep + 1, rl + 1);
	char *el = NULL, *er = NULL;
	unsigned long uv = strtoul(left, &el, 16);
	unsigned long kv = strtoul(right, &er, 16);
	if (el == left || *el != '\0' || er == right || *er != '\0') return false;
	if (uv > UINT32_MAX || kv > UINT32_MAX) return false;
	if (user_out != NULL) *user_out = (uint32_t)uv;
	if (key_out != NULL) *key_out = (uint32_t)kv;
	return true;
}

bool
hk_fpdec_relpath_safe(const char *rel)
{
	if (rel == NULL || rel[0] == '\0' || rel[0] == '/') return false;
	const char *p = rel;
	while (*p != '\0') {
		const char *slash = strchr(p, '/');
		size_t seglen = slash != NULL ? (size_t)(slash - p) : strlen(p);
		if (seglen == 0) return false;
		if (seglen == 1 && p[0] == '.') return false;
		if (seglen == 2 && p[0] == '.' && p[1] == '.') return false;
		if (slash == NULL) break;
		p = slash + 1;
	}
	return true;
}

typedef struct {
	char typ[4];
	size_t start;
	size_t end;
} sinf_atom_t;

static hk_fpdec_err_t
parse_atom_list(const uint8_t *buf, size_t off, size_t end,
    sinf_atom_t *out, size_t cap, size_t *count_out)
{
	size_t cnt = 0;
	while (off < end) {
		if (end - off < 8) return HK_FPDEC_ERR_BOUNDS;
		uint32_t sz = rd_be32(buf + off);
		if (sz < 8 || (size_t)sz > end - off) return HK_FPDEC_ERR_BOUNDS;
		if (cnt >= cap) return HK_FPDEC_ERR_FORMAT;
		memcpy(out[cnt].typ, buf + off + 4, 4);
		out[cnt].start = off + 8;
		out[cnt].end = off + (size_t)sz;
		cnt++;
		off += (size_t)sz;
	}
	*count_out = cnt;
	return HK_FPDEC_OK;
}

static int
find_unique_atom(const sinf_atom_t *atoms, size_t count, const char typ[4])
{
	int found = -1;
	for (size_t i = 0; i < count; i++) {
		if (memcmp(atoms[i].typ, typ, 4) == 0) {
			if (found >= 0) return -2;
			found = (int)i;
		}
	}
	return found;
}

hk_fpdec_err_t
hk_fpdec_parse_sinf(const uint8_t *buf, size_t len, hk_fpdec_sinf_t *out)
{
	if (buf == NULL || out == NULL || len < 16 || len > HK_FPDEC_MAX_SINF_BYTES) {
		return HK_FPDEC_ERR_INVALID_ARG;
	}
	memset(out, 0, sizeof(*out));
	sinf_atom_t roots[4];
	size_t rcnt = 0;
	hk_fpdec_err_t err = parse_atom_list(buf, 0, len, roots, 4, &rcnt);
	if (err != HK_FPDEC_OK) return err;
	if (rcnt != 1 || memcmp(roots[0].typ, "sinf", 4) != 0 || roots[0].end != len) {
		return HK_FPDEC_ERR_FORMAT;
	}

	sinf_atom_t outer[16];
	size_t ocnt = 0;
	err = parse_atom_list(buf, roots[0].start, roots[0].end, outer, 16, &ocnt);
	if (err != HK_FPDEC_OK) return err;

	int i_frma = find_unique_atom(outer, ocnt, "frma");
	if (i_frma >= 0 && (outer[i_frma].end - outer[i_frma].start) == 4) {
		memcpy(out->frma, buf + outer[i_frma].start, 4);
	}
	int i_schm = find_unique_atom(outer, ocnt, "schm");
	if (i_schm >= 0 && (outer[i_schm].end - outer[i_schm].start) >= 8) {
		memcpy(out->schm, buf + outer[i_schm].start + 4, 4);
	}
	int i_schi = find_unique_atom(outer, ocnt, "schi");
	if (i_schi < 0) return HK_FPDEC_ERR_FORMAT;

	sinf_atom_t fields[24];
	size_t fcnt = 0;
	err = parse_atom_list(buf, outer[i_schi].start, outer[i_schi].end, fields, 24, &fcnt);
	if (err != HK_FPDEC_OK) return err;

	int iu = find_unique_atom(fields, fcnt, "user");
	int ik = find_unique_atom(fields, fcnt, "key ");
	int ii = find_unique_atom(fields, fcnt, "iviv");
	int ir = find_unique_atom(fields, fcnt, "righ");
	int in = find_unique_atom(fields, fcnt, "name");
	int ip = find_unique_atom(fields, fcnt, "priv");
	if (iu < 0 || ik < 0 || ii < 0 || ir < 0 || in < 0 || ip < 0) return HK_FPDEC_ERR_FORMAT;
	if ((fields[iu].end - fields[iu].start) != 4 ||
	    (fields[ik].end - fields[ik].start) != 4 ||
	    (fields[ii].end - fields[ii].start) != 16) return HK_FPDEC_ERR_FORMAT;

	size_t rlen = fields[ir].end - fields[ir].start;
	size_t nlen = fields[in].end - fields[in].start;
	size_t plen = fields[ip].end - fields[ip].start;
	if (rlen < 80 || rlen > sizeof(out->righ) || (rlen % 8) != 0) return HK_FPDEC_ERR_FORMAT;
	if (nlen == 0 || nlen > sizeof(out->name)) return HK_FPDEC_ERR_FORMAT;
	if (plen != 360u + rlen || plen > sizeof(out->priv)) return HK_FPDEC_ERR_FORMAT;

	size_t trailer = plen % 16u;
	if (trailer != 0 && trailer != 8) return HK_FPDEC_ERR_FORMAT;
	for (size_t t = plen - trailer; t < plen; t++) {
		if (buf[fields[ip].start + t] != 0) return HK_FPDEC_ERR_FORMAT;
	}

	out->user_id = rd_be32(buf + fields[iu].start);
	out->key_id = rd_be32(buf + fields[ik].start);
	memcpy(out->iviv, buf + fields[ii].start, 16);
	memcpy(out->righ, buf + fields[ir].start, rlen);
	out->righ_len = rlen;
	memcpy(out->name, buf + fields[in].start, nlen);
	out->name_len = nlen;
	while (out->name_trim_len < nlen && out->name[out->name_trim_len] != 0) out->name_trim_len++;
	memcpy(out->priv, buf + fields[ip].start, plen);
	out->priv_len = plen;
	return HK_FPDEC_OK;
}

static bool
validate_priv_clear_atoms(const uint8_t *atoms, size_t atoms_len,
    const uint8_t *vis_righ, size_t vis_righ_len, uint8_t work16_out[16])
{
	if (atoms_len != 24u + 24u + 24u + 8u + vis_righ_len + 264u) return false;
	size_t pos = 0;
	if (rd_be32(atoms + pos) != 24u || memcmp(atoms + pos + 4, "key ", 4) != 0) return false;
	const uint8_t *cand_work = atoms + pos + 8;
	pos += 24;
	if (rd_be32(atoms + pos) != 24u || memcmp(atoms + pos + 4, "iviv", 4) != 0) return false;
	pos += 24;
	if (rd_be32(atoms + pos) != 24u || memcmp(atoms + pos + 4, "tmpr", 4) != 0) return false;
	pos += 24;
	uint32_t righ_sz = rd_be32(atoms + pos);
	if (righ_sz != (uint32_t)(8u + vis_righ_len) || memcmp(atoms + pos + 4, "righ", 4) != 0) return false;
	if (memcmp(atoms + pos + 8, vis_righ, vis_righ_len) != 0) return false;
	pos += righ_sz;
	if (rd_be32(atoms + pos) != 264u || memcmp(atoms + pos + 4, "name", 4) != 0) return false;
	pos += 264;
	if (pos != atoms_len) return false;
	memcpy(work16_out, cand_work, 16);
	return true;
}

hk_fpdec_err_t
hk_fpdec_derive_work16(const hk_fpdec_cred_t *cred,
    const hk_fpdec_sinf_t *sinf, uint8_t work16_out[16])
{
	if (cred == NULL || sinf == NULL || work16_out == NULL ||
	    cred->kind == HK_FPDEC_CRED_NONE || sinf->priv_len < 48 ||
	    sinf->priv_len > sizeof(sinf->priv)) {
		return HK_FPDEC_ERR_INVALID_ARG;
	}
	size_t trailer = sinf->priv_len % 16u;
	if (trailer != 0 && trailer != 8) return HK_FPDEC_ERR_FORMAT;
	size_t enc_len = sinf->priv_len - trailer;

	uint8_t logical[640] = {0}, dec1[640] = {0}, work_a[16] = {0};
	for (size_t i = 0; i < enc_len; i++) {
		unsigned p = (unsigned)(i & 15u);
		uint8_t ext = (uint8_t)(sinf->priv[i] ^ cred->whitening[p]);
		logical[i] = cred->input_decode[p * 256u + ext];
	}
	bool path1_ok = false;
	if (hk_fpdec_aes128_cbc_decrypt(cred->aes_key, logical, logical + 16, dec1, enc_len - 16) == 0) {
		path1_ok = validate_priv_clear_atoms(dec1, sinf->priv_len - 16,
		    sinf->righ, sinf->righ_len, work_a);
	}

	uint8_t iv_src[256 + 16] = {0}, iv[16] = {0}, dec2[640] = {0}, work_b[16] = {0};
	if (sinf->name_trim_len > 0) memcpy(iv_src, sinf->name, sinf->name_trim_len);
	memcpy(iv_src + sinf->name_trim_len, sinf->iviv, 16);
	hk_fpdec_md5(iv_src, sinf->name_trim_len + 16, iv);
	bool path2_ok = false;
	if (hk_fpdec_aes128_cbc_decrypt(cred->aes_key, iv, sinf->priv, dec2, enc_len) == 0) {
		if (memcmp(dec2, "itun", 4) == 0 &&
		    validate_priv_clear_atoms(dec2 + 16, sinf->priv_len - 16,
		        sinf->righ, sinf->righ_len, work_b)) {
			path2_ok = true;
		}
	}

	hk_fpdec_err_t res = HK_FPDEC_ERR_KEY_MISMATCH;
	if (!cred->has_custom_decode) {
		if (path1_ok && path2_ok && memcmp(work_a, work_b, 16) == 0) {
			memcpy(work16_out, work_a, 16);
			res = HK_FPDEC_OK;
		}
	} else if (path1_ok) {
		memcpy(work16_out, work_a, 16);
		res = HK_FPDEC_OK;
	}

	hk_fpdec_secure_zero(logical, sizeof(logical));
	hk_fpdec_secure_zero(dec1, sizeof(dec1));
	hk_fpdec_secure_zero(dec2, sizeof(dec2));
	hk_fpdec_secure_zero(work_a, sizeof(work_a));
	hk_fpdec_secure_zero(work_b, sizeof(work_b));
	return res;
}

hk_fpdec_err_t
hk_fpdec_parse_supf(const uint8_t *buf, size_t len, hk_fpdec_supf_t *out)
{
	if (buf == NULL || out == NULL || len < 12 || len > HK_FPDEC_MAX_SUPF_BYTES) {
		return HK_FPDEC_ERR_INVALID_ARG;
	}
	memset(out, 0, sizeof(*out));
	uint32_t variant = rd_be32(buf);
	if (variant != 3u && variant != 5u) return HK_FPDEC_ERR_FORMAT;
	uint32_t outer_payload = rd_be32(buf + 4);
	if ((size_t)outer_payload > len - 8 || outer_payload < 4) return HK_FPDEC_ERR_BOUNDS;
	size_t outer_end = 8u + (size_t)outer_payload;
	uint32_t arch_count = rd_be32(buf + 8);
	if (arch_count == 0 || arch_count > HK_FPDEC_MAX_SUPF_ARCHS) return HK_FPDEC_ERR_FORMAT;

	out->variant = variant;
	size_t cur = 12;
	for (uint32_t i = 0; i < arch_count; i++) {
		if (outer_end - cur < 4) return HK_FPDEC_ERR_BOUNDS;
		uint32_t alen = rd_be32(buf + cur);
		size_t start = cur + 4;
		if ((size_t)alen > outer_end - start || alen < 12) return HK_FPDEC_ERR_BOUNDS;
		size_t end = start + alen;
		uint32_t cpu = rd_be32(buf + start);
		uint32_t sub = rd_be32(buf + start + 4);
		for (size_t j = 0; j < out->arch_count; j++) {
			if (out->archs[j].cpu_type == cpu && out->archs[j].cpu_subtype == sub) {
				return HK_FPDEC_ERR_FORMAT;
			}
		}
		size_t payload = start + 8;
		hk_fpdec_supf_arch_t *a = &out->archs[out->arch_count];
		a->cpu_type = cpu;
		a->cpu_subtype = sub;
		if (variant == 3u) {
			if (end - payload < 24) return HK_FPDEC_ERR_BOUNDS;
			memcpy(a->sig_sha1, buf + payload, 20);
			a->has_sig_sha1 = true;
			payload += 20;
		}
		if (end - payload < 4) return HK_FPDEC_ERR_BOUNDS;
		uint32_t pages = rd_be32(buf + payload);
		size_t koff = payload + 4;
		if (pages > (HK_FPDEC_MAX_SUPF_BYTES / 32u) || (uint64_t)pages * 32ULL != (uint64_t)(end - koff)) {
			return HK_FPDEC_ERR_BOUNDS;
		}
		a->page_count = pages;
		a->records_offset = koff;
		out->arch_count++;
		cur = end;
	}
	return (cur == outer_end) ? HK_FPDEC_OK : HK_FPDEC_ERR_FORMAT;
}

const hk_fpdec_supf_arch_t *
hk_fpdec_supf_find_arch(const hk_fpdec_supf_t *supf, uint32_t cpu_type, uint32_t cpu_subtype)
{
	if (supf == NULL) return NULL;
	for (size_t i = 0; i < supf->arch_count; i++) {
		if (supf->archs[i].cpu_type == cpu_type && supf->archs[i].cpu_subtype == cpu_subtype) {
			return &supf->archs[i];
		}
	}
	return NULL;
}

void
hk_fpdec_page_fold(const uint8_t in[16], uint8_t out[16])
{
	if (in == NULL || out == NULL) return;
	static const uint8_t k_perm[4][8] = {
		{0,1,2,3,4,5,6,7}, {2,1,0,3,4,7,6,5}, {2,0,4,1,6,3,7,5}, {1,2,4,0,7,3,5,6}
	};
	static const uint32_t k_rc[4] = {0x68547c2eu, 0x7e05e1deu, 0xd495038bu, 0x0ab24addu};
	static const uint8_t k_fq[4][4] = {{0,1,2,3}, {0,2,4,6}, {0,3,5,7}, {4,5,6,7}};
	static const uint32_t k_fc[4] = {0x5b7198c7u, 0xeb5de22cu, 0x0f8aa8fau, 0xf6e1bb3fu};

	uint16_t init[8], st[8];
	for (unsigned i = 0; i < 8; i++) {
		init[i] = rd_be16(in + i * 2);
		st[i] = init[i];
	}
	for (unsigned r = 0; r < 4; r++) {
		uint16_t nxt[8];
		for (unsigned p = 0; p < 4; p++) {
			uint32_t sum = (uint32_t)st[k_perm[r][p * 2]] + (uint32_t)st[k_perm[r][p * 2 + 1]];
			uint32_t sq32 = (uint32_t)((uint64_t)sum * (uint64_t)sum);
			uint32_t x = sq32 ^ (sum >> 16) ^ k_rc[p];
			nxt[p * 2] = (uint16_t)(x & 0xffffu);
			nxt[p * 2 + 1] = (uint16_t)(x >> 16);
		}
		memcpy(st, nxt, sizeof(st));
	}
	for (unsigned p = 0; p < 4; p++) {
		uint32_t a = ((uint32_t)st[k_fq[p][1]] << 16) | (uint32_t)st[k_fq[p][0]];
		uint32_t b = ((uint32_t)st[k_fq[p][3]] << 16) | (uint32_t)st[k_fq[p][2]];
		uint32_t mixed = (uint32_t)(a + b);
		uint64_t sq64 = (uint64_t)mixed * (uint64_t)mixed;
		uint32_t x = (uint32_t)(sq64 & 0xffffffffULL) ^ (uint32_t)(sq64 >> 32) ^ k_fc[p];
		wr_be16(out + p * 4, (uint16_t)(init[p * 2] ^ (uint16_t)(x & 0xffffu)));
		wr_be16(out + p * 4 + 2, (uint16_t)(init[p * 2 + 1] ^ (uint16_t)(x >> 16)));
	}
	hk_fpdec_secure_zero(init, sizeof(init));
	hk_fpdec_secure_zero(st, sizeof(st));
}

int
hk_fpdec_derive_page_key(const uint8_t wrapped16[16], uint64_t page_byte_offset,
    const uint8_t work16[16], uint8_t page_key_out[16])
{
	if (wrapped16 == NULL || work16 == NULL || page_key_out == NULL) return -1;
	uint8_t src[3][16], enc[3][16], off_be[8], s[16];
	wr_be64(off_be, page_byte_offset);
	memcpy(src[0], wrapped16 + 8, 8);
	memcpy(src[0] + 8, off_be, 8);
	memcpy(src[1], wrapped16, 16);
	memcpy(src[2], off_be, 8);
	memcpy(src[2] + 8, wrapped16, 8);
	for (unsigned i = 0; i < 3; i++) {
		if (hk_fpdec_aes128_ecb_encrypt(work16, src[i], enc[i]) != 0) {
			hk_fpdec_secure_zero(src, sizeof(src));
			hk_fpdec_secure_zero(enc, sizeof(enc));
			return -1;
		}
	}
	hk_fpdec_page_fold(enc[0], s);
	for (unsigned i = 0; i < 16; i++) s[i] ^= enc[1][i];
	hk_fpdec_page_fold(s, s);
	for (unsigned i = 0; i < 16; i++) s[i] ^= enc[2][i];
	hk_fpdec_page_fold(s, page_key_out);
	hk_fpdec_secure_zero(src, sizeof(src));
	hk_fpdec_secure_zero(enc, sizeof(enc));
	hk_fpdec_secure_zero(s, sizeof(s));
	return 0;
}

typedef int (*read_cb_t)(void *, void *, size_t, uint64_t);

static int
buf_read_cb(void *ctx, void *dst, size_t len, uint64_t off)
{
	const struct { const uint8_t *b; size_t l; } *c = ctx;
	if (off > c->l || len > c->l - off) return -1;
	memcpy(dst, c->b + off, len);
	return 0;
}

static int
fd_read_cb(void *ctx, void *dst, size_t len, uint64_t off)
{
	int fd = *(const int *)ctx;
	uint8_t *p = (uint8_t *)dst;
	size_t got = 0;
	while (got < len) {
		ssize_t n = pread(fd, p + got, len - got, (off_t)(off + got));
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) return -1;
		got += (size_t)n;
	}
	return 0;
}

static hk_fpdec_err_t
parse_arm64_slice(read_cb_t rfn, void *opaque, uint64_t file_size,
    uint64_t slice_off, uint64_t slice_size, hk_fpdec_slice_t *out)
{
	if (slice_off > file_size || slice_size > file_size - slice_off || slice_size < 32ULL) {
		return HK_FPDEC_ERR_BOUNDS;
	}
	uint8_t hdr[32];
	if (rfn(opaque, hdr, 32, slice_off) != 0) return HK_FPDEC_ERR_IO;
	uint32_t magic = rd_le32(hdr);
	uint32_t cpu = rd_le32(hdr + 4);
	uint32_t sub = rd_le32(hdr + 8);
	uint32_t ncmds = rd_le32(hdr + 16);
	uint32_t sizeofcmds = rd_le32(hdr + 20);
	if (magic != 0xfeedfacfU || cpu != HK_FPDEC_CPU_TYPE_ARM64 ||
	    ncmds > HK_FPDEC_MAX_NCMDS || sizeofcmds > HK_FPDEC_MAX_SIZEOFCMDS) {
		return HK_FPDEC_ERR_FORMAT;
	}
	if (32ULL + sizeofcmds > slice_size) return HK_FPDEC_ERR_BOUNDS;
	uint8_t *cmds = (uint8_t *)malloc(sizeofcmds ? sizeofcmds : 1);
	if (!cmds) return HK_FPDEC_ERR_OOM;
	if (sizeofcmds && rfn(opaque, cmds, sizeofcmds, slice_off + 32ULL) != 0) {
		free(cmds);
		return HK_FPDEC_ERR_IO;
	}
	memset(out, 0, sizeof(*out));
	out->slice_offset = slice_off;
	out->slice_size = slice_size;
	out->cpu_type = cpu;
	out->cpu_subtype = sub;

	size_t pos = 0;
	for (uint32_t i = 0; i < ncmds; i++) {
		if (sizeofcmds - pos < 8) { free(cmds); return HK_FPDEC_ERR_FORMAT; }
		uint32_t cmd = rd_le32(cmds + pos);
		uint32_t csz = rd_le32(cmds + pos + 4);
		if (csz < 8 || csz > sizeofcmds - pos) { free(cmds); return HK_FPDEC_ERR_FORMAT; }
		if (cmd == 0x2cU /* LC_ENCRYPTION_INFO_64 */ && csz >= 24) {
			out->cryptoff = rd_le32(cmds + pos + 8);
			out->cryptsize = rd_le32(cmds + pos + 12);
			out->cryptid = rd_le32(cmds + pos + 16);
			out->cryptid_file_offset = slice_off + 32ULL + pos + 16ULL;
		} else if (cmd == 0x1dU /* LC_CODE_SIGNATURE */ && csz >= 16) {
			out->has_sig = true;
			out->sig_offset = rd_le32(cmds + pos + 8);
			out->sig_size = rd_le32(cmds + pos + 12);
		}
		pos += csz;
	}
	free(cmds);
	return HK_FPDEC_OK;
}

static hk_fpdec_err_t
parse_macho_common(read_cb_t rfn, void *opaque, uint64_t file_size, hk_fpdec_macho_t *out)
{
	if (out == NULL || file_size < 32) return HK_FPDEC_ERR_FORMAT;
	memset(out, 0, sizeof(*out));
	uint8_t top[8];
	if (rfn(opaque, top, 8, 0) != 0) return HK_FPDEC_ERR_IO;
	uint32_t be_magic = rd_be32(top);
	uint32_t le_magic = rd_le32(top);
	if (be_magic == 0xcafebabeU || be_magic == 0xcafebabfU) {
		out->is_fat = true;
		bool fat64 = (be_magic == 0xcafebabfU);
		uint32_t nfat = rd_be32(top + 4);
		if (nfat == 0 || nfat > HK_FPDEC_MAX_SLICES) return HK_FPDEC_ERR_FORMAT;
		size_t esz = fat64 ? 32u : 20u;
		uint8_t *arch_tbl = malloc(nfat * esz);
		if (!arch_tbl) return HK_FPDEC_ERR_OOM;
		if (rfn(opaque, arch_tbl, nfat * esz, 8) != 0) {
			free(arch_tbl);
			return HK_FPDEC_ERR_IO;
		}
		for (uint32_t i = 0; i < nfat; i++) {
			const uint8_t *e = arch_tbl + i * esz;
			uint32_t cpu = rd_be32(e);
			uint64_t off = fat64 ? rd_be64(e + 8) : rd_be32(e + 8);
			uint64_t sz  = fat64 ? rd_be64(e + 16) : rd_be32(e + 12);
			if (cpu != HK_FPDEC_CPU_TYPE_ARM64) continue;
			hk_fpdec_slice_t sl;
			hk_fpdec_err_t err = parse_arm64_slice(rfn, opaque, file_size, off, sz, &sl);
			if (err == HK_FPDEC_OK) {
				out->slices[out->slice_count++] = sl;
				if (sl.cryptid == 1u) out->encrypted_count++;
			}
		}
		free(arch_tbl);
		return out->slice_count > 0 ? HK_FPDEC_OK : HK_FPDEC_ERR_FORMAT;
	}
	if (le_magic == 0xfeedfacfU) {
		hk_fpdec_err_t err = parse_arm64_slice(rfn, opaque, file_size, 0, file_size, &out->slices[0]);
		if (err != HK_FPDEC_OK) return err;
		out->slice_count = 1;
		if (out->slices[0].cryptid == 1u) out->encrypted_count = 1;
		return HK_FPDEC_OK;
	}
	return HK_FPDEC_ERR_FORMAT;
}

hk_fpdec_err_t
hk_fpdec_parse_macho_buf(const uint8_t *buf, size_t len, hk_fpdec_macho_t *out)
{
	if (buf == NULL) return HK_FPDEC_ERR_INVALID_ARG;
	struct { const uint8_t *b; size_t l; } ctx = { buf, len };
	return parse_macho_common(buf_read_cb, &ctx, len, out);
}

hk_fpdec_err_t
hk_fpdec_parse_macho_fd(int fd, uint64_t file_size, hk_fpdec_macho_t *out)
{
	if (fd < 0) return HK_FPDEC_ERR_INVALID_ARG;
	return parse_macho_common(fd_read_cb, &fd, file_size, out);
}

hk_fpdec_err_t
hk_fpdec_decrypt_buffer(uint8_t *macho_buf, size_t macho_len,
    const uint8_t *sinf_buf, size_t sinf_len,
    const uint8_t *supf_buf, size_t supf_len,
    const hk_fpdec_cred_t *cred, uint64_t *pages_out)
{
	if (pages_out) *pages_out = 0;
	if (!macho_buf || !sinf_buf || !supf_buf || !cred) return HK_FPDEC_ERR_INVALID_ARG;
	hk_fpdec_macho_t macho;
	hk_fpdec_err_t err = hk_fpdec_parse_macho_buf(macho_buf, macho_len, &macho);
	if (err != HK_FPDEC_OK) return err;
	if (macho.encrypted_count == 0) return HK_FPDEC_ERR_NO_ENCRYPTED;

	hk_fpdec_sinf_t sinf;
	if ((err = hk_fpdec_parse_sinf(sinf_buf, sinf_len, &sinf)) != HK_FPDEC_OK) return err;
	hk_fpdec_supf_t supf;
	if ((err = hk_fpdec_parse_supf(supf_buf, supf_len, &supf)) != HK_FPDEC_OK) return err;

	uint8_t work16[16];
	if ((err = hk_fpdec_derive_work16(cred, &sinf, work16)) != HK_FPDEC_OK) return err;

	uint64_t total_pages = 0;
	uint8_t page_key[16];
	uint8_t *plain = malloc(HK_FPDEC_PAGE_SIZE);
	if (!plain) { hk_fpdec_secure_zero(work16, 16); return HK_FPDEC_ERR_OOM; }

	for (size_t i = 0; i < macho.slice_count; i++) {
		const hk_fpdec_slice_t *sl = &macho.slices[i];
		if (sl->cryptid != 1u) continue;
		const hk_fpdec_supf_arch_t *arch = hk_fpdec_supf_find_arch(&supf, sl->cpu_type, sl->cpu_subtype);
		if (!arch || arch->page_count != sl->cryptsize / HK_FPDEC_PAGE_SIZE) {
			free(plain);
			hk_fpdec_secure_zero(work16, 16);
			return HK_FPDEC_ERR_SUPF_MISMATCH;
		}
		if (arch->has_sig_sha1) {
			if (!sl->has_sig || (uint64_t)sl->sig_offset + sl->sig_size > sl->slice_size) {
				free(plain);
				hk_fpdec_secure_zero(work16, 16);
				return HK_FPDEC_ERR_SIG_BINDING;
			}
			uint8_t sha[20];
			hk_fpdec_sha1(macho_buf + sl->slice_offset + sl->cryptoff - sl->cryptoff + sl->sig_offset,
			    sl->sig_size, sha);
			if (memcmp(sha, arch->sig_sha1, 20) != 0) {
				free(plain);
				hk_fpdec_secure_zero(work16, 16);
				return HK_FPDEC_ERR_SIG_BINDING;
			}
		}
		for (uint32_t p = 0; p < arch->page_count; p++) {
			const uint8_t *rec = supf_buf + arch->records_offset + (size_t)p * 32u;
			uint64_t page_off = sl->slice_offset + sl->cryptoff + (uint64_t)p * HK_FPDEC_PAGE_SIZE;
			if (page_off + HK_FPDEC_PAGE_SIZE > macho_len ||
			    hk_fpdec_derive_page_key(rec, page_off, work16, page_key) != 0 ||
			    hk_fpdec_aes128_cbc_decrypt(page_key, rec + 16, macho_buf + page_off, plain, HK_FPDEC_PAGE_SIZE) != 0) {
				free(plain);
				hk_fpdec_secure_zero(page_key, 16);
				hk_fpdec_secure_zero(work16, 16);
				return HK_FPDEC_ERR_CRYPTO;
			}
			memcpy(macho_buf + page_off, plain, HK_FPDEC_PAGE_SIZE);
			total_pages++;
		}
		wr_le32(macho_buf + sl->cryptid_file_offset, 0u);
	}
	free(plain);
	hk_fpdec_secure_zero(page_key, 16);
	hk_fpdec_secure_zero(work16, 16);
	if (pages_out) *pages_out = total_pages;
	return HK_FPDEC_OK;
}

bool
hk_fpdec_ident_is_valid(const char *ident)
{
	if (!ident || ident[0] == '\0' || strlen(ident) > 255) return false;
	for (const char *p = ident; *p; p++) {
		unsigned char c = (unsigned char)*p;
		if (!(isalnum(c) || c == '.' || c == '-' || c == '_')) return false;
	}
	return true;
}

bool
hk_fpdec_teamid_is_valid(const char *teamid)
{
	if (!teamid || strlen(teamid) != 10) return false;
	for (size_t i = 0; i < 10; i++) {
		if (!isupper((unsigned char)teamid[i]) && !isdigit((unsigned char)teamid[i])) return false;
	}
	return true;
}

hk_fpdec_err_t
hk_fpdec_extract_cd_ident_buf(const uint8_t *buf, size_t len, char *ident_out, size_t ident_cap)
{
	if (!buf || !ident_out || ident_cap == 0 || len < 48) return HK_FPDEC_ERR_INVALID_ARG;
	hk_fpdec_macho_t m;
	hk_fpdec_err_t err = hk_fpdec_parse_macho_buf(buf, len, &m);
	if (err != HK_FPDEC_OK || !m.slices[0].has_sig) return HK_FPDEC_ERR_FORMAT;
	const hk_fpdec_slice_t *sl = &m.slices[0];
	if (sl->sig_size < 16 || sl->slice_offset + sl->sig_offset + sl->sig_size > len) return HK_FPDEC_ERR_BOUNDS;
	const uint8_t *sb = buf + sl->slice_offset + sl->sig_offset;
	if (rd_be32(sb) != 0xfade0cc0U) return HK_FPDEC_ERR_FORMAT;
	uint32_t cnt = rd_be32(sb + 8);
	for (uint32_t i = 0; i < cnt && 12u + (i + 1u) * 8u <= sl->sig_size; i++) {
		uint32_t type = rd_be32(sb + 12u + i * 8u);
		uint32_t off  = rd_be32(sb + 12u + i * 8u + 4u);
		if (type == 0u /* CSSLOT_CODEDIRECTORY */ && off + 44u <= sl->sig_size) {
			const uint8_t *cd = sb + off;
			if (rd_be32(cd) == 0xfade0c02U) {
				uint32_t ident_off = rd_be32(cd + 20);
				if (off + ident_off < sl->sig_size) {
					const char *id = (const char *)(cd + ident_off);
					size_t maxlen = sl->sig_size - (off + ident_off);
					size_t il = strnlen(id, maxlen);
					if (il > 0 && il < maxlen && il < ident_cap) {
						memcpy(ident_out, id, il);
						ident_out[il] = '\0';
						return HK_FPDEC_OK;
					}
				}
			}
		}
	}
	return HK_FPDEC_ERR_FORMAT;
}

hk_fpdec_err_t
hk_fpdec_extract_plist_bundle_id(const uint8_t *buf, size_t len, char *ident_out, size_t ident_cap)
{
	if (!buf || !ident_out || ident_cap == 0 || len == 0) return HK_FPDEC_ERR_INVALID_ARG;
	static const char kKey[] = "<key>CFBundleIdentifier</key>";
	const char *p = (const char *)buf;
	const char *end = p + len;
	while (p + sizeof(kKey) - 1 < end) {
		if (memcmp(p, kKey, sizeof(kKey) - 1) == 0) {
			const char *q = p + sizeof(kKey) - 1;
			while (q < end && isspace((unsigned char)*q)) q++;
			if (q + 8 < end && strncmp(q, "<string>", 8) == 0) {
				const char *s = q + 8;
				const char *e = memchr(s, '<', (size_t)(end - s));
				if (e && (size_t)(e - s) < ident_cap) {
					memcpy(ident_out, s, (size_t)(e - s));
					ident_out[e - s] = '\0';
					return HK_FPDEC_OK;
				}
			}
		}
		p++;
	}
	return HK_FPDEC_ERR_FORMAT;
}

static bool
ends_with(const char *s, const char *suf)
{
	size_t sl = strlen(s), xl = strlen(suf);
	return sl >= xl && strcmp(s + sl - xl, suf) == 0;
}

static int
read_entire_file(const char *path, uint8_t **buf_out, size_t *len_out, size_t max_bytes)
{
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) return -1;
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size > max_bytes) {
		close(fd);
		return -1;
	}
	size_t sz = (size_t)st.st_size;
	uint8_t *b = malloc(sz ? sz : 1);
	if (!b) { close(fd); return -1; }
	size_t got = 0;
	while (got < sz) {
		ssize_t r = read(fd, b + got, sz - got);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) { free(b); close(fd); return -1; }
		got += (size_t)r;
	}
	close(fd);
	*buf_out = b;
	*len_out = sz;
	return 0;
}

static size_t
load_creds_from_dir(const char *cred_dir, hk_fpdec_cred_t *creds, size_t cap)
{
	const char *dir = (cred_dir && cred_dir[0]) ? cred_dir : HK_FPDEC_DEFAULT_CRED_DIR;
	DIR *d = opendir(dir);
	if (!d) return 0;
	size_t count = 0;
	struct dirent *de;
	while (count < cap && (de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.') continue;
		char p[PATH_MAX];
		snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
		uint8_t *buf = NULL;
		size_t blen = 0;
		if (read_entire_file(p, &buf, &blen, HK_FPDEC_MAX_CRED_BYTES) != 0) continue;
		if (hk_fpdec_parse_cred(buf, blen, &creds[count]) == HK_FPDEC_OK) count++;
		hk_fpdec_secure_zero(buf, blen);
		free(buf);
	}
	closedir(d);
	return count;
}

size_t
hk_fpdec_count_creds(const char *cred_dir)
{
	hk_fpdec_cred_t tmp[16];
	size_t n = load_creds_from_dir(cred_dir, tmp, 16);
	hk_fpdec_secure_zero(tmp, sizeof(tmp));
	return n;
}

hk_fpdec_err_t
hk_fpdec_import_cred_bytes(const uint8_t *raw, size_t raw_len,
    const char *dest_dir, const char *selector_opt, char *saved_path_out, size_t saved_cap)
{
	if (!raw || raw_len == 0 || raw_len > HK_FPDEC_MAX_CRED_BYTES) return HK_FPDEC_ERR_INVALID_ARG;
	hk_fpdec_cred_t cred;
	hk_fpdec_err_t err = hk_fpdec_parse_cred(raw, raw_len, &cred);
	if (err != HK_FPDEC_OK) return err;

	uint32_t uid = cred.user_id, kid = cred.key_id;
	bool has_sel = cred.has_selector;
	if (selector_opt && selector_opt[0] != '\0') {
		if (!hk_fpdec_parse_selector_str(selector_opt, &uid, &kid)) {
			hk_fpdec_secure_zero(&cred, sizeof(cred));
			return HK_FPDEC_ERR_INVALID_ARG;
		}
		has_sel = true;
	}
	hk_fpdec_secure_zero(&cred, sizeof(cred));

	const char *dir = (dest_dir && dest_dir[0]) ? dest_dir : HK_FPDEC_DEFAULT_CRED_DIR;
	(void)mkdir(HACKIOS_AUTH_BASE_DIR, 0755);
	(void)mkdir(dir, 0700);
	char dst[PATH_MAX], tmp[PATH_MAX];
	if (has_sel) snprintf(dst, sizeof(dst), "%s/%08x_%08x.cred", dir, uid, kid);
	else         snprintf(dst, sizeof(dst), "%s/default.cred", dir);
	snprintf(tmp, sizeof(tmp), "%s.tmp.%d", dst, (int)getpid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) return HK_FPDEC_ERR_IO;
	size_t off = 0;
	while (off < raw_len) {
		ssize_t w = write(fd, raw + off, raw_len - off);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) { close(fd); unlink(tmp); return HK_FPDEC_ERR_IO; }
		off += (size_t)w;
	}
	close(fd);
	if (rename(tmp, dst) != 0) { unlink(tmp); return HK_FPDEC_ERR_IO; }
	if (saved_path_out && saved_cap > 0) snprintf(saved_path_out, saved_cap, "%s", dst);
	return HK_FPDEC_OK;
}

static void
resign_with_ldid(const char *ldid_path, const char *macho_path)
{
	if (!ldid_path || access(ldid_path, X_OK) != 0) return;
	pid_t pid = -1;
	char *argv[] = {(char *)ldid_path, "-S", (char *)macho_path, NULL};
	if (posix_spawn(&pid, ldid_path, NULL, NULL, argv, environ) == 0) {
		int status = 0;
		(void)waitpid(pid, &status, 0);
	}
}

static hk_fpdec_err_t
decrypt_one_binary(const char *bin_path, const char *sc_dir, const char *base_name,
    const hk_fpdec_cred_t *creds, size_t ncreds, const char *ldid_path, uint64_t *pages_out)
{
	char sinf_p[PATH_MAX], supf_p[PATH_MAX];
	snprintf(sinf_p, sizeof(sinf_p), "%s/%s.sinf", sc_dir, base_name);
	snprintf(supf_p, sizeof(supf_p), "%s/%s.supf", sc_dir, base_name);
	if (access(sinf_p, F_OK) != 0 || access(supf_p, F_OK) != 0) return HK_FPDEC_ERR_NO_ENCRYPTED;

	uint8_t *bin = NULL, *sinf = NULL, *supf = NULL;
	size_t bin_len = 0, sinf_len = 0, supf_len = 0;
	if (read_entire_file(sinf_p, &sinf, &sinf_len, HK_FPDEC_MAX_SINF_BYTES) != 0) return HK_FPDEC_ERR_IO;
	if (read_entire_file(supf_p, &supf, &supf_len, HK_FPDEC_MAX_SUPF_BYTES) != 0) { free(sinf); return HK_FPDEC_ERR_IO; }
	if (read_entire_file(bin_path, &bin, &bin_len, 512u * 1024u * 1024u) != 0) { free(sinf); free(supf); return HK_FPDEC_ERR_IO; }

	hk_fpdec_err_t last_err = HK_FPDEC_ERR_KEY_MISMATCH;
	uint64_t pages = 0;
	for (size_t i = 0; i < ncreds; i++) {
		last_err = hk_fpdec_decrypt_buffer(bin, bin_len, sinf, sinf_len, supf, supf_len, &creds[i], &pages);
		if (last_err == HK_FPDEC_OK || last_err == HK_FPDEC_ERR_NO_ENCRYPTED) break;
	}
	free(sinf);
	free(supf);
	if (last_err != HK_FPDEC_OK) { free(bin); return last_err; }

	struct stat st;
	mode_t mode = (stat(bin_path, &st) == 0) ? (st.st_mode & 07777) : 0755;
	char tmp[PATH_MAX];
	snprintf(tmp, sizeof(tmp), "%s.fpdec.tmp.%d", bin_path, (int)getpid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, mode);
	if (fd < 0) { free(bin); return HK_FPDEC_ERR_IO; }
	size_t off = 0;
	while (off < bin_len) {
		ssize_t w = write(fd, bin + off, bin_len - off);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) { close(fd); unlink(tmp); free(bin); return HK_FPDEC_ERR_IO; }
		off += (size_t)w;
	}
	close(fd);
	free(bin);
	if (rename(tmp, bin_path) != 0) { unlink(tmp); return HK_FPDEC_ERR_IO; }
	resign_with_ldid(ldid_path, bin_path);
	if (pages_out) *pages_out += pages;
	return HK_FPDEC_OK;
}

static void
decrypt_bundle_dir(const char *dir_path, const hk_fpdec_cred_t *creds, size_t ncreds,
    const char *ldid_path, hk_fpdec_stats_t *stats, int depth)
{
	if (depth > 8 || !dir_path) return;
	char info_p[PATH_MAX], sc_p[PATH_MAX];
	snprintf(info_p, sizeof(info_p), "%s/Info.plist", dir_path);
	snprintf(sc_p, sizeof(sc_p), "%s/SC_Info", dir_path);
	if (access(info_p, F_OK) == 0 && access(sc_p, F_OK) == 0) {
		stats->bundles_scanned++;
		DIR *scd = opendir(sc_p);
		if (scd) {
			struct dirent *de;
			while ((de = readdir(scd)) != NULL) {
				if (!ends_with(de->d_name, ".sinf")) continue;
				char stem[NAME_MAX + 1];
				size_t sl = strlen(de->d_name) - 5u;
				if (sl == 0 || sl >= sizeof(stem)) continue;
				memcpy(stem, de->d_name, sl);
				stem[sl] = '\0';
				char tgt[PATH_MAX];
				snprintf(tgt, sizeof(tgt), "%s/%s", dir_path, stem);
				if (access(tgt, F_OK) != 0) continue;
				stats->binaries_scanned++;
				hk_fpdec_err_t rc = decrypt_one_binary(tgt, sc_p, stem, creds, ncreds, ldid_path, &stats->pages_decrypted);
				if (rc == HK_FPDEC_OK) stats->binaries_decrypted++;
				else if (rc == HK_FPDEC_ERR_NO_ENCRYPTED) stats->binaries_skipped++;
				else stats->binaries_failed++;
			}
			closedir(scd);
		}
	}
	DIR *d = opendir(dir_path);
	if (!d) return;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.') continue;
		char child[PATH_MAX];
		snprintf(child, sizeof(child), "%s/%s", dir_path, de->d_name);
		struct stat st;
		if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
			if (strcmp(de->d_name, "Frameworks") == 0 ||
			    strcmp(de->d_name, "PlugIns") == 0 ||
			    strcmp(de->d_name, "Extensions") == 0 ||
			    ends_with(de->d_name, ".framework") ||
			    ends_with(de->d_name, ".appex") ||
			    ends_with(de->d_name, ".app")) {
				decrypt_bundle_dir(child, creds, ncreds, ldid_path, stats, depth + 1);
			}
		}
	}
	closedir(d);
}

hk_fpdec_err_t
hk_fpdec_decrypt_bundle(const char *bundle_path, const char *cred_dir,
    const char *ldid_path, hk_fpdec_stats_t *stats_out)
{
	if (!bundle_path || !bundle_path[0]) return HK_FPDEC_ERR_INVALID_ARG;
	hk_fpdec_stats_t st = {0};
	hk_fpdec_cred_t creds[16];
	size_t n = load_creds_from_dir(cred_dir, creds, 16);
	if (n == 0) return HK_FPDEC_ERR_KEY_MISMATCH;
	decrypt_bundle_dir(bundle_path, creds, n, ldid_path ? ldid_path : HK_FPDEC_DEFAULT_LDID, &st, 0);
	hk_fpdec_secure_zero(creds, sizeof(creds));
	if (stats_out) *stats_out = st;
	return (st.binaries_failed == 0) ? HK_FPDEC_OK : HK_FPDEC_ERR_CRYPTO;
}

hk_fpdec_err_t
hk_fpdec_scan_installed(const char *apps_root, const char *cred_dir,
    const char *ldid_path, hk_fpdec_stats_t *stats_out)
{
	const char *root = (apps_root && apps_root[0]) ? apps_root : "/private/var/containers/Bundle/Application";
	hk_fpdec_stats_t st = {0};
	hk_fpdec_cred_t creds[16];
	size_t n = load_creds_from_dir(cred_dir, creds, 16);
	if (n == 0) {
		if (stats_out) *stats_out = st;
		return HK_FPDEC_ERR_KEY_MISMATCH;
	}
	DIR *rd = opendir(root);
	if (rd) {
		struct dirent *de;
		while ((de = readdir(rd)) != NULL) {
			if (de->d_name[0] == '.') continue;
			char entry[PATH_MAX];
			snprintf(entry, sizeof(entry), "%s/%s", root, de->d_name);
			struct stat est;
			if (lstat(entry, &est) != 0 || !S_ISDIR(est.st_mode)) continue;
			if (ends_with(de->d_name, ".app")) {
				decrypt_bundle_dir(entry, creds, n, ldid_path ? ldid_path : HK_FPDEC_DEFAULT_LDID, &st, 0);
				continue;
			}
			DIR *ud = opendir(entry);
			if (!ud) continue;
			struct dirent *ude;
			while ((ude = readdir(ud)) != NULL) {
				if (ude->d_name[0] == '.' || !ends_with(ude->d_name, ".app")) continue;
				char app_p[PATH_MAX];
				snprintf(app_p, sizeof(app_p), "%s/%s", entry, ude->d_name);
				decrypt_bundle_dir(app_p, creds, n, ldid_path ? ldid_path : HK_FPDEC_DEFAULT_LDID, &st, 0);
			}
			closedir(ud);
		}
		closedir(rd);
	}
	hk_fpdec_secure_zero(creds, sizeof(creds));
	if (stats_out) *stats_out = st;
	return (st.binaries_failed == 0) ? HK_FPDEC_OK : HK_FPDEC_ERR_IO;
}
