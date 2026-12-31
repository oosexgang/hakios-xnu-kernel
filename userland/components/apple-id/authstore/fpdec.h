/*
 * HackiOS FairPlay Stream Decryptor & Offline Code Signer
 * Copyright (c) 2026 hacki-oss-distributions. All rights reserved.
 */
#ifndef HACKIOS_FPDEC_H
#define HACKIOS_FPDEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HK_FPDEC_PAGE_SIZE        16384u
#define HK_FPDEC_MAX_SINF_BYTES   (128u * 1024u)
#define HK_FPDEC_MAX_SUPF_BYTES   (64u * 1024u * 1024u)
#define HK_FPDEC_MAX_CRED_BYTES   (64u * 1024u)
#define HK_FPDEC_MAX_SLICES       16u
#define HK_FPDEC_MAX_SUPF_ARCHS   16u
#define HK_FPDEC_MAX_NCMDS        4096u
#define HK_FPDEC_MAX_SIZEOFCMDS   (4u * 1024u * 1024u)
#define HK_FPDEC_MODEL_V1_BYTES   4176u
#define HK_FPDEC_MODEL_V2_BYTES   4184u
#define HK_FPDEC_DEFAULT_CRED_DIR "/private/var/db/hackios-auth/fp"
#define HK_FPDEC_DEFAULT_LDID     "/darwin/bin/ldid"
#define HK_FPDEC_CPU_TYPE_ARM64   0x0100000cU

typedef enum {
	HK_FPDEC_OK = 0,
	HK_FPDEC_ERR_INVALID_ARG,
	HK_FPDEC_ERR_IO,
	HK_FPDEC_ERR_FORMAT,
	HK_FPDEC_ERR_BOUNDS,
	HK_FPDEC_ERR_NO_ENCRYPTED,
	HK_FPDEC_ERR_KEY_MISMATCH,
	HK_FPDEC_ERR_SUPF_MISMATCH,
	HK_FPDEC_ERR_SIG_BINDING,
	HK_FPDEC_ERR_CRYPTO,
	HK_FPDEC_ERR_RESIGN,
	HK_FPDEC_ERR_OOM,
} hk_fpdec_err_t;

typedef enum {
	HK_FPDEC_CRED_NONE = 0,
	HK_FPDEC_CRED_RAW16,
	HK_FPDEC_CRED_HEX32,
	HK_FPDEC_CRED_FPSENR1,
	HK_FPDEC_CRED_FPSENR2,
} hk_fpdec_cred_kind_t;

typedef struct {
	hk_fpdec_cred_kind_t kind;
	bool has_selector;
	uint32_t user_id;
	uint32_t key_id;
	uint8_t aes_key[16];
	uint8_t whitening[16];
	uint8_t input_decode[16 * 256];
	bool has_custom_decode;
} hk_fpdec_cred_t;

typedef struct {
	char frma[8];
	char schm[8];
	uint32_t user_id;
	uint32_t key_id;
	uint8_t iviv[16];
	uint8_t righ[256];
	size_t righ_len;
	uint8_t name[256];
	size_t name_len;
	size_t name_trim_len;
	uint8_t priv[640];
	size_t priv_len;
} hk_fpdec_sinf_t;

typedef struct {
	uint32_t cpu_type;
	uint32_t cpu_subtype;
	bool has_sig_sha1;
	uint8_t sig_sha1[20];
	uint32_t page_count;
	size_t records_offset;
} hk_fpdec_supf_arch_t;

typedef struct {
	uint32_t variant;
	size_t arch_count;
	hk_fpdec_supf_arch_t archs[HK_FPDEC_MAX_SUPF_ARCHS];
} hk_fpdec_supf_t;

typedef struct {
	uint64_t slice_offset;
	uint64_t slice_size;
	uint32_t cpu_type;
	uint32_t cpu_subtype;
	uint32_t cryptid;
	uint32_t cryptoff;
	uint32_t cryptsize;
	uint64_t cryptid_file_offset;
	bool has_sig;
	uint32_t sig_offset;
	uint32_t sig_size;
} hk_fpdec_slice_t;

typedef struct {
	bool is_fat;
	size_t slice_count;
	size_t encrypted_count;
	hk_fpdec_slice_t slices[HK_FPDEC_MAX_SLICES];
} hk_fpdec_macho_t;

