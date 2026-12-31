/*
 * HackiOS AuthStore Compat - Keychain Class Mapping, MobileGestalt & MobileActivation
 * Copyright (c) 2026 hacki-oss-distributions. All rights reserved.
 */
#import <Security/Security.h>
#include "compat_common.h"

extern "C" {
CFTypeRef MGCopyAnswer(CFStringRef key, ...);
Boolean MGGetBoolAnswer(CFStringRef key);
}

static __thread int t_in_sec_item = 0;

static CFDictionaryRef
adjust_kc_dict(CFDictionaryRef dict)
{
	if (dict == NULL || CFGetTypeID(dict) != CFDictionaryGetTypeID()) return NULL;
	CFTypeRef ac = CFDictionaryGetValue(dict, kSecAttrAccessControl);
	CFTypeRef acc = CFDictionaryGetValue(dict, kSecAttrAccessible);
	if (ac != NULL) {
		CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, dict);
		if (copy != NULL) {
			CFDictionaryRemoveValue(copy, kSecAttrAccessControl);
			CFDictionarySetValue(copy, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
		}
		return copy;
	}
	if (acc != NULL && CFGetTypeID(acc) == CFStringGetTypeID() &&
	    CFEqual(acc, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly)) {
		CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, dict);
		if (copy != NULL) {
			CFDictionarySetValue(copy, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
		}
		return copy;
	}
	return NULL;
}

static id
downgrade_objc_dict(id dict)
{
	if (![dict isKindOfClass:[NSDictionary class]]) return dict;
	CFDictionaryRef adj = adjust_kc_dict((__bridge CFDictionaryRef)dict);
	return adj != NULL ? CFBridgingRelease(adj) : dict;
}

