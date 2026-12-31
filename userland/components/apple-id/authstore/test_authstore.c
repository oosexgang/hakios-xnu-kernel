/*
 * HackiOS AuthStore Host Unit Tests (policy, HTTP parser, MIG reply, FairPlay fpdec)
 * Copyright (c) 2026 hacki-oss-distributions. All rights reserved.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "anisetted_http.h"
#include "authstore_policy.h"
#include "fp_dead_xpc.h"
#include "fpdec.h"

static void wr_be32_t(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)(v);
}

static void wr_le32_t(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v); p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void test_policy(void)
{
	assert(hk_is_auth_daemon("akd"));
	assert(hk_is_auth_daemon("cloudd"));
	assert(hk_is_auth_daemon("cdpd"));
	assert(!hk_is_auth_daemon("SpringBoard"));

	assert(hk_is_store_daemon("appstored"));
	assert(hk_is_store_daemon("installd"));
	assert(hk_is_store_daemon("passd"));
	assert(hk_proc_wants_fp_guard("appstored"));
	assert(!hk_proc_wants_fp_guard("installd"));

	assert(hk_proc_needs_kc_compat("akd"));
	assert(hk_proc_needs_kc_compat("accountsd"));
	assert(hk_proc_needs_kc_compat("cdpd"));
	assert(hk_url_host_needs_c2_no_h3("p101-content.icloud-content.com"));
	assert(!hk_url_host_needs_c2_no_h3("example.com"));
	assert(hk_persona_needs_normalization(HACKIOS_SYNTH_PERSONAL_PERSONA));
	assert(!hk_persona_needs_normalization(HACKIOS_REAL_PERSONAL_PERSONA));
	assert(hk_should_bypass_fp_service("com.apple.fairplayd.H2"));
	assert(hk_should_bypass_fp_service("com.apple.fairplaydeviceidentityd"));
	assert(hk_should_bypass_fp_service("com.apple.absd"));
}

static void test_http(void)
{
	const char raw[] =
	    "POST /v1/fairplay/import?selector=00000001_00000002 HTTP/1.1\r\n"
	    "Host: 127.0.0.1:6969\r\n"
	    "Content-Length: 32\r\n\r\n";
	hk_http_req_t req;
	assert(hk_parse_http_head(raw, sizeof(raw) - 1, &req));
	assert(strcmp(req.method, "POST") == 0);
	assert(strcmp(req.path, "/v1/fairplay/import") == 0);
	assert(req.content_length == 32);
	assert(hk_classify_route(req.raw_target) == HK_ROUTE_FP_IMPORT);

	char sel[32];
	assert(hk_query_get_param(req.query, "selector", sel, sizeof(sel)));
	assert(strcmp(sel, "00000001_00000002") == 0);

	uint32_t u = 0, k = 0;
	assert(hk_fpdec_parse_selector_str(sel, &u, &k));
	assert(u == 1 && k == 2);

	bool ok = false;
	assert(hk_parse_store_dsid_str("-1", &ok) == UINT64_MAX && ok);
	assert(hk_parse_store_dsid_str("123456789", &ok) == 123456789ULL && ok);
	assert(hk_parse_store_dsid_str("0", &ok) == UINT64_MAX && !ok);
}

static void test_fpdec(void)
{
	/* Test raw16 and hex32 cred parsing (xor 0x30) */
	uint8_t raw[16];
	for (int i = 0; i < 16; i++) raw[i] = (uint8_t)i;
	hk_fpdec_cred_t c;
	assert(hk_fpdec_parse_cred(raw, 16, &c) == HK_FPDEC_OK);
	assert(c.kind == HK_FPDEC_CRED_RAW16);
	assert(c.aes_key[0] == 0x30 && c.aes_key[15] == 0x3f);

	const char *hex = "000102030405060708090a0b0c0d0e0f\n";
	assert(hk_fpdec_parse_cred((const uint8_t *)hex, strlen(hex), &c) == HK_FPDEC_OK);
	assert(c.kind == HK_FPDEC_CRED_HEX32);
	assert(c.aes_key[1] == 0x31);

	/* Test minimal Mach-O parser */
	uint8_t macho[128] = {0};
	wr_le32_t(macho + 0, 0xfeedfacfU);
	wr_le32_t(macho + 4, HK_FPDEC_CPU_TYPE_ARM64);
	wr_le32_t(macho + 8, 2);
	wr_le32_t(macho + 16, 1);
	wr_le32_t(macho + 20, 24);
	wr_le32_t(macho + 32, 0x2cU); /* LC_ENCRYPTION_INFO_64 */
	wr_le32_t(macho + 36, 24);
	wr_le32_t(macho + 40, 4096);
	wr_le32_t(macho + 44, 16384);
	wr_le32_t(macho + 48, 1);
	hk_fpdec_macho_t m;
	assert(hk_fpdec_parse_macho_buf(macho, sizeof(macho), &m) == HK_FPDEC_OK);
	assert(m.slice_count == 1 && m.encrypted_count == 1);
	assert(m.slices[0].cryptid == 1 && m.slices[0].cryptid_file_offset == 48);

	/* Test plist CFBundleIdentifier extraction */
	const char *pl = "<dict><key>CFBundleIdentifier</key><string>com.hackios.demo</string></dict>";
	char bid[64];
	assert(hk_fpdec_extract_plist_bundle_id((const uint8_t *)pl, strlen(pl), bid, sizeof(bid)) == HK_FPDEC_OK);
	assert(strcmp(bid, "com.hackios.demo") == 0);
	assert(hk_fpdec_ident_is_valid(bid));
	assert(hk_fpdec_teamid_is_valid("AB12CD34EF"));
	assert(!hk_fpdec_teamid_is_valid("short"));

	/* Test page_fold determinism */
	uint8_t in[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16}, out1[16], out2[16];
	hk_fpdec_page_fold(in, out1);
	hk_fpdec_page_fold(in, out2);
	assert(memcmp(out1, out2, 16) == 0);

	/* Test SUPF variant 5 bounds check */
	uint8_t supf[12 + 4 + 8 + 4 + 32] = {0};
	wr_be32_t(supf + 0, 5);
	wr_be32_t(supf + 4, 4 + 4 + 8 + 4 + 32);
	wr_be32_t(supf + 8, 1);
	wr_be32_t(supf + 12, 8 + 4 + 32);
	wr_be32_t(supf + 16, HK_FPDEC_CPU_TYPE_ARM64);
	wr_be32_t(supf + 20, 2);
	wr_be32_t(supf + 24, 1);
	hk_fpdec_supf_t sf;
	assert(hk_fpdec_parse_supf(supf, sizeof(supf), &sf) == HK_FPDEC_OK);
	assert(sf.arch_count == 1 && sf.archs[0].page_count == 1);
}

