/*
 * HackiOS AuthStore Compat Policy Helpers
 * Copyright (c) 2026 hacki-oss-distributions. All rights reserved.
 *
 * Pure-C process classification, Keychain accessibility normalization,
 * CloudKit persona/HTTP3 policy, APNs standalone identity policy, and
 * Installd / App Store compatibility decisions.
 */
#ifndef HACKIOS_AUTHSTORE_POLICY_H
#define HACKIOS_AUTHSTORE_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>

#ifndef HK_UNUSED
#define HK_UNUSED __attribute__((unused))
#endif

#define HACKIOS_AUTH_BASE_DIR           "/private/var/db/hackios-auth"
#define HACKIOS_AUTH_ADI_DIR            "/private/var/db/hackios-auth/adi"
#define HACKIOS_AUTH_FP_CRED_DIR        "/private/var/db/hackios-auth/fp"
#define HACKIOS_FP_ARMED_MARKER         "/private/var/containers/Bundle/Application/.fpdec_armed"
#define HACKIOS_APPS_CONTAINER_ROOT     "/private/var/containers/Bundle/Application"
#define HACKIOS_REAL_PERSONAL_PERSONA   "FEEDEEEE-DDDD-CCCC-BBBB-0000000001F5"
#define HACKIOS_SYNTH_PERSONAL_PERSONA  "11111111-1111-4111-8111-000000000501"
#define HACKIOS_ANISETTED_PORT          6969u
#define HACKIOS_SAPD_PORT               8099u

typedef enum {
	HK_FP_HW_UNAVAILABLE = 0,
	HK_FP_HW_AVAILABLE   = 1,
} hk_fp_hw_probe_t;

static inline bool
hk_str_eq(const char *a, const char *b)
{
	return a != NULL && b != NULL && strcmp(a, b) == 0;
}

static inline bool
hk_str_ieq(const char *a, const char *b)
{
	return a != NULL && b != NULL && strcasecmp(a, b) == 0;
}

static inline bool
hk_str_endswith_ci(const char *s, const char *suffix)
{
	if (s == NULL || suffix == NULL) return false;
	size_t sl = strlen(s);
	size_t xl = strlen(suffix);
	if (sl < xl) return false;
	return strcasecmp(s + sl - xl, suffix) == 0;
}

static inline const char *
hk_proc_basename(const char *argv0)
{
	if (argv0 == NULL) return "";
	const char *slash = strrchr(argv0, '/');
	return slash != NULL ? slash + 1 : argv0;
}

static inline HK_UNUSED bool
hk_is_auth_daemon(const char *proc)
{
	static const char *const kAuthProcs[] = {
		"mobileactivationd", "akd", "accountsd", "appleaccountd",
		"Preferences", "Family", "Setup", "PurpleBuddy",
		"ind", "familycircled", "cdpd", "cloudd", "bird",
		"cloudphotod", "photolibraryd", "dataaccessd", "calaccessd",
		"com.apple.sbd", "ProtectedCloudKeySyncing", "ckdiscretionaryd",
		"fileproviderd", "identityservicesd", "apsd", "Passwords",
	};
	if (proc == NULL || proc[0] == '\0') return false;
	for (size_t i = 0; i < sizeof(kAuthProcs) / sizeof(kAuthProcs[0]); i++) {
		if (strcmp(proc, kAuthProcs[i]) == 0) return true;
	}
	return false;
}

static inline HK_UNUSED bool
hk_is_store_daemon(const char *proc)
{
	static const char *const kStoreProcs[] = {
		"AppStore", "appstored", "itunesstored", "amsaccountsd",
		"amsengagementd", "storekitd", "storekitagent", "jetpackassetd",
		"itunescloudd", "MobileStore", "Music", "Books", "News",
		"Podcasts", "Weather", "weatherd", "WeatherWidget",
		"Stocks", "StocksWidget", "installd", "installcoordinationd",
		"amsondevicestoraged", "adprivacyd", "promotedcontentd",
		"absd", "fairplayd.H2", "passd", "nehelper",
		"com.apple.weatherkit.authservice", "gamed", "musicd",
		"videosubscriptionsd", "bookassetd", "bookdatastored",
		"managedappdistributiond", "askpermissiond",
	};
	if (proc == NULL || proc[0] == '\0') return false;
	for (size_t i = 0; i < sizeof(kStoreProcs) / sizeof(kStoreProcs[0]); i++) {
		if (strcmp(proc, kStoreProcs[i]) == 0) return true;
	}
	return false;
}

