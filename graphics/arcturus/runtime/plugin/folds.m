/*
 * The sets of constants a pipeline was drawn with, kept on disk and compiled before they are asked for again.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/* boot-arg metal_nospec: every draw with the pipeline's own program, no uber shader specialised */
BOOL
hm_spec_off(void)
{
	static int off = -1;

	if (off < 0) {
		off = hm_boot_arg_set("metal_nospec");
	}
	return off != 0;
}

bool
hm_spec_process_excluded(void)
{
	static int excluded = -1;

	if (excluded < 0) {
		const char *name = getprogname();

		excluded = name != NULL && strcmp(name, "iconservicesagent") == 0;
	}
	return excluded != 0;
}

/* boot-arg arcturus_spec_words=N (or metal_spec_words=N): fragment stage size in instruction words from which a pipeline's
 * program is specialised for its deciding buffer (1200 by default: catches CoreAnimation uber shaders and
 * glass_background_cr_lph ~1600 words so first-open glass passes don't fall back to unspecialised multi-ms shaders). */
unsigned
hm_spec_words(void)
{
	static int words = -1;

	if (words < 0) {
		char val[64] = {0};

		words = 1200;
		if (hm_boot_arg_value("metal_spec_words=", val, sizeof(val))) {
			words = atoi(val);
			if (words < 64) words = 64;
		}
	}
	return (unsigned)words;
}
/*
 * The bytes of an uber shader's buffer that choose its path (arcturus_engine_function_control_bytes), by its module, its
 * constants, the binding, the length and the compiler: one answer for every pipeline of that shader in the process, and
 * kept beside the compiled stages for the next boot (fold-KEY in the stage cache's directory). Asked by each pipeline
 * anew, a translation of CoreAnimation's uber shader on a queue of its own (0.15-1 s), a pipeline new to the process --
 * an application's snapshot surface as it closed, a format not seen yet -- drew with the uber shader itself meanwhile:
 * 22-30 ms a pass of 6 to 11 draws over 832x1792, the first frames of Settings closing (setc1, 26.11).
 */
static pthread_mutex_t hm_folds_lock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary *hm_folds;

uint64_t
hm_fold_key(NSData *air, const arcturus_engine_constant *constants, unsigned count, int binding, unsigned length)
{
	uint64_t h = 0xcbf29ce484222325ull;
	const uint8_t *a = [air bytes];
	const char *build = arcturus_engine_compiler_build();

	for (NSUInteger i = 0; i < [air length]; i++) h = (h ^ a[i]) * 0x100000001b3ull;
	for (unsigned i = 0; i < count; i++) {
		h = (h ^ constants[i].index) * 0x100000001b3ull;
		h = (h ^ constants[i].bits) * 0x100000001b3ull;
	}
	h = (h ^ (uint32_t)binding) * 0x100000001b3ull;
	h = (h ^ length) * 0x100000001b3ull;
	for (const char *c = build != NULL ? build : ""; *c != 0; c++) h = (h ^ (uint8_t)*c) * 0x100000001b3ull;
	return h;
}

/*
 * The file of a fold in DIR (the writable cache when NULL): named as a stage of this compiler's generation is, GEN-fold-KEY.stage, so
 * that it goes where the stages go -- bench-out.py's --stages keeps the generation's *.stage files in the seed, and
 * root26-darwin.sh puts the seed's *.stage into the next image. As "fold-KEY" it stayed in /private/var, which starts empty at every
 * boot: every boot translated CoreAnimation's uber shaders again to find their folds, and the glass's (VfxXgh+A3Xghfc, 57024 words)
 * drew with its own program meanwhile -- 456 to 817 of its draws, a full-screen one 16 to 25 ms, a pass of 42 ms.
 * Boot-arg metal_fold_seed=0: the image's seed not looked in for one, as before.
 */
static BOOL
hm_fold_path_in(const char *dir, uint64_t key, char *path, size_t size)
{
	if (dir == NULL) dir = getenv("ARCTURUS_ENGINE_CACHE");
	return dir != NULL && *dir != 0 &&
	       snprintf(path, size, "%s/%08x-fold-%016llx.stage", dir, arcturus_engine_cache_generation(), (unsigned long long)key) < (int)size;
}

static BOOL
hm_fold_path(uint64_t key, char *path, size_t size)
{
	return hm_fold_path_in(NULL, key, path, size);
}

/* a fold's LENGTH bytes from PATH: the file exactly that long */
static BOOL
hm_fold_read(const char *path, uint8_t *fold, unsigned length)
{
	FILE *f = fopen(path, "rb");
	if (f == NULL) return NO;
	const size_t got = fread(fold, 1, length, f);
	const int more = fgetc(f);
	fclose(f);
	return got == length && more == EOF;
}

