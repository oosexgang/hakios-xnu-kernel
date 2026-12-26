/*
 * darwin-installer: what a phone shows when this system has no iOS on it yet (gsi/image/start.sh runs it before darwin-launcher,
 * doc/gsi/setup.md): a Wi-Fi network is chosen, and darwin-setup makes iOS's volume out of Apple's own IPSW while the panel shows how
 * far it is. It ends with 0 when iOS is there, with 1 when it could not be shown (its log says why), with 2 to turn the phone
 * off.
 *
 *   darwin-installer HERE DIR NETWORK
 *
 * HERE: where darwin-setup, recipe and sums are. DIR: where iOS goes; an IPSW there already (restore.ipsw) is used instead of
 * the network. NETWORK: the file darwin-wifid reads the network to join from, which iOS then joins by itself too.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>
#include <arpa/inet.h>

#include "display.h"
#include "input.h"
#include "net.h"
#include "ui.h"

#define say(...)        fprintf(stderr, "darwin-installer: " __VA_ARGS__)
#define WIFID           "/system/bin/darwin-wifid"
#define FETCH_DEX       "/system/framework/darwin-fetch.dex"
#define INPUTS          8
#define TRIES           5       /* (of darwin-setup's, each after a wait, before the panel says that it failed) */

static struct display panel;
static struct ui ui;
static struct net net = { .fd = -1 };
static struct input_dev inputs[INPUTS];
static int ninputs;
static const char *here, *dir, *network_file;
static char ipsw[512];                          /* a file; empty: Apple's server */

/* darwin-setup while it runs */
static struct {
	pid_t pid;                              /* 0: it does not */
	int out, err;
	char line[128], said[400];              /* the output's line so far; the last it said on the error's */
	int line_n, said_n;
	bool said_whole;
	int stage, failed;                      /* (failed: how often without getting further) */
	double failed_at;
	double part;                            /* of the stage, 0 to 1 */
	uint64_t again;                         /* when to start it again; 0: not waited for */
	uint64_t since;                         /* when the part counted from was reached, for the time left */
	double from;
} work;
static bool downloaded;
static uint64_t wanted;

/* how much of the whole each stage is, of a thousand: the two images, the two small members, the changes, the comparison */
static const int share[] = { 0, 600, 250, 5, 5, 80, 60 };

static void
draw(void)
{
	ui_draw(&ui);
	for (int y = 0; y < ui.h; y++) {
		display_row(&panel, (uint32_t)y, 0, ui.px + (size_t)y * (size_t)ui.w, (uint32_t)ui.w);
	}
	display_flush(&panel);
}

static void
show(enum ui_screen screen, const char *title, const char *text)
{
	ui.screen = screen;
	ui.held = UI_NONE;
	snprintf(ui.title, sizeof(ui.title), "%s", title);
	snprintf(ui.text, sizeof(ui.text), "%s", text);
	draw();
}

/* NAME beside what this one was given, as in a trial of it by hand, or where the image has it */
static const char *
beside(const char *name, const char *place, char *path, size_t size)
{
	snprintf(path, size, "%s/%s", here, name);
	return access(path, R_OK) == 0 ? path : place;
}

/* ---- darwin-setup ----------------------------------------------------------------------------------------------- */

static pid_t
run(char *const argv[], int *out, int *err)
{
	int o[2], e[2];

	if (pipe2(o, O_CLOEXEC) != 0) {
		return -1;
	}
	if (err != NULL && pipe2(e, O_CLOEXEC) != 0) {
		close(o[0]);
		close(o[1]);
		return -1;
	}
	const pid_t pid = fork();
	if (pid == 0) {
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		dup2(o[1], 1);
		if (err != NULL) {
			dup2(e[1], 2);
		}
		execv(argv[0], argv);
		_exit(127);
	}
	close(o[1]);
	*out = o[0];
	if (err != NULL) {
		close(e[1]);
		*err = e[0];
	}
	return pid;
}

