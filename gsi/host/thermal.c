/*
 * Darwin GSI: keeping the phone from getting hot, as Darwin keeps a phone of its own (bsd/dev/board/power/thermal.c), in
 * place of the vendor's daemon (doc/gsi/gsi-internals.md, "Heat").
 *
 * Android holds a phone back by its skin: redwood's vendor daemon (mi_thermald) had the big cores at 1651 and 1862 of
 * 2400 MHz and the GPU at 450 of 550 with the board at 41-44 C, through the kernel's cooling devices. Darwin on a phone
 * of its own holds it back by the SoC's own sensors, at 70 C, and the SoC's limits hardware has the last word: so here.
 * A process of its own (darwin-launcher --thermal, started by thermal_start()), so that whatever ends darwin-launcher
 * -- its end, a crash, SIGKILL -- gives the phone back to Android: it waits on a pipe darwin-launcher holds the other
 * end of.
 *
 *   - the vendor's daemons stopped: init's services that are running and have "thermal" in their name, not a HAL's
 *     and not the one-shot that makes the thermal HAL's links (ctl.stop), and started again at the end (ctl.start);
 *   - what they left held back given back: the kernel's cooling devices of the processors and the GPU (thermal-cpufreq-*,
 *     thermal-cluster-*, cpu-hotplug*, cpu-isolate*, thermal-devfreq-*) to state 0 -- the kernel's own thermal zones,
 *     which use them too (redwood: at 95 and 100 C, and the battery's current limits), raise them again as they see fit;
 *   - then each second the hottest of the SoC's sensors (the thermal zones of its cores, GPU, DSP, memory, video, camera,
 *     modem subsystem and always-on block, not the thermistors of the board, the battery or the skin), and the arithmetic
 *     of Darwin's own (bsd/dev/board/power/thermal_core.h): every group of cores (cpufreq policy) held back a row of its
 *     table a second at or above the trip, given back a row a second at or below the clear, all the way down to its
 *     floor at once at critical; the floor the first row at 45% of its top speed or at 1 GHz, whichever is more (on
 *     redwood the rows native Darwin's board file gives, 1000, 1100 and 1100 MHz). Its scaling_max_freq is written,
 *     Linux's own limit for a user; and the panel's light held to 60% of what Darwin asks when every group is at its floor.
 *
 * Boot-args (among darwin-launcher's, as native Darwin has them): thermal=0 the phone's own, nothing stopped or
 * written; thermal=1 the vendor's daemons stopped and the sensors read, nothing held back (native Darwin's default, its
 * SoC's limits hardware alone); thermal=2 (the default here) held back as above. th_trip=N, th_clear=N, th_critical=N
 * in tenths of a degree (700, 620, 950), th_period_ms=N (1000).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include "../../bsd/dev/board/power/thermal_core.h"
#include "say.h"
#include "thermal.h"

#define TH_FD           3               /* the child's end of the pipe: its read gives 0 once darwin-launcher is gone */
#define GROUPS          8
#define ROWS            48
#define NO_ROW          UINT32_MAX
#define SENSORS         96
#define DAEMONS         8
#define FLOOR_PCT       45
#define FLOOR_KHZ       1000000

struct settings {
	unsigned mode;                  /* thermal=N */
	struct th_policy policy;
	unsigned period_ms;
};

