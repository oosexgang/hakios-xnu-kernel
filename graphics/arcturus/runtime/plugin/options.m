/*
 * Which processes the plug-in serves, and the boot arguments and files that change what it does.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/* boot-arg metal_dump=refused (a diagnostic, beside metal_dump=FNV): the bitcode of each function in a pipeline the
 * compiler refused, into the log in hex, labelled, for the host's front end to take apart. What it prints is the
 * system's code: it stays in the log. metal_dump=refused:NAME[,NAME...] dumps those functions alone -- a process
 * refusing a dozen pipelines at once overruns the console ring, and a module with lines missing cannot be read back.
 * metal_dump=fn:NAME[,NAME...] dumps those functions when a pipeline is made of them though nothing was refused, with
 * the function constants they were specialised by: a pipeline that compiles and draws the wrong thing (VideoToolbox's
 * converter over the live wallpaper's frames) is read the same way. */
/* What a draw, dispatch or copy this device refuses does to its command buffer. Apple's driver validates nothing and runs
 * a frame whatever is wrong in it, so by default the refused piece of work is left out -- said, as every refusal is --
 * and the rest of the buffer runs: Resident Evil 4 has, every frame, one dispatch this does not serve yet, and failing
 * the buffer for it showed nothing at all. Boot-arg metal_strict ends the buffer in error instead, as the plug-in
 * always did: what to boot with to find the first refusal of a frame; and ARCTURUS_ENGINE_STRICT=1 in a process's
 * environment, read at each command buffer, for the tests whose refusals are checked by the buffer's error. */
BOOL
hm_strict(void)
{
	static int strict = -1;
	const char *env = getenv("ARCTURUS_ENGINE_STRICT");

	if (env != NULL) {
		return strcmp(env, "1") == 0;
	}
	if (strict < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		strict = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_strict") != NULL;
	}
	return strict != 0;
}

/* whether this process is the window server, the client the CoreAnimation-only parts of this plug-in were made for */
bool
hm_window_server(void)
{
	static int is = -1;

	if (is < 0) {
		const char *name = getprogname();

		is = name != NULL && strcmp(name, "backboardd") == 0;
	}
	return is != 0;
}

/* whether NAME is one of the comma-separated words of LIST (ending at space or NUL) */
static bool
hm_listed(const char *list, const char *name)
{
	size_t length = strlen(name), word;

	for (const char *at = list; at != NULL && *at != 0 && *at != ' '; at += word + (at[word] == ',')) {
		word = strcspn(at, ", ");
		if (word == length && strncmp(at, name, length) == 0) {
			return true;
		}
	}
	return false;
}

/* Whether this process is a user-installed app bundle (excluding .appex extensions). */
static bool
hm_owner_app(void)
{
	char path[1024];
	uint32_t size = sizeof(path);

	return _NSGetExecutablePath(path, &size) == 0 && strstr(path, "/containers/Bundle/Application/") != NULL &&
	       strstr(path, ".appex/") == NULL;
}

/* whether the process NAME is shown the device: window server, HM_SHOWN, boot-arg metal_procs=/arcturus_procs=,
 * installed app bundles (metal_apps=0 to disable), or every process with metal_all=1. metal_not= overrides (except backboardd). */
bool
hm_shown(const char *name)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *at;

	if (name == NULL) {
		return false;
	}
	if (strcmp(name, "backboardd") == 0) {
		return true;
	}
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		args[0] = 0;
	}
	if ((at = strstr(args, "metal_not=")) != NULL && hm_listed(at + 10, name)) {
		return false;
	}
	if ((at = strstr(args, "arcturus_not=")) != NULL && hm_listed(at + 13, name)) {
		return false;
	}
	if (strstr(args, "metal_all=1") != NULL || strstr(args, "arcturus_all=1") != NULL || hm_listed(HM_SHOWN, name)) {
		return true;
	}
	if ((at = strstr(args, "metal_procs=")) != NULL && hm_listed(at + 12, name)) {
		return true;
	}
	if ((at = strstr(args, "arcturus_procs=")) != NULL && hm_listed(at + 15, name)) {
		return true;
	}
	return strstr(args, "metal_apps=0") == NULL && strstr(args, "arcturus_apps=0") == NULL && hm_owner_app();
}

bool
hm_boot_arg_value(const char *what, char *out, size_t outCap)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *at = NULL;
	size_t prefixLen = 0;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return false;
	}
	if ((at = strstr(args, what)) != NULL) {
		prefixLen = strlen(what);
	} else if (strncmp(what, "metal_", 6) == 0) {
		char alt[96];
		snprintf(alt, sizeof(alt), "arcturus_%s", what + 6);
		if ((at = strstr(args, alt)) != NULL) {
			prefixLen = strlen(alt);
		}
	}
	if (at == NULL) {
		return false;
	}
	if (out != NULL && outCap > 0) {
		const char *v = at + prefixLen;
		size_t n = strcspn(v, " \t\r\n");
		if (n >= outCap) n = outCap - 1;
		memcpy(out, v, n);
		out[n] = '\0';
	}
	return true;
}

bool
hm_boot_arg_set(const char *what)
{
	return hm_boot_arg_value(what, NULL, 0);
}

/*
 * Whether DIR may hold this process's compiled stages: made 0700 when missing, and taken only when it is a directory
 * (not a link) of this process's user. The stages in it are machine code the GPU runs in the window server and loaded
 * without a second look at where they came from, so no one else may write there. A process shown the device compiles
 * its own stages (hm_shown(): iconservicesagent and the others of metal_procs=, as mobile), so the cache is per user:
 * one that finds the directory another user's goes on to the next. A directory of its own that an older build made open
 * to all (01777) is closed again; a stage someone else left in it is not this user's or root's, and the loader
 * (compiler.cpp: stageCacheLoad) passes over it and compiles the stage again.
 */
bool
hm_own_cache_dir(const char *dir)
{
	struct stat st;

	mkdir(dir, 0700);
	if (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid()) {
		return false;
	}
	if ((st.st_mode & 07077) != 0 && chmod(dir, 0700) != 0) {
		return false;
	}
	return access(dir, W_OK | X_OK) == 0;
}

/*
 * Whether DIR is a directory the system made for every user to keep a cache of their own in: root's, open to all and
 * sticky (01777), as the image's var.skel makes HM_CACHE_DIR, which the window server may not make itself in
 * /private/var/db. hm_own_cache_dir() refuses it to every user but root -- and root would close it (0700) on everyone
 * else -- so each user's stages go into a directory of its own inside it (HM_CACHE_DIR/UID), made 0700 and taken only
 * as hm_own_cache_dir() takes any: one someone else made there first (the sticky bit leaves it theirs) or a link is
 * passed over, never used. Without it the window server's cache went to /var/tmp, empty at every boot, and every boot
 * compiled CoreAnimation's warm-up anew (28 to 40 s, with chronod and three others aborting meanwhile).
 */
bool
hm_shared_cache_parent(const char *dir)
{
	struct stat st;

	return lstat(dir, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == 0 && (st.st_mode & 07777) == 01777;
}
