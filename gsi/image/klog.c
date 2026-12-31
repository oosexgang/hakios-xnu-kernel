/*
 * Darwin gsi/image: the kernel's log into a file, for reading a GSI's boot after it -- from the phone's own system,
 * on a phone that keeps no log across a reboot (no pstore). /metadata is mounted from first-stage init on, and outlives
 * the reboot that a critical service's failure makes (doc/gsi/gsi-internals.md, "The GSI").
 *
 *   klog [-s] [-p] [-m COPY] -f FILE    from the first record the kernel still has, everything until the system stops:
 *                                       FILE up to 1 MB, then FILE.1 (FILE of the boot before goes to FILE.1 first)
 *   klog FILE COMMAND [ARGUMENT...]     COMMAND, then the kernel's log buffer into FILE, ending as COMMAND did
 *
 * For a phone nobody can reach with a root shell -- a GSI tried by someone else, who reports back (mkgsi.sh's
 * DARWIN_DEBUG=1 gives -s -p -m):
 *   -s  the log on the panel too, as it comes, until darwin-launcher takes the panel (it says so in the kernel's log: "darwin: darwin-launcher
 *       takes the panel") or the vendor's composer starts; and again when init reboots the phone, with why, until the
 *       end -- what a film of the screen shows, if nothing else does
 *   -p  into pstore at the reboot too (printk.always_kmsg_dump), and every message to the consoles (the console log
 *       level at 8) unless one of them is a serial line, which that would slow: `adb bugreport` takes pstore's from
 *       the phone's own system after, no root needed
 *   -m  a copy that adb's shell can read (0644), once COPY's directory can be made (once /data is there)
 *
 * While it runs, what processes write to /dev/kmsg is not rate-limited (kernel.printk_devkmsg = on): apexd and init
 * log there before logd, and the limit drops the very lines that say why a boot fails. darwin.rc starts klog -f;
 * mkgsi.sh makes init.rc start it before apexd-bootstrap, the first step of a boot that a GSI's APEXes can fail.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "display.h"
#include "screen.h"

#define LIMIT           (1 << 20)
#define COPY_LIMIT      (16 << 20)
#define TAKES_PANEL     "darwin: darwin-launcher takes the panel" /* (gsi/host/launcher.c writes it) */

static char devkmsg_was[32];
static volatile sig_atomic_t stopping;

static void
on_term(int sig)
{
	(void)sig;
	stopping = 1;
}

static void
devkmsg_on(void)
{
	int fd = open("/proc/sys/kernel/printk_devkmsg", O_RDWR | O_CLOEXEC);
	if (fd >= 0) {
		ssize_t r = read(fd, devkmsg_was, sizeof(devkmsg_was) - 1);
		devkmsg_was[r > 0 ? r : 0] = 0;
		if (pwrite(fd, "on\n", 3, 0) < 0) {
			devkmsg_was[0] = 0;
		}
		close(fd);
	}
}

static void
devkmsg_back(void)
{
	int fd = open("/proc/sys/kernel/printk_devkmsg", O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		if (devkmsg_was[0] != 0 && write(fd, devkmsg_was, strlen(devkmsg_was)) < 0) {
			devkmsg_was[0] = 0;
		}
		close(fd);
	}
}

static void
rotate(const char *file)
{
	char old[512];
	snprintf(old, sizeof(old), "%s.1", file);
	rename(file, old);
}

