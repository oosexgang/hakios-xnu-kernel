/*
 * The process that keeps an Android phone cool under darwin-launcher (gsi/host/thermal.c), compiled as it is, on a
 * phone made of
 * files: two groups of cores, the SoC's sensors and others, a cooling device the vendor's daemon left on, a panel's light.
 * Each time it has looked, the test looks at what it wrote, and says how warm it is next.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <sys/system_properties.h>

#include "say.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static char said[8192];

void
say(const char *format, ...)
{
	const size_t at = strlen(said);
	va_list ap;

	va_start(ap, format);
	vsnprintf(said + at, sizeof(said) - at, format, ap);
	va_end(ap);
}

void
say_to_kmsg(void)
{
}

/* ---- the phone's files ---- */

static char root[256];

static const char *
phones(const char *path)
{
	static char where[4][512];
	static unsigned next;
	char *const to = where[next++ % 4];

	snprintf(to, sizeof(where[0]), "%s%s", strncmp(path, "/sys/", 5) == 0 ? root : "", path);
	return to;
}

static void
put(const char *path, const char *text)
{
	char full[512];

	snprintf(full, sizeof(full), "%s", phones(path));
	for (char *c = full + strlen(root) + 1; (c = strchr(c, '/')) != NULL; c++) {
		*c = 0;
		(void)mkdir(full, 0755);
		*c = '/';
	}
	FILE *const f = fopen(full, "w");
	if (f == NULL || fputs(text, f) < 0 || fclose(f) != 0) {
		perror(full);
		exit(2);
	}
}

static char *
get(const char *path)
{
	static char text[4][256];
	static unsigned next;
	char *const to = text[next++ % 4];
	FILE *const f = fopen(phones(path), "r");

	to[0] = 0;
	if (f != NULL) {
		(void)!fgets(to, sizeof(text[0]), f);
		to[strcspn(to, "\n")] = 0;
		fclose(f);
	}
	return to;
}
#define NUMBER(path)    ((unsigned)strtoul(get(path), NULL, 10))

#define CPUFREQ         "/sys/devices/system/cpu/cpufreq/"
#define SMALL_MAX       CPUFREQ "policy0/scaling_max_freq"
#define BIG_MAX         CPUFREQ "policy4/scaling_max_freq"
#define LIGHT           "/sys/class/backlight/panel0-backlight/brightness"
#define LED_LIGHT       "/sys/class/leds/lcd-backlight/brightness"
#define HOT             "/sys/class/thermal/thermal_zone0/temp"
#define COOLING         "/sys/class/thermal/cooling_device0/cur_state"

static void
phone(void)
{
	static const char *const zones[][2] = { { "cpu-1-0-usr", "50000" }, { "cpu-1-0-step", "99000" }, { "gpuss-0-usr", "48000" },
		{ "skin-therm-usr", "99000" }, { "battery", "99000" }, { "modem-lte-sub6-pa1", "99000" } };

	put(CPUFREQ "policy0/scaling_available_frequencies", "300000 691200 1190400 1516800 1804800 \n");
	put(CPUFREQ "policy0/cpuinfo_max_freq", "1804800\n");
	put(SMALL_MAX, "1516800\n");
	put(CPUFREQ "policy0/related_cpus", "0 1 2 3\n");
	put(CPUFREQ "policy4/scaling_available_frequencies", "2400000 1900800 1651200 1324800 1056000 691200 2600000\n");
	put(CPUFREQ "policy4/cpuinfo_max_freq", "2400000\n");
	put(BIG_MAX, "1651200\n");
	put(CPUFREQ "policy4/related_cpus", "4 5 6 7\n");
	for (int cpu = 1; cpu < 8; cpu++) {
		char path[96];

		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/online", cpu);
		put(path, "1\n");
	}
	for (unsigned i = 0; i < sizeof(zones) / sizeof(zones[0]); i++) {
		char path[96];

		snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%u/type", i);
		put(path, zones[i][0]);
		snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%u/temp", i);
		put(path, zones[i][1]);
	}
	put("/sys/class/thermal/cooling_device0/type", "thermal-cpufreq-4\n");
	put(COOLING, "3\n");
	put("/sys/class/thermal/cooling_device1/type", "wlan\n");
	put("/sys/class/thermal/cooling_device1/cur_state", "2\n");
}

/* ---- init's services ---- */

struct prop_info {
	char name[PROP_NAME_MAX + 16], value[PROP_VALUE_MAX];
};
static struct prop_info services[] = {
	{ "init.svc.mi_thermald", "running" }, { "init.svc.vendor.thermal-hal", "running" },
	{ "init.svc.vendor.thermal.symlinks", "running" }, { "init.svc.thermal-engine", "stopped" }, { "ro.board", "thermal" },
};
#define SERVICES        (sizeof(services) / sizeof(services[0]))

int
__system_property_get(const char *name, char *value)
{
	for (unsigned i = 0; i < SERVICES; i++) {
		if (strcmp(services[i].name, name) == 0) {
			return (int)strlen(strcpy(value, services[i].value));
		}
	}
	return 0;
}

