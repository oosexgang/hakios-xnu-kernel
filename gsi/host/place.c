/*
 * darwin-place [big|split|off] [boost]: where the threads that make a frame run.
 *
 * Linux spreads Darwin's processes over every core alike, the slow ones too: the thread that composites a frame is a
 * Linux thread as any other, and nothing of iOS's own priorities reaches Linux's scheduler. This keeps the programs that
 * stand between a finger and the screen on the fast cores, ahead of the rest:
 *
 *   big    (the default) their threads on the fast cores, at nice BOOST (-8 by default)
 *   split  that, and every other Darwin program on the slow cores
 *   off    every thread on every core at nice 0, once, and out
 *
 * Darwin's kernel is one program more, darwin-launcher: every call of a Darwin program into it is answered by one of
 * its threads, and on a slow core the frame waits for that. Its threads go to the fast cores too, once the system is up
 * (SpringBoard there for BOOTED_AFTER seconds): a boot is very many threads, and is better off with every core.
 *
 * The fast cores are those whose top clock (cpufreq) is more than a tenth above the slowest's; where all are alike, or
 * the fast ones are fewer than four (six slow and two fast: the whole system would wait for those two), there is nothing
 * to do. A program is known by its name (Linux's comm, at most 15 bytes); looked for again every second, as
 * programs and their threads come and go.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

/* the frame's way: iOS's compositor and home screen, the GPU's and the screen's hosts, and the usual apps in front */
static const char *const frame[] = {
	"backboardd", "SpringBoard", "darwin-gpud", "darwin-sfshow", "surfaceflinger",
	"Preferences", "AppStore", "Camera", "MobileSafari", "MobileSlideShow", "MobileCal", "MobileNotes",
	"MobileMail", "MobileSMS", "MobilePhone", "MobileTimer", "Music", "Maps", "Weather", "InputUI",
};

#define KERNEL          "darwin-launcher"       /* (15 bytes: comm whole) */
#define BOOTED_AFTER    90                      /* seconds of SpringBoard's being there */

static cpu_set_t every, fast, slow;

/* false: the cores are all alike, or cpufreq does not tell */
static bool
cores(void)
{
	long top[CPU_SETSIZE], least = 0;
	int n = (int)sysconf(_SC_NPROCESSORS_CONF), known = 0;

	CPU_ZERO(&every);
	CPU_ZERO(&fast);
	CPU_ZERO(&slow);
	for (int i = 0; i < n && i < CPU_SETSIZE; i++) {
		char path[96];
		FILE *f;

		top[i] = 0;
		CPU_SET(i, &every);
		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
		if ((f = fopen(path, "re")) != NULL) {
			if (fscanf(f, "%ld", &top[i]) == 1 && top[i] > 0) {
				known++;
				if (least == 0 || top[i] < least) {
					least = top[i];
				}
			}
			fclose(f);
		}
	}
	for (int i = 0; i < n && i < CPU_SETSIZE; i++) {
		if (top[i] > least + least / 10) {
			CPU_SET(i, &fast);
		} else {
			CPU_SET(i, &slow);
		}
	}
	return known == n && CPU_COUNT(&fast) >= 4;
}

static bool
read_name(const char *pid, const char *file, char *out, size_t size)
{
	char path[64];
	FILE *f;
	size_t n;

	snprintf(path, sizeof(path), "/proc/%s/%s", pid, file);
	if ((f = fopen(path, "re")) == NULL) {
		return false;
	}
	n = fread(out, 1, size - 1, f);
	fclose(f);
	out[n] = 0;
	out[strcspn(out, "\n")] = 0;
	return n != 0;
}

/* each of the process's threads: its cores and its nice, set only where they differ */
static void
put(const char *pid, const cpu_set_t *set, int nice_, bool keep_higher)
{
	char path[64];
	DIR *d;
	struct dirent *e;

	snprintf(path, sizeof(path), "/proc/%s/task", pid);
	if ((d = opendir(path)) == NULL) {
		return;
	}
	while ((e = readdir(d)) != NULL) {
		const pid_t tid = atoi(e->d_name);
		cpu_set_t now;

		if (tid <= 0) {
			continue;
		}
		if (sched_getaffinity(tid, sizeof(now), &now) == 0 && !CPU_EQUAL(&now, set)) {
			(void)sched_setaffinity(tid, sizeof(*set), set);
		}
		const int prio = getpriority(PRIO_PROCESS, (id_t)tid);
		if (prio != nice_ && !(keep_higher && prio < nice_)) {
			(void)setpriority(PRIO_PROCESS, (id_t)tid, nice_);
		}
	}
	closedir(d);
}

static bool
is_frame_proc(const char *name, const char *cmd)
{
	for (size_t i = 0; i < sizeof(frame) / sizeof(frame[0]); i++) {
		/* (comm keeps 15 bytes of a name) */
		if (strncmp(name, frame[i], 15) == 0) {
			return true;
		}
	}
	/* Also elevate Android HWC composer/allocator daemons whose truncated comm/cmdline identifies them. (hacki-oss-distributions) */
	return strstr(name, "composer") != NULL || strstr(cmd, "composer") != NULL ||
	       strstr(cmd, "hwcomposer") != NULL;
}

/* one look at every process; up: the system has booted. True if SpringBoard is there */
static bool
pass(const char *mode, int boost, bool up)
{
	DIR *d = opendir("/proc");
	struct dirent *e;
	bool springboard = false;

	if (d == NULL) {
		return false;
	}
	while ((e = readdir(d)) != NULL) {
		char name[32], cmd[128] = "";
		bool in_frame, ios;

		if (!isdigit((unsigned char)e->d_name[0]) || !read_name(e->d_name, "comm", name, sizeof(name))) {
			continue;
		}
		(void)read_name(e->d_name, "cmdline", cmd, sizeof(cmd));
		if (strcmp(name, KERNEL) == 0) {
			/* Preserve display_main/thermal nice -10 instead of resetting to 0 each tick. (hacki-oss-distributions) */
			put(e->d_name, up && strcmp(mode, "off") != 0 ? &fast : &every, up && strcmp(mode, "off") != 0 ? boost / 2 : 0, true);
			continue;
		}
		springboard = springboard || strcmp(name, "SpringBoard") == 0;
		in_frame = is_frame_proc(name, cmd);
		ios = strncmp(cmd, "darwin-stub", 11) == 0;
		if (!in_frame && !ios) {
			continue;
		}
		if (strcmp(mode, "off") == 0) {
			put(e->d_name, &every, 0, false);
		} else if (in_frame) {
			put(e->d_name, &fast, boost, false);
		} else {
			put(e->d_name, strcmp(mode, "split") == 0 ? &slow : &every, 0, false);
		}
	}
	closedir(d);
	return springboard;
}

int
main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "big";
	const int boost = argc > 2 ? atoi(argv[2]) : -8;

	if (strcmp(mode, "big") != 0 && strcmp(mode, "split") != 0 && strcmp(mode, "off") != 0) {
		fprintf(stderr, "usage: darwin-place [big|split|off] [nice]\n");
		return 2;
	}
	if (!cores()) {
		printf("darwin-place: the cores are all alike here: nothing to place\n");
		return 0;
	}
	printf("darwin-place: %s, %d fast cores of %d\n", mode, CPU_COUNT(&fast), CPU_COUNT(&every));
	fflush(stdout);
	for (int seen = 0;;) {
		seen = !pass(mode, boost, seen >= BOOTED_AFTER) ? 0 : seen < BOOTED_AFTER ? seen + 1 : seen;
		if (strcmp(mode, "off") == 0) {
			return 0;
		}
		sleep(1);
	}
}