/* the boot-args' thermal=, th_* */
static void
settings_from(struct settings *s, int n, char **args)
{
	s->mode = 2;
	s->policy = (struct th_policy){ 700, 620, 950 };
	s->period_ms = 1000;
	for (int i = 0; i < n; i++) {
		unsigned v;

		if (sscanf(args[i], "thermal=%u", &v) == 1) {
			s->mode = v;
		} else if (sscanf(args[i], "th_trip=%u", &v) == 1) {
			s->policy.trip = (int32_t)v;
		} else if (sscanf(args[i], "th_clear=%u", &v) == 1) {
			s->policy.clear = (int32_t)v;
		} else if (sscanf(args[i], "th_critical=%u", &v) == 1) {
			s->policy.critical = (int32_t)v;
		} else if (sscanf(args[i], "th_period_ms=%u", &v) == 1 && v >= 100 && v <= 10000) {
			s->period_ms = v;
		}
	}
	if (s->policy.clear < 0 || s->policy.clear >= s->policy.trip || s->policy.trip >= s->policy.critical ||
	    s->policy.critical > 1250) {
		say("darwin-launcher: thermal: 0 <= th_clear < th_trip < th_critical <= 1250 does not hold (%d, %d, %d): the defaults\n",
		    s->policy.clear, s->policy.trip, s->policy.critical);
		s->policy = (struct th_policy){ 700, 620, 950 };
	}
}

/* whether a process gsi-thermal of an earlier darwin-launcher is there */
static bool
earlier_running(void)
{
	DIR *dir = opendir("/proc");
	struct dirent *de;
	bool found = false;

	while (dir != NULL && !found && (de = readdir(dir)) != NULL) {
		char path[64], comm[32];

		if (de->d_name[0] < '1' || de->d_name[0] > '9') {
			continue;
		}
		snprintf(path, sizeof(path), "/proc/%s/comm", de->d_name);
		const int fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0) {
			continue;
		}
		const ssize_t n = read(fd, comm, sizeof(comm) - 1);
		close(fd);
		comm[n > 0 ? n : 0] = 0;
		found = strncmp(comm, "gsi-thermal", 11) == 0;
	}
	if (dir != NULL) {
		closedir(dir);
	}
	return found;
}

void
thermal_start(int nargs, char **args)
{
	struct settings s;
	int fds[2];

	settings_from(&s, nargs, args);
	if (s.mode == 0) {
		say("darwin-launcher: thermal: the phone's own (thermal=0)\n");
		return;
	}
	/*
	 * An earlier darwin-launcher's, still giving the phone back (starting the vendor's daemons again), waited for:
	 * started meanwhile, this one would find the daemons not yet running and leave them be (5 s at most)
	 */
	for (int tries = 0; tries < 50 && earlier_running(); tries++) {
		usleep(100000);
	}
	if (pipe2(fds, O_CLOEXEC) != 0) {
		say("darwin-launcher: thermal: the phone's own (pipe: %s)\n", strerror(errno));
		return;
	}
	const pid_t pid = fork();
	if (pid < 0) {
		say("darwin-launcher: thermal: the phone's own (fork: %s)\n", strerror(errno));
		close(fds[0]);
		close(fds[1]);
		return;
	}
	if (pid == 0) {
		/* (nothing of the launcher's but stdin, stdout, stderr and the pipe's end, TH_FD) */
		const int hi = fcntl(fds[0], F_DUPFD, 400);

		for (int fd = 3; fd < 400; fd++) {
			close(fd);
		}
		if (hi < 0 || dup2(hi, TH_FD) != TH_FD) {
			_exit(127);
		}
		close(hi);
		setpgid(0, 0);
		char **argv = calloc((size_t)nargs + 3, sizeof(*argv));
		if (argv == NULL) {
			_exit(127);
		}
		argv[0] = "gsi-thermal";
		argv[1] = "--thermal";
		for (int i = 0; i < nargs; i++) {
			argv[i + 2] = args[i];
		}
		execv("/proc/self/exe", argv);
		_exit(127);
	}
	close(fds[0]);
	/* (darwin-launcher's end: held until darwin-launcher is gone, by no other process -- every child of darwin-launcher's execs, and it is close-on-exec) */
	if (fcntl(fds[1], F_DUPFD_CLOEXEC, 200) < 0) {
		say("darwin-launcher: thermal: the pipe's end: %s\n", strerror(errno));
	}
	close(fds[1]);
}

/* ---- the child --------------------------------------------------------------------------------------------- */

static volatile sig_atomic_t ending;