/* what the recipe says of itself: false, and it is no recipe */
static bool
about(void)
{
	char setup[512], recipe[512], text[256] = "";
	char *const argv[] = { setup, "about", recipe, (char *)dir, NULL };
	int out, n = 0, status = 1;
	ssize_t got;
	unsigned done = 0;
	unsigned long long a = 0, b = 0;

	snprintf(setup, sizeof(setup), "%s/darwin-setup", here);
	snprintf(recipe, sizeof(recipe), "%s/recipe", here);
	const pid_t pid = run(argv, &out, NULL);
	if (pid < 0) {
		return false;
	}
	while (n < (int)sizeof(text) - 1 && (got = read(out, text + n, sizeof(text) - 1 - (size_t)n)) > 0) {
		n += (int)got;
	}
	close(out);
	waitpid(pid, &status, 0);
	char *second = strchr(text, '\n');
	if (status != 0 || second == NULL || sscanf(second, "%llu %llu %u", &a, &b, &done) != 3) {
		return false;
	}
	*second = 0;
	snprintf(ui.name, sizeof(ui.name), "%s", text);
	wanted = b;
	downloaded = done != 0;
	ui.load = (double)a / 1e9;
	ui.room = (double)b / 1e9;
	return true;
}

static void
work_start(void)
{
	char setup[512], recipe[512], sums[512], dex[512], fetch[256], dns[64] = "";
	char *argv[] = { setup, "install", recipe, sums, ipsw, (char *)dir, NULL };

	snprintf(setup, sizeof(setup), "%s/darwin-setup", here);
	snprintf(recipe, sizeof(recipe), "%s/recipe", here);
	snprintf(sums, sizeof(sums), "%s/sums", here);
	if (ipsw[0] == 0) {
		argv[4] = (char *)dir;
		argv[5] = NULL;
	}
	for (int i = 0; i < 3 && net.lease.dns[i] != 0; i++) {
		char one[INET_ADDRSTRLEN];

		inet_ntop(AF_INET, &net.lease.dns[i], one, sizeof(one));
		snprintf(dns + strlen(dns), sizeof(dns) - strlen(dns), "%s%s", i ? "," : "", one);
	}
	/* (without netd nothing answers the system's resolver: Fetch asks these) */
	snprintf(fetch, sizeof(fetch), "/system/bin/app_process -Ddns=%s /system/bin darwin.Fetch", dns);
	setenv("DARWIN_FETCH", fetch, 1);
	setenv("CLASSPATH", beside("darwin-fetch.dex", FETCH_DEX, dex, sizeof(dex)), 1);
	work.line_n = work.said_n = 0;
	work.stage = 0;
	work.part = 0;
	work.since = 0;
	work.again = 0;
	work.pid = run(argv, &work.out, &work.err);
	if (work.pid < 0) {
		work.pid = 0;
		show(UI_ERROR, "That Did Not Work", strerror(errno));
		return;
	}
	(void)fcntl(work.out, F_SETFL, O_NONBLOCK);
	(void)fcntl(work.err, F_SETFL, O_NONBLOCK);
}

static void
work_shown(void)
{
	double before = 0;

	for (int i = 1; i < work.stage && i < 7; i++) {
		before += share[i];
	}
	const double done = (before + (work.stage < 7 ? share[work.stage] : 0) * work.part) / 1000;
	const int percent = (int)(ui.done * 100);
	char text[sizeof(ui.text)] = "";
	const char *title = work.stage < 5 ? (ipsw[0] != 0 ? "Unpacking iOS" : "Downloading iOS") :
	    work.stage == 5 ? "Preparing iOS" : "Checking iOS";

	/* (the time left: the download's, by its speed since a minute into it) */
	if (work.stage >= 1 && work.stage < 5) {
		const uint64_t now = now_s();
		const double all = (share[1] + share[2]) / 1000.;

		if (work.since == 0) {
			work.since = now;
			work.from = done;
		} else if (now - work.since > 60 && done > work.from) {
			const double left = (all - done) / (done - work.from) * (double)(now - work.since) / 60;

			if (left > 90) {
				snprintf(text, sizeof(text), "About %.0f hours left", left / 60 + .5);
			} else if (left >= 1.5) {
				snprintf(text, sizeof(text), "About %.0f minutes left", left);
			} else if (left > 0) {
				snprintf(text, sizeof(text), "About a minute left");
			}
		}
	}
	/* (never backwards: one stage done before counts whole) */
	if (done > ui.done) {
		ui.done = done;
	}
	if (ui.screen != UI_WORK || percent != (int)(ui.done * 100) || strcmp(title, ui.title) != 0 || strcmp(text, ui.text) != 0) {
		snprintf(ui.title, sizeof(ui.title), "%s", title);
		snprintf(ui.text, sizeof(ui.text), "%s", text);
		ui.screen = UI_WORK;
		draw();
	}
}

