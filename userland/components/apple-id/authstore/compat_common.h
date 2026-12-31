/*
 * HackiOS AuthStore Unified Compatibility Layer - Common Utilities
 * Copyright (c) 2026 hacki-oss-distributions. All rights reserved.
 */
#ifndef HACKIOS_COMPAT_COMMON_H
#define HACKIOS_COMPAT_COMMON_H

#import <Foundation/Foundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

#include "authstore_policy.h"

#ifndef DYLD_INTERPOSE
#define DYLD_INTERPOSE(_replacement, _replacee) \
	__attribute__((used)) static struct { \
		const void *replacement; \
		const void *replacee; \
	} _hk_interpose_##_replacee \
	__attribute__((section("__DATA,__interpose"))) = { \
		(const void *)(unsigned long)&_replacement, \
		(const void *)(unsigned long)&_replacee \
	}
#endif

extern char g_hk_proc[128];
extern bool g_hk_verbose;
extern bool g_hk_is_auth;
extern bool g_hk_is_store;
extern bool g_hk_is_fp_guard;
extern bool g_hk_is_kc_compat;
extern bool g_hk_is_mad;
extern bool g_hk_is_cdpd;
extern bool g_hk_is_cloudd;
extern bool g_hk_is_apsd;
extern bool g_hk_is_installd;
extern bool g_hk_is_appstored;
extern bool g_hk_is_passd;
extern bool g_hk_is_nehelper;

os_log_t hk_compat_oslog(void);

static inline void HK_UNUSED
hk_log(const char *fmt, ...)
{
	if (!g_hk_verbose) return;
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	os_log(hk_compat_oslog(), "%{public}s", buf);
}

static inline bool HK_UNUSED
hk_hook_method(const char *cls_name, const char *sel_name, bool is_class_method,
    IMP replacement, IMP *orig_out)
{
	Class cls = objc_getClass(cls_name);
	if (cls == Nil) return false;
	SEL sel = sel_registerName(sel_name);
	Method m = is_class_method ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
	if (m == NULL) return false;
	IMP prev = method_setImplementation(m, replacement);
	if (orig_out != NULL && prev != replacement) *orig_out = prev;
	return prev != NULL;
}

static inline bool HK_UNUSED
hk_hook_own_method(const char *cls_name, const char *sel_name, bool is_class_method,
    IMP replacement, IMP *orig_out)
{
	Class cls = objc_getClass(cls_name);
	if (cls == Nil) return false;
	SEL sel = sel_registerName(sel_name);
	Method m = is_class_method ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
	if (m == NULL) return false;
	Class sup = class_getSuperclass(cls);
	if (sup != Nil) {
		Method sm = is_class_method ? class_getClassMethod(sup, sel) : class_getInstanceMethod(sup, sel);
		if (sm == m) return false;
	}
	IMP prev = method_setImplementation(m, replacement);
	if (orig_out != NULL && prev != replacement) *orig_out = prev;
	return prev != NULL;
}

static inline NSDictionary * HK_UNUSED
hk_anisetted_get_json(const char *path)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return nil;
	struct timeval tv = {1, 0};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	struct sockaddr_in sin;
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons((uint16_t)HACKIOS_ANISETTED_PORT);
	inet_pton(AF_INET, "127.0.0.1", &sin.sin_addr);
	if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
		close(fd);
		return nil;
	}
	char req[512];
	int rn = snprintf(req, sizeof(req),
	    "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
	    path, (unsigned)HACKIOS_ANISETTED_PORT);
	if (rn <= 0 || send(fd, req, (size_t)rn, 0) != rn) {
		close(fd);
		return nil;
	}
	NSMutableData *raw = [NSMutableData dataWithCapacity:2048];
	uint8_t buf[2048];
	for (;;) {
		ssize_t r = recv(fd, buf, sizeof(buf), 0);
		if (r <= 0) break;
		[raw appendBytes:buf length:(NSUInteger)r];
	}
	close(fd);
	const uint8_t *bytes = (const uint8_t *)raw.bytes;
	const uint8_t *sep = (const uint8_t *)memmem(bytes, raw.length, "\r\n\r\n", 4);
	if (!sep) return nil;
	size_t off = (size_t)(sep - bytes) + 4u;
	if (off >= raw.length) return nil;
	NSData *body = [NSData dataWithBytes:bytes + off length:raw.length - off];
	id obj = [NSJSONSerialization JSONObjectWithData:body options:0 error:nil];
	return [obj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)obj : nil;
}

static inline NSData * HK_UNUSED
hk_anisetted_post_bin(const char *path, const void *data, size_t len, int *status_out)
{
	if (status_out) *status_out = 0;
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return nil;
	struct timeval tv = {2, 0};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	struct sockaddr_in sin;
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons((uint16_t)HACKIOS_ANISETTED_PORT);
	inet_pton(AF_INET, "127.0.0.1", &sin.sin_addr);
	if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
		close(fd);
		return nil;
	}
	char req[512];
	int rn = snprintf(req, sizeof(req),
	    "POST %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
	    "Content-Type: application/octet-stream\r\nContent-Length: %zu\r\n"
	    "Connection: close\r\n\r\n",
	    path, (unsigned)HACKIOS_ANISETTED_PORT, len);
	if (rn <= 0 || send(fd, req, (size_t)rn, 0) != rn) {
		close(fd);
		return nil;
	}
	if (data && len > 0) send(fd, data, len, 0);
	NSMutableData *raw = [NSMutableData dataWithCapacity:2048];
	uint8_t buf[2048];
	for (;;) {
		ssize_t r = recv(fd, buf, sizeof(buf), 0);
		if (r <= 0) break;
		[raw appendBytes:buf length:(NSUInteger)r];
	}
	close(fd);
	const uint8_t *bytes = (const uint8_t *)raw.bytes;
	const uint8_t *sep = (const uint8_t *)memmem(bytes, raw.length, "\r\n\r\n", 4);
	if (!sep) return nil;
	if (status_out && raw.length >= 12) *status_out = atoi((const char *)bytes + 9);
	size_t off = (size_t)(sep - bytes) + 4u;
	return [NSData dataWithBytes:bytes + off length:raw.length - off];
}

void hk_install_keychain_mad_hooks(void);
void hk_install_authkit_icloud_hooks(void);
void hk_install_store_fairplay_hooks(void);
void hk_install_installd_daemons_hooks(void);
void hk_install_fp_ipc_hooks(void);

#endif /* HACKIOS_COMPAT_COMMON_H */
