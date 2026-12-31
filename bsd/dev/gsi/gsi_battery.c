/*
 * Darwin GSI: the phone's battery, as Linux's power supply class has it (/sys/class/power_supply), for Darwin's
 * power source (bsd/dev/board/battery.c darwin_battery_report(), iokit/Kernel/BoardBattery.cpp).
 *
 * Every phone's Android reads its battery there -- its health HAL does -- whatever the fuel gauge: a supply of the type
 * "Battery" (named "battery" on nearly every phone) with its capacity, voltage, current, temperature, status and the
 * rest, and supplies of the types "USB", "Mains", "Wireless" and their kin whose "online" says whether a charger is
 * there. So does this file, from a thread of the kernel's, every 5 s, reading the files themselves (the kernel runs in
 * a process of that Linux's, and the GSI's SELinux domain for it is permissive).
 *
 * What the files hold follows the class's documentation (Documentation/ABI/testing/sysfs-class-power): microvolts,
 * microamperes, microampere-hours, tenths of a degree. Which way a current goes is not fixed there, and phones differ:
 * the sign is learnt from the status, a current while "Charging" goes into the battery, and one while "Discharging"
 * out of it; until one of those has been seen with a current worth the name, a phone's current is taken as more than 0
 * going out (Qualcomm's and MediaTek's gauges). A voltage below 10000 is taken for millivolts, as some drivers give it.
 *
 * Boot-arg gsi_battery=0: not read (Darwin then has no battery, as on a phone without one).
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>
#include <sys/board/battery.h>

extern long gsi_linux_syscall(long nr, long a, long b, long c, long d, long e, long f);
void darwin_gsi_battery_init(void);

/* Linux's (arm64) */
#define LNX_getdents64          61
#define LNX_openat              56
#define LNX_close               57
#define LNX_read                63
#define LNX_AT_FDCWD            (-100)
#define LNX_O_RDONLY            0
#define LNX_O_DIRECTORY         040000
#define LNX_O_CLOEXEC           02000000

#define CLASS                   "/sys/class/power_supply/"
#define SUPPLIES_MOST           12

static char battery_dir[96];                    /* the supply of the type "Battery" */
static char external_dir[SUPPLIES_MOST][96];    /* those whose "online" says a charger is there */
static unsigned external_count;
static int current_sign;                        /* 1: the files' current is more than 0 into the battery; -1 out of it;
                                                 * 0: not learnt yet (taken as -1) */
static uint64_t reads, said_at, say_every;

/* the file DIR/NAME, its first line, without its end; false where there is none */
static bool
read_line(const char *dir, const char *name, char *out, unsigned room)
{
	char path[160];
	long fd, n;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	fd = gsi_linux_syscall(LNX_openat, LNX_AT_FDCWD, (long)path, LNX_O_RDONLY | LNX_O_CLOEXEC, 0, 0, 0);
	if (fd < 0) {
		return false;
	}
	n = gsi_linux_syscall(LNX_read, fd, (long)out, room - 1, 0, 0, 0);
	gsi_linux_syscall(LNX_close, fd, 0, 0, 0, 0, 0);
	if (n <= 0) {
		return false;
	}
	out[n] = 0;
	for (long i = 0; i < n; i++) {
		if (out[i] == '\n') {
			out[i] = 0;
			break;
		}
	}
	return true;
}

static bool
read_number(const char *dir, const char *name, long long *v)
{
	char line[32];
	const char *p = line;
	long long n = 0;
	bool negative = false, digits = false;

	if (!read_line(dir, name, line, sizeof(line))) {
		return false;
	}
	while (*p == ' ') {
		p++;
	}
	if (*p == '-' || *p == '+') {
		negative = *p++ == '-';
	}
	for (; *p >= '0' && *p <= '9'; p++) {
		n = n * 10 + (*p - '0');
		digits = true;
	}
	*v = negative ? -n : n;
	return digits;
}