/* what darwin-setup said */
static void
work_read(void)
{
	char text[4096];
	ssize_t n;

	while ((n = read(work.out, text, sizeof(text))) > 0) {
		for (ssize_t i = 0; i < n; i++) {
			unsigned long long a, b;

			if (text[i] != '\n') {
				if (work.line_n < (int)sizeof(work.line) - 1) {
					work.line[work.line_n++] = text[i];
				}
				continue;
			}
			work.line[work.line_n] = 0;
			work.line_n = 0;
			if (sscanf(work.line, "stage %llu", &a) == 1 && a >= 1 && a <= 6) {
				work.stage = (int)a;
				work.part = 0;
			} else if (sscanf(work.line, "at %llu %llu", &a, &b) == 2 && b != 0 && a <= b) {
				work.part = (double)a / (double)b;
			}
		}
	}
	while ((n = read(work.err, text, sizeof(text))) > 0) {
		(void)!write(2, text, (size_t)n);       /* (and into this one's log) */
		for (ssize_t i = 0; i < n; i++) {
			if (work.said_whole) {
				work.said_n = 0;
				work.said_whole = false;
			}
			if (text[i] == '\n') {
				work.said_whole = true;
			} else if (work.said_n < (int)sizeof(work.said) - 1) {
				work.said[work.said_n++] = text[i];
			}
			work.said[work.said_n] = 0;
		}
	}
}

/* ---- what happens ----------------------------------------------------------------------------------------------- */

static uint32_t scanning, joining;      /* the requests waited for */
static uint64_t scan_next;
static struct ui heard;                 /* the list of the scan under way */