static void
on_end(int sig)
{
	(void)sig;
	ending = 1;
}

static int
read_text(const char *path, char *text, size_t size)
{
	const int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return -1;
	}
	const ssize_t n = read(fd, text, size - 1);
	close(fd);
	if (n < 0) {
		return -1;
	}
	size_t len = (size_t)n;
	while (len > 0 && (text[len - 1] == '\n' || text[len - 1] == ' ')) {
		len--;
	}
	text[len] = 0;
	return 0;
}

static int
write_text(const char *path, const char *text)
{
	const int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0) {
		return -1;
	}
	const ssize_t n = write(fd, text, strlen(text));
	close(fd);
	return n == (ssize_t)strlen(text) ? 0 : -1;
}

/* a group of cores: one cpufreq policy */
static struct group {
	char name[16];                  /* "policy4" */
	int max_fd;                     /* its scaling_max_freq */
	unsigned rows;
	uint32_t khz[ROWS];             /* its table, slowest first */
	uint32_t top, floor, row;       /* rows; row NO_ROW: its limit was never taken */
} groups[GROUPS];
static unsigned ngroups;
static uint32_t most;

static int
by_khz(const void *a, const void *b)
{
	const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
	return x < y ? -1 : x > y;
}

static int
by_policy(const void *a, const void *b)
{
	const unsigned x = (unsigned)atoi(((const struct group *)a)->name + 6), y = (unsigned)atoi(((const struct group *)b)->name + 6);
	return x < y ? -1 : x > y;
}

static void
groups_find(void)
{
	DIR *dir = opendir("/sys/devices/system/cpu/cpufreq");
	struct dirent *de;

	while (dir != NULL && (de = readdir(dir)) != NULL && ngroups < GROUPS) {
		struct group *g = &groups[ngroups];
		char path[160], text[1024];

		if (strncmp(de->d_name, "policy", 6) != 0) {
			continue;
		}
		snprintf(g->name, sizeof(g->name), "%s", de->d_name);
		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpufreq/%s/scaling_available_frequencies", de->d_name);
		if (read_text(path, text, sizeof(text)) != 0) {
			say("darwin-launcher: thermal: %s has no table of frequencies: never held back\n", de->d_name);
			continue;
		}
		g->rows = 0;
		for (char *p = text, *end; *p != 0 && g->rows < ROWS; p = end) {
			const unsigned long khz = strtoul(p, &end, 10);
			if (end == p) {
				break;
			}
			if (khz != 0) {
				g->khz[g->rows++] = (uint32_t)khz;
			}
		}
		if (g->rows == 0) {
			continue;
		}
		qsort(g->khz, g->rows, sizeof(g->khz[0]), by_khz);
		/* (the top: cpuinfo_max_freq's row, not a boost frequency above it) */
		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpufreq/%s/cpuinfo_max_freq", de->d_name);
		const uint32_t top_khz = read_text(path, text, sizeof(text)) == 0 ? (uint32_t)strtoul(text, NULL, 10) : 0;
		g->top = g->rows - 1;
		while (top_khz != 0 && g->top > 0 && g->khz[g->top] > top_khz) {
			g->top--;
		}
		const uint32_t floor_khz = g->khz[g->top] / 100 * FLOOR_PCT > FLOOR_KHZ ? g->khz[g->top] / 100 * FLOOR_PCT : FLOOR_KHZ;
		for (g->floor = 0; g->floor < g->top && g->khz[g->floor] < floor_khz; g->floor++) {
		}
		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpufreq/%s/scaling_max_freq", de->d_name);
		g->max_fd = open(path, O_WRONLY | O_CLOEXEC);
		if (g->max_fd < 0) {
			say("darwin-launcher: thermal: %s: %s: never held back\n", path, strerror(errno));
			continue;
		}
		g->row = NO_ROW;
		most = g->top - g->floor > most ? g->top - g->floor : most;
		ngroups++;
	}
	if (dir != NULL) {
		closedir(dir);
	}
	/* (in the policies' order, as Linux numbers them: the log reads small cores first) */
	qsort(groups, ngroups, sizeof(groups[0]), by_policy);
}

