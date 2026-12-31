/*
 * darwin-installer: what a phone shows when this system has no iOS on it yet (gsi/image/start.sh runs it before darwin-launcher,
 * doc/gsi/setup.md): a Wi-Fi network is chosen, and darwin-setup makes iOS's volume out of Apple's own IPSW while the panel shows how
 * far it is. It ends with 0 when iOS is there, with 1 when it could not be shown (its log says why), with 2 to turn the phone
 * off, with 3 to restart it.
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
#include "phone.h"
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
static char lang_file[512];

enum {
	MSG_START_FAILED,
	MSG_STAGE_DL, MSG_STAGE_UNPACK, MSG_STAGE_PREP, MSG_STAGE_CHECK,
	MSG_WAIT_WIFI, MSG_WAIT_JOIN, MSG_WAIT_CONN, MSG_WAIT_APPLE,
	MSG_WAIT_IOS, MSG_WAIT_IOS_SUB, MSG_WAIT_OFF, MSG_WAIT_RESTART,
	MSG_NO_CONN, MSG_WRONG_PASS, MSG_NO_JOIN,
	MSG_NOT_HEARD, MSG_REFUSED, MSG_NO_ANSWER,
	MSG_NO_WIFI, MSG_NO_WIFI_BODY,
	MSG_RETRY_CONN, MSG_STORAGE_TITLE,
	MSG_COUNT
};

static const char *const lmsg[UI_LANG_COUNT][MSG_COUNT] = {
	[UI_LANG_EN] = {
		[MSG_START_FAILED] = "That Did Not Work",
		[MSG_STAGE_DL] = "Downloading iOS",
		[MSG_STAGE_UNPACK] = "Unpacking iOS",
		[MSG_STAGE_PREP] = "Preparing iOS",
		[MSG_STAGE_CHECK] = "Checking iOS",
		[MSG_WAIT_WIFI] = "Starting Wi-Fi",
		[MSG_WAIT_JOIN] = "Joining the Network",
		[MSG_WAIT_CONN] = "Connecting",
		[MSG_WAIT_APPLE] = "Connecting to Apple",
		[MSG_WAIT_IOS] = "Starting iOS",
		[MSG_WAIT_IOS_SUB] = "The first start takes a few minutes.",
		[MSG_WAIT_OFF] = "Turning Off",
		[MSG_WAIT_RESTART] = "Restarting",
		[MSG_NO_CONN] = "No Connection",
		[MSG_WRONG_PASS] = "The password is not right.",
		[MSG_NO_JOIN] = "Could Not Join",
		[MSG_NOT_HEARD] = "The network is not heard any more.",
		[MSG_REFUSED] = "The access point refused the phone.",
		[MSG_NO_ANSWER] = "The network did not answer.",
		[MSG_NO_WIFI] = "No Wi-Fi",
		[MSG_NO_WIFI_BODY] = "This system could not start Wi-Fi. Put restore.ipsw at /data/darwin/ios/restore.ipsw with adb and try again.",
		[MSG_RETRY_CONN] = "The connection was lost. Trying again.",
		[MSG_STORAGE_TITLE] = "Not Enough Storage",
	},
	[UI_LANG_RU] = {
		[MSG_START_FAILED] = "Произошла ошибка",
		[MSG_STAGE_DL] = "Загрузка iOS",
		[MSG_STAGE_UNPACK] = "Распаковка iOS",
		[MSG_STAGE_PREP] = "Подготовка iOS",
		[MSG_STAGE_CHECK] = "Проверка iOS",
		[MSG_WAIT_WIFI] = "Запуск Wi-Fi",
		[MSG_WAIT_JOIN] = "Подключение к сети",
		[MSG_WAIT_CONN] = "Получение адреса",
		[MSG_WAIT_APPLE] = "Соединение с Apple",
		[MSG_WAIT_IOS] = "Запуск iOS",
		[MSG_WAIT_IOS_SUB] = "Первый запуск займёт несколько минут.",
		[MSG_WAIT_OFF] = "Выключение",
		[MSG_WAIT_RESTART] = "Перезагрузка",
		[MSG_NO_CONN] = "Нет подключения",
		[MSG_WRONG_PASS] = "Неверный пароль.",
		[MSG_NO_JOIN] = "Не удалось подключиться",
		[MSG_NOT_HEARD] = "Сеть больше не обнаружена.",
		[MSG_REFUSED] = "Точка доступа отклонила подключение.",
		[MSG_NO_ANSWER] = "Сеть не отвечает.",
		[MSG_NO_WIFI] = "Нет Wi-Fi",
		[MSG_NO_WIFI_BODY] = "Не удалось запустить Wi-Fi. Поместите restore.ipsw в /data/darwin/ios/restore.ipsw через adb и повторите.",
		[MSG_RETRY_CONN] = "Соединение прервано. Повтор...",
		[MSG_STORAGE_TITLE] = "Недостаточно памяти",
	},
	[UI_LANG_UK] = {
		[MSG_START_FAILED] = "Сталася помилка",
		[MSG_STAGE_DL] = "Завантаження iOS",
		[MSG_STAGE_UNPACK] = "Розпакування iOS",
		[MSG_STAGE_PREP] = "Підготовка iOS",
		[MSG_STAGE_CHECK] = "Перевірка iOS",
		[MSG_WAIT_WIFI] = "Запуск Wi-Fi",
		[MSG_WAIT_JOIN] = "Підключення до мережі",
		[MSG_WAIT_CONN] = "Отримання адреси",
		[MSG_WAIT_APPLE] = "З'єднання з Apple",
		[MSG_WAIT_IOS] = "Запуск iOS",
		[MSG_WAIT_IOS_SUB] = "Перший запуск триватиме кілька хвилин.",
		[MSG_WAIT_OFF] = "Вимкнення",
		[MSG_WAIT_RESTART] = "Перезавантаження",
		[MSG_NO_CONN] = "Немає з'єднання",
		[MSG_WRONG_PASS] = "Невірний пароль.",
		[MSG_NO_JOIN] = "Не вдалося приєднатися",
		[MSG_NOT_HEARD] = "Мережа більше не знайдена.",
		[MSG_REFUSED] = "Точка доступу відхилила запит.",
		[MSG_NO_ANSWER] = "Мережа не відповідає.",
		[MSG_NO_WIFI] = "Немає Wi-Fi",
		[MSG_NO_WIFI_BODY] = "Не вдалося запустити Wi-Fi. Скопіюйте restore.ipsw у /data/darwin/ios/restore.ipsw через adb і повторіть.",
		[MSG_RETRY_CONN] = "З'єднання втрачено. Повтор...",
		[MSG_STORAGE_TITLE] = "Недостатньо пам'яті",
	},
};

static const char *
tmsg(int id)
{
	return lmsg[ui.lang < UI_LANG_COUNT ? ui.lang : UI_LANG_EN][id];
}

static void
lang_save(void)
{
	static const char *const codes[UI_LANG_COUNT] = { "en\n", "ru\n", "uk\n" };
	const int fd = open(lang_file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);

	if (fd >= 0) {
		const char *s = codes[ui.lang < UI_LANG_COUNT ? ui.lang : UI_LANG_EN];
		(void)!write(fd, s, strlen(s));
		close(fd);
	}
}

static bool
lang_load(void)
{
	const int fd = open(lang_file, O_RDONLY | O_CLOEXEC);
	char buf[16] = "";
	ssize_t n;

	if (fd < 0) {
		return false;
	}
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) {
		return false;
	}
	if (strncmp(buf, "ru", 2) == 0) {
		ui.lang = UI_LANG_RU;
	} else if (strncmp(buf, "uk", 2) == 0) {
		ui.lang = UI_LANG_UK;
	} else {
		ui.lang = UI_LANG_EN;
	}
	return true;
}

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
static bool dragging;                   /* a finger moves the list of networks */