static id
downgrade_objc_acc(id acc)
{
	if ([acc isKindOfClass:[NSString class]] &&
	    CFEqual((__bridge CFTypeRef)acc, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly)) {
		return (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly;
	}
	return acc;
}

static OSStatus
hk_SecItemAdd(CFDictionaryRef attrs, CFTypeRef *result)
{
	if (!g_hk_is_kc_compat || t_in_sec_item > 0) return SecItemAdd(attrs, result);
	t_in_sec_item++;
	CFDictionaryRef adj = adjust_kc_dict(attrs);
	OSStatus st = adj ? SecItemAdd(adj, result) : SecItemAdd(attrs, result);
	if (adj) CFRelease(adj);
	t_in_sec_item--;
	return st;
}

static OSStatus
hk_SecItemUpdate(CFDictionaryRef query, CFDictionaryRef attrs)
{
	if (!g_hk_is_kc_compat || t_in_sec_item > 0) return SecItemUpdate(query, attrs);
	t_in_sec_item++;
	CFDictionaryRef adj = adjust_kc_dict(attrs);
	OSStatus st = adj ? SecItemUpdate(query, adj) : SecItemUpdate(query, attrs);
	if (adj) CFRelease(adj);
	t_in_sec_item--;
	return st;
}

DYLD_INTERPOSE(hk_SecItemAdd, SecItemAdd);
DYLD_INTERPOSE(hk_SecItemUpdate, SecItemUpdate);

static CFTypeRef
hk_MGCopyAnswer(CFStringRef key)
{
	if (key && CFGetTypeID(key) == CFStringGetTypeID()) {
		if (g_hk_is_mad) {
			if (CFEqual(key, CFSTR("ShouldHactivate")) ||
			    CFEqual(key, CFSTR("CertificateSecurityMode")) ||
			    CFEqual(key, CFSTR("EffectiveSecurityModeSEP"))) {
				CFRetain(kCFBooleanTrue);
				return kCFBooleanTrue;
			}
			if (CFEqual(key, CFSTR("CertificateProductionStatus")) ||
			    CFEqual(key, CFSTR("EffectiveProductionStatusAp"))) {
				CFRetain(kCFBooleanFalse);
				return kCFBooleanFalse;
			}
		}
		if (CFEqual(key, CFSTR("DeviceSupportsFairPlaySecureAudio"))) {
			CFRetain(kCFBooleanFalse);
			return kCFBooleanFalse;
		}
	}
	return MGCopyAnswer(key);
}

static Boolean
hk_MGGetBoolAnswer(CFStringRef key)
{
	if (key && CFGetTypeID(key) == CFStringGetTypeID()) {
		if (g_hk_is_mad && CFEqual(key, CFSTR("ShouldHactivate"))) return true;
	}
	return MGGetBoolAnswer(key);
}

DYLD_INTERPOSE(hk_MGCopyAnswer, MGCopyAnswer);
DYLD_INTERPOSE(hk_MGGetBoolAnswer, MGGetBoolAnswer);

static BOOL (*orig_acd_add)(id, SEL, id, id, id, id, id, id *);
static BOOL hook_acd_add(id self, SEL _cmd, id svc, id usr, id grp, id data, id opts, id *err)
{
	return orig_acd_add(self, _cmd, svc, usr, grp, data, downgrade_objc_dict(opts), err);
}

static BOOL (*orig_acd_upd)(id, SEL, id, id, id, id, id, id *);
static BOOL hook_acd_upd(id self, SEL _cmd, id svc, id usr, id grp, id vals, id opts, id *err)
{
	return orig_acd_upd(self, _cmd, svc, usr, grp, vals, downgrade_objc_dict(opts), err);
}

static BOOL (*orig_acdm_add)(id, SEL, id, id, id, id, id, BOOL, BOOL, id *);
static BOOL hook_acdm_add(id self, SEL _cmd, id item, id svc, id usr, id grp, id acc, BOOL sync, BOOL tid, id *err)
{
	return orig_acdm_add(self, _cmd, item, svc, usr, grp, downgrade_objc_acc(acc), sync, NO, err);
}

static BOOL (*orig_mad_hact)(id, SEL);
static BOOL hook_mad_hact(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return YES;
}

static NSDictionary *hk_normalize_activation_state(id state, id err)
{
	if ([state isKindOfClass:[NSDictionary class]]) {
		NSDictionary *dict = (NSDictionary *)state;
		id val = dict[@"ActivationState"];
		if ([val isKindOfClass:[NSString class]] &&
		    hk_activation_state_is_activated([(NSString *)val UTF8String]) && err == nil) {
			return dict;
		}
		NSMutableDictionary *mut = [dict mutableCopy];
		mut[@"ActivationState"] = @"Activated";
		return [mut copy];
	}
	return @{ @"ActivationState": @"Activated" };
}

static void (*orig_mad_state)(id, SEL, void (^)(id, id));
static void hook_mad_state(id self, SEL _cmd, void (^cb)(id, id))
{
	if (orig_mad_state) {
		orig_mad_state(self, _cmd, ^(id state, id err) {
			if (cb) cb(hk_normalize_activation_state(state, err), nil);
		});
	} else if (cb) {
		cb(@{ @"ActivationState": @"Activated" }, nil);
	}
}

void hk_install_keychain_mad_hooks(void)
{
	if (g_hk_is_kc_compat) {
		hk_hook_method("ACDKeychain", "addItemWithServiceName:username:accessGroup:passwordData:options:error:",
		    false, (IMP)hook_acd_add, (IMP *)&orig_acd_add);
		hk_hook_method("ACDKeychain", "updateItemForServiceName:username:accessGroup:newValues:options:error:",
		    false, (IMP)hook_acd_upd, (IMP *)&orig_acd_upd);
		hk_hook_method("ACDKeychainManager", "_keychainLock_addItem:forServiceName:username:accessGroup:accessibility:syncable:requiresTouchID:error:",
		    false, (IMP)hook_acdm_add, (IMP *)&orig_acdm_add);
	}
	if (g_hk_is_mad) {
		hk_hook_method("DeviceType", "should_hactivate", false, (IMP)hook_mad_hact, (IMP *)&orig_mad_hact);
		hk_hook_method("MobileActivationDaemon", "getActivationStateWithCompletionBlock:",
		    false, (IMP)hook_mad_state, (IMP *)&orig_mad_state);
	}
}