static int
open_log(const char *file)
{
	char dir[512];
	snprintf(dir, sizeof(dir), "%s", file);
	char *slash = strrchr(dir, '/');
	if (slash != NULL && slash != dir) {
		*slash = 0;
		mkdir(dir, 0700);
	}
	return open(file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
}

/* what is in file, after what is in to; room is for reading it. How much there was */
static off_t
append(int to, const char *file, char *room, size_t size)
{
	const int from = open(file, O_RDONLY | O_CLOEXEC);
	off_t all = 0;
	ssize_t r;

	while (from >= 0 && (r = read(from, room, size)) > 0 && write(to, room, (size_t)r) == r) {
		all += r;
	}
	if (from >= 0) {
		close(from);
	}
	return all;
}

/* the panel's state (-s), and the last lines, for showing them again when the panel is taken back */
static struct {
	int wanted, open, tries;
	struct display d;
	struct screen s;
	char stage[64], reboot[96];
	char last[SCREEN_ROWS_MAX][256];
	uint32_t color[SCREEN_ROWS_MAX];
	unsigned n;
	int dirty;
} panel;

static uint32_t
color_of(const char *t)
{
	static const char *const red[] = { "Reboot start", "shutdown_command", "reboot_on_failure", "Kernel panic", "Oops",
		"BUG:", "has crashed", "crashed 4 times", "Failed to mount", "failed to mount", "Unable to mount",
		"bootstrap-apexd", "killed by signal", "FATAL", "Fatal" };
	static const char *const yellow[] = { "fail", "Fail", "error", "Error", "denied", "nable to", "annot " };
	const char *st = strstr(t, "exited with status ");

	if (st != NULL && st[19] != '0') {
		return SCREEN_RED;
	}
	for (unsigned i = 0; i < sizeof(red) / sizeof(red[0]); i++) {
		if (strstr(t, red[i]) != NULL) {
			return SCREEN_RED;
		}
	}
	for (unsigned i = 0; i < sizeof(yellow) / sizeof(yellow[0]); i++) {
		if (strstr(t, yellow[i]) != NULL) {
			return SCREEN_YELLOW;
		}
	}
	if (strstr(t, "darwin") != NULL || strstr(t, "darwin-launcher") != NULL || strstr(t, "Darwin") != NULL) {
		return SCREEN_GREEN;
	}
	if (strstr(t, "processing action (") != NULL) {
		return SCREEN_CYAN;
	}
	return SCREEN_GRAY;
}

static void
panel_title(unsigned long long us)
{
	char title[256];

	if (panel.reboot[0] != 0) {
		snprintf(title, sizeof(title), "Darwin GSI: REBOOT (%s) at %llu.%llu s, stage %s", panel.reboot, us / 1000000,
		    us / 100000 % 10, panel.stage);
	} else {
		snprintf(title, sizeof(title), "Darwin GSI boot log: %llu.%llu s, stage %s", us / 1000000, us / 100000 % 10,
		    panel.stage);
	}
	if (panel.open) {
		screen_title(&panel.s, panel.reboot[0] != 0 ? SCREEN_RED : SCREEN_WHITE, title);
	}
}

static void kmsg_say(const char *what);

static void
panel_let_go(const char *to)
{
	char said[128];

	if (panel.open) {
		display_close(&panel.d);
		panel.open = 0;
		snprintf(said, sizeof(said), "darwin-klog: the panel let go, for %s\n", to);
		kmsg_say(said);
	}
}

static void
panel_take(void)
{
	if (panel.open || !panel.wanted || panel.tries >= 60 || access("/dev/dri/card0", F_OK) != 0) {
		return;
	}
	panel.tries++;
	if (display_open(&panel.d, "/dev/dri/card0", DISPLAY_DRM | DISPLAY_FBDEV) != 0) {
		return;
	}
	panel.open = 1;
	screen_init(&panel.s, &panel.d);
	char said[128];
	snprintf(said, sizeof(said), "darwin-klog: the panel taken (%ux%u, %u columns)\n", panel.d.width, panel.d.height,
	    panel.s.cols);
	kmsg_say(said);
	unsigned from = panel.n > SCREEN_ROWS_MAX ? panel.n - SCREEN_ROWS_MAX : 0;
	for (unsigned i = from; i < panel.n; i++) {
		screen_add(&panel.s, panel.color[i % SCREEN_ROWS_MAX], panel.last[i % SCREEN_ROWS_MAX]);
	}
	panel.dirty = 1;
}

/* a line of the log: kept for the panel, shown on it, and what it says about the panel's holders */
static void
panel_line(const char *line, const char *text, unsigned long long us)
{
	const uint32_t rgb = color_of(text);
	const char *p;

	snprintf(panel.last[panel.n % SCREEN_ROWS_MAX], sizeof(panel.last[0]), "%s", line);
	panel.color[panel.n++ % SCREEN_ROWS_MAX] = rgb;
	if ((p = strstr(text, "processing action (")) != NULL) {
		snprintf(panel.stage, sizeof(panel.stage), "%.*s", (int)strcspn(p + 19, ")"), p + 19);
	}
	if (strstr(text, TAKES_PANEL) != NULL) {
		panel.wanted = 0;
		panel_let_go("darwin-launcher");
	}
	if ((p = strstr(text, "init: starting service '")) != NULL && panel.reboot[0] == 0) {
		char name[96];
		snprintf(name, sizeof(name), "%.*s", (int)strcspn(p + 24, "'"), p + 24);
		if (strstr(name, "composer") != NULL || strstr(name, "hwc") != NULL) {
			panel.wanted = 0;
			panel_let_go(name);
		}
	}
	if ((p = strstr(text, "Reboot start, reason: ")) != NULL) {
		snprintf(panel.reboot, sizeof(panel.reboot), "%.*s", (int)strcspn(p + 22, ","), p + 22);
		panel.wanted = 1;
		panel.tries = 0;
	}
	if (panel.open) {
		screen_add(&panel.s, rgb, line);
		panel.dirty = 1;
	}
	panel_title(us);
}

static void
kmsg_say(const char *what)
{
	int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);

	if (fd >= 0) {
		if (write(fd, what, strlen(what)) < 0) {
			what = NULL;
		}
		close(fd);
	}
}

