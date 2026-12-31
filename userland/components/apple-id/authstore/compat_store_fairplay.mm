/*
 * HackiOS AuthStore Compat - App Store, AMS, Mescal & FairPlay Fast-Fail Guards
 * Copyright (c) 2026 hacki-oss-distributions. All rights reserved.
 */
#include "compat_common.h"
#include "fp_dead_xpc.h"
#include <dlfcn.h>
#include <fcntl.h>

extern "C" {
kern_return_t bootstrap_look_up(mach_port_t bp, const char *service_name, mach_port_t *sp);
kern_return_t bootstrap_look_up2(mach_port_t bp, const char *service_name, mach_port_t *sp, pid_t target_pid, uint64_t flags);
void *xpc_connection_create_mach_service(const char *name, void *targetq, uint64_t flags);
}

static mach_port_t g_dead_fp_port = MACH_PORT_NULL;
static pthread_once_t g_dead_fp_once = PTHREAD_ONCE_INIT;

static void *dead_fp_mig_loop(void *arg)
{
	(void)arg;
	struct {
		mach_msg_header_t hdr;
		uint8_t body[4096];
		mach_msg_trailer_t tr;
	} req;
	for (;;) {
		memset(&req, 0, sizeof(req));
		kern_return_t kr = mach_msg(&req.hdr, MACH_RCV_MSG | MACH_RCV_LARGE, 0,
		    (mach_msg_size_t)sizeof(req), g_dead_fp_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
		if (kr != KERN_SUCCESS) continue;
		hk_mig_reply_error_t rep;
		if (req.hdr.msgh_remote_port != MACH_PORT_NULL &&
		    hk_fp_build_mig_error_reply(&req.hdr, &rep, KERN_FAILURE)) {
			(void)mach_msg(&rep.Head, MACH_SEND_MSG, rep.Head.msgh_size,
			    0, MACH_PORT_NULL, 1000, MACH_PORT_NULL);
		}
	}
	return NULL;
}

static void init_dead_fp_port(void)
{
	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &g_dead_fp_port) != KERN_SUCCESS) return;
	mach_port_insert_right(mach_task_self(), g_dead_fp_port, g_dead_fp_port, MACH_MSG_TYPE_MAKE_SEND);
	pthread_t thr;
	if (pthread_create(&thr, NULL, dead_fp_mig_loop, NULL) == 0) pthread_detach(thr);
}

static kern_return_t hk_bootstrap_look_up(mach_port_t bp, const char *name, mach_port_t *sp)
{
	if (g_hk_is_fp_guard && hk_should_bypass_fp_service(name)) {
		pthread_once(&g_dead_fp_once, init_dead_fp_port);
		if (sp && g_dead_fp_port != MACH_PORT_NULL) { *sp = g_dead_fp_port; return KERN_SUCCESS; }
		return KERN_FAILURE;
	}
	return bootstrap_look_up(bp, name, sp);
}

static kern_return_t hk_bootstrap_look_up2(mach_port_t bp, const char *name, mach_port_t *sp, pid_t pid, uint64_t flags)
{
	if (g_hk_is_fp_guard && hk_should_bypass_fp_service(name)) {
		pthread_once(&g_dead_fp_once, init_dead_fp_port);
		if (sp && g_dead_fp_port != MACH_PORT_NULL) { *sp = g_dead_fp_port; return KERN_SUCCESS; }
		return KERN_FAILURE;
	}
	return bootstrap_look_up2(bp, name, sp, pid, flags);
}

DYLD_INTERPOSE(hk_bootstrap_look_up, bootstrap_look_up);
DYLD_INTERPOSE(hk_bootstrap_look_up2, bootstrap_look_up2);

void hk_install_fp_ipc_hooks(void) {}

static id (*orig_ams_fp_ctx)(id, SEL, NSError *__autoreleasing *);
static id hook_ams_fp_ctx(id self, SEL _cmd, NSError *__autoreleasing *err)
{
	(void)self; (void)_cmd;
	if (err) *err = [NSError errorWithDomain:@"AMSErrorDomain" code:-100 userInfo:nil];
	return nil;
}