static inline HK_UNUSED bool
hk_proc_wants_fp_guard(const char *proc)
{
	return (hk_is_store_daemon(proc) || hk_is_auth_daemon(proc)) &&
	       !hk_str_eq(proc, "installd") &&
	       !hk_str_eq(proc, "installcoordinationd") &&
	       !hk_str_eq(proc, "nehelper");
}

static inline HK_UNUSED bool
hk_proc_needs_kc_compat(const char *proc)
{
	return hk_str_eq(proc, "akd") ||
	       hk_str_eq(proc, "accountsd") ||
	       hk_str_eq(proc, "appleaccountd") ||
	       hk_str_eq(proc, "cdpd") ||
	       hk_str_eq(proc, "cloudd") ||
	       hk_str_eq(proc, "ProtectedCloudKeySyncing") ||
	       hk_str_eq(proc, "com.apple.sbd") ||
	       hk_str_eq(proc, "apsd") ||
	       hk_str_eq(proc, "amsaccountsd") ||
	       hk_str_eq(proc, "Passwords");
}

static inline HK_UNUSED bool
hk_proc_wants_baa_exempt(const char *proc)
{
	return hk_str_eq(proc, "akd") ||
	       hk_str_eq(proc, "accountsd") ||
	       hk_str_eq(proc, "appleaccountd") ||
	       hk_str_eq(proc, "Preferences") ||
	       hk_str_eq(proc, "AppStore") ||
	       hk_str_eq(proc, "appstored") ||
	       hk_str_eq(proc, "Setup") ||
	       hk_str_eq(proc, "PurpleBuddy") ||
	       hk_str_eq(proc, "apsd") ||
	       hk_str_eq(proc, "cloudd") ||
	       hk_str_eq(proc, "identityservicesd");
}

static inline HK_UNUSED bool
hk_url_host_needs_c2_no_h3(const char *host)
{
	if (host == NULL || host[0] == '\0') return false;
	return hk_str_endswith_ci(host, ".icloud-content.com") ||
	       hk_str_ieq(host, "icloud-content.com") ||
	       hk_str_endswith_ci(host, ".icloud.com") ||
	       hk_str_endswith_ci(host, ".apple-cloudkit.com");
}

static inline HK_UNUSED bool
hk_persona_needs_normalization(const char *persona_uuid)
{
	if (persona_uuid == NULL || persona_uuid[0] == '\0') return false;
	return hk_str_ieq(persona_uuid, HACKIOS_SYNTH_PERSONAL_PERSONA);
}

static inline HK_UNUSED bool
hk_should_bypass_fp_service(const char *mach_service)
{
	if (mach_service == NULL) return false;
	return hk_str_eq(mach_service, "com.apple.fairplayd") ||
	       hk_str_eq(mach_service, "com.apple.fairplayd.H2") ||
	       strncmp(mach_service, "com.apple.fairplayd.", 20) == 0 ||
	       hk_str_eq(mach_service, "com.apple.fairplaydeviceidentityd") ||
	       strncmp(mach_service, "com.apple.fairplaydeviceidentity", 32) == 0 ||
	       hk_str_eq(mach_service, "com.apple.absd");
}

static inline HK_UNUSED bool
hk_activation_state_is_activated(const char *state)
{
	return state != NULL && hk_str_eq(state, "Activated");
}

static inline HK_UNUSED bool
hk_macho_header_sane(uint32_t magic, uint32_t ncmds, uint32_t sizeofcmds)
{
	return magic == 0xfeedfacfU && ncmds > 0U && ncmds < 4096U &&
	       sizeofcmds > 0U && sizeofcmds < (16U * 1024U * 1024U);
}

#endif /* HACKIOS_AUTHSTORE_POLICY_H */