/* -p: the log into pstore at the reboot, and every message to the consoles if none is a serial line */
static void
to_pstore(void)
{
	char buf[1024], said[256];
	int fd = open("/sys/module/printk/parameters/always_kmsg_dump", O_WRONLY | O_CLOEXEC);
	int dump = fd >= 0 && write(fd, "Y", 1) == 1;
	int serial = 0;

	if (fd >= 0) {
		close(fd);
	}
	fd = open("/proc/consoles", O_RDONLY | O_CLOEXEC);
	ssize_t n = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;
	if (fd >= 0) {
		close(fd);
	}
	buf[n > 0 ? n : 0] = 0;
	for (char *l = buf; *l != 0; l = strchr(l, '\n') != NULL ? strchr(l, '\n') + 1 : l + strlen(l)) {
		if (strncmp(l, "pstore", 6) != 0 && strncmp(l, "ttynull", 7) != 0 && *l != '\n') {
			serial = 1;
		}
	}
	int level = 0;
	if (!serial) {
		fd = open("/proc/sys/kernel/printk", O_WRONLY | O_CLOEXEC);
		level = fd >= 0 && write(fd, "8", 1) == 1;
		if (fd >= 0) {
			close(fd);
		}
	}
	snprintf(said, sizeof(said), "darwin-klog: pstore: the log at the reboot %s; every message to the consoles %s\n",
	    dump ? "yes" : "no (printk.always_kmsg_dump)", serial ? "no: a serial console" : level ? "yes" : "no");
	kmsg_say(said);
}

/* Honor androidboot.selinux=permissive when user GSI init forced enforcing mode (hacki-oss-distributions). */
static void
honor_permissive(void)
{
	char cmdline[4096], buf[64];
	int fd = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return;
	}
	ssize_t n = read(fd, cmdline, sizeof(cmdline) - 1);
	close(fd);
	if (n <= 0) {
		return;
	}
	cmdline[n] = 0;
	const char *needle = "androidboot.selinux=permissive";
	const size_t nlen = strlen(needle);
	const char *hit = strstr(cmdline, needle);
	while (hit != NULL) {
		const int left_ok = hit == cmdline || hit[-1] == ' ' || hit[-1] == '\t' || hit[-1] == '\n';
		const char right = hit[nlen];
		const int right_ok = right == 0 || right == ' ' || right == '\t' || right == '\n';
		if (left_ok && right_ok) {
			break;
		}
		hit = strstr(hit + nlen, needle);
	}
	if (hit == NULL) {
		return;
	}
	fd = open("/sys/fs/selinux/enforce", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		snprintf(buf, sizeof(buf), "darwin-klog: selinux permissive open failed: %s\n", strerror(errno));
		kmsg_say(buf);
		return;
	}
	char cur = 0;
	if (read(fd, &cur, 1) == 1 && cur == '1') {
		if (pwrite(fd, "0", 1, 0) == 1) {
			kmsg_say("darwin-klog: selinux set permissive (androidboot.selinux=permissive)\n");
		} else {
			snprintf(buf, sizeof(buf), "darwin-klog: selinux permissive write failed: %s\n", strerror(errno));
			kmsg_say(buf);
		}
	}
	close(fd);
}

