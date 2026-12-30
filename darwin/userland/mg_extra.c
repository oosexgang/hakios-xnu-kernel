#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define CACHE "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist"
#define ISLAND_KEY "oPeik/9e8lQWMszEjbPzng"
#define ISLAND_SUBKEY "ArtworkDeviceSubType"
#define HOME_BUTTON_KEY "JwLB44/jEB8aFDpXQ16Tuw"
#define ISLAND_BOOL_KEY "YlEtTtHlNesRBMal1CqRaA"

extern Boolean MGGetBoolAnswer(CFStringRef question);
extern CFTypeRef MGCopyAnswer(CFStringRef question, CFDictionaryRef options);

static struct stat st;

static int
boot_arg_value(const char *name, long long *out)
{
	char args[1024] = "", key[64];
	size_t size = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return 0;
	}
	snprintf(key, sizeof(key), "%s=", name);
	for (char *p = args; (p = strstr(p, key)) != NULL; p++) {
		if (p == args || p[-1] == ' ') {
			*out = atoll(p + strlen(key));
			return 1;
		}
	}
	return 0;
}

static long long
number_of(CFTypeRef v, long long fallback)
{
	long long n = fallback;

	if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
		CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &n);
	}
	return n;
}

static CFMutableDictionaryRef
load_cache(int wait)
{
	for (int t = 0;; t++) {
		FILE *f = stat(CACHE, &st) == 0 && st.st_size > 0 ? fopen(CACHE, "rb") : NULL;
		if (f != NULL) {
			unsigned char *buf = malloc((size_t)st.st_size);
			CFPropertyListRef p = NULL;

			if (buf != NULL && fread(buf, 1, (size_t)st.st_size, f) == (size_t)st.st_size) {
				CFDataRef data = CFDataCreate(NULL, buf, (CFIndex)st.st_size);
				p = CFPropertyListCreateWithData(NULL, data, kCFPropertyListMutableContainersAndLeaves, NULL, NULL);
				CFRelease(data);
			}
			free(buf);
			fclose(f);
			if (p != NULL && CFGetTypeID(p) == CFDictionaryGetTypeID() &&
			    CFDictionaryGetValue((CFDictionaryRef)p, CFSTR("CacheData")) != NULL) {
				return (CFMutableDictionaryRef)p;
			}
			if (p != NULL) {
				CFRelease(p);
			}
		}
		if (t >= wait) {
			printf("mg_extra: no MobileGestalt cache at %s after %d s\n", CACHE, wait);
			return NULL;
		}
		sleep(1);
	}
}

static CFMutableDictionaryRef
extra_of(CFMutableDictionaryRef cache)
{
	CFMutableDictionaryRef extra = (CFMutableDictionaryRef)CFDictionaryGetValue(cache, CFSTR("CacheExtra"));
	if (extra == NULL) {
		extra = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFDictionarySetValue(cache, CFSTR("CacheExtra"), extra);
		CFRelease(extra);
	}
	return extra;
}

static int
save_cache(CFMutableDictionaryRef cache)
{
	char tmp[256];
	CFDataRef data = CFPropertyListCreateData(NULL, cache, kCFPropertyListBinaryFormat_v1_0, 0, NULL);
	if (data == NULL) {
		printf("mg_extra: could not serialize plist\n");
		return 2;
	}
	snprintf(tmp, sizeof(tmp), "%s.mg_extra", CACHE);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 0777);
	if (fd < 0) {
		printf("mg_extra: open %s failed: %s\n", tmp, strerror(errno));
		CFRelease(data);
		return 2;
	}
	CFIndex len = CFDataGetLength(data);
	ssize_t wr = write(fd, CFDataGetBytePtr(data), (size_t)len);
	fchown(fd, st.st_uid, st.st_gid);
	fchmod(fd, st.st_mode & 0777);
	fsync(fd);
	close(fd);
	CFRelease(data);
	if (wr != len) {
		printf("mg_extra: short write to %s\n", tmp);
		unlink(tmp);
		return 2;
	}
	if (rename(tmp, CACHE) != 0) {
		printf("mg_extra: rename failed: %s\n", strerror(errno));
		unlink(tmp);
		return 2;
	}
	return 0;
}