static void
network_kept(const struct ui_network *n)
{
	const int fd = open(network_file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	char text[128];

	if (fd < 0) {
		return;
	}
	const int length = snprintf(text, sizeof(text), "%.*s\n%s\n", n->ssid_length, (const char *)n->ssid, n->secure ? ui.password : "");
	(void)!write(fd, text, (size_t)length);
	(void)fchmod(fd, 0600);
	close(fd);
	wipe(text, sizeof(text));
}

static void
join(void)
{
	const struct ui_network *n = &ui.networks[ui.chosen];
	struct gsi_wifi_join j;

	memset(&j, 0, sizeof(j));
	memcpy(j.ssid, n->ssid, n->ssid_length);
	j.ssid_length = n->ssid_length;
	if (n->secure) {
		j.security = GSI_WIFI_PSK;
		j.passphrase_length = (uint8_t)strlen(ui.password);
		memcpy(j.passphrase, ui.password, j.passphrase_length);
	}
	joining = net_ask(&net, GSI_WIFI_JOIN, &j, sizeof(j));
	wipe(&j, sizeof(j));
	show(UI_WAIT, "Joining the Network", "");
}

static void
networks_shown(void)
{
	ui.first = 0;
	scan_next = 0;
	show(UI_NETWORKS, "", "");
}

/* the network is joined: an address, and the work begins */
static void
connected(void)
{
	char why[200];

	net.lost = false;
	show(UI_WAIT, "Connecting", "");
	if (!net_address(&net, why, sizeof(why))) {
		show(UI_ERROR, "No Connection", why);
		return;
	}
	network_kept(&ui.networks[ui.chosen]);
	show(UI_WAIT, "Connecting to Apple", "");
	work_start();
}

static void
wifi_start(void)
{
	char wifid[512];

	if (net.gone || net.pid == 0) {
		net_stop(&net);
		(void)net_start(&net, beside("darwin-wifid", WIFID, wifid, sizeof(wifid)));
	}
	if (net.ready && net.lease.address != 0 && !net.lost) {
		connected();                    /* (joined already: what failed was after it) */
	} else if (net.ready) {
		networks_shown();
	} else {
		show(UI_WAIT, "Starting Wi-Fi", "");
	}
}

static void
begin(void)
{
	struct statvfs v;
	struct stat st;
	char part[512], text[256];
	uint64_t had = 0;

	/* (what an earlier run has on the flash already) */
	snprintf(part, sizeof(part), "%s/system.part", dir);
	had += stat(part, &st) == 0 ? (uint64_t)st.st_blocks * 512 : 0;
	snprintf(part, sizeof(part), "%s/scratch.part", dir);
	had += stat(part, &st) == 0 ? (uint64_t)st.st_blocks * 512 : 0;
	if (statvfs(dir, &v) == 0 && (uint64_t)v.f_bavail * v.f_frsize + had < wanted) {
		snprintf(text, sizeof(text), "iOS needs %.0f GB more of storage than there is. With DSU, give the system a larger "
		    "userdata: 24 GB or more.", (double)(wanted - had - (uint64_t)v.f_bavail * v.f_frsize) / 1e9 + .5);
		show(UI_ERROR, "Not Enough Storage", text);
	} else if (ipsw[0] != 0 || downloaded) {
		work_start();
	} else {
		wifi_start();
	}
}

static void
wifi_said(void)
{
	struct gsi_wifi_msg m;
	static uint8_t body[GSI_WIFI_BODY_MOST];

	while (net_message(&net, &m, body)) {
		if (m.op == GSI_WIFI_READY && ui.screen == UI_WAIT && work.pid == 0 && joining == 0) {
			networks_shown();
		} else if (m.op == GSI_WIFI_STANDING && ui.screen == UI_NETWORKS) {
			/* (the network of an installation begun before, or one given over adb: start.sh) */
			const struct gsi_wifi_join *j = (const struct gsi_wifi_join *)body;
			struct ui_network *n = &ui.networks[0];

			ui.count = 1;
			ui.chosen = 0;
			memset(n, 0, sizeof(*n));
			n->ssid_length = j->ssid_length > 32 ? 32 : j->ssid_length;
			memcpy(n->ssid, j->ssid, n->ssid_length);
			n->secure = j->security != GSI_WIFI_OPEN;
			memset(ui.password, 0, sizeof(ui.password));
			memcpy(ui.password, j->passphrase, j->passphrase_length < sizeof(ui.password) ? j->passphrase_length : sizeof(ui.password) - 1);
			wipe(body, sizeof(body));
			join();
		} else if (m.op == GSI_WIFI_BSS && m.seq == scanning) {
			net_heard(&heard, (const struct gsi_wifi_bss *)body);
		} else if (m.op == GSI_WIFI_DONE && m.seq != 0 && m.seq == scanning) {
			scanning = 0;
			scan_next = now_s() + 8;
			/* (a scan refused, as one may be while another ends, leaves the list) */
			if (heard.count > 0 && ui.screen == UI_NETWORKS && ui.held == UI_NONE) {
				net_sort(&heard);
				memcpy(ui.networks, heard.networks, sizeof(ui.networks));
				ui.count = heard.count;
				ui.first = ui.first < ui.count ? ui.first : 0;
				draw();
			}
		} else if (m.op == GSI_WIFI_DONE && m.seq != 0 && m.seq == joining) {
			joining = 0;
			if (m.a[0] == GSI_WIFI_E_OK) {
				connected();
			} else if (m.a[0] == GSI_WIFI_E_KEY && ui.networks[ui.chosen].secure) {
				show(UI_PASSWORD, "", "The password is not right.");
			} else {
				show(UI_ERROR, "Could Not Join", m.a[0] == GSI_WIFI_E_NOTFOUND ? "The network is not heard any more." :
				    m.a[0] == GSI_WIFI_E_REFUSED ? "The access point refused the phone." : "The network did not answer.");
			}
		}
	}
	if (net.gone && work.pid == 0 && (ui.screen == UI_WAIT || ui.screen == UI_NETWORKS)) {
		scanning = joining = 0;
		show(UI_ERROR, "No Wi-Fi", "This system could not start the phone's Wi-Fi. iOS can be installed from a computer "
		    "instead: put Apple's IPSW at /data/darwin/ios/restore.ipsw with adb, then try again.");
	}
}

/* the network lost while iOS is downloaded: joined again, by the file kept of it */
static void
wifi_kept(void)
{
	static uint64_t next;

	if (work.stage >= 5 || ipsw[0] != 0 || net.fd < 0 || joining != 0 || now_s() < next) {
		return;
	}
	if (net.lost) {
		const struct ui_network *n = &ui.networks[ui.chosen];
		struct gsi_wifi_join j;

		memset(&j, 0, sizeof(j));
		memcpy(j.ssid, n->ssid, n->ssid_length);
		j.ssid_length = n->ssid_length;
		j.security = n->secure ? GSI_WIFI_PSK : GSI_WIFI_OPEN;
		j.passphrase_length = (uint8_t)strlen(ui.password);
		memcpy(j.passphrase, ui.password, j.passphrase_length);
		joining = net_ask(&net, GSI_WIFI_JOIN, &j, sizeof(j));
		wipe(&j, sizeof(j));
		next = now_s() + 15;
	} else if (net.renew != 0 && now_s() >= net.renew) {
		char why[200];

		if (!net_address(&net, why, sizeof(why))) {
			say("%s\n", why);
			net.renew = now_s() + 60;
		}
	}
}

static void
wifi_said_at_work(void)
{
	struct gsi_wifi_msg m;
	static uint8_t body[GSI_WIFI_BODY_MOST];

	while (net_message(&net, &m, body)) {
		if (m.op == GSI_WIFI_DONE && m.seq != 0 && m.seq == joining) {
			joining = 0;
			if (m.a[0] == GSI_WIFI_E_OK) {
				net.lost = false;
				net.renew = now_s();    /* (another access point may be another network's) */
			}
		}
	}
}

/* true: iOS is there */
static bool
work_ended(void)
{
	int status;

	if (work.pid == 0 || waitpid(work.pid, &status, WNOHANG) != work.pid) {
		return false;
	}
	work_read();
	close(work.out);
	close(work.err);
	work.pid = 0;
	if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
		return true;
	}
	const char *why = strncmp(work.said, "darwin-setup: ", 14) == 0 ? work.said + 14 : work.said;
	if (WIFSIGNALED(status)) {
		snprintf(work.said, sizeof(work.said), "darwin-setup was ended by signal %d", WTERMSIG(status));
		why = work.said;
	}
	say("darwin-setup failed: %s\n", why);
	if (ui.done > work.failed_at + .005) {
		work.failed = 0;
	}
	work.failed_at = ui.done;
	if (++work.failed < TRIES && work.stage < 5) {
		work.again = now_s() + 5 * (uint64_t)work.failed;
		show(ui.screen, ui.title, "The connection was lost. Trying again.");
	} else {
		char text[sizeof(work.said) + 64];

		snprintf(text, sizeof(text), "%s.\nWhat is there already is kept.", why);
		show(UI_ERROR, "That Did Not Work", text);
	}
	return false;
}

