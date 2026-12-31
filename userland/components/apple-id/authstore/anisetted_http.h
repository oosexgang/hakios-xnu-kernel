/*
 * HackiOS Anisette / Store Daemon HTTP/1.1 Protocol Helpers
 * Copyright (c) 2026 hacki-oss-distributions. All rights reserved.
 *
 * Bounded pure-C request parser, endpoint classifier, query extractor,
 * and JSON response helpers for darwin-anisetted (127.0.0.1:6969).
 */
#ifndef HACKIOS_ANISETTED_HTTP_H
#define HACKIOS_ANISETTED_HTTP_H

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef enum {
	HK_ROUTE_UNKNOWN = 0,
	HK_ROUTE_HEALTH,
	HK_ROUTE_GS_HEADERS,
	HK_ROUTE_STORE_HEADERS,
	HK_ROUTE_STORE_START,
	HK_ROUTE_STORE_FINISH,
	HK_ROUTE_STORE_ERASE,
	HK_ROUTE_MESCAL_SIGN,
	HK_ROUTE_ABSINTHE_SIGN,
	HK_ROUTE_ABSINTHE_HEALTHZ,
	HK_ROUTE_FP_SETUP,
	HK_ROUTE_FP_STATUS,
	HK_ROUTE_FP_IMPORT,
	HK_ROUTE_FP_DECRYPT,
	HK_ROUTE_FP_SCAN,
} hk_http_route_t;

typedef struct {
	char method[16];
	char raw_target[2048];
	char path[1024];
	char query[1024];
	size_t content_length;
	bool valid;
} hk_http_req_t;

static inline bool
hk_path_matches_endpoint(const char *path, const char *endpoint)
{
	if (path == NULL || endpoint == NULL) return false;
	size_t elen = strlen(endpoint);
	if (strncmp(path, endpoint, elen) != 0) return false;
	char next = path[elen];
	return next == '\0' || next == '?' || next == '#';
}

static inline hk_http_route_t
hk_classify_route(const char *path)
{
	if (path == NULL) return HK_ROUTE_UNKNOWN;
	if (hk_path_matches_endpoint(path, "/health") ||
	    hk_path_matches_endpoint(path, "/v1/health")) {
		return HK_ROUTE_HEALTH;
	}
	if (hk_path_matches_endpoint(path, "/mescal-sign") ||
	    hk_path_matches_endpoint(path, "/mescal")) {
		return HK_ROUTE_MESCAL_SIGN;
	}
	if (hk_path_matches_endpoint(path, "/absinthe-sign") ||
	    hk_path_matches_endpoint(path, "/absinthe")) {
		return HK_ROUTE_ABSINTHE_SIGN;
	}
	if (hk_path_matches_endpoint(path, "/absinthe-healthz") ||
	    hk_path_matches_endpoint(path, "/healthz")) {
		return HK_ROUTE_ABSINTHE_HEALTHZ;
	}
	if (hk_path_matches_endpoint(path, "/store/start")) return HK_ROUTE_STORE_START;
	if (hk_path_matches_endpoint(path, "/store/finish")) return HK_ROUTE_STORE_FINISH;
	if (hk_path_matches_endpoint(path, "/store/erase")) return HK_ROUTE_STORE_ERASE;
	if (hk_path_matches_endpoint(path, "/store") ||
	    hk_path_matches_endpoint(path, "/v1/store/amd") ||
	    hk_path_matches_endpoint(path, "/v1/store/md")) {
		return HK_ROUTE_STORE_HEADERS;
	}
	if (hk_path_matches_endpoint(path, "/v1/fairplay/setup")) return HK_ROUTE_FP_SETUP;
	if (hk_path_matches_endpoint(path, "/v1/fairplay/status")) return HK_ROUTE_FP_STATUS;
	if (hk_path_matches_endpoint(path, "/v1/fairplay/import")) return HK_ROUTE_FP_IMPORT;
	if (hk_path_matches_endpoint(path, "/v1/fairplay/decrypt")) return HK_ROUTE_FP_DECRYPT;
	if (hk_path_matches_endpoint(path, "/v1/fairplay/scan")) return HK_ROUTE_FP_SCAN;
	if (hk_path_matches_endpoint(path, "/") ||
	    hk_path_matches_endpoint(path, "/v1/headers") ||
	    hk_path_matches_endpoint(path, "/v1/gs/otp") ||
	    hk_path_matches_endpoint(path, "/v1/gs/provision") ||
	    hk_path_matches_endpoint(path, "/anisette") ||
	    hk_path_matches_endpoint(path, "/reprovision")) {
		return HK_ROUTE_GS_HEADERS;
	}
	return HK_ROUTE_UNKNOWN;
}