static void
group_set(struct group *g, uint32_t row)
{
	char text[16];

	if (row == g->row) {
		return;
	}
	const int n = snprintf(text, sizeof(text), "%u", g->khz[row]);
	if (pwrite(g->max_fd, text, (size_t)n, 0) == n) {
		g->row = row;
	}
}

/* the SoC's sensors: thermal zones whose names say a part of the SoC, not a thermistor of the board's */
static struct sensor {
	char name[40];
	int fd;
	bool answered;
} sensors[SENSORS];
static unsigned nsensors;

static bool
soc_sensor(const char *type)
{
	static const char *const parts[] = { "cpu", "gpu", "nsp", "cdsp", "aoss", "ddr", "video", "camera", "mdmss", "tsens",
		"apc", "cluster", "soc_max", "big", "mid", "little", "g3d", "npu" };
	static const char *const not[] = { "therm", "skin", "modem", "batt", "bcl", "ibat", "vbat", "usb", "charg", "_tz",
		"pa_", "pa-" };
	bool part = false;

	for (unsigned i = 0; i < sizeof(not) / sizeof(not[0]); i++) {
		if (strstr(type, not[i]) != NULL) {
			return false;
		}
	}
	for (unsigned i = 0; i < sizeof(parts) / sizeof(parts[0]) && !part; i++) {
		part = strstr(type, parts[i]) != NULL;
	}
	return part;
}

static void
sensors_find(void)
{
	DIR *dir = opendir("/sys/class/thermal");
	struct dirent *de;
	char types[SENSORS][40];
	unsigned n = 0;
	char zone[SENSORS][24];

	while (dir != NULL && (de = readdir(dir)) != NULL && n < SENSORS) {
		char path[128], type[64];

		if (strncmp(de->d_name, "thermal_zone", 12) != 0) {
			continue;
		}
		snprintf(path, sizeof(path), "/sys/class/thermal/%s/type", de->d_name);
		if (read_text(path, type, sizeof(type)) != 0) {
			continue;
		}
		for (char *c = type; *c != 0; c++) {
			*c = (char)(*c >= 'A' && *c <= 'Z' ? *c - 'A' + 'a' : *c);
		}
		if (soc_sensor(type)) {
			snprintf(types[n], sizeof(types[n]), "%s", type);
			snprintf(zone[n], sizeof(zone[n]), "%s", de->d_name);
			n++;
		}
	}
	if (dir != NULL) {
		closedir(dir);
	}
	for (unsigned i = 0; i < n; i++) {
		/* (Qualcomm's sensors are two zones each, "-usr" and "-step": one read is enough) */
		const size_t len = strlen(types[i]);
		bool twin = false;
		if (len > 5 && strcmp(types[i] + len - 5, "-step") == 0) {
			for (unsigned j = 0; j < n && !twin; j++) {
				twin = strncmp(types[j], types[i], len - 5) == 0 && strcmp(types[j] + len - 5, "-usr") == 0 &&
				    strlen(types[j]) == len - 1;
			}
		}
		char path[128];
		snprintf(path, sizeof(path), "/sys/class/thermal/%s/temp", zone[i]);
		const int fd = twin ? -1 : open(path, O_RDONLY | O_CLOEXEC);
		if (fd >= 0) {
			snprintf(sensors[nsensors].name, sizeof(sensors[nsensors].name), "%s", types[i]);
			sensors[nsensors].fd = fd;
			nsensors++;
		}
	}
}