static int
status_of(const char *s)
{
	return strcmp(s, "Charging") == 0 ? 1 : strcmp(s, "Discharging") == 0 ? 2 : strcmp(s, "Not charging") == 0 ? 3 :
	       strcmp(s, "Full") == 0 ? 4 : 0;
}

/* Linux's POWER_SUPPLY_USB_TYPE_*, from the word in brackets of "usb_type" ("Unknown SDP [DCP] CDP ...") */
static int
usb_type_of(const char *s)
{
	static const char *const names[] = { "Unknown", "SDP", "DCP", "CDP", "ACA", "C", "PD", "PD_DRP", "PD_PPS",
		                             "BrickID" };
	const char *open = strchr(s, '['), *close = open != NULL ? strchr(open, ']') : NULL;

	if (open == NULL || close == NULL) {
		return 0;
	}
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (strlen(names[i]) == (size_t)(close - open - 1) && strncmp(open + 1, names[i], close - open - 1) == 0) {
			return (int)i;
		}
	}
	return 0;
}

/* which supplies there are: the battery, and the chargers */
static bool
find_supplies(void)
{
	char entries[4096];
	long dir = gsi_linux_syscall(LNX_openat, LNX_AT_FDCWD, (long)CLASS, LNX_O_RDONLY | LNX_O_DIRECTORY | LNX_O_CLOEXEC,
	    0, 0, 0), n;

	if (dir < 0) {
		printf("gsi-battery: %s: %ld: no battery\n", CLASS, -dir);
		return false;
	}
	while ((n = gsi_linux_syscall(LNX_getdents64, dir, (long)entries, sizeof(entries), 0, 0, 0)) > 0) {
		for (long at = 0; at < n;) {
			/* (struct linux_dirent64: ino 8, off 8, reclen 2, type 1, name) */
			const uint16_t reclen = *(const uint16_t *)(const void *)(entries + at + 16);
			const char *name = entries + at + 19;
			char path[96], type[32];

			at += reclen;
			if (name[0] == '.' || reclen == 0) {
				continue;
			}
			snprintf(path, sizeof(path), "%s%s", CLASS, name);
			if (!read_line(path, "type", type, sizeof(type))) {
				continue;
			}
			if (strcmp(type, "Battery") == 0) {
				/* ("battery" before any other: phones list their gauge's own and the charger's battery too) */
				if (battery_dir[0] == 0 || strcmp(name, "battery") == 0) {
					strlcpy(battery_dir, path, sizeof(battery_dir));
				}
			} else if (external_count < SUPPLIES_MOST && (strncmp(type, "USB", 3) == 0 || strcmp(type, "Mains") == 0 ||
			    strcmp(type, "Wireless") == 0)) {
				char online[8];

				if (read_line(path, "online", online, sizeof(online))) {
					strlcpy(external_dir[external_count++], path, sizeof(external_dir[0]));
				}
			}
		}
	}
	gsi_linux_syscall(LNX_close, dir, 0, 0, 0, 0, 0);
	if (battery_dir[0] == 0) {
		printf("gsi-battery: none of %s is a battery: no battery\n", CLASS);
		return false;
	}
	printf("gsi-battery: %s, and %u chargers' supplies\n", battery_dir, external_count);
	return true;
}

