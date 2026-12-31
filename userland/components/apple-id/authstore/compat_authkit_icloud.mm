/*
 * HackiOS AuthStore Compat - AuthKit Anisette Relay, iCloud (cdpd/cloudd) & APNs (apsd)
 * Copyright (c) 2026 hacki-oss-distributions. All rights reserved.
 */
#include "compat_common.h"

static id build_ak_anisette_data(NSDictionary *hdrs)
{
	Class cls = objc_getClass("AKAnisetteData");
	if (cls == Nil || ![hdrs isKindOfClass:[NSDictionary class]]) return nil;
	NSString *otp = hdrs[@"X-Apple-I-MD"];
	NSString *mid = hdrs[@"X-Apple-I-MD-M"];
	if (![otp isKindOfClass:[NSString class]] || ![mid isKindOfClass:[NSString class]]) return nil;

	id data = [[cls alloc] init];
	if (data == nil) return nil;
	SEL setMid = sel_registerName("setMachineID:");
	SEL setOtp = sel_registerName("setOneTimePassword:");
	SEL setRinfo = sel_registerName("setRoutingInfo:");
	if ([data respondsToSelector:setMid]) ((void (*)(id, SEL, id))objc_msgSend)(data, setMid, mid);
	if ([data respondsToSelector:setOtp]) ((void (*)(id, SEL, id))objc_msgSend)(data, setOtp, otp);
	NSString *rstr = hdrs[@"X-Apple-I-MD-RINFO"];
	unsigned long long ri = ([rstr isKindOfClass:[NSString class]] && rstr.length > 0) ?
	    strtoull(rstr.UTF8String, NULL, 10) : 17106176ULL;
	if (ri == 0ULL) ri = 17106176ULL;
	if ([data respondsToSelector:setRinfo]) ((void (*)(id, SEL, unsigned long long))objc_msgSend)(data, setRinfo, ri);
	return data;
}

static id fetch_anisette_data(bool reprov)
{
	NSDictionary *hdrs = hk_anisetted_get_json(reprov ? "/reprovision" : "/v1/headers");
	return build_ak_anisette_data(hdrs);
}

static void (*orig_nat_fetch)(id, SEL, BOOL, void (^)(id, NSError *));
static void hook_nat_fetch(id self, SEL _cmd, BOOL prov, void (^comp)(id, NSError *))
{
	id data = fetch_anisette_data(false);
	if (data != nil) {
		if (comp) comp(data, nil);
		return;
	}
	if (orig_nat_fetch) orig_nat_fetch(self, _cmd, prov, comp);
	else if (comp) comp(nil, [NSError errorWithDomain:@"AKAnisetteError" code:-8004 userInfo:nil]);
}

static void (*orig_nat_prov)(id, SEL, void (^)(BOOL, NSError *));
static void hook_nat_prov(id self, SEL _cmd, void (^comp)(BOOL, NSError *))
{
	id data = fetch_anisette_data(true);
	if (data != nil) { if (comp) comp(YES, nil); return; }
	if (orig_nat_prov) orig_nat_prov(self, _cmd, comp);
	else if (comp) comp(NO, nil);
}

static void (*orig_svc_fetch)(id, SEL, id, BOOL, void (^)(id, NSError *));
static void hook_svc_fetch(id self, SEL _cmd, id ctx, BOOL prov, void (^comp)(id, NSError *))
{
	id data = fetch_anisette_data(false);
	if (data != nil) { if (comp) comp(data, nil); return; }
	if (orig_svc_fetch) orig_svc_fetch(self, _cmd, ctx, prov, comp);
	else if (comp) comp(nil, [NSError errorWithDomain:@"AKAnisetteError" code:-8004 userInfo:nil]);
}

static void (*orig_apc_fetch_comp)(id, SEL, BOOL, void (^)(id, NSError *));
static void hook_apc_fetch_comp(id self, SEL _cmd, BOOL prov, void (^comp)(id, NSError *))
{
	id data = fetch_anisette_data(false);
	if (data != nil) { if (comp) comp(data, nil); return; }
	if (orig_apc_fetch_comp) orig_apc_fetch_comp(self, _cmd, prov, comp);
	else if (comp) comp(nil, [NSError errorWithDomain:@"AKAnisetteError" code:-8004 userInfo:nil]);
}

