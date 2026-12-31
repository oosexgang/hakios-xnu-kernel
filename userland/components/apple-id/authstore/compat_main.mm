/*
 * HackiOS AuthStore Unified Compatibility Layer - Entry Point & Image Loader
 * Copyright (c) 2026 hacki-oss-distributions. All rights reserved.
 */
#include "compat_common.h"
#include <mach-o/dyld.h>

char g_hk_proc[128] = "";
bool g_hk_verbose = false;
bool g_hk_is_auth = false;
bool g_hk_is_store = false;
bool g_hk_is_fp_guard = false;
bool g_hk_is_kc_compat = false;
bool g_hk_is_mad = false;
bool g_hk_is_cdpd = false;
bool g_hk_is_cloudd = false;
bool g_hk_is_apsd = false;
bool g_hk_is_installd = false;
bool g_hk_is_appstored = false;
bool g_hk_is_passd = false;
bool g_hk_is_nehelper = false;

static os_log_t g_log = NULL;
static pthread_mutex_t g_hook_mu = PTHREAD_MUTEX_INITIALIZER;

os_log_t hk_compat_oslog(void)
{
	if (g_log == NULL) g_log = os_log_create("org.hackios.authstore", "compat");
	return g_log;
}

static void install_all_hooks(void)
{
	pthread_mutex_lock(&g_hook_mu);
	hk_install_keychain_mad_hooks();
	hk_install_authkit_icloud_hooks();
	hk_install_store_fairplay_hooks();
	hk_install_installd_daemons_hooks();
	hk_install_fp_ipc_hooks();
	pthread_mutex_unlock(&g_hook_mu);
}

static void on_image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	install_all_hooks();
}

__attribute__((constructor))
static void hk_authstore_init(void)
{
	const char *p = hk_proc_basename(getprogname());
	strlcpy(g_hk_proc, p, sizeof(g_hk_proc));

	const char *v = getenv("HACKIOS_AUTHSTORE_VERBOSE");
	g_hk_verbose = (v && strcmp(v, "1") == 0);

	g_hk_is_auth = hk_is_auth_daemon(g_hk_proc);
	g_hk_is_store = hk_is_store_daemon(g_hk_proc);
	g_hk_is_fp_guard = hk_proc_wants_fp_guard(g_hk_proc);
	g_hk_is_kc_compat = hk_proc_needs_kc_compat(g_hk_proc);
	g_hk_is_mad = hk_str_eq(g_hk_proc, "mobileactivationd");
	g_hk_is_cdpd = hk_str_eq(g_hk_proc, "cdpd");
	g_hk_is_cloudd = hk_str_eq(g_hk_proc, "cloudd") || hk_str_eq(g_hk_proc, "bird") ||
	                 hk_str_eq(g_hk_proc, "cloudphotod");
	g_hk_is_apsd = hk_str_eq(g_hk_proc, "apsd");
	g_hk_is_installd = hk_str_eq(g_hk_proc, "installd") || hk_str_eq(g_hk_proc, "installcoordinationd");
	g_hk_is_appstored = hk_str_eq(g_hk_proc, "appstored");
	g_hk_is_passd = hk_str_eq(g_hk_proc, "passd");
	g_hk_is_nehelper = hk_str_eq(g_hk_proc, "nehelper");

	install_all_hooks();
	_dyld_register_func_for_add_image(on_image_added);
	hk_log("authstore[%s]: initialized (auth=%d store=%d kc=%d)\n",
	    g_hk_proc, g_hk_is_auth, g_hk_is_store, g_hk_is_kc_compat);
}