int
__system_property_set(const char *name, const char *value)
{
	for (unsigned i = 0; i < SERVICES; i++) {
		if (strcmp(services[i].name + strlen("init.svc."), value) == 0) {
			strcpy(services[i].value, strcmp(name, "ctl.stop") == 0 ? "stopped" : "running");
		}
	}
	return 0;
}

int
__system_property_foreach(void (*each)(const prop_info *pi, void *cookie), void *cookie)
{
	for (unsigned i = 0; i < SERVICES; i++) {
		each(&services[i], cookie);
	}
	return 0;
}

void
__system_property_read_callback(const prop_info *pi, void (*callback)(void *cookie, const char *name, const char *value,
    uint32_t serial), void *cookie)
{
	callback(cookie, pi->name, pi->value, 0);
}

/* ---- Linux, as thermal.c asks it ---- */

static bool refuses;                    /* the big cores' limit takes nothing */
static int big_fd = -1;

static int
fake_open(const char *path, int flags)
{
	/* (a policy whose cores are all offline says nothing) */
	if (strstr(path, "policy4/scaling_available") != NULL && NUMBER("/sys/devices/system/cpu/cpu4/online") == 0) {
		errno = EBUSY;
		return -1;
	}
	const int fd = open(phones(path), flags | (flags & O_WRONLY ? O_TRUNC : 0));
	if (strcmp(path, BIG_MAX) == 0 && (flags & O_WRONLY)) {
		big_fd = fd;
	}
	return fd;
}

static ssize_t
fake_pwrite(int fd, const void *text, size_t n, off_t where)
{
	if (refuses && fd == big_fd) {
		errno = EINVAL;
		return -1;
	}
	(void)ftruncate(fd, 0);
	return pwrite(fd, text, n, where);
}

static int
pipe2(int fds[2], int flags)
{
	(void)flags;
	return pipe(fds);
}

static bool (*scene)(unsigned look);    /* false: darwin-launcher is gone */
static unsigned looks_done;

static int
fake_poll(int ms)
{
	CHECK(ms == 1000, "%d ms between looks", ms);
	return scene(looks_done++) && failures == 0 ? 0 : 1;
}

#define open(path, flags)       fake_open(path, flags)
#define opendir(path)           opendir(phones(path))
#define access(path, how)       access(phones(path), how)
#define pwrite(fd, p, n, off)   fake_pwrite(fd, p, n, off)
#define poll(p, n, ms)          ((void)(p), fake_poll(ms))
#define usleep(us)              ((void)(us))
#include "../gsi/host/thermal.c"
#undef open
#undef opendir
#undef access
#undef pwrite
#undef poll

/* ---- what happens ---- */

static bool
warms_and_cools(unsigned look)
{
	static const struct { const char *temp; unsigned small, big, light; } then[] = {
		{ "50000", 1804800, 2400000, 1000 },    /* (as it was put; after the look) */
		{ "69900", 1804800, 2400000, 1000 },
		{ "70000", 1516800, 1900800, 867 },     /* a row a look */
		{ "65000", 1516800, 1900800, 867 },     /* (between the two: it stays) */
		{ "71", 1190400, 1651200, 734 },        /* (a driver that says degrees) */
		{ "50000", 1516800, 1900800, 867 },
		{ "95000", 1190400, 1324800, 600 },     /* all the way, never under the floor */
		{ "62000", 1190400, 1651200, 734 },
		{ "", 1190400, 1651200, 734 },          /* silent: nothing given back though the others are cool */
		{ "62000", 1516800, 1900800, 867 },
		{ "62000", 1804800, 2400000, 1000 },
		{ "99000", 1190400, 1324800, 600 },
	};
	const unsigned n = sizeof(then) / sizeof(then[0]);

	if (look == 0) {
		CHECK(strcmp(services[0].value, "stopped") == 0, "the vendor's daemon");
		CHECK(strcmp(services[1].value, "running") == 0 && strcmp(services[2].value, "running") == 0, "the HAL's");
		CHECK(NUMBER(COOLING) == 0 && NUMBER("/sys/class/thermal/cooling_device1/cur_state") == 2, "the cooling devices");
		CHECK(strstr(said, "2 sensors of the SoC, 2 groups") != NULL, "%s", said);
	}
	CHECK(NUMBER(SMALL_MAX) == then[look].small && NUMBER(BIG_MAX) == then[look].big, "look %u at %s: %u and %u", look,
	    then[look].temp, NUMBER(SMALL_MAX), NUMBER(BIG_MAX));
	CHECK(NUMBER(LIGHT) == then[look].light, "look %u: the light %u", look, NUMBER(LIGHT));
	if (look + 1 == n) {
		return false;
	}
	put(HOT, then[look + 1].temp);
	return true;
}

static void
given_back(void)
{
	CHECK(NUMBER(SMALL_MAX) == 1804800 && NUMBER(BIG_MAX) == 2400000 && NUMBER(LIGHT) == 1000, "given back: %u, %u, %u",
	    NUMBER(SMALL_MAX), NUMBER(BIG_MAX), NUMBER(LIGHT));
	CHECK(strcmp(services[0].value, "running") == 0 && strcmp(services[3].value, "stopped") == 0, "the daemons");
}