static NSString *(*orig_ss_devtype)(id, SEL);
static NSString *hook_ss_devtype(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return nil;
}

static id (*orig_ams_xpc_init)(id, SEL, NSString *, NSUInteger);
static id hook_ams_xpc_init(id self, SEL _cmd, NSString *name, NSUInteger opts)
{
	if (name && hk_should_bypass_fp_service(name.UTF8String)) {
		return nil;
	}
	return orig_ams_xpc_init ? orig_ams_xpc_init(self, _cmd, name, opts) : nil;
}

static NSData *hk_sign_mescal_data(id data)
{
	if (![data isKindOfClass:[NSData class]]) return nil;
	NSData *d = (NSData *)data;
	if (d.length == 0) return nil;
	int st = 0;
	NSData *sig = hk_anisetted_post_bin("/mescal-sign", d.bytes, d.length, &st);
	return (st == 200 && sig.length > 0) ? sig : nil;
}

static id hk_sign_mescal_promise(id data)
{
	NSData *sig = hk_sign_mescal_data(data);
	Class promiseCls = sig ? objc_getClass("AMSPromise") : Nil;
	if (promiseCls == Nil) return nil;
	return ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls, sel_registerName("promiseWithResult:"), sig);
}

static NSData *(*orig_mescal_sign)(id, SEL, NSData *, id, NSError *__autoreleasing *);
static NSData *hook_mescal_sign(id self, SEL _cmd, NSData *data, id bag, NSError *__autoreleasing *err)
{
	NSData *sig = hk_sign_mescal_data(data);
	if (sig) {
		if (err) *err = nil;
		return sig;
	}
	return orig_mescal_sign ? orig_mescal_sign(self, _cmd, data, bag, err) : nil;
}

static id (*orig_mescal_session_async)(id, SEL, id, id);
static id hook_mescal_session_async(id self, SEL _cmd, id data, id bag)
{
	id p = hk_sign_mescal_promise(data);
	if (p != nil) return p;
	return orig_mescal_session_async ? orig_mescal_session_async(self, _cmd, data, bag) : nil;
}

static id (*orig_mescal_promise)(id, SEL, id, NSInteger, id);
static id hook_mescal_promise(id self, SEL _cmd, id data, NSInteger type, id bag)
{
	id p = hk_sign_mescal_promise(data);
	if (p != nil) return p;
	return orig_mescal_promise ? orig_mescal_promise(self, _cmd, data, type, bag) : nil;
}

static id (*orig_mescal_sync)(id, SEL, id, NSInteger, id, NSError *__autoreleasing *);
static id hook_mescal_sync(id self, SEL _cmd, id data, NSInteger type, id bag, NSError *__autoreleasing *err)
{
	NSData *sig = hk_sign_mescal_data(data);
	if (sig) {
		if (err) *err = nil;
		return sig;
	}
	return orig_mescal_sync ? orig_mescal_sync(self, _cmd, data, type, bag, err) : nil;
}

static id (*orig_fp_sign_data)(id, SEL, id, NSError *__autoreleasing *);
static id hook_fp_sign_data(id self, SEL _cmd, id data, NSError *__autoreleasing *err)
{
	NSData *sig = hk_sign_mescal_data(data);
	if (sig) {
		if (err) *err = nil;
		return sig;
	}
	if (orig_fp_sign_data) return orig_fp_sign_data(self, _cmd, data, err);
	if (err) *err = [NSError errorWithDomain:@"AMSErrorDomain" code:-100 userInfo:nil];
	return nil;
}