/* a sensor's reading in tenths of a degree, TH_NONE when it has none */
static int32_t
sensor_read(const struct sensor *s)
{
	char text[24];
	const ssize_t n = pread(s->fd, text, sizeof(text) - 1, 0);
	char *end;

	if (n <= 0) {
		return TH_NONE;
	}
	text[n] = 0;
	const long v = strtol(text, &end, 10);
	if (end == text) {
		return TH_NONE;
	}
	/* (millidegrees, as Linux has them; a driver that says degrees says less than 200) */
	const int32_t tenths = (int32_t)(v > -200 && v < 200 ? v * 10 : v / 100);
	return tenths < TH_PLAUSIBLE_LOW || tenths > TH_PLAUSIBLE_HIGH ? TH_NONE : tenths;
}

static int32_t
read_hottest(unsigned *which, unsigned *silent)
{
	int32_t hottest = TH_NONE;

	*silent = 0;
	*which = 0;
	for (unsigned i = 0; i < nsensors; i++) {
		const int32_t t = sensor_read(&sensors[i]);

		if (t == TH_NONE) {
			*silent += sensors[i].answered;
			continue;
		}
		sensors[i].answered = true;
		if (t > hottest) {
			hottest = t;
			*which = i;
		}
	}
	return hottest;
}

/*
 * The panel's light, which this holds back when the SoC is at its hottest: the first backlight's, or the LED driver's that
 * is one. It is not this one's alone: Darwin sets it meanwhile (display.c, or the composer for it), its slider, its automatic
 * brightness, its display off. So what is wished of it is what was last found there that this had not put there.
 */
static char light_path[128];
static uint32_t light_wish, light_ours, light_cap = 1000;

static bool
light_read(uint32_t *value)
{
	char text[24];

	if (light_path[0] == 0 || read_text(light_path, text, sizeof(text)) != 0) {
		return false;
	}
	*value = (uint32_t)strtoul(text, NULL, 10);
	return true;
}

static void
light_find(void)
{
	static const char *const classes[] = { "/sys/class/backlight", "/sys/class/leds" };

	for (unsigned c = 0; c < 2 && light_path[0] == 0; c++) {
		DIR *dir = opendir(classes[c]);
		struct dirent *de;

		while (dir != NULL && (de = readdir(dir)) != NULL && light_path[0] == 0) {
			uint32_t now;

			if (de->d_name[0] == '.' || (c == 1 && strstr(de->d_name, "backlight") == NULL)) {
				continue;
			}
			snprintf(light_path, sizeof(light_path), "%s/%s/brightness", classes[c], de->d_name);
			if (!light_read(&now)) {
				light_path[0] = 0;
			}
		}
		if (dir != NULL) {
			closedir(dir);
		}
	}
}

/* the light at cap thousandths of what is wished of it: every look, as the wish may have changed; 1000: as wished */
static void
light_set(uint32_t cap)
{
	char text[24];
	uint32_t now;

	if ((cap == 1000 && light_cap == 1000) || !light_read(&now)) {
		return;
	}
	if (light_cap == 1000 || now != light_ours) {
		light_wish = now;
		light_cap = 1000;
	}
	/* (the panel dark is left dark, and one held back is not made dark) */
	if (now == 0 || cap == light_cap) {
		return;
	}
	const uint32_t to = (uint32_t)((uint64_t)light_wish * cap / 1000);
	snprintf(text, sizeof(text), "%u", to != 0 ? to : 1);
	if (write_text(light_path, text) == 0 && light_read(&light_ours)) {
		light_cap = cap;
	}
}

/*
 * init's services that hold the phone back: running, "thermal" in the name, not a HAL's -- and not a Pixel's
 * vendor.thermal.symlinks, the one-shot that links /dev/thermal/{tz,cdev}-by-name and then sets
 * vendor.thermal.link_ready=1, on which alone init starts the thermal HAL (vendor.thermal-hal, which declares no
 * interface to be started by). Caught running as darwin-launcher started (the Pixel 7, 20.12: "vendor.thermal.symlinks
 * stopped" at both boots) it never finished: no IThermal all boot, the USB HAL's main thread waiting for it ("Waited
 * one second for android.hardware.thermal.IThermal/default"), the audio HAL's thermal tuning without it.
 */