BOOL
hm_fold_known(uint64_t key, uint8_t *fold, unsigned length)
{
	NSData *d;
	char path[512];

	pthread_mutex_lock(&hm_folds_lock);
	d = [[hm_folds objectForKey:@(key)] retain];
	pthread_mutex_unlock(&hm_folds_lock);
	if (d != nil) {
		BOOL ok = [d length] == length;
		if (ok) memcpy(fold, [d bytes], length);
		[d release];
		return ok;
	}
	BOOL found = hm_fold_path(key, path, sizeof(path)) && hm_fold_read(path, fold, length);
	/* (then the image's seed, read-only, its directories ':' between them, as the stages' are: compiler.cpp's compileStageCached) */
	const char *seed = getenv("ARCTURUS_ENGINE_CACHE_SEED");
	static int seedOff = -1;
	if (seedOff < 0) seedOff = hm_boot_arg_set("metal_fold_seed=0");
	for (const char *p = seed; !found && !seedOff && p != NULL && *p != 0;) {
		const char *colon = strchr(p, ':');
		char dir[400];
		const size_t n = colon != NULL ? (size_t)(colon - p) : strlen(p);
		const BOOL fits = n != 0 && n < sizeof(dir);
		if (fits) memcpy(dir, p, n), dir[n] = 0;
		p = colon != NULL ? colon + 1 : NULL;
		if (!fits) continue;
		found = hm_fold_path_in(dir, key, path, sizeof(path)) && hm_fold_read(path, fold, length);
	}
	if (!found) return NO;
	pthread_mutex_lock(&hm_folds_lock);
	if (hm_folds == nil) hm_folds = [[NSMutableDictionary alloc] init];
	[hm_folds setObject:[NSData dataWithBytes:fold length:length] forKey:@(key)];
	pthread_mutex_unlock(&hm_folds_lock);
	return YES;
}

void
hm_fold_keep(uint64_t key, const uint8_t *fold, unsigned length)
{
	char path[512], tmp[540];

	pthread_mutex_lock(&hm_folds_lock);
	if (hm_folds == nil) hm_folds = [[NSMutableDictionary alloc] init];
	[hm_folds setObject:[NSData dataWithBytes:fold length:length] forKey:@(key)];
	pthread_mutex_unlock(&hm_folds_lock);
	if (!hm_fold_path(key, path, sizeof(path))) return;
	snprintf(tmp, sizeof(tmp), "%s.%d", path, getpid());
	FILE *f = fopen(tmp, "wb");
	if (f == NULL) return;
	const BOOL ok = fwrite(fold, 1, length, f) == length;
	if (fclose(f) == 0 && ok) {
		rename(tmp, path);
	} else {
		unlink(tmp);
	}
}

/* the file of a fold, as a boot before this one or the image left it, into what this process knows, under KEY. A fold is as
 * long as the buffer it is of, 256 bytes at most (darwinKeepFragment:): a longer file is not one. */
BOOL
hm_fold_load(const char *path, uint64_t key)
{
	uint8_t fold[257];
	const int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0) return NO;
	const ssize_t got = read(fd, fold, sizeof(fold));
	close(fd);
	if (got <= 0 || got == (ssize_t)sizeof(fold)) return NO;
	pthread_mutex_lock(&hm_folds_lock);
	if (hm_folds == nil) hm_folds = [[NSMutableDictionary alloc] init];
	[hm_folds setObject:[NSData dataWithBytes:fold length:(NSUInteger)got] forKey:@(key)];
	pthread_mutex_unlock(&hm_folds_lock);
	return YES;
}

/* (the directory is everybody's: a file made anew each time, not whatever somebody put there under its name) */
static void
hm_warmup_write_status(uint32_t done, uint32_t total, int running, uint32_t folds, const char *label)
{
	const char *path = "/private/var/tmp/arcturus_warmup.status";
	char tmp[96];
	snprintf(tmp, sizeof(tmp), "%s.%d", path, getpid());
	(void)unlink(tmp);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
	if (fd < 0) return;
	char buf[160];
	int len = snprintf(buf, sizeof(buf), "%u/%u/%d/%u/%s\n", done, total, running, folds,
	                   (label != NULL && *label != 0) ? label : "arcturus");
	if (len > 0) (void)write(fd, buf, (size_t)len);
	fchmod(fd, 0644);
	close(fd);
	rename(tmp, path);
}