static id (*orig_apc_fetch_err)(id, SEL, BOOL, NSError *__autoreleasing *);
static id hook_apc_fetch_err(id self, SEL _cmd, BOOL prov, NSError *__autoreleasing *err)
{
	id data = fetch_anisette_data(false);
	if (data != nil) { if (err) *err = nil; return data; }
	return orig_apc_fetch_err ? orig_apc_fetch_err(self, _cmd, prov, err) : nil;
}

static void (*orig_ak_add_ani_hdrs)(id, SEL);
static void hook_ak_add_ani_hdrs(id self, SEL _cmd)
{
	if (orig_ak_add_ani_hdrs) orig_ak_add_ani_hdrs(self, _cmd);
	if ([self isKindOfClass:[NSMutableURLRequest class]]) {
		NSDictionary *hdrs = hk_anisetted_get_json("/v1/headers");
		if (hdrs) {
			NSMutableURLRequest *req = (NSMutableURLRequest *)self;
			for (NSString *k in @[@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-LU",
			                      @"X-Apple-I-MD-RINFO", @"X-Apple-I-Client-Time"]) {
				NSString *v = hdrs[k];
				if ([v isKindOfClass:[NSString class]] && v.length > 0) [req setValue:v forHTTPHeaderField:k];
			}
		}
	}
}

static BOOL (*orig_ak_vm_exempt)(id, SEL);
static BOOL hook_ak_vm_exempt(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return YES;
}

static BOOL (*orig_ak_strong_id)(id, SEL);
static BOOL hook_ak_strong_id(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return NO;
}

/* cdpd non-SEP guards */
static void (*orig_cdpd_handle)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void hook_cdpd_handle(id self, SEL _cmd, id ctx, id ui, void (^comp)(BOOL, NSError *))
{
	(void)self; (void)_cmd; (void)ctx; (void)ui;
	if (comp) comp(YES, nil);
}

static BOOL (*orig_cdpd_allow)(id, SEL);
static BOOL hook_cdpd_allow(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return NO;
}

/* cloudd Dual-Persona Normalization & C2 HTTP/3 Opt-Out */
static id normalize_persona_str(id pstr)
{
	if ([pstr isKindOfClass:[NSString class]] &&
	    hk_persona_needs_normalization([(NSString *)pstr UTF8String])) {
		return @HACKIOS_REAL_PERSONAL_PERSONA;
	}
	return pstr;
}

static id (*orig_ckp_with_id)(id, SEL, id, NSError *__autoreleasing *);
static id hook_ckp_with_id(id self, SEL _cmd, id pid, NSError *__autoreleasing *err)
{
	return orig_ckp_with_id ? orig_ckp_with_id(self, _cmd, normalize_persona_str(pid), err) : nil;
}

static id (*orig_um_attr)(id, SEL, id);
static id hook_um_attr(id self, SEL _cmd, id pid)
{
	return orig_um_attr ? orig_um_attr(self, _cmd, normalize_persona_str(pid)) : nil;
}

static id (*orig_ckd_acct_primary)(id, SEL, id);
static id hook_ckd_acct_primary(id self, SEL _cmd, id pid)
{
	return orig_ckd_acct_primary ? orig_ckd_acct_primary(self, _cmd, normalize_persona_str(pid)) : nil;
}

static id (*orig_c2_sess_cfg)(id, SEL, id);
static id hook_c2_sess_cfg(id self, SEL _cmd, id name)
{
	id cfg = orig_c2_sess_cfg ? orig_c2_sess_cfg(self, _cmd, name) : nil;
	if (cfg != nil) {
		SEL s = sel_registerName("set_allowsHTTP3:");
		if ([cfg respondsToSelector:s]) ((void (*)(id, SEL, BOOL))objc_msgSend)(cfg, s, NO);
	}
	return cfg;
}

static id (*orig_c2_dec_req)(id, SEL, id);
static id hook_c2_dec_req(id self, SEL _cmd, id req)
{
	id out = orig_c2_dec_req ? orig_c2_dec_req(self, _cmd, req) : req;
	if ([out isKindOfClass:[NSURLRequest class]]) {
		NSString *h = ((NSURLRequest *)out).URL.host;
		if (h && hk_url_host_needs_c2_no_h3(h.UTF8String)) {
			SEL s = sel_registerName("setAssumesHTTP3Capable:");
			if ([out respondsToSelector:s]) ((void (*)(id, SEL, BOOL))objc_msgSend)(out, s, NO);
		}
	}
	return out;
}

/* apsd standalone client identity guards */
static BOOL (*orig_aps_false)(id, SEL);
static BOOL hook_aps_false(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return NO;
}