enum { STAY, END_OFF = 2, END_RESTART = 3 };    /* what a touch asks for: this program's exit status */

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

/* what an installation cut short has on the flash already */
static uint64_t
had_bytes(void)
{
	static const char *const parts[] = { "system.part", "scratch.part" };
	uint64_t had = 0;

	for (int i = 0; i < 2; i++) {
		char path[512];
		struct stat st;

		snprintf(path, sizeof(path), "%s/%s", dir, parts[i]);
		had += stat(path, &st) == 0 ? (uint64_t)st.st_blocks * 512 : 0;
	}
	return had;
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
	ui.ipsw_ready = (ipsw[0] != 0 || downloaded) ? 1 : 0;
	struct statvfs v;
	const uint64_t had = had_bytes();

	ui.had_gb = (double)had / 1e9;
	if (statvfs(dir, &v) == 0) {
		ui.free_gb = (double)((uint64_t)v.f_bavail * v.f_frsize + had) / 1e9;
	}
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
		show(UI_ERROR, tmsg(MSG_START_FAILED), strerror(errno));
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
	char detail[sizeof(ui.detail)] = "";
	ui.step = work.stage < 5 ? 0 : work.stage == 5 ? 1 : 2;
	const char *title = work.stage < 5 ? tmsg(ipsw[0] != 0 ? MSG_STAGE_UNPACK : MSG_STAGE_DL) :
	    tmsg(work.stage == 5 ? MSG_STAGE_PREP : MSG_STAGE_CHECK);

	/* (the time left: the download's, by its speed since a minute into it) */
	if (work.stage >= 1 && work.stage < 5) {
		const uint64_t now = now_s();
		const double all = (share[1] + share[2]) / 1000.;

		if (work.since == 0) {
			work.since = now;
			work.from = done;
		} else if (now - work.since > 10 && done > work.from) {
			const double dt = (double)(now - work.since);
			const double mbps = (done - work.from) / all * ui.load * 1000.0 / dt;
			if (ipsw[0] == 0 && mbps >= 0.05) {
				snprintf(detail, sizeof(detail), ui.lang == UI_LANG_EN ? "%.1f MB/s" : "%.1f МБ/с", mbps);
			}
			if (now - work.since > 30) {
				const double left = (all - done) / (done - work.from) * dt / 60;
				if (left > 90) {
					snprintf(text, sizeof(text),
					    ui.lang == UI_LANG_RU ? "Осталось около %.0f ч." :
					    ui.lang == UI_LANG_UK ? "Залишилось близько %.0f год." :
					    "About %.0f hours left", left / 60 + .5);
				} else if (left >= 1.5) {
					snprintf(text, sizeof(text),
					    ui.lang == UI_LANG_RU ? "Осталось около %.0f мин." :
					    ui.lang == UI_LANG_UK ? "Залишилось близько %.0f хв." :
					    "About %.0f minutes left", left);
				} else if (left > 0) {
					snprintf(text, sizeof(text), "%s",
					    ui.lang == UI_LANG_RU ? "Осталось около минуты" :
					    ui.lang == UI_LANG_UK ? "Залишилась близько хвилини" :
					    "About a minute left");
				}
			}
		}
	}
	/* (never backwards: one stage done before counts whole) */
	if (done > ui.done) {
		ui.done = done;
	}
	if (ui.screen != UI_WORK || percent != (int)(ui.done * 100) || strcmp(title, ui.title) != 0 ||
	    strcmp(text, ui.text) != 0 || strcmp(detail, ui.detail) != 0) {
		snprintf(ui.title, sizeof(ui.title), "%s", title);
		snprintf(ui.text, sizeof(ui.text), "%s", text);
		snprintf(ui.detail, sizeof(ui.detail), "%s", detail);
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

/* it is ended wherever it is: what it has written is counted only once it is on the flash (recipe.rs, set_state()) */
static void
work_stop(void)
{
	if (work.pid != 0) {
		kill(work.pid, SIGKILL);
		waitpid(work.pid, NULL, 0);
		close(work.out);
		close(work.err);
		work.pid = 0;
	}
	work.again = 0;
	work.failed = 0;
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
	show(UI_WAIT, tmsg(MSG_WAIT_JOIN), "");
}

static void
networks_shown(void)
{
	ui.scroll = 0;
	scan_next = 0;
	show(UI_NETWORKS, "", "");
}

/* the network is joined: an address, and the work begins */
static void
connected(void)
{
	char why[200];

	net.lost = false;
	show(UI_WAIT, tmsg(MSG_WAIT_CONN), "");
	if (!net_address(&net, why, sizeof(why))) {
		show(UI_ERROR, tmsg(MSG_NO_CONN), why);
		return;
	}
	network_kept(&ui.networks[ui.chosen]);
	show(UI_WAIT, tmsg(MSG_WAIT_APPLE), "");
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
		show(UI_WAIT, tmsg(MSG_WAIT_WIFI), "");
	}
}

static void
begin(void)
{
	struct statvfs v;
	char text[256];
	const uint64_t had = had_bytes();

	if (statvfs(dir, &v) == 0 && (uint64_t)v.f_bavail * v.f_frsize + had < wanted) {
		const double lack = (double)(wanted - had - (uint64_t)v.f_bavail * v.f_frsize) / 1e9 + .5;
		snprintf(text, sizeof(text),
		    ui.lang == UI_LANG_RU ? "Нужно ещё %.0f ГБ свободного места. Выделите в DSU 24 ГБ или больше." :
		    ui.lang == UI_LANG_UK ? "Потрібно ще %.0f ГБ вільного місця. Виділіть у DSU 24 ГБ або більше." :
		    "iOS needs %.0f GB more of storage than there is. With DSU, give the system a larger userdata: 24 GB or more.",
		    lack);
		show(UI_ERROR, tmsg(MSG_STORAGE_TITLE), text);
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
			if (heard.count > 0 && ui.screen == UI_NETWORKS && ui.held == UI_NONE && !dragging) {
				net_sort(&heard);
				memcpy(ui.networks, heard.networks, sizeof(ui.networks));
				ui.count = heard.count;
				draw();
			}
		} else if (m.op == GSI_WIFI_DONE && m.seq != 0 && m.seq == joining) {
			joining = 0;
			if (m.a[0] == GSI_WIFI_E_OK) {
				connected();
			} else if (m.a[0] == GSI_WIFI_E_KEY && ui.networks[ui.chosen].secure) {
				show(UI_PASSWORD, "", tmsg(MSG_WRONG_PASS));
			} else {
				show(UI_ERROR, tmsg(MSG_NO_JOIN), m.a[0] == GSI_WIFI_E_NOTFOUND ? tmsg(MSG_NOT_HEARD) :
				    m.a[0] == GSI_WIFI_E_REFUSED ? tmsg(MSG_REFUSED) : tmsg(MSG_NO_ANSWER));
			}
		}
	}
	if (net.gone && work.pid == 0 && (ui.screen == UI_WAIT || ui.screen == UI_NETWORKS)) {
		scanning = joining = 0;
		show(UI_ERROR, tmsg(MSG_NO_WIFI), tmsg(MSG_NO_WIFI_BODY));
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
		show(ui.screen, ui.title, tmsg(MSG_RETRY_CONN));
	} else {
		char text[sizeof(work.said) + 96];

		snprintf(text, sizeof(text), "%s\n%s", why,
		    ui.lang == UI_LANG_RU ? "Загруженные ранее данные сохранены." :
		    ui.lang == UI_LANG_UK ? "Завантажені раніше дані збережено." :
		    "What is there already is kept.");
		show(UI_ERROR, tmsg(MSG_START_FAILED), text);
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

/* the screen the menus were opened over, as it was: an error's words among it */
static struct {
	enum ui_screen screen;
	char title[sizeof(ui.title)], text[sizeof(ui.text)];
} behind = { .screen = UI_WELCOME };

static void
menu_open(enum ui_screen menu)
{
	behind.screen = ui.screen == UI_ERROR ? UI_ERROR : UI_WELCOME;
	snprintf(behind.title, sizeof(behind.title), "%s", ui.title);
	snprintf(behind.text, sizeof(behind.text), "%s", ui.text);
	phone_read(&ui, "");
	show(menu, "", "");
}

static void
menu_close(void)
{
	phone_read(&ui, "");                    /* (the language may be another now) */
	show(behind.screen, behind.title, behind.text);
}

/* the installation cut short is deleted: the volume so far, what was kept beside it, and how far they are, that first */
static void
start_over(void)
{
	static const char *const files[] = { "state", "state.new", "scratch.part", "system.part" };

	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		char path[512];

		snprintf(path, sizeof(path), "%s/%s", dir, files[i]);
		if (unlink(path) != 0 && errno != ENOENT) {
			say("%s: %s\n", path, strerror(errno));
		}
	}
	say("begun anew, as asked\n");
	ui.done = 0;
	work.failed = 0;
	work.failed_at = 0;
	(void)about();
	show(UI_WELCOME, "", "");
}

/* a finger was lifted from WHAT: how this program is to end, or STAY */
static int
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
		return STAY;
	} else if (what >= UI_LANG_OPT && what < UI_LANG_OPT + UI_LANG_COUNT) {
		ui.lang = (uint8_t)(what - UI_LANG_OPT);
		lang_save();
		draw();
		return STAY;
	}
	switch (what) {
	case UI_NEXT:
		if (ui.screen == UI_LANGUAGE) {
			lang_save();
			menu_close();
		} else {
			begin();
		}
		return STAY;
	case UI_RETRY:
		work.failed = 0;
		snprintf(ipsw, sizeof(ipsw), "%s/restore.ipsw", dir);
		if (access(ipsw, R_OK) != 0) {
			ipsw[0] = 0;
		}
		(void)about();
		begin();
		return STAY;
	case UI_BACK:
		if (ui.screen == UI_LANGUAGE || ui.screen == UI_PHONE || ui.screen == UI_POWER) {
			menu_close();
		} else if (ui.screen == UI_ERASE) {
			show(UI_POWER, "", "");
		} else if (ui.screen == UI_NETWORKS) {
			show(UI_WELCOME, "", "");
		} else {
			networks_shown();
		}
		return STAY;
	case UI_WIFI_PICK:
		net.lost = true;
		wifi_start();
		return STAY;
	case UI_LANG_PICK: menu_open(UI_LANGUAGE); return STAY;
	case UI_PHONE_PICK: menu_open(UI_PHONE); return STAY;
	case UI_POWER_PICK:
		(void)about();
		menu_open(UI_POWER);
		return STAY;
	case UI_ERASE_PICK: show(UI_ERASE, "", ""); return STAY;
	case UI_ERASE_DO: start_over(); return STAY;
	case UI_STOP:
		say("paused at %d%%\n", (int)(ui.done * 100));
		work_stop();
		joining = 0;                    /* (its answer would begin the work again) */
		(void)about();
		phone_read(&ui, "");
		show(UI_WELCOME, "", "");
		return STAY;
	case UI_SCAN:
		scan_next = 0;
		ui.count = 0;
		ui.scroll = 0;
		draw();
		return STAY;
	case UI_JOIN:
		join();
		return STAY;
	case UI_OFF: return END_OFF;
	case UI_RESTART: return END_RESTART;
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
	}
	draw();
	return STAY;
}