static void
hm_prewarm_scan_dir(const char *dir, const char *prefix, size_t prefixLen, NSMutableArray *paths)
{
	if (dir == NULL || *dir == 0) return;
	DIR *d = opendir(dir);
	if (d == NULL) return;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		const size_t nlen = strlen(ent->d_name);
		if (nlen <= prefixLen + 6) continue;
		if (strncmp(ent->d_name, prefix, prefixLen) != 0) continue;
		const BOOL isStage = strcmp(ent->d_name + nlen - 6, ".stage") == 0;
		const BOOL isKernel = nlen > prefixLen + 7 && strcmp(ent->d_name + nlen - 7, ".kernel") == 0;
		if (!isStage && !isKernel) continue;
		NSString *full = [[NSString alloc] initWithFormat:@"%s/%s", dir, ent->d_name];
		[paths addObject:full];
		[full release];
	}
	closedir(d);
}

/* Preload all current-generation fold masks into hm_folds and stream .stage binaries into the OS page
 * cache while publishing real progress to /private/var/tmp/arcturus_warmup.status for SpringBoard's HUD. */
void
hm_prewarm_start(void)
{
	const uint32_t gen = arcturus_engine_cache_generation();
	char prefix[16], foldPrefix[24];
	snprintf(prefix, sizeof(prefix), "%08x-", gen);
	snprintf(foldPrefix, sizeof(foldPrefix), "%08x-fold-", gen);
	const size_t prefixLen = strlen(prefix), foldPrefixLen = strlen(foldPrefix);

	NSMutableArray *paths = [[NSMutableArray alloc] init];
	const char *seed = getenv("ARCTURUS_ENGINE_CACHE_SEED");
	for (const char *p = seed; p != NULL && *p != 0;) {
		const char *colon = strchr(p, ':');
		char dir[400];
		const size_t n = colon != NULL ? (size_t)(colon - p) : strlen(p);
		if (n != 0 && n < sizeof(dir)) {
			memcpy(dir, p, n);
			dir[n] = 0;
			hm_prewarm_scan_dir(dir, prefix, prefixLen, paths);
		}
		p = colon != NULL ? colon + 1 : NULL;
	}
	hm_prewarm_scan_dir(getenv("ARCTURUS_ENGINE_CACHE"), prefix, prefixLen, paths);

	const uint32_t total = (uint32_t)[paths count];
	if (total == 0) {
		hm_print("cache warmup: 0 stages found in seed/cache paths\n");
		hm_warmup_write_status(0, 0, 0, 0, "none");
		[paths release];
		return;
	}
	hm_warmup_write_status(0, total, 0, 0, "waiting_for_start");
	if (!hm_boot_arg_set("arcturus_hud=0")) {
		for (unsigned waitMs = 0; waitMs < 300000; waitMs += 40) {
			if (access("/private/var/tmp/arcturus_warmup.go", F_OK) == 0) break;
			if (access("/private/var/tmp/arcturus_warmup.done", F_OK) == 0) {
				[paths release];
				return;
			}
			usleep(40000);
		}
		if (access("/private/var/tmp/arcturus_warmup.go", F_OK) != 0) {
			[paths release];
			return;
		}
	}
	hm_warmup_write_status(0, total, 1, 0, "init");
	uint8_t scratch[16384];
	uint32_t done = 0, folds = 0;
	for (NSString *full in paths) {
		const char *cpath = [full UTF8String];
		const char *base = strrchr(cpath, '/');
		base = base != NULL ? base + 1 : cpath;
		char stageLabel[48] = "stage";
		if (strncmp(base, foldPrefix, foldPrefixLen) == 0) {
			unsigned long long key = 0;
			if (sscanf(base + foldPrefixLen, "%16llx.stage", &key) == 1 && key != 0) {
				snprintf(stageLabel, sizeof(stageLabel), "fold_%08llx", key & 0xffffffffull);
				folds += hm_fold_load(cpath, key);
			}
		} else {
			const char *dash = strchr(base, '-');
			const char *dot = strstr(base, ".stage");
			if (dot == NULL) dot = strstr(base, ".kernel");
			if (dash != NULL && dot != NULL && dot > dash + 1) {
				size_t len = (size_t)(dot - (dash + 1));
				if (len > 16) len = 16;
				snprintf(stageLabel, sizeof(stageLabel), "ir3_%.*s", (int)len, dash + 1);
			}
			int fd = open(cpath, O_RDONLY);
			if (fd >= 0) {
				while (read(fd, scratch, sizeof(scratch)) > 0) {}
				close(fd);
			}
		}
		done++;
		if (done == total || (done & 15u) == 0) {
			hm_warmup_write_status(done, total, done < total ? 1 : 0, folds, stageLabel);
		}
	}
	hm_print("cache warmup: preloaded %u stages (%u folds) into memory\n", total, folds);
	[paths release];
}