static id (*orig_ams_ani_hdrs)(id, SEL, id, id, long);
static id hook_ams_ani_hdrs(id self, SEL _cmd, id req, id acct, long type)
{
	id base = orig_ams_ani_hdrs ? orig_ams_ani_hdrs(self, _cmd, req, acct, type) : nil;
	NSMutableDictionary *out = [base isKindOfClass:[NSDictionary class]] ? [base mutableCopy] : [NSMutableDictionary dictionary];
	NSDictionary *j = hk_anisetted_get_json("/store");
	if (j) {
		for (NSString *k in @[@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-RINFO"]) {
			NSString *v = j[k];
			if ([v isKindOfClass:[NSString class]] && v.length > 0) out[k] = v;
		}
	}
	return out;
}

static id (*orig_kb_sync)(id, SEL, id, unsigned int, NSError *__autoreleasing *);
static id hook_kb_sync(id self, SEL _cmd, id aid, unsigned int tx, NSError *__autoreleasing *err)
{
	if (aid) {
		char path[128];
		snprintf(path, sizeof(path), "/kbsync?dsid=%llu", [aid unsignedLongLongValue]);
		NSDictionary *j = hk_anisetted_get_json(path);
		NSString *b64 = [j isKindOfClass:[NSDictionary class]] ? j[@"kbsync"] : nil;
		if ([b64 isKindOfClass:[NSString class]] && b64.length > 0) {
			NSData *kb = [[NSData alloc] initWithBase64EncodedString:b64 options:0];
			if (kb.length > 0) { if (err) *err = nil; return kb; }
		}
	}
	return orig_kb_sync ? orig_kb_sync(self, _cmd, aid, tx, err) : nil;
}

static void (*orig_pat_fetch)(id, SEL, dispatch_queue_t, id);
static void hook_pat_fetch(id self, SEL _cmd, dispatch_queue_t q, id handler)
{
	(void)self; (void)_cmd;
	if (!handler) return;
	void (^comp)(NSData *, NSError *) = handler;
	NSError *err = [NSError errorWithDomain:@"NSPErrorDomain" code:1 userInfo:@{
		NSLocalizedDescriptionKey: @"Private Access Tokens are not available on this device"
	}];
	dispatch_queue_t target = q != nil ? q : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
	dispatch_async(target, ^{
		comp(nil, err);
	});
}

/*
 * Storefront, Local iTunes Account & Bag Deadlock Prevention (AppStore / appstored / amsaccountsd):
 * On a clean boot without an initialized local iTunes account row, AMS bag fetch waits for account
 * storefront resolution while account storefront resolution waits on the bag (NSConditionLock cycle).
 * Provide a default storefront and synthesized in-memory local iTunes account when none exists yet.
 */
static id s_hk_local_acct = nil;
static pthread_mutex_t s_hk_acct_mu = PTHREAD_MUTEX_INITIALIZER;

static NSString *hk_storefront_str(void)
{
	const char *env = getenv("HACKIOS_STOREFRONT");
	if (env && env[0] != '\0') return [NSString stringWithUTF8String:env];
	return @"143441-1,29";
}

@interface NSObject (HKStoreCompat)
- (instancetype)initWithAccountType:(id)type;
@end

static id hk_account_continue_block(id self, SEL _cmd, id block)
{
	(void)_cmd;
	if (block) {
		void (^blk)(id, NSError *) = block;
		blk(self, nil);
	}
	Class p = objc_getClass("AMSPromise");
	return p != Nil ? ((id (*)(id, SEL, id))objc_msgSend)((id)p, sel_registerName("promiseWithResult:"), nil) : nil;
}

static void hk_teach_account_promise(Class acctCls)
{
	static bool taught = false;
	if (taught || acctCls == Nil) return;
	taught = true;
	SEL s1 = sel_registerName("continueWithBlock:");
	SEL s2 = sel_registerName("thenWithBlock:");
	if (class_getInstanceMethod(acctCls, s1) == NULL) {
		class_addMethod(acctCls, s1, (IMP)hk_account_continue_block, "@@:@?");
	}
	if (class_getInstanceMethod(acctCls, s2) == NULL) {
		class_addMethod(acctCls, s2, (IMP)hk_account_continue_block, "@@:@?");
	}
}

static id hk_make_local_itunes_account(id store)
{
	pthread_mutex_lock(&s_hk_acct_mu);
	if (s_hk_local_acct == nil) {
		Class acctCls = objc_getClass("ACAccount");
		if (acctCls != Nil) {
			id type = store ? ((id (*)(id, SEL, id))objc_msgSend)(store,
			    sel_registerName("accountTypeWithAccountTypeIdentifier:"), @"com.apple.account.iTunesStore") : nil;
			if (type == nil) {
				Class typeCls = objc_getClass("ACAccountType");
				if (typeCls != Nil) {
					type = [[typeCls alloc] init];
					if (type != nil) {
						((void (*)(id, SEL, id, id))objc_msgSend)(type, sel_registerName("setValue:forKey:"),
						    @"com.apple.account.iTunesStore", @"identifier");
						((void (*)(id, SEL, id, id))objc_msgSend)(type, sel_registerName("setValue:forKey:"),
						    @"iTunes Store", @"accountTypeDescription");
					}
				}
			}
			if (type != nil) {
				id acct = [[acctCls alloc] initWithAccountType:type];
				if (acct != nil) {
					s_hk_local_acct = acct;
					hk_teach_account_promise(acctCls);
					hk_log("authstore[%s]: synthesized local iTunes account (%p)\n",
					    g_hk_proc, (__bridge void *)acct);
				}
			}
		}
	}
	id out = s_hk_local_acct;
	pthread_mutex_unlock(&s_hk_acct_mu);
	return out;
}

static id (*orig_ams_storefront)(id, SEL);
static id hook_ams_storefront(id self, SEL _cmd)
{
	id was = orig_ams_storefront ? orig_ams_storefront(self, _cmd) : nil;
	return was != nil ? was : hk_storefront_str();
}

static id (*orig_ams_storefront_media)(id, SEL, id);
static id hook_ams_storefront_media(id self, SEL _cmd, id mediaType)
{
	id was = orig_ams_storefront_media ? orig_ams_storefront_media(self, _cmd, mediaType) : nil;
	return was != nil ? was : hk_storefront_str();
}

static id (*orig_ams_copy_storefront)(id, SEL, id);
static id hook_ams_copy_storefront(id self, SEL _cmd, id acct)
{
	id was = orig_ams_copy_storefront ? orig_ams_copy_storefront(self, _cmd, acct) : nil;
	return was != nil ? was : hk_storefront_str();
}

static id (*orig_cached_storefront)(id, SEL);
static id hook_cached_storefront(id self, SEL _cmd)
{
	id was = orig_cached_storefront ? orig_cached_storefront(self, _cmd) : nil;
	return was != nil ? was : hk_storefront_str();
}

static id (*orig_bag_storefront_fixed)(id, SEL, id);
static id hook_bag_storefront_fixed(id self, SEL _cmd, id mediaType)
{
	id was = orig_bag_storefront_fixed ? orig_bag_storefront_fixed(self, _cmd, mediaType) : nil;
	return was != nil ? was : hk_storefront_str();
}

static id (*orig_bag_storefront_active)(id, SEL, id);
static id hook_bag_storefront_active(id self, SEL _cmd, id mediaType)
{
	id was = orig_bag_storefront_active ? orig_bag_storefront_active(self, _cmd, mediaType) : nil;
	return was != nil ? was : hk_storefront_str();
}

static BOOL (*orig_is_local_account)(id, SEL);
static BOOL hook_is_local_account(id self, SEL _cmd)
{
	if (self != nil && self == s_hk_local_acct) return YES;
	return orig_is_local_account ? orig_is_local_account(self, _cmd) : NO;
}

static id (*orig_local_itunes_acct)(id, SEL);
static __thread int s_hk_acct_depth = 0;

static id hk_resolve_local_itunes(id self)
{
	/* Break AppleMediaServices recursion when orig ams_localiTunesAccount calls _ams_localiTunesAccountForAccountMediaType: (hacki-oss-distributions). */
	if (s_hk_acct_depth > 0) {
		return hk_make_local_itunes_account(self);
	}
	s_hk_acct_depth++;
	id acct = orig_local_itunes_acct ? orig_local_itunes_acct(self, sel_registerName("ams_localiTunesAccount")) : nil;
	s_hk_acct_depth--;
	return acct != nil ? acct : hk_make_local_itunes_account(self);
}

static id hook_local_itunes_acct(id self, SEL _cmd)
{
	(void)_cmd;
	return hk_resolve_local_itunes(self);
}

static id (*orig_active_itunes_acct)(id, SEL);
static id hook_active_itunes_acct(id self, SEL _cmd)
{
	id acct = orig_active_itunes_acct ? orig_active_itunes_acct(self, _cmd) : nil;
	if (acct != nil) return acct;
	return hk_resolve_local_itunes(self);
}

static id hook_active_itunes_acct_media(id self, SEL _cmd, id mediaType)
{
	(void)_cmd; (void)mediaType;
	id acct = hook_active_itunes_acct(self, sel_registerName("ams_activeiTunesAccount"));
	Class p = objc_getClass("AMSPromise");
	if (p != Nil) return ((id (*)(id, SEL, id))objc_msgSend)((id)p, sel_registerName("promiseWithResult:"), acct);
	return acct;
}

static id hook_local_acct_after_update(id self, SEL _cmd, id storefront)
{
	(void)_cmd; (void)storefront;
	return hk_resolve_local_itunes(self);
}

static id hook_local_acct_for_media(id self, SEL _cmd, id mediaType, BOOL updateStorefront)
{
	(void)_cmd; (void)mediaType; (void)updateStorefront;
	id acct = hk_resolve_local_itunes(self);
	Class p = objc_getClass("AMSPromise");
	if (p != Nil) return ((id (*)(id, SEL, id))objc_msgSend)((id)p, sel_registerName("promiseWithResult:"), acct);
	return acct;
}

static long long hook_restricted_region_zero(id self, SEL _cmd, id bag)
{
	(void)self; (void)_cmd; (void)bag;
	return 0;
}

void hk_install_store_fairplay_hooks(void)
{
	if (!g_hk_is_store) return;

	if (g_hk_is_fp_guard) {
		hk_hook_own_method("AMSFairPlayContext", "fairplayContextIDWithError:", false, (IMP)hook_ams_fp_ctx, (IMP *)&orig_ams_fp_ctx);
		hk_hook_own_method("AMSKeybag", "fairplayContextWithError:", false, (IMP)hook_ams_fp_ctx, (IMP *)&orig_ams_fp_ctx);
		hk_hook_own_method("AMSKeybag", "fairplayContextWithErrorForSwift:", false, (IMP)hook_ams_fp_ctx, (IMP *)&orig_ams_fp_ctx);
		hk_hook_own_method("SSDevice", "_fairPlayDeviceTypeString", false, (IMP)hook_ss_devtype, (IMP *)&orig_ss_devtype);
		hk_hook_own_method("NSXPCConnection", "initWithMachServiceName:options:", false, (IMP)hook_ams_xpc_init, (IMP *)&orig_ams_xpc_init);
	}
	hk_hook_own_method("AMSMescalSession", "signData:bag:error:", false, (IMP)hook_mescal_sign, (IMP *)&orig_mescal_sign);
	hk_hook_own_method("AMSMescalSession", "signData:bag:", false, (IMP)hook_mescal_session_async, (IMP *)&orig_mescal_session_async);
	hk_hook_own_method("AMSMescal", "signaturePromiseFromData:type:bag:", true, (IMP)hook_mescal_promise, (IMP *)&orig_mescal_promise);
	hk_hook_own_method("AMSMescal", "signatureFromData:type:bag:error:", true, (IMP)hook_mescal_sync, (IMP *)&orig_mescal_sync);
	hk_hook_own_method("AMSMescalFairPlay", "signData:error:", false, (IMP)hook_fp_sign_data, (IMP *)&orig_fp_sign_data);
	hk_hook_own_method("AMSAnisette", "_headersForRequest:account:type:", true, (IMP)hook_ams_ani_hdrs, (IMP *)&orig_ams_ani_hdrs);
	hk_hook_own_method("AMSKeybag", "keybagSyncDataWithAccountID:transactionType:error:", false, (IMP)hook_kb_sync, (IMP *)&orig_kb_sync);
	hk_hook_own_method("NSPPrivateAccessTokenFetcher", "fetchTokenWithQueue:completionHandler:", false, (IMP)hook_pat_fetch, (IMP *)&orig_pat_fetch);

	/* Storefront & local account hooks for Store daemons and apps */
	hk_hook_own_method("ACAccount", "ams_storefront", false, (IMP)hook_ams_storefront, (IMP *)&orig_ams_storefront);
	hk_hook_own_method("ACAccount", "ams_storefrontForMediaType:", false, (IMP)hook_ams_storefront_media, (IMP *)&orig_ams_storefront_media);
	hk_hook_own_method("ACAccount", "ams_copyStorefrontFromAccount:", false, (IMP)hook_ams_copy_storefront, (IMP *)&orig_ams_copy_storefront);
	hk_hook_own_method("ACAccount", "ams_isLocalAccount", false, (IMP)hook_is_local_account, (IMP *)&orig_is_local_account);
	hk_hook_own_method("ACAccountStore", "ams_localiTunesAccount", false, (IMP)hook_local_itunes_acct, (IMP *)&orig_local_itunes_acct);
	hk_hook_own_method("ACAccountStore", "ams_activeiTunesAccount", false, (IMP)hook_active_itunes_acct, (IMP *)&orig_active_itunes_acct);
	hk_hook_own_method("ACAccountStore", "ams_activeiTunesAccountForMediaType:", false, (IMP)hook_active_itunes_acct_media, NULL);
	hk_hook_own_method("ACAccountStore", "_ams_localiTunesAccountAfterUpdatingStorefront:", false, (IMP)hook_local_acct_after_update, NULL);
	hk_hook_own_method("ACAccountStore", "_ams_localiTunesAccountForAccountMediaType:updateStorefront:", false, (IMP)hook_local_acct_for_media, NULL);
	hk_hook_own_method("AMSBagNetworkDataSource", "cachedStorefront", false, (IMP)hook_cached_storefront, (IMP *)&orig_cached_storefront);
	hk_hook_own_method("AMSBagFixedAccountProvider", "bagStorefrontForAccountMediaType:", false, (IMP)hook_bag_storefront_fixed, (IMP *)&orig_bag_storefront_fixed);
	hk_hook_own_method("AMSBagActiveAccountProvider", "bagStorefrontForAccountMediaType:", false, (IMP)hook_bag_storefront_active, (IMP *)&orig_bag_storefront_active);
	hk_hook_own_method("AMSSyncRestrictedRegionTask", "storefrontContainsRestrictedRegionsValueFromBag:", true, (IMP)hook_restricted_region_zero, NULL);
	hk_hook_own_method("AMSSyncRestrictedRegionTask", "durationOfSyncRestrictedRegionValueFromBag:", true, (IMP)hook_restricted_region_zero, NULL);

	static bool s_logged = false;
	if (!s_logged && (g_hk_is_appstored || hk_str_eq(g_hk_proc, "AppStore") || hk_str_eq(g_hk_proc, "amsaccountsd"))) {
		s_logged = true;
		int cfd = open("/dev/console", O_WRONLY | O_CLOEXEC);
		if (cfd >= 0) {
			char msg[160];
			int n = snprintf(msg, sizeof(msg), "authstore[%s]: store/front/mescal hooks active\n", g_hk_proc);
			if (n > 0) (void)write(cfd, msg, (size_t)n);
			close(cfd);
		}
	}
}
