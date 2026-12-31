/*
 * HackiOS AuthStore Compat - Installd Synchronous FairPlay, Passd & Nehelper Guards
 * Copyright (c) 2026 hacki-oss-distributions. All rights reserved.
 */
#include "compat_common.h"
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>

static uint32_t g_fpdec_seq = 0u;

static BOOL (*orig_mi_validate_sinf)(id, SEL, id *);
static BOOL hook_mi_validate_sinf(id self, SEL _cmd, id *err)
{
	if (!orig_mi_validate_sinf) return YES;
	id local_err = nil;
	BOOL ok = orig_mi_validate_sinf(self, _cmd, &local_err);
	if (ok) {
		if (err) *err = local_err;
		return YES;
	}
	if ([local_err isKindOfClass:[NSError class]]) {
		NSError *e = (NSError *)local_err;
		if ([e.domain isEqualToString:@"MIInstallerErrorDomain"] && (e.code == 120 || e.code == 174)) {
			if (err) *err = nil;
			return YES;
		}
	}
	if (err) *err = local_err;
	return NO;
}

static bool resolve_live_bundle_path(id installer_obj, char *out, size_t cap)
{
	if (installer_obj == nil) return false;
	static const char *const kSels[] = { "bundleURL", "bundleContainerURL", "bundlePath" };
	for (size_t i = 0; i < sizeof(kSels) / sizeof(kSels[0]); i++) {
		SEL s = sel_registerName(kSels[i]);
		if (![installer_obj respondsToSelector:s]) continue;
		id v = ((id (*)(id, SEL))objc_msgSend)(installer_obj, s);
		if ([v isKindOfClass:[NSURL class]]) v = [(NSURL *)v path];
		if ([v isKindOfClass:[NSString class]] && [(NSString *)v hasSuffix:@".app"]) {
			strlcpy(out, [(NSString *)v UTF8String], cap);
			return true;
		}
	}
	return false;
}

static void sync_decrypt_via_daemon(const char *bundle_path)
{
	int st = 0;
	NSData *resp = hk_anisetted_post_bin("/v1/fairplay/decrypt", bundle_path, strlen(bundle_path), &st);
	(void)resp;
	if (st == 200) return;

	/* Sandbox fallback via mailbox trigger watched by darwin-anisetted kqueue loop */
	uint32_t seq = __atomic_fetch_add(&g_fpdec_seq, 1u, __ATOMIC_RELAXED);
	char req[512], done[512];
	snprintf(req, sizeof(req), "%s/.fpdec_req_%d_%u", HACKIOS_APPS_CONTAINER_ROOT, (int)getpid(), seq);
	snprintf(done, sizeof(done), "%s/.fpdec_done_%d_%u", HACKIOS_APPS_CONTAINER_ROOT, (int)getpid(), seq);
	int fd = open(req, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) {
		hk_log("authstore[%s]: fpdec mailbox open %s failed errno=%d\n", g_hk_proc, req, errno);
		return;
	}
	size_t blen = strlen(bundle_path), off = 0;
	while (off < blen) {
		ssize_t w = write(fd, bundle_path + off, blen - off);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) break;
		off += (size_t)w;
	}
	close(fd);
	for (int i = 0; i < 300; i++) {
		if (access(done, F_OK) == 0) { unlink(done); break; }
		usleep(50000);
	}
}

static BOOL (*orig_mi_finalize_install)(id, SEL, id *);
static BOOL hook_mi_finalize_install(id self, SEL _cmd, id *err)
{
	if (!orig_mi_finalize_install) return NO;
	BOOL ok = orig_mi_finalize_install(self, _cmd, err);
	if (!ok || self == nil) return ok;
	SEL ph = sel_registerName("isPlaceholderInstall");
	if ([self respondsToSelector:ph] && ((BOOL (*)(id, SEL))objc_msgSend)(self, ph)) return YES;
	if (access(HACKIOS_FP_ARMED_MARKER, F_OK) != 0) return YES;

	char bp[1024];
	if (resolve_live_bundle_path(self, bp, sizeof(bp))) {
		char sc[1088];
		snprintf(sc, sizeof(sc), "%s/SC_Info", bp);
		struct stat st{};
		if (stat(sc, &st) == 0 && S_ISDIR(st.st_mode)) sync_decrypt_via_daemon(bp);
	}
	return YES;
}

/* passd FinanceKit / CloudStore SIGTRAP guards */
static id hook_fk_nil(id self, SEL _cmd) { (void)self; (void)_cmd; return nil; }
__attribute__((ns_returns_retained))
static id hook_fk_init_nil(__attribute__((ns_consumed)) id self, SEL _cmd) { (void)self; (void)_cmd; return nil; }

static void (*orig_psc_add_desc)(id, SEL, id, void (^)(id, NSError *));
static void hook_psc_add_desc(id self, SEL _cmd, id desc, void (^comp)(id, NSError *))
{
	NSString *type = [desc respondsToSelector:sel_registerName("type")] ?
	    ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("type")) : nil;
	if ([type isKindOfClass:[NSString class]] && [type containsString:@"NSXPC"]) {
		if (comp) comp(desc, nil);
		return;
	}
	if (orig_psc_add_desc) orig_psc_add_desc(self, _cmd, desc, comp);
	else if (comp) comp(desc, nil);
}

/* nehelper no-passcode VPN LocalAuth guard */
static BOOL (*orig_ne_prompt)(id, SEL);
static BOOL hook_ne_prompt(id self, SEL _cmd)
{
	BOOL base = orig_ne_prompt ? orig_ne_prompt(self, _cmd) : YES;
	if (!base) return NO;
	return NO;
}

void hk_install_installd_daemons_hooks(void)
{
	if (g_hk_is_installd) {
		hk_hook_method("MIExecutableBundle", "validateSinfWithError:",
		    false, (IMP)hook_mi_validate_sinf, (IMP *)&orig_mi_validate_sinf);
		hk_hook_method("MIInstallableBundle", "finalizeInstallationWithError:",
		    false, (IMP)hook_mi_finalize_install, (IMP *)&orig_mi_finalize_install);
	}
	if (g_hk_is_passd) {
		hk_hook_method("FKPaymentTransactionProcessor", "makeTransactionProcessor", true, (IMP)hook_fk_nil, NULL);
		hk_hook_method("FKPaymentTransactionProcessor", "init", false, (IMP)hook_fk_init_nil, NULL);
		hk_hook_method("NSPersistentStoreCoordinator", "addPersistentStoreWithDescription:completionHandler:",
		    false, (IMP)hook_psc_add_desc, (IMP *)&orig_psc_add_desc);
	}
	if (g_hk_is_nehelper) {
		hk_hook_method("NEUserNotification", "shouldPromptForLocalAuthentication",
		    true, (IMP)hook_ne_prompt, (IMP *)&orig_ne_prompt);
	}
}