static void
respring(void)
{
	int mib[3] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL };
	size_t size = 0;
	struct kinfo_proc *procs;

	if (sysctl(mib, 3, NULL, &size, NULL, 0) != 0 || (procs = malloc(size + 64 * sizeof(*procs))) == NULL) {
		return;
	}
	size += 64 * sizeof(*procs);
	if (sysctl(mib, 3, procs, &size, NULL, 0) == 0) {
		for (size_t k = 0; k < size / sizeof(*procs); k++) {
			if (strcmp(procs[k].kp_proc.p_comm, "SpringBoard") == 0) {
				unlink("/var/mobile/tmp/tweaks-starting");
				printf("mg_extra: island-boot: restarting SpringBoard[%d]\n", procs[k].kp_proc.p_pid);
				kill(procs[k].kp_proc.p_pid, SIGTERM);
			}
		}
	}
	free(procs);
}

int
main(int argc, char **argv)
{
	int wait = 120, i = 1;
	long long target = 2868, old = -1;

	if (argc > 2 && strcmp(argv[1], "-w") == 0) {
		wait = atoi(argv[2]);
		i = 3;
	}
	if (i >= argc || strcmp(argv[i], "island-boot") != 0) {
		fprintf(stderr, "usage: mg_extra [-w SECONDS] island-boot\n");
		return 2;
	}
	if (boot_arg_value("island", &target) && target == 0) {
		printf("mg_extra: island=0, leaving cache untouched\n");
		return 0;
	}
	if (target != 2556 && target != 2796 && target != 2622 && target != 2868) {
		target = 2868;
	}
	CFMutableDictionaryRef cache = load_cache(wait);
	if (cache == NULL) {
		return 2;
	}
	CFMutableDictionaryRef extra = extra_of(cache);
	CFMutableDictionaryRef traits = (CFMutableDictionaryRef)CFDictionaryGetValue(extra, CFSTR(ISLAND_KEY));
	if (traits == NULL || CFGetTypeID(traits) != CFDictionaryGetTypeID()) {
		printf("mg_extra: CacheExtra has no dict %s (keys=%ld)\n", ISLAND_KEY, (long)CFDictionaryGetCount(extra));
		CFRelease(cache);
		return 2;
	}
	old = number_of(CFDictionaryGetValue(traits, CFSTR(ISLAND_SUBKEY)), -1);
	int changed = 0;
	if (old != target) {
		CFNumberRef n = CFNumberCreate(NULL, kCFNumberLongLongType, &target);
		CFDictionarySetValue(traits, CFSTR(ISLAND_SUBKEY), n);
		CFRelease(n);
		changed = 1;
	}
	if (CFDictionaryGetValue(extra, CFSTR(HOME_BUTTON_KEY)) != NULL) {
		CFDictionaryRemoveValue(extra, CFSTR(HOME_BUTTON_KEY));
		changed = 1;
	}
	int had_bool = CFDictionaryGetValue(extra, CFSTR(ISLAND_BOOL_KEY)) == kCFBooleanTrue;
	if (!had_bool) {
		CFDictionarySetValue(extra, CFSTR(ISLAND_BOOL_KEY), kCFBooleanTrue);
		changed = 1;
	}
	if (changed) {
		if (save_cache(cache) != 0) {
			CFRelease(cache);
			return 2;
		}
		printf("mg_extra: island: %s %lld -> %lld, DeviceSupportsDynamicIsland %s -> true\n",
		    ISLAND_SUBKEY, old, target, had_bool ? "true" : "unset");
		sleep(2);
		respring();
	} else {
		printf("mg_extra: island: already %lld and DeviceSupportsDynamicIsland=true\n", target);
	}
	CFRelease(cache);
	CFTypeRef sub = MGCopyAnswer(CFSTR("ArtworkDeviceSubType"), NULL);
	printf("mg_extra: live MG: DeviceSupportsDynamicIsland=%s, ArtworkDeviceSubType=%lld\n",
	    MGGetBoolAnswer(CFSTR("DeviceSupportsDynamicIsland")) ? "TRUE" : "false", number_of(sub, -1));
	if (sub != NULL) {
		CFRelease(sub);
	}
	return 0;
}