/* /dev/kmsg's records ("PRIORITY,SEQ,MICROSECONDS,FLAGS;TEXT", continuation lines after) as dmesg prints them */
static int
follow(const char *file, int screen, int pstore, const char *copy)
{
	static char rec[8192], line[8400];
	int in = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (in < 0) {
		return 1;
	}
	honor_permissive();
	struct sigaction sa = { .sa_handler = on_term }; /* no SA_RESTART: a signal ends the wait */
	sigaction(SIGTERM, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	devkmsg_on();
	rotate(file);
	int out = open_log(file), cp = -1;
	off_t size = 0, cp_size = 0;
	int turned = 0;                 /* whether FILE.1 is this boot's too */
	struct timespec last = { 0 }, drawn = { 0 }, tried = { 0 };
	unsigned long long us = 0;

	panel.wanted = screen;
	snprintf(panel.stage, sizeof(panel.stage), "-");
	snprintf(line, sizeof(line), "darwin-klog: the kernel's log into %s%s%s%s\n", file, screen ? ", on the panel" : "",
	    copy != NULL ? ", copied to " : "", copy != NULL ? copy : "");
	kmsg_say(line);
	if (pstore) {
		to_pstore();
	}
	/* (on a SIGTERM -- init stopping everything to reboot -- it goes on while it shows why on the panel) */
	while (!stopping || (screen && (panel.open || panel.wanted))) {
		struct pollfd pfd = { .fd = in, .events = POLLIN };
		(void)poll(&pfd, 1, panel.open || panel.wanted ? 100 : 1000);
		for (;;) {
			ssize_t n = read(in, rec, sizeof(rec) - 1);
			if (n < 0) {
				if (errno == EPIPE) {
					continue; /* overwritten before it was read */
				}
				break;    /* EAGAIN: no more now; EINTR: a signal */
			}
			rec[n] = 0;
			char *text = strchr(rec, ';');
			char *comma = strchr(rec, ',');
			if (comma != NULL) {
				comma = strchr(comma + 1, ',');
			}
			if (comma != NULL) {
				us = strtoull(comma + 1, NULL, 10);
			}
			text = text != NULL ? text + 1 : rec;
			char *nl = strchr(text, '\n');
			if (nl != NULL) {
				*nl = 0;
			}
			int k = snprintf(line, sizeof(line), "[%5llu.%06llu] %s\n", us / 1000000, us % 1000000, text);
			if (k > (int)sizeof(line) - 1) {
				k = (int)sizeof(line) - 1;
			}
			if (out < 0 || size + k > LIMIT) {
				if (out >= 0) {
					fsync(out);
					close(out);
					rotate(file);
					turned = 1;
				}
				out = open_log(file);
				size = 0;
			}
			if (out >= 0 && write(out, line, (size_t)k) == k) {
				size += k;
			}
			if (cp >= 0 && cp_size + k <= COPY_LIMIT && write(cp, line, (size_t)k) == k) {
				cp_size += k;
			}
			if (screen) {
				line[k - 1] = 0;
				panel_line(line, text, us);
			}
		}
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		long since_sync = (now.tv_sec - last.tv_sec) * 1000 + (now.tv_nsec - last.tv_nsec) / 1000000;
		long since_draw = (now.tv_sec - drawn.tv_sec) * 1000 + (now.tv_nsec - drawn.tv_nsec) / 1000000;
		long since_try = (now.tv_sec - tried.tv_sec) * 1000 + (now.tv_nsec - tried.tv_nsec) / 1000000;
		/* to the disk often: a failed boot ends in a reboot, perhaps without a sync */
		if (since_sync >= 200) {
			if (out >= 0) {
				fsync(out);
			}
			if (cp >= 0) {
				fsync(cp);
			}
			last = now;
		}
		if (since_try >= 1000) {
			tried = now;
			if (copy != NULL && cp < 0) {
				char dir[512];
				snprintf(dir, sizeof(dir), "%s", copy);
				char *slash = strrchr(dir, '/');
				if (slash != NULL && slash != dir) {
					*slash = 0;
					/* (0755 whatever the umask -- init gives its services 077, and a directory of 0700 is
					 * closed to adb's shell; also one an earlier image made so) */
					mkdir(dir, 0755);
					chmod(dir, 0755);
				}
				cp = open(copy, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
				if (cp >= 0) {
					/* (what the files have so far of this boot, then the rest as it comes) */
					fchmod(cp, 0644);
					if (out >= 0) {
						fsync(out);
					}
					if (turned) {
						char old[512];
						snprintf(old, sizeof(old), "%s.1", file);
						cp_size += append(cp, old, rec, sizeof(rec));
					}
					cp_size += append(cp, file, rec, sizeof(rec));
				}
			}
			if (screen) {
				panel_take();
			}
		}
		if (panel.open && panel.dirty && since_draw >= 100) {
			panel_title(us);
			screen_draw(&panel.s);
			panel.dirty = 0;
			drawn = now;
		}
	}
	if (out >= 0) {
		fsync(out);
	}
	devkmsg_back();
	return stopping ? 0 : 1;
}

int
main(int argc, char **argv)
{
	int status = 0;
	char tail[256], how[64];

	if (argc > 1 && argv[1][0] == '-') {
		const char *file = NULL, *copy = NULL;
		int screen = 0, pstore = 0, opt;
		while ((opt = getopt(argc, argv, "f:spm:")) != -1) {
			switch (opt) {
			case 'f': file = optarg; break;
			case 's': screen = 1; break;
			case 'p': pstore = 1; break;
			case 'm': copy = optarg; break;
			default: file = NULL; optind = argc + 1; break;
			}
		}
		if (file != NULL && optind == argc) {
			return follow(file, screen, pstore, copy);
		}
		argc = 0;
	}
	if (argc < 3) {
		fputs("usage: klog [-s] [-p] [-m COPY] -f FILE\n       klog FILE COMMAND [ARGUMENT...]\n", stderr);
		return 2;
	}
	devkmsg_on();
	pid_t pid = fork();
	if (pid == 0) {
		execv(argv[2], argv + 2);
		_exit(127);
	}
	while (pid > 0 && waitpid(pid, &status, 0) < 0 && errno == EINTR) {
	}
	devkmsg_back();

	int size = klogctl(10 /* SYSLOG_ACTION_SIZE_BUFFER */, NULL, 0);
	char *buf = size > 0 ? malloc((size_t)size) : NULL;
	int n = buf != NULL ? klogctl(3 /* SYSLOG_ACTION_READ_ALL */, buf, size) : -1;
	const char *why = n < 0 ? strerror(errno) : "ok";
	if (pid < 0) {
		snprintf(how, sizeof(how), "did not start");
	} else if (WIFEXITED(status)) {
		snprintf(how, sizeof(how), "exited with %d", WEXITSTATUS(status));
	} else {
		snprintf(how, sizeof(how), "was killed by signal %d", WTERMSIG(status));
	}
	snprintf(tail, sizeof(tail), "\nklog: %s %s (klogctl: %s)\n", argv[2], how, why);
	rotate(argv[1]);
	int fd = open_log(argv[1]);
	if (fd >= 0) {
		if (n > 0 && write(fd, buf, (size_t)n) < 0) {
			n = 0;
		}
		if (write(fd, tail, strlen(tail)) < 0) {
			n = 0;
		}
		fsync(fd);
		close(fd);
	}
	if (pid < 0) {
		return 127;
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