static void
look(void)
{
	struct darwin_battery_state b;
	long long v;
	char line[64];
	int usb_type = 0;
	long long usb_uv = 0, usb_ua = 0;

	bzero(&b, sizeof(b));
	b.minutes_to_empty = b.minutes_to_full = -1;
	b.present = !read_number(battery_dir, "present", &v) || v != 0;
	b.percent_hundredths = read_number(battery_dir, "capacity", &v) ? (int32_t)(v * 100) : -1;
	if (read_number(battery_dir, "voltage_now", &v)) {
		b.voltage_uv = (int32_t)(v > 0 && v < 10000 ? v * 1000 : v);
	}
	b.temperature_hundredths = read_number(battery_dir, "temp", &v) ? (int32_t)(v * 10) : 2500;
	b.status = read_line(battery_dir, "status", line, sizeof(line)) ? status_of(line) : 0;
	for (unsigned i = 0; i < external_count; i++) {
		if (read_number(external_dir[i], "online", &v) && v != 0) {
			b.external = 1;
			if (usb_type == 0 && read_line(external_dir[i], "usb_type", line, sizeof(line))) {
				usb_type = usb_type_of(line);
			}
			if (usb_uv == 0 && read_number(external_dir[i], "voltage_now", &v)) {
				usb_uv = v;
			}
			if (usb_ua == 0 && (read_number(external_dir[i], "current_now", &v) ||
			    read_number(external_dir[i], "input_current_now", &v)) && v > 0) {
				usb_ua = v;
			}
		}
	}
	if (b.status == 1 || b.status == 4) {
		b.external = 1;         /* (a gauge that says it charges has a charger, whatever the chargers' supplies say) */
	}
	if (read_number(battery_dir, "current_now", &v)) {
		/* the sign, learnt once (see above): only from a current worth the name, 50 mA either way */
		if (current_sign == 0 && (v > 50000 || v < -50000) && (b.status == 1 || b.status == 2)) {
			current_sign = (v > 0) == (b.status == 1) ? 1 : -1;
			printf("gsi-battery: the current read is more than 0 %s the battery\n", current_sign > 0 ? "into" : "out of");
		}
		b.current_ua = (int32_t)(current_sign > 0 ? v : -v);
	}
	if (read_number(battery_dir, "charge_counter", &v) && v > 0) {
		b.charge_uah = (int32_t)v;
	}
	if (read_number(battery_dir, "charge_full", &v) && v > 0) {
		b.full_uah = (int32_t)v;
	}
	if (read_number(battery_dir, "charge_full_design", &v) && v > 0) {
		b.design_uah = (int32_t)v;
	}
	if (read_number(battery_dir, "cycle_count", &v) && v > 0) {
		b.cycles = (int32_t)v;
	}
	b.usb_type = b.external ? (usb_type != 0 ? usb_type : 2) : 0;
	b.usb_voltage_uv = (int32_t)usb_uv;
	b.usb_current_ua = (int32_t)usb_ua;
	if (b.percent_hundredths < 0) {
		return;                 /* (no capacity: nothing worth telling Darwin) */
	}
	reads++;
	darwin_battery_report(&b);
	if (say_every == 0) {
		nanoseconds_to_absolutetime(600ULL * NSEC_PER_SEC, &say_every);         /* (every 10 minutes, a line) */
	}
	if (reads == 1 || mach_absolute_time() - said_at > say_every) {
		said_at = mach_absolute_time();
		printf("gsi-battery: %d%%, %d mV, %d mA, %d.%d C, status %d, charger %d (type %d), %d of %d mAh (%llu reads)\n",
		    b.percent_hundredths / 100, b.voltage_uv / 1000, b.current_ua / 1000, b.temperature_hundredths / 100,
		    (b.temperature_hundredths % 100) / 10, b.status, b.external, b.usb_type, b.charge_uah / 1000, b.full_uah / 1000,
		    reads);
	}
}

static void
battery_runs(__unused void *parameter, __unused wait_result_t result)
{
	for (;;) {
		look();
		delay_for_interval(5000, NSEC_PER_MSEC);
	}
}

void
darwin_gsi_battery_init(void)
{
	uint32_t wanted = 1;
	thread_t thread;

	PE_parse_boot_argn("gsi_battery", &wanted, sizeof(wanted));
	if (!wanted || !find_supplies()) {
		return;
	}
	if (kernel_thread_start(battery_runs, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "gsi-battery");
		thread_deallocate(thread);
	}
}