void hk_install_authkit_icloud_hooks(void)
{
	if (!g_hk_is_auth && !g_hk_is_store) return;

	if (objc_getClass("AKNativeAnisetteService") != Nil) {
		hk_hook_method("AKNativeAnisetteService", "fetchAnisetteDataAndProvisionIfNecessary:withCompletion:",
		    false, (IMP)hook_nat_fetch, (IMP *)&orig_nat_fetch);
		hk_hook_method("AKNativeAnisetteService", "provisionAnisetteWithCompletion:",
		    false, (IMP)hook_nat_prov, (IMP *)&orig_nat_prov);
		if (hk_proc_wants_baa_exempt(g_hk_proc)) {
			hk_hook_method("AKNativeAnisetteService", "_isProcessExemptedFromVMBAA",
			    false, (IMP)hook_ak_vm_exempt, (IMP *)&orig_ak_vm_exempt);
		}
	}
	if (objc_getClass("AKAnisetteProvisioningService") != Nil) {
		hk_hook_method("AKAnisetteProvisioningService", "fetchAnisetteDataForContext:provisionIfNecessary:withCompletion:",
		    false, (IMP)hook_svc_fetch, (IMP *)&orig_svc_fetch);
	}
	if (objc_getClass("AKAnisetteProvisioningController") != Nil) {
		hk_hook_method("AKAnisetteProvisioningController", "fetchAnisetteDataAndProvisionIfNecessary:withCompletion:",
		    false, (IMP)hook_apc_fetch_comp, (IMP *)&orig_apc_fetch_comp);
		hk_hook_method("AKAnisetteProvisioningController", "fetchAnisetteDataAndProvisionIfNecessary:error:",
		    false, (IMP)hook_apc_fetch_err, (IMP *)&orig_apc_fetch_err);
	}
	if (objc_getClass("NSMutableURLRequest") != Nil) {
		hk_hook_method("NSMutableURLRequest", "ak_addAnisetteHeaders",
		    false, (IMP)hook_ak_add_ani_hdrs, (IMP *)&orig_ak_add_ani_hdrs);
	}
	if (objc_getClass("AKDevice") != Nil) {
		hk_hook_method("AKDevice", "isStrongDeviceIdentitySupported",
		    false, (IMP)hook_ak_strong_id, (IMP *)&orig_ak_strong_id);
	}

	if (g_hk_is_cdpd) {
		hk_hook_method("CDPDClientHandler", "handleCloudDataProtectionStateWithContext:uiProvider:completion:",
		    false, (IMP)hook_cdpd_handle, (IMP *)&orig_cdpd_handle);
		hk_hook_method("CDPDClientHandler", "repairCloudDataProtectionStateWithContext:uiProvider:completion:",
		    false, (IMP)hook_cdpd_handle, (IMP *)&orig_cdpd_handle);
		hk_hook_method("CDPDStateMachine", "shouldAllowCDPEnrollment",
		    false, (IMP)hook_cdpd_allow, (IMP *)&orig_cdpd_allow);
	}

	if (g_hk_is_cloudd) {
		hk_hook_method("CKPersona", "personaWithIdentifier:error:", true, (IMP)hook_ckp_with_id, (IMP *)&orig_ckp_with_id);
		hk_hook_method("UMUserPersonaAttributes", "personaAttributesForPersonaUniqueString:",
		    true, (IMP)hook_um_attr, (IMP *)&orig_um_attr);
		hk_hook_method("CKDAccountStore", "primaryAccountWithPersonaIdentifier:",
		    false, (IMP)hook_ckd_acct_primary, (IMP *)&orig_ckd_acct_primary);
		hk_hook_method("C2RequestOptions", "sessionConfigurationWithName:",
		    false, (IMP)hook_c2_sess_cfg, (IMP *)&orig_c2_sess_cfg);
		hk_hook_method("C2RequestOptions", "copyAndDecorateRequest:",
		    false, (IMP)hook_c2_dec_req, (IMP *)&orig_c2_dec_req);
	}

	if (g_hk_is_apsd) {
		hk_hook_method("APSIdentityUtilities", "baaPushIdentityEnabled", false, (IMP)hook_aps_false, (IMP *)&orig_aps_false);
		hk_hook_method("APSIdentityUtilities", "deviceIdentitySupported", false, (IMP)hook_aps_false, (IMP *)&orig_aps_false);
	}
}