static void
network_chosen(int which)
{
	if (which >= ui.count) {
		return;
	}
	ui.chosen = which;
	wipe(ui.password, sizeof(ui.password));
	ui.shift = ui.symbols = ui.show = 0;
	if (ui.networks[which].secure) {
		show(UI_PASSWORD, "", "");
	} else {
		join();
	}
}

/* a finger was lifted from WHAT; true: the phone is to be turned off */
static bool
touched(int what)
{
	const size_t n = strlen(ui.password);

	if (what >= UI_KEY) {
		if (n < sizeof(ui.password) - 1) {
			ui.password[n] = (char)(what - UI_KEY);
			ui.password[n + 1] = 0;
		}
		ui.shift = 0;
		ui.text[0] = 0;
	} else if (what >= UI_NETWORK) {
		network_chosen(what - UI_NETWORK);
		return false;
	}
	switch (what) {
	case UI_NEXT:
		begin();
		return false;
	case UI_RETRY:
		work.failed = 0;
		snprintf(ipsw, sizeof(ipsw), "%s/restore.ipsw", dir);
		if (access(ipsw, R_OK) != 0) {
			ipsw[0] = 0;
		}
		(void)about();
		begin();
		return false;
	case UI_BACK:
		networks_shown();
		return false;
	case UI_JOIN:
		join();
		return false;
	case UI_OFF:
		return true;
	case UI_SHOW: ui.show = !ui.show; break;
	case UI_DELETE:
		if (n > 0) {
			ui.password[n - 1] = 0;
		}
		break;
	case UI_SHIFT:
		if (ui.symbols != 0) {
			ui.symbols = 3 - ui.symbols;
		} else {
			ui.shift = !ui.shift;
		}
		break;
	case UI_SYMBOLS: ui.symbols = ui.symbols == 0; break;
	case UI_DOWN: ui.first += 5; break;
	case UI_UP: ui.first = ui.first > 5 ? ui.first - 5 : 0; break;
	}
	draw();
	return false;
}