static char daemons[DAEMONS][PROP_NAME_MAX];
static unsigned ndaemons;

static void
service_seen(void *cookie, const char *name, const char *value, uint32_t serial)
{
	(void)cookie;
	(void)serial;
	if (strncmp(name, "init.svc.", 9) == 0 && strcmp(value, "running") == 0 && strstr(name + 9, "thermal") != NULL &&
	    strstr(name + 9, "hal") == NULL && strstr(name + 9, "symlink") == NULL && ndaemons < DAEMONS) {
		snprintf(daemons[ndaemons++], PROP_NAME_MAX, "%s", name + 9);
	}
}

static void
property_seen(const prop_info *pi, void *cookie)
{
	__system_property_read_callback(pi, service_seen, cookie);
}

/* until init says the service is `state`, three seconds at most */
static bool
service_wait(const char *service, const char *state)
{
	char name[PROP_NAME_MAX + 16], value[PROP_VALUE_MAX];

	snprintf(name, sizeof(name), "init.svc.%s", service);
	for (int i = 0; i < 60; i++) {
		if (__system_property_get(name, value) > 0 && strcmp(value, state) == 0) {
			return true;
		}
		usleep(50000);
	}
	return false;
}

/* the cooling devices of the processors and the GPU some daemon left held back: to 0 (a thermal zone of the kernel's
 * that wants them raises them again) */
static void
cooling_given_back(void)
{
	static const char *const kinds[] = { "thermal-cpufreq", "thermal-cluster", "cpu-hotplug", "cpu-isolate", "cpu-pause",
		"thermal-devfreq" };
	DIR *dir = opendir("/sys/class/thermal");
	struct dirent *de;
	char given[256] = "";
	size_t at = 0;

	while (dir != NULL && (de = readdir(dir)) != NULL) {
		char path[128], type[48], state[24];
		bool kind = false;

		if (strncmp(de->d_name, "cooling_device", 14) != 0) {
			continue;
		}
		snprintf(path, sizeof(path), "/sys/class/thermal/%s/type", de->d_name);
		if (read_text(path, type, sizeof(type)) != 0) {
			continue;
		}
		for (unsigned i = 0; i < sizeof(kinds) / sizeof(kinds[0]) && !kind; i++) {
			kind = strncmp(type, kinds[i], strlen(kinds[i])) == 0;
		}
		snprintf(path, sizeof(path), "/sys/class/thermal/%s/cur_state", de->d_name);
		if (!kind || read_text(path, state, sizeof(state)) != 0 || strtoul(state, NULL, 10) == 0) {
			continue;
		}
		if (write_text(path, "0") == 0 && at < sizeof(given)) {
			at += (size_t)snprintf(given + at, sizeof(given) - at, " %s (%s)", type, state);
		}
	}
	if (dir != NULL) {
		closedir(dir);
	}
	if (given[0] != 0) {
		say("darwin-launcher: thermal: given back:%s\n", given);
	}
}

/*
 * The cores a vendor's daemon took offline (Xiaomi's mi_thermald writes cpuN/online), online again: before the groups are
 * looked for, as Linux says nothing of a policy whose cores are all offline (EBUSY) and it would never be held back.
 */
static void
cores_given_back(void)
{
	char text[24], path[96], online[256] = "";
	size_t at = 0;

	for (int cpu = 1; cpu < 64; cpu++) {
		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/online", cpu);
		if (read_text(path, text, sizeof(text)) != 0) {
			if (access(path, F_OK) != 0 && cpu > 8) {
				break;
			}
			continue;
		}
		if (strcmp(text, "0") == 0 && write_text(path, "1") == 0 && at < sizeof(online)) {
			at += (size_t)snprintf(online + at, sizeof(online) - at, " %d", cpu);
		}
	}
	if (online[0] != 0) {
		say("darwin-launcher: thermal: cores online again:%s\n", online);
	}
}