typedef struct {
	uint32_t bundles_scanned;
	uint32_t binaries_scanned;
	uint32_t binaries_decrypted;
	uint32_t binaries_skipped;
	uint32_t binaries_failed;
	uint64_t pages_decrypted;
} hk_fpdec_stats_t;

void hk_fpdec_secure_zero(void *ptr, size_t len);
const char *hk_fpdec_err_str(hk_fpdec_err_t err);
const char *hk_fpdec_cred_kind_str(hk_fpdec_cred_kind_t kind);

int hk_fpdec_aes128_ecb_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
int hk_fpdec_aes128_cbc_decrypt(const uint8_t key[16], const uint8_t iv[16],
    const uint8_t *in, uint8_t *out, size_t len);
void hk_fpdec_md5(const uint8_t *in, size_t len, uint8_t out[16]);
void hk_fpdec_sha1(const uint8_t *in, size_t len, uint8_t out[20]);
void hk_fpdec_sha256(const uint8_t *in, size_t len, uint8_t out[32]);

hk_fpdec_err_t hk_fpdec_parse_cred(const uint8_t *buf, size_t len, hk_fpdec_cred_t *out);
bool hk_fpdec_parse_selector_str(const char *s, uint32_t *user_out, uint32_t *key_out);
bool hk_fpdec_relpath_safe(const char *rel);

hk_fpdec_err_t hk_fpdec_parse_sinf(const uint8_t *buf, size_t len, hk_fpdec_sinf_t *out);
hk_fpdec_err_t hk_fpdec_derive_work16(const hk_fpdec_cred_t *cred,
    const hk_fpdec_sinf_t *sinf, uint8_t work16_out[16]);

hk_fpdec_err_t hk_fpdec_parse_supf(const uint8_t *buf, size_t len, hk_fpdec_supf_t *out);
const hk_fpdec_supf_arch_t *hk_fpdec_supf_find_arch(const hk_fpdec_supf_t *supf,
    uint32_t cpu_type, uint32_t cpu_subtype);

void hk_fpdec_page_fold(const uint8_t in[16], uint8_t out[16]);
int hk_fpdec_derive_page_key(const uint8_t wrapped16[16], uint64_t page_byte_offset,
    const uint8_t work16[16], uint8_t page_key_out[16]);

hk_fpdec_err_t hk_fpdec_parse_macho_buf(const uint8_t *buf, size_t len, hk_fpdec_macho_t *out);
hk_fpdec_err_t hk_fpdec_parse_macho_fd(int fd, uint64_t file_size, hk_fpdec_macho_t *out);

hk_fpdec_err_t hk_fpdec_decrypt_buffer(uint8_t *macho_buf, size_t macho_len,
    const uint8_t *sinf_buf, size_t sinf_len,
    const uint8_t *supf_buf, size_t supf_len,
    const hk_fpdec_cred_t *cred, uint64_t *pages_out);

bool hk_fpdec_ident_is_valid(const char *ident);
bool hk_fpdec_teamid_is_valid(const char *teamid);
hk_fpdec_err_t hk_fpdec_extract_cd_ident_buf(const uint8_t *buf, size_t len,
    char *ident_out, size_t ident_cap);
hk_fpdec_err_t hk_fpdec_extract_plist_bundle_id(const uint8_t *buf, size_t len,
    char *ident_out, size_t ident_cap);

size_t hk_fpdec_count_creds(const char *cred_dir);
hk_fpdec_err_t hk_fpdec_import_cred_bytes(const uint8_t *raw, size_t raw_len,
    const char *dest_dir, const char *selector_opt, char *saved_path_out, size_t saved_cap);
hk_fpdec_err_t hk_fpdec_decrypt_bundle(const char *bundle_path, const char *cred_dir,
    const char *ldid_path, hk_fpdec_stats_t *stats_out);
hk_fpdec_err_t hk_fpdec_scan_installed(const char *apps_root, const char *cred_dir,
    const char *ldid_path, hk_fpdec_stats_t *stats_out);

#ifdef __cplusplus
}
#endif

#endif /* HACKIOS_FPDEC_H */