/* the first finger's place, as the touch screen's events say it; true: the phone is to be turned off */
static bool
finger(struct input_dev *d)
{
	static int slot, x = -1, y = -1, down = -1;     /* (down: 1 on the glass, 0 lifted, -1 nothing new) */
	struct input_event e[64];
	ssize_t n;
	bool off = false;

	while ((n = read(d->fd, e, sizeof(e))) > 0) {
		for (size_t i = 0; i < (size_t)n / sizeof(e[0]); i++) {
			const int v = e[i].value;

			if (e[i].type == EV_ABS && e[i].code == ABS_MT_SLOT) {
				slot = v;
			} else if (e[i].type == EV_ABS && slot == 0 && (e[i].code == ABS_MT_POSITION_X || e[i].code == ABS_X)) {
				x = (int)((int64_t)(v - d->x_min) * ui.w / (d->x_max - d->x_min + 1));
			} else if (e[i].type == EV_ABS && slot == 0 && (e[i].code == ABS_MT_POSITION_Y || e[i].code == ABS_Y)) {
				y = (int)((int64_t)(v - d->y_min) * ui.h / (d->y_max - d->y_min + 1));
			} else if (e[i].type == EV_ABS && slot == 0 && e[i].code == ABS_MT_TRACKING_ID) {
				down = v >= 0;
			} else if (e[i].type == EV_KEY && e[i].code == BTN_TOUCH) {
				down = v != 0;
			} else if (e[i].type == EV_SYN && e[i].code == SYN_REPORT) {
				const int on = ui_at(&ui, x, y);

				if (down == 0) {
					const int held = ui.held;

					/* (lifted elsewhere than it was put: nothing is meant) */
					ui.held = UI_NONE;
					down = -1;
					if (held != UI_NONE) {
						if (held == on) {
							off |= touched(held);
						} else {
							draw();
						}
					}
				} else if (down == 1) {
					down = 2;
					ui.held = on;
					if (on != UI_NONE) {
						draw();
					}
				}
			}
		}
	}
	return off;
}

/* a volume and an identity of a computer's, put there over adb while this waits */
static bool
made_elsewhere(void)
{
	char volume[512], identity[512];

	snprintf(volume, sizeof(volume), "%s/system.apfs", dir);
	snprintf(identity, sizeof(identity), "%s/identity.idnt", dir);
	return access(volume, R_OK) == 0 && access(identity, R_OK) == 0;
}