/*
 * The vendor's own limits on Xiaomi's kernels, thermal_message/cpu_limits: a request of the kernel's of its own for each
 * core, which the daemon's stop leaves where it was (redwood: 1651 and 1862 MHz, from one run of Android's to the next of
 * ours). "cpuN F" there holds core N three rows of its table above F, and a row past the top is not taken at all: tried
 * from the top row down, four rows at most, until the group is at its top again.
 */
static void
vendor_limits_given_back(void)
{
	static const char limits[] = "/sys/class/thermal/thermal_message/cpu_limits";
	char text[160], path[96];

	if (access(limits, W_OK) != 0) {
		return;
	}
	for (unsigned g = 0; g < ngroups; g++) {
		struct group *gr = &groups[g];
		char cpus[96];
		uint32_t now = 0;

		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpufreq/%s/related_cpus", gr->name);
		if (read_text(path, cpus, sizeof(cpus)) != 0) {
			continue;
		}
		for (uint32_t tries = 0, row = gr->top; tries < 4; tries++, row--) {
			for (char *c = cpus, *end; *c != 0; c = end) {
				const long cpu = strtol(c, &end, 10);
				if (end == c) {
					break;
				}
				snprintf(text, sizeof(text), "cpu%ld %u", cpu, gr->khz[row]);
				(void)write_text(limits, text);
			}
			/* (the kernel takes it a moment later: 200 ms at most) */
			snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpufreq/%s/scaling_max_freq", gr->name);
			for (int wait = 0; wait < 20; wait++) {
				now = read_text(path, text, sizeof(text)) == 0 ? (uint32_t)strtoul(text, NULL, 10) : 0;
				if (now >= gr->khz[gr->top]) {
					break;
				}
				usleep(10000);
			}
			if (now >= gr->khz[gr->top] || row == 0) {
				break;
			}
		}
		if (now < gr->khz[gr->top]) {
			say("darwin-launcher: thermal: %s held at %u MHz by something else (Xiaomi's cpu_limits, the kernel's)\n", gr->name,
			    now / 1000);
		}
	}
}

static const char *
tenths_text(int32_t t, char *text, size_t size)
{
	if (t == TH_NONE) {
		snprintf(text, size, "?");
	} else {
		snprintf(text, size, "%s%d.%d", t < 0 ? "-" : "", abs(t / 10), abs(t % 10));
	}
	return text;
}

static const char *
groups_text(char *text, size_t size)
{
	size_t at = 0;

	text[0] = 0;
	for (unsigned g = 0; g < ngroups && at < size; g++) {
		const struct group *gr = &groups[g];

		at += (size_t)(gr->row == NO_ROW ? snprintf(text + at, size - at, "%s?", g ? " " : "") :
		    snprintf(text + at, size - at, "%s%u", g ? " " : "", gr->khz[gr->row] / 1000));
	}
	return text;
}