/* the first finger's place, as the touch screen's events say it: how this program is to end, or STAY */
static int
finger(struct input_dev *d)
{
	static int slot, x = -1, y = -1, down = -1;     /* (down: 1 put on the glass, 2 on it, 0 lifted, -1 not on it) */
	static int from_y;                              /* where it was put, and where the list was then */
	static float from_scroll;
	struct input_event e[64];
	ssize_t n;
	int end = STAY;
	bool moved = false;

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
					dragging = false;
					if (held != UI_NONE) {
						if (held == on) {
							const int asked = touched(held);

							end = asked != STAY ? asked : end;
						} else {
							draw();
						}
					}
				} else if (down == 1) {
					down = 2;
					from_y = y;
					from_scroll = ui.scroll;
					ui.held = on;
					if (on != UI_NONE) {
						draw();
					}
				} else if (down == 2 && ui.screen == UI_NETWORKS) {
					/* (a finger is never quite still: a hundredth of the panel is no movement yet) */
					if (!dragging && abs(y - from_y) > ui.h / 100) {
						dragging = true;
						moved |= ui.held != UI_NONE;
						ui.held = UI_NONE;
					}
					moved |= dragging && ui_drag(&ui, from_scroll, y - from_y);
				}
			}
		}
	}
	/* (once for all that was read: the panel is slower than the glass) */
	if (moved) {
		draw();
	}
	return end;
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
	snprintf(lang_file, sizeof(lang_file), "%s/lang", dir);
	const bool had_lang = lang_load();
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
	phone_read(&ui, "");
	ninputs = input_probe(inputs, INPUTS, panel.width, panel.height);
	awake(true);
	setenv("DARWIN_WIFI_NETWORK", network_file, 1);
	/* (one begun before goes on by itself, by the network it had) */
	if (ipsw[0] != 0 || downloaded || access(network_file, R_OK) == 0) {
		begin();
	} else {
		show(had_lang ? UI_WELCOME : UI_LANGUAGE, "", "");
	}
	int end = STAY;
	uint64_t battery_next = 0;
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
				end = finger(&inputs[i]);
				if (end != STAY) {
					goto end;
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
		if ((ui.screen == UI_WELCOME || ui.screen == UI_PHONE) && now_s() >= battery_next) {
			const int percent = ui.battery, charging = ui.charging;

			battery_next = now_s() + 5;
			phone_battery(&ui, "");
			if (percent != ui.battery || charging != ui.charging) {
				draw();
			}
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
	show(UI_WAIT, tmsg(MSG_WAIT_IOS), tmsg(MSG_WAIT_IOS_SUB));
	net_stop(&net);
	awake(false);
	return 0;
end:
	show(UI_WAIT, tmsg(end == END_OFF ? MSG_WAIT_OFF : MSG_WAIT_RESTART), "");
	work_stop();
	net_stop(&net);
	return end;
}