/* (while it works the phone does not sleep, where the kernel has such locks) */
static void
awake(bool on)
{
	const int fd = open(on ? "/sys/power/wake_lock" : "/sys/power/wake_unlock", O_WRONLY | O_CLOEXEC);

	if (fd >= 0) {
		(void)!write(fd, "darwin-installer", 16);
		close(fd);
	}
}

int
main(int argc, char **argv)
{
	if (argc != 4) {
		fprintf(stderr, "usage: darwin-installer HERE DIR NETWORK\n");
		return 1;
	}
	here = argv[1];
	dir = argv[2];
	network_file = argv[3];
	signal(SIGPIPE, SIG_IGN);
	snprintf(ipsw, sizeof(ipsw), "%s/restore.ipsw", dir);
	if (access(ipsw, R_OK) != 0) {
		ipsw[0] = 0;
	}
	if (!about()) {
		say("%s has no recipe that darwin-setup can read\n", here);
		return 1;
	}
	if (display_open(&panel, "/dev/dri/card0", DISPLAY_DRM | DISPLAY_SF | DISPLAY_FBDEV | DISPLAY_SF_FIRST) != 0) {
		return 1;
	}
	ui.w = (int)panel.width;
	ui.h = (int)panel.height;
	ui.px = malloc((size_t)ui.w * (size_t)ui.h * 4);
	if (ui.px == NULL) {
		return 1;
	}
	ninputs = input_probe(inputs, INPUTS, panel.width, panel.height);
	awake(true);
	setenv("DARWIN_WIFI_NETWORK", network_file, 1);
	/* (one begun before goes on by itself, by the network it had) */
	if (ipsw[0] != 0 || downloaded || access(network_file, R_OK) == 0) {
		begin();
	} else {
		show(UI_WELCOME, "", "");
	}
	for (;;) {
		struct pollfd p[INPUTS + 3];
		int n = 0;

		for (int i = 0; i < ninputs; i++) {
			p[n++] = (struct pollfd){ .fd = inputs[i].fd, .events = POLLIN };
		}
		p[n++] = (struct pollfd){ .fd = net.fd, .events = POLLIN };
		p[n++] = (struct pollfd){ .fd = work.pid != 0 ? work.out : -1, .events = POLLIN };
		p[n++] = (struct pollfd){ .fd = work.pid != 0 ? work.err : -1, .events = POLLIN };
		(void)poll(p, (nfds_t)n, 500);
		for (int i = 0; i < ninputs; i++) {
			struct input_event e;

			if (inputs[i].kind == INPUT_TOUCH) {
				if (finger(&inputs[i])) {
					goto off;
				}
			} else {
				while (read(inputs[i].fd, &e, sizeof(e)) > 0) {
				}
			}
		}
		if (work.pid != 0 || work.again != 0) {
			wifi_said_at_work();
			wifi_kept();
			if (work.pid != 0) {
				work_read();
				if (work.stage != 0) {
					work_shown();
				}
				if (work_ended()) {
					break;
				}
			} else if (now_s() >= work.again) {
				work_start();
			}
			continue;
		}
		if (made_elsewhere()) {
			break;
		}
		wifi_said();
		if (ui.screen == UI_NETWORKS && net.ready && scanning == 0 && now_s() >= scan_next) {
			struct gsi_wifi_scan all;

			memset(&all, 0, sizeof(all));
			heard.count = 0;
			scanning = net_ask(&net, GSI_WIFI_SCAN, &all, sizeof(all));
		}
	}
	wipe(ui.password, sizeof(ui.password));
	if (ipsw[0] != 0) {
		say("%s is not needed any more\n", ipsw);
		unlink(ipsw);
	}
	show(UI_WAIT, "Starting iOS", "The first start takes a few minutes.");
	net_stop(&net);
	awake(false);
	return 0;
off:
	show(UI_WAIT, "Turning Off", "");
	net_stop(&net);
	return 2;
}