static inline bool
hk_parse_http_head(const char *buf, size_t len, hk_http_req_t *out)
{
	if (buf == NULL || out == NULL || len == 0) return false;
	memset(out, 0, sizeof(*out));

	const char *eol = NULL;
	for (size_t i = 0; i + 1 < len; i++) {
		if (buf[i] == '\r' && buf[i + 1] == '\n') {
			eol = buf + i;
			break;
		}
	}
	if (eol == NULL) return false;

	const char *sp1 = (const char *)memchr(buf, ' ', (size_t)(eol - buf));
	if (sp1 == NULL || sp1 == buf) return false;
	size_t mlen = (size_t)(sp1 - buf);
	if (mlen >= sizeof(out->method)) return false;
	memcpy(out->method, buf, mlen);
	out->method[mlen] = '\0';

	const char *tstart = sp1 + 1;
	const char *sp2 = (const char *)memchr(tstart, ' ', (size_t)(eol - tstart));
	if (sp2 == NULL || sp2 == tstart) return false;
	size_t tlen = (size_t)(sp2 - tstart);
	if (tlen >= sizeof(out->raw_target)) return false;
	memcpy(out->raw_target, tstart, tlen);
	out->raw_target[tlen] = '\0';

	const char *qmark = strchr(out->raw_target, '?');
	if (qmark != NULL) {
		size_t plen = (size_t)(qmark - out->raw_target);
		if (plen >= sizeof(out->path)) return false;
		memcpy(out->path, out->raw_target, plen);
		out->path[plen] = '\0';
		strlcpy(out->query, qmark + 1, sizeof(out->query));
	} else {
		strlcpy(out->path, out->raw_target, sizeof(out->path));
	}

	const char *cur = eol + 2;
	const char *end = buf + len;
	while (cur < end) {
		const char *next = NULL;
		for (const char *p = cur; p + 1 < end; p++) {
			if (p[0] == '\r' && p[1] == '\n') {
				next = p;
				break;
			}
		}
		if (next == NULL || next == cur) break;
		size_t line_len = (size_t)(next - cur);
		if (line_len > 15 && strncasecmp(cur, "Content-Length:", 15) == 0) {
			const char *v = cur + 15;
			while (v < next && (*v == ' ' || *v == '\t')) v++;
			char num[32];
			size_t nlen = (size_t)(next - v);
			if (nlen > 0 && nlen < sizeof(num)) {
				memcpy(num, v, nlen);
				num[nlen] = '\0';
				out->content_length = (size_t)strtoull(num, NULL, 10);
			}
		}
		cur = next + 2;
	}

	out->valid = true;
	return true;
}

static inline bool
hk_query_get_param(const char *query, const char *key, char *val_out, size_t val_cap)
{
	if (query == NULL || key == NULL || val_out == NULL || val_cap == 0) return false;
	size_t klen = strlen(key);
	const char *p = query;
	while (*p != '\0') {
		const char *amp = strchr(p, '&');
		size_t seg_len = amp != NULL ? (size_t)(amp - p) : strlen(p);
		if (seg_len > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
			size_t vlen = seg_len - (klen + 1);
			if (vlen >= val_cap) vlen = val_cap - 1;
			memcpy(val_out, p + klen + 1, vlen);
			val_out[vlen] = '\0';
			return true;
		}
		if (amp == NULL) break;
		p = amp + 1;
	}
	return false;
}

static inline uint64_t
hk_parse_store_dsid_str(const char *s, bool *is_valid_out)
{
	if (is_valid_out != NULL) *is_valid_out = false;
	if (s == NULL || s[0] == '\0') return UINT64_MAX;
	if (strcmp(s, "-1") == 0) {
		if (is_valid_out != NULL) *is_valid_out = true;
		return UINT64_MAX;
	}
	char *endp = NULL;
	unsigned long long v = strtoull(s, &endp, 10);
	if (endp == s || *endp != '\0' || v == 0ULL) return UINT64_MAX;
	if (is_valid_out != NULL) *is_valid_out = true;
	return (uint64_t)v;
}

static inline int
hk_http_resp_status(const char *head, size_t head_len)
{
	if (head == NULL || head_len < 12) return 0;
	if (strncmp(head, "HTTP/", 5) != 0) return 0;
	const char *sp = (const char *)memchr(head, ' ', head_len);
	if (sp == NULL || (size_t)(sp - head) + 4 > head_len) return 0;
	const char *p = sp + 1;
	if (p[0] < '1' || p[0] > '5' || p[1] < '0' || p[1] > '9' || p[2] < '0' || p[2] > '9') return 0;
	return (p[0] - '0') * 100 + (p[1] - '0') * 10 + (p[2] - '0');
}

static inline const char *
hk_http_reason(int status)
{
	switch (status) {
	case 200: return "OK";
	case 400: return "Bad Request";
	case 404: return "Not Found";
	case 405: return "Method Not Allowed";
	case 413: return "Payload Too Large";
	case 502: return "Bad Gateway";
	case 503: return "Service Unavailable";
	default:  return "Error";
	}
}

#endif /* HACKIOS_ANISETTED_HTTP_H */