static void test_mig_reply(void)
{
	mach_msg_header_t req;
	memset(&req, 0, sizeof(req));
	req.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	req.msgh_remote_port = 42;
	req.msgh_id = 50000;
	hk_mig_reply_error_t rep;
	assert(hk_fp_build_mig_error_reply(&req, &rep, KERN_FAILURE));
	assert(rep.Head.msgh_id == 50100);
	assert(rep.RetCode == KERN_FAILURE);
}

static void test_activation_and_http_resp(void)
{
	assert(!hk_activation_state_is_activated(NULL));
	assert(!hk_activation_state_is_activated(""));
	assert(!hk_activation_state_is_activated("Unactivated"));
	assert(!hk_activation_state_is_activated("FactoryActivated"));
	assert(hk_activation_state_is_activated("Activated"));

	static const char ok[] = "HTTP/1.1 200 OK\r\nContent-Length: 4";
	static const char err500[] = "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0";
	static const char err404[] = "HTTP/1.0 404 Not Found";
	static const char bad1[] = "NOTHTTP 200 OK";
	static const char bad2[] = "HTTP/1.1";
	assert(hk_http_resp_status(ok, sizeof(ok) - 1) == 200);
	assert(hk_http_resp_status(err500, sizeof(err500) - 1) == 500);
	assert(hk_http_resp_status(err404, sizeof(err404) - 1) == 404);
	assert(hk_http_resp_status(bad1, sizeof(bad1) - 1) == 0);
	assert(hk_http_resp_status(bad2, sizeof(bad2) - 1) == 0);
	assert(hk_http_resp_status(NULL, 0) == 0);
}

int main(void)
{
	test_policy();
	test_http();
	test_fpdec();
	test_mig_reply();
	test_activation_and_http_resp();
	printf("test_authstore: ALL PASSED\n");
	return 0;
}