int
thermal_main(int nargs, char **args)
{
	struct settings s;
	uint32_t step = 0, said_step = 0, looks = 0;
	bool held_for_silence = false;
	char text[160], degrees[16];

	/* (its name, which earlier_running() looks for: exec'd as /proc/self/exe it would be "exe") */
	prctl(PR_SET_NAME, "gsi-thermal", 0, 0, 0);
	say_to_kmsg();
	settings_from(&s, nargs, args);
	signal(SIGTERM, on_end);
	signal(SIGINT, on_end);
	signal(SIGHUP, on_end);
	signal(SIGPIPE, SIG_IGN);
	/* (darwin-launcher gone before this was started: nothing to do) */
	if (getppid() == 1) {
		return 0;
	}
	__system_property_foreach(property_seen, NULL);
	for (unsigned i = 0; i < ndaemons; i++) {
		(void)__system_property_set("ctl.stop", daemons[i]);
	}
	for (unsigned i = 0; i < ndaemons; i++) {
		const bool stopped = service_wait(daemons[i], "stopped");
		say("darwin-launcher: thermal: %s %s\n", daemons[i], stopped ? "stopped" : "not stopped in 3 s");
	}
	cooling_given_back();
	cores_given_back();
	groups_find();
	sensors_find();
	light_find();
	for (unsigned g = 0; g < ngroups; g++) {
		group_set(&groups[g], groups[g].top);
	}
	vendor_limits_given_back();
	{
		char tops[64], floors[64];
		size_t a = 0, b = 0;

		tops[0] = floors[0] = 0;
		for (unsigned g = 0; g < ngroups; g++) {
			a += (size_t)snprintf(tops + a, sizeof(tops) - a, "%s%u", g ? " " : "", groups[g].khz[groups[g].top] / 1000);
			b += (size_t)snprintf(floors + b, sizeof(floors) - b, "%s%u", g ? " " : "", groups[g].khz[groups[g].floor] / 1000);
		}
		say("darwin-launcher: thermal: %u sensors of the SoC, %u groups of cores at %s MHz (floors %s); trip %d.%d C, clear %d.%d C, "
		    "critical %d.%d C%s\n", nsensors, ngroups, tops, floors, s.policy.trip / 10, s.policy.trip % 10,
		    s.policy.clear / 10, s.policy.clear % 10, s.policy.critical / 10, s.policy.critical % 10,
		    s.mode >= 2 ? "" : " (thermal=1: looking only)");
	}
	while (!ending) {
		unsigned which = 0, silent = 0;
		const int32_t t = read_hottest(&which, &silent);

		if (s.mode >= 2) {
			uint32_t next = th_next_step(step, most, t, &s.policy);

			/* (as native Darwin: nothing given back while a sensor that answered before is silent -- it may be the hot one) */
			if (silent != 0 && next < step) {
				if (!held_for_silence) {
					say("darwin-launcher: thermal: %u sensors that answered before are silent: held back %u of %u, nothing given back "
					    "until every one answers again\n", silent, step, most);
				}
				held_for_silence = true;
				next = step;
			} else if (silent == 0) {
				held_for_silence = false;
			}
			step = next;
			/* (every look, not only when the step changes: a write refused is tried again) */
			for (unsigned g = 0; g < ngroups; g++) {
				group_set(&groups[g], th_row(groups[g].top, groups[g].floor, step));
			}
			light_set(th_backlight_cap(step, most, 600));
			if (step != said_step) {
				say("darwin-launcher: thermal: %s C (%s): held back %u of %u, %s MHz\n", tenths_text(t, degrees, sizeof(degrees)),
				    nsensors ? sensors[which].name : "-", step, most, groups_text(text, sizeof(text)));
				said_step = step;
			}
		}
		if (looks++ % 60 == 0) {
			say("darwin-launcher: thermal: hottest %s C (%s), held back %u of %u, %s MHz\n", tenths_text(t, degrees, sizeof(degrees)),
			    nsensors ? sensors[which].name : "-", step, most, groups_text(text, sizeof(text)));
		}
		struct pollfd p = { .fd = TH_FD, .events = POLLIN };
		const int r = poll(&p, 1, (int)s.period_ms);
		if (r > 0) {
			char c;
			if (read(TH_FD, &c, 1) <= 0) {
				break;          /* (darwin-launcher gone) */
			}
		}
	}
	/* the phone given back as it was found: every group's limit at its top, the light, the vendor's daemons */
	for (unsigned g = 0; g < ngroups; g++) {
		group_set(&groups[g], groups[g].top);
	}
	light_set(1000);
	for (unsigned i = 0; i < ndaemons; i++) {
		(void)__system_property_set("ctl.start", daemons[i]);
	}
	say("darwin-launcher: thermal: the phone given back to Android%s%s\n", ndaemons ? ": started again " : "",
	    ndaemons ? daemons[0] : "");
	return 0;
}