/* Darwin's slider and its display off, while the phone is hot */
static bool
light_is_darwins(unsigned look)
{
	static const struct { const char *temp, *wished; unsigned light; } then[] = {
		{ "50000", NULL, 1000 }, { "50000", "100", 100 },
		{ "95000", NULL, 60 },                  /* not 600, which is brighter than what is asked */
		{ "95000", "500", 300 }, { "95000", "0", 0 }, { "95000", "200", 120 }, { "95000", "1", 1 }, { "95000", "300", 180 },
		{ "50000", NULL, 220 }, { "50000", "80", 69 }, { "50000", NULL, 80 }, { "50000", "700", 700 },
	};

	CHECK(NUMBER(LIGHT) == then[look].light, "look %u: the light %u, not %u", look, NUMBER(LIGHT), then[look].light);
	if (look + 1 == sizeof(then) / sizeof(then[0])) {
		return false;
	}
	put(HOT, then[look + 1].temp);
	if (then[look + 1].wished != NULL) {
		put(LIGHT, then[look + 1].wished);
	}
	return true;
}

static bool
hot(unsigned look)
{
	put(HOT, "96000");
	return look < 2;
}

static bool
led_at_most(unsigned look)
{
	CHECK(look == 0 || NUMBER(LED_LIGHT) == 120, "the LED's light %u", NUMBER(LED_LIGHT));
	return hot(look);
}

static bool
big_at_floor(unsigned look)
{
	CHECK(look == 0 || NUMBER(BIG_MAX) == 1324800, "the big cores at %u", NUMBER(BIG_MAX));
	return hot(look);
}

static bool
only_looks(unsigned look)
{
	CHECK(NUMBER(SMALL_MAX) == 1804800 && NUMBER(BIG_MAX) == 2400000 && NUMBER(LIGHT) == 1000, "thermal=1 held back");
	return hot(look);
}

static void
run(const char *what, bool (*of)(unsigned), void (*made)(void), void (*after)(void), char *arg)
{
	int status = -1;
	char remove[300];

	snprintf(root, sizeof(root), "%s", "/tmp/gsi_thermal_test.XXXXXX");
	if (mkdtemp(root) == NULL) {
		perror(root);
		exit(2);
	}
	fflush(NULL);
	const pid_t pid = fork();       /* (the process's own state is made once) */
	if (pid == 0) {
		failures = 0;
		if (dup2(open("/dev/null", O_RDONLY), TH_FD) != TH_FD) {
			_exit(2);
		}
		phone();
		if (made != NULL) {
			made();
		} else {
			put(LIGHT, "1000\n");
		}
		scene = of;
		CHECK(thermal_main(arg != NULL, &arg) == 0, "its end");
		if (after != NULL) {
			after();
		}
		if (failures != 0) {
			fprintf(stderr, "%s\n", said);
		}
		fflush(NULL);
		_exit(failures != 0);
	}
	waitpid(pid, &status, 0);
	snprintf(remove, sizeof(remove), "rm -r '%s'", root);
	(void)!system(remove);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "%s: %s %d", what, WIFSIGNALED(status) ? "signal" : "status",
	    WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
}

static void
made_refusing(void)
{
	put(LIGHT, "1000\n");
	refuses = true;
}

static void
daemon_again(void)
{
	CHECK(strcmp(services[0].value, "running") == 0, "the vendor's daemon was not started again");
	CHECK(NUMBER(SMALL_MAX) == 1804800, "the small cores at %u", NUMBER(SMALL_MAX));
}

static void
made_offline(void)
{
	put(LIGHT, "1000\n");
	for (int cpu = 4; cpu < 8; cpu++) {
		char path[96];

		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/online", cpu);
		put(path, "0\n");
	}
}

static void
made_with_led(void)
{
	put("/sys/class/leds/flashlight/brightness", "0\n");
	put(LED_LIGHT, "200\n");
}

static void
led_given_back(void)
{
	CHECK(NUMBER(LED_LIGHT) == 200 && NUMBER("/sys/class/leds/flashlight/brightness") == 0, "the LED's light %u", NUMBER(LED_LIGHT));
}

int
main(void)
{
	run("a phone that warms and cools", warms_and_cools, NULL, given_back, NULL);
	run("trip points that make no sense", warms_and_cools, NULL, given_back, "th_trip=1300");
	run("a limit that is refused", hot, made_refusing, daemon_again, NULL);
	run("cores the daemon took offline", big_at_floor, made_offline, given_back, NULL);
	run("the light is Darwin's too", light_is_darwins, NULL, NULL, NULL);
	run("a panel lit by an LED driver", led_at_most, made_with_led, led_given_back, NULL);
	run("thermal=1", only_looks, NULL, given_back, "thermal=1");
	fprintf(stderr, "gsi_thermal_test: %s\n", failures ? "FAILED" : "ok");
	return failures != 0;
}
