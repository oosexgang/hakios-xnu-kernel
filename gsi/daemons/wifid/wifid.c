/*
 * Darwin GSI: darwin-wifid, the Wi-Fi's host (osfmk/gsi/gsi_wifi.h). The launcher starts it before the kernel with
 * its end of their socket on GSI_WIFI_WIFID_FD; it brings the phone's radio up, runs a wpa_supplicant of its own on the
 * radio's interface, and from then on answers the kernel's station requests (bsd/dev/gsi/gsi_wifi.c) through it, until
 * the socket's other end is gone.
 *
 * The radio, as Android's framework brings it up when Wi-Fi is switched on:
 *   - the vendor's Wi-Fi HAL, android.hardware.wifi.IWifi/default (stable AIDL, Android 14 and up), through the
 *     system's libbinder_ndk opened at run time: start() -- which loads the driver and its firmware the vendor's way --
 *     then the first chip configured in its first mode, unless it is in one already, and the chip's station interface,
 *     the one there is or a new one (createStaIface()); its name is the interface's;
 *   - where there is no such HAL (an older vendor's is HIDL), an interface of Linux's that is a radio's (it has a
 *     phy80211) and a station's by its name, wlan0 first; and where there is none of those either, the driver's own
 *     switch, as the vendors' libwifi-hal throws it: /dev/wlan ("ON", Qualcomm's), /dev/wmtWifi ("1", MediaTek's).
 * On that interface: no IPv6 and no forwarding of Linux's (the frames that arrive there for Darwin's addresses are
 * Darwin's; the kernel takes them off a packet socket), no GRO (en0 takes 1514 bytes a frame), and up.
 *
 * The wpa_supplicant is the vendor's own program (/vendor/bin/hw/wpa_supplicant), which knows the vendor's driver,
 * started on that interface alone with a configuration of this file's (in /dev/darwin-wifi, with its control socket):
 * nothing of a network is kept there, each join is given to it anew. It is spoken to as wpa_cli speaks to it, by its
 * control interface: SCAN, BSS, ADD_NETWORK, SELECT_NETWORK, SIGNAL_POLL, DRIVER COUNTRY, and its events (ATTACH). The
 * radio's regulatory country is read off nl80211 for its wiphy. A join is open or
 * WPA2/WPA3 with a passphrase (WPA-PSK, WPA-PSK-SHA256 and SAE, protected management frames where the access point
 * has them), or WPA2 with the key made of it. If the access point sends the station away, the network is forgotten
 * and the kernel told (GSI_WIFI_LOST): Darwin decides what to join next. If the wpa_supplicant ends, it is started
 * again, and the kernel told the radio is there again (GSI_WIFI_READY).
 *
 * What it says goes to stderr, which is darwin-launcher's (the machine's console): the steps, the outcomes, and the
 * events of the wpa_supplicant by their names -- never a network's name or its passphrase. If the wpa_supplicant does
 * not start, the end of its log (logcat) is said too.
 *
 *   darwin-wifid [-n FILE]                     darwin-launcher's
 *   darwin-wifid -t [-n FILE]                  by hand, as root, with nothing else using the radio (on a phone's own
 *                                              Android: Wi-Fi switched off first): the radio brought up, a scan, and
 *                                              the network of FILE joined for 20 s, if there is one
 *
 * Its parts (wifid.h): the HAL is hal.c, the wpa_supplicant spoken to for the kernel station.c, the country country.c; here
 * are the interface, the wpa_supplicant's process, and the loop.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "wifid.h"

#define HOME                    "/dev/darwin-wifi"
#define AID_WIFI                1010                    /* (system/core/libcutils/include/private/android_filesystem_config.h) */

char ifname[IFNAMSIZ];
char how[32] = "?";
static const char *network_file;
bool by_hand;
int kernel = -1;                 /* the kernel's socket (GSI_WIFI_WIFID_FD); -1 by hand */

uint64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* the milliseconds until UNTIL, none if it has passed */
int
left_ms(uint64_t until)
{
	const uint64_t now = now_ms();

	return until > now ? (int)(until - now) : 0;
}

/* ---- the interface ---------------------------------------------------------------------------------------------- */

static bool
is_radio(const char *name)
{
	char path[96];
	struct stat st;

	snprintf(path, sizeof(path), "/sys/class/net/%s/phy80211", name);
	if (stat(path, &st) == 0) {
		return true;
	}
	snprintf(path, sizeof(path), "/sys/class/net/%s/wireless", name);
	return stat(path, &st) == 0;
}

/* a radio's station interface of Linux's: wlan0 if it is one, else the first whose name is not another role's */
static bool
find_interface(void)
{
	static const char *const not_station[] = { "p2p", "wifi-aware", "aware", "nan", "ap", "swlan", "softap", "wigig" };
	DIR *d;
	struct dirent *e;

	if (is_radio("wlan0")) {
		snprintf(ifname, sizeof(ifname), "wlan0");
		return true;
	}
	if ((d = opendir("/sys/class/net")) == NULL) {
		return false;
	}
	while ((e = readdir(d)) != NULL) {
		bool other = e->d_name[0] == '.';

		for (unsigned i = 0; i < sizeof(not_station) / sizeof(not_station[0]) && !other; i++) {
			other = strncmp(e->d_name, not_station[i], strlen(not_station[i])) == 0;
		}
		if (!other && strlen(e->d_name) < sizeof(ifname) && is_radio(e->d_name)) {
			snprintf(ifname, sizeof(ifname), "%s", e->d_name);
			closedir(d);
			return true;
		}
	}
	closedir(d);
	return false;
}

static bool
write_file(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	bool ok;

	if (fd < 0) {
		return false;
	}
	ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
	close(fd);
	return ok;
}

/* the radio up, its interface's name in ifname; false: there is none */
static bool
radio_up(void)
{
	static const struct {
		const char *path, *on, *whose;
	} switches[] = {
		{ "/dev/wlan", "ON", "Qualcomm's /dev/wlan" },
		{ "/dev/wmtWifi", "1", "MediaTek's /dev/wmtWifi" },
	};

	if (hal_up()) {
		/* (the HAL's name, once Linux has the interface: a few seconds at most) */
		for (int i = 0; i < 100 && if_nametoindex(ifname) == 0; i++) {
			usleep(100000);
		}
		if (if_nametoindex(ifname) != 0) {
			return true;
		}
		say("the HAL's station interface %s is not one of Linux's\n", ifname);
	}
	if (find_interface()) {
		snprintf(how, sizeof(how), "there already");
		return true;
	}
	for (unsigned i = 0; i < sizeof(switches) / sizeof(switches[0]); i++) {
		if (access(switches[i].path, W_OK) != 0) {
			continue;
		}
		say("the radio switched on by %s\n", switches[i].whose);
		write_file(switches[i].path, switches[i].on);
		for (int t = 0; t < 150 && !find_interface(); t++) {
			usleep(100000);
		}
		if (ifname[0] != 0) {
			snprintf(how, sizeof(how), "%s", switches[i].whose);
			return true;
		}
	}
	return false;
}

bool
interface_flags(bool up)
{
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct ifreq r;
	bool ok = false;

	if (s < 0) {
		return false;
	}
	memset(&r, 0, sizeof(r));
	snprintf(r.ifr_name, sizeof(r.ifr_name), "%s", ifname);
	if (ioctl(s, SIOCGIFFLAGS, &r) == 0) {
		r.ifr_flags = up ? (r.ifr_flags | IFF_UP) : (r.ifr_flags & ~IFF_UP);
		ok = ioctl(s, SIOCSIFFLAGS, &r) == 0;
	}
	close(s);
	return ok;
}

static bool
interface_address(uint8_t address[6])
{
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct ifreq r;
	bool ok;

	if (s < 0) {
		return false;
	}
	memset(&r, 0, sizeof(r));
	snprintf(r.ifr_name, sizeof(r.ifr_name), "%s", ifname);
	ok = ioctl(s, SIOCGIFHWADDR, &r) == 0;
	if (ok) {
		memcpy(address, r.ifr_hwaddr.sa_data, 6);
	}
	close(s);
	return ok;
}

/* Linux out of the way on the interface (see the top of osfmk/gsi/gsi_wifi.h), and the interface up */
static void
interface_prepare(void)
{
	static const char *const settings[][2] = {
		{ "/proc/sys/net/ipv6/conf/%s/disable_ipv6", "1" },
		{ "/proc/sys/net/ipv6/conf/%s/accept_ra", "0" },
		{ "/proc/sys/net/ipv4/conf/%s/forwarding", "0" },
	};
	struct ethtool_value gro = { .cmd = ETHTOOL_SGRO, .data = 0 };
	struct ifreq r;
	int s;

	for (unsigned i = 0; i < sizeof(settings) / sizeof(settings[0]); i++) {
		char path[128];

		snprintf(path, sizeof(path), settings[i][0], ifname);
		if (!write_file(path, settings[i][1])) {
			say("%s: %s\n", path, strerror(errno));
		}
	}
	if ((s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) >= 0) {
		memset(&r, 0, sizeof(r));
		snprintf(r.ifr_name, sizeof(r.ifr_name), "%s", ifname);
		r.ifr_data = (char *)&gro;
		if (ioctl(s, SIOCETHTOOL, &r) != 0 && errno != EOPNOTSUPP) {
			say("GRO not switched off on %s: %s\n", ifname, strerror(errno));
		}
		close(s);
	}
	if (!interface_flags(true)) {
		say("%s not up: %s\n", ifname, strerror(errno));
	}
}

/* ---- the wpa_supplicant ----------------------------------------------------------------------------------------- */

pid_t supplicant;
int command_socket = -1, event_socket = -1;
static unsigned supplicant_starts;
static uint64_t supplicant_started_at;

static const char *
supplicant_program(void)
{
	static const char *const places[] = { "/vendor/bin/hw/wpa_supplicant", "/vendor/bin/wpa_supplicant",
		                              "/system/vendor/bin/hw/wpa_supplicant", "/system/bin/wpa_supplicant" };

	for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
		if (access(places[i], X_OK) == 0) {
			return places[i];
		}
	}
	return NULL;
}

/* what logcat has of the wpa_supplicant, the end of it, to stderr: why it did not start */
static void
supplicant_said(void)
{
	FILE *f = popen("/system/bin/logcat -d -v brief -s wpa_supplicant:V 2>/dev/null | tail -n 25", "r");
	char line[256];

	if (f == NULL) {
		return;
	}
	say("what the wpa_supplicant said last (logcat):\n");
	while (fgets(line, sizeof(line), f) != NULL) {
		fprintf(stderr, "    %s", line);
	}
	pclose(f);
}

/* this program's ends of the control interface (control_open()), and those of runs before it that are gone */
static void
control_sockets_clean(bool own_too)
{
	DIR *d = opendir(HOME);
	struct dirent *e;

	if (d == NULL) {
		return;
	}
	while ((e = readdir(d)) != NULL) {
		int pid;
		char path[sizeof(HOME) + 256];

		if (sscanf(e->d_name, "wifid-%d-", &pid) != 1 || (pid == getpid() ? !own_too : kill(pid, 0) == 0)) {
			continue;
		}
		snprintf(path, sizeof(path), HOME "/%s", e->d_name);
		unlink(path);
	}
	closedir(d);
}

static void
supplicant_stop(void)
{
	if (command_socket >= 0) {
		close(command_socket);
		command_socket = -1;
	}
	if (event_socket >= 0) {
		close(event_socket);
		event_socket = -1;
	}
	control_sockets_clean(true);
	if (supplicant > 0) {
		pid_t there = 0;

		kill(supplicant, SIGTERM);
		for (int i = 0; i < 30 && waitpid(supplicant, NULL, WNOHANG) == 0; i++) {
			usleep(100000);
		}
		if (there == 0) {               /* (once waited for, its number may be another program's) */
			kill(supplicant, SIGKILL);
			waitpid(supplicant, NULL, 0);
		}
		supplicant = 0;
	}
}

/*
 * One left by a darwin-wifid before this one, that could not stop it (killed): stopped -- it holds the interface and
 * the control socket, and the new one would end at once. Found among the processes by its configuration, this
 * program's: Android's wpa_supplicant writes no pid file unless it is a daemon (-B), and the death of its parent is
 * no signal to it (PR_SET_PDEATHSIG goes when it makes itself the wifi user).
 */
static void
supplicant_stop_stale(void)
{
	DIR *d = opendir("/proc");
	struct dirent *e;

	if (d == NULL) {
		return;
	}
	while ((e = readdir(d)) != NULL) {
		char path[64], cmdline[512];
		pid_t pid = (pid_t)atoi(e->d_name);
		int fd;
		ssize_t n;

		if (pid <= 1 || pid == supplicant) {
			continue;
		}
		snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
		if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) {
			continue;
		}
		n = read(fd, cmdline, sizeof(cmdline) - 1);
		close(fd);
		if (n <= 0) {
			continue;
		}
		cmdline[n] = 0;
		for (ssize_t i = 0; i < n; i++) {
			cmdline[i] = cmdline[i] == 0 ? ' ' : cmdline[i];
		}
		if (strstr(cmdline, "wpa_supplicant") == NULL || strstr(cmdline, HOME "/wpa.conf") == NULL) {
			continue;
		}
		say("a wpa_supplicant of a run before this one (%d) is stopped\n", pid);
		kill(pid, SIGTERM);
		bool there = true;
		for (int i = 0; i < 30 && (there = kill(pid, 0) == 0); i++) {
			usleep(100000);
		}
		if (there) {
			kill(pid, SIGKILL);
		}
	}
	closedir(d);
}

static int
control_open(const char *tag)
{
	struct sockaddr_un me = { .sun_family = AF_UNIX }, it = { .sun_family = AF_UNIX };
	int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);

	if (s < 0) {
		return -1;
	}
	snprintf(me.sun_path, sizeof(me.sun_path), HOME "/wifid-%d-%s", getpid(), tag);
	unlink(me.sun_path);
	snprintf(it.sun_path, sizeof(it.sun_path), HOME "/%s", ifname);
	/*
	 * The wpa_supplicant answers to this end as the wifi user (supplicant_start()), and a datagram to a socket's path
	 * needs leave to write it: the socket the wifi group's and writable by it, whatever umask this program was started
	 * with (with 022 every reply was refused, and the radio was given up as ATTACH went unanswered).
	 */
	if (bind(s, (struct sockaddr *)&me, sizeof(me)) != 0 || chown(me.sun_path, 0, AID_WIFI) != 0 ||
	    chmod(me.sun_path, 0660) != 0 || connect(s, (struct sockaddr *)&it, sizeof(it)) != 0) {
		close(s);
		unlink(me.sun_path);
		return -1;
	}
	return s;
}

static bool
supplicant_start(void)
{
	const char *program = supplicant_program();
	char country[PROP_VALUE_MAX] = "", conf[256];
	int fd;

	if (program == NULL) {
		say("no wpa_supplicant among the vendor's programs\n");
		return false;
	}
	/*
	 * Android's wpa_supplicant makes itself the wifi user as it starts (os_program_init(): uid and gid AID_WIFI, only
	 * CAP_NET_ADMIN and CAP_NET_RAW left): its home, where it reads its configuration and makes its control socket
	 * and pid file, is the wifi user's.
	 */
	mkdir(HOME, 0770);
	if (chown(HOME, AID_WIFI, AID_WIFI) != 0 || chmod(HOME, 0770) != 0) {
		say(HOME ": %s\n", strerror(errno));
	}
	supplicant_stop();              /* (the sockets to one that ended in the middle of a join) */
	supplicant_stop_stale();
	control_sockets_clean(false);
	__system_property_get("ro.boot.wificountrycode", country);
	snprintf(conf, sizeof(conf), "ctrl_interface=" HOME "\nupdate_config=0\nap_scan=1\nfast_reauth=1\npmf=1\nsae_pwe=2\n"
	    "p2p_disabled=1\n%s%s%s", strlen(country) == 2 && strcmp(country, "00") != 0 ? "country=" : "",
	    strlen(country) == 2 && strcmp(country, "00") != 0 ? country : "",
	    strlen(country) == 2 && strcmp(country, "00") != 0 ? "\n" : "");
	if ((fd = open(HOME "/wpa.conf", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0640)) < 0 ||
	    fchown(fd, 0, AID_WIFI) != 0 || fchmod(fd, 0640) != 0 || write(fd, conf, strlen(conf)) != (ssize_t)strlen(conf)) {
		say(HOME "/wpa.conf: %s\n", strerror(errno));
		if (fd >= 0) {
			close(fd);
		}
		return false;
	}
	close(fd);
	supplicant_starts++;
	supplicant_started_at = now_ms();
	if ((supplicant = fork()) == 0) {
		int null = open("/dev/null", O_RDWR);

		prctl(PR_SET_PDEATHSIG, SIGTERM);
		if (null >= 0) {
			dup2(null, 0);
			dup2(null, 1);
			close(null);
		}
		for (int i = 3; i < 256; i++) {
			close(i);
		}
		execl(program, "wpa_supplicant", "-i", ifname, "-D", "nl80211", "-c", HOME "/wpa.conf", (char *)NULL);
		_exit(127);
	}
	if (supplicant < 0) {
		say("fork: %s\n", strerror(errno));
		supplicant = 0;
		return false;
	}
	/* its control socket, once it has made it */
	for (int i = 0; i < 100; i++) {
		int status;

		if (waitpid(supplicant, &status, WNOHANG) == supplicant) {
			say("%s ended at once (%s %d)\n", program, WIFEXITED(status) ? "exit" : "signal",
			    WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
			supplicant = 0;
			supplicant_said();
			return false;
		}
		if ((command_socket = control_open("c")) >= 0) {
			break;
		}
		usleep(100000);
	}
	control_new();
	if (command_socket < 0 || (event_socket = control_open("e")) < 0) {
		say("the wpa_supplicant's control interface is not there after 10 s\n");
		supplicant_said();
		supplicant_stop();
		return false;
	}
	char reply[16];
	if (send(event_socket, "ATTACH", 6, 0) != 6 || poll(&(struct pollfd){ .fd = event_socket, .events = POLLIN }, 1, 5000) != 1 ||
	    recv(event_socket, reply, sizeof(reply), 0) < 2 || strncmp(reply, "OK", 2) != 0) {
		say("the wpa_supplicant takes no listener for its events\n");
		supplicant_stop();
		return false;
	}
	say("the wpa_supplicant (%d, %s) runs on %s\n", supplicant, program, ifname);
	return true;
}

/* ---- the radio, said to the kernel ------------------------------------------------------------------------------- */

static void
ready_tell(void)
{
	struct gsi_wifi_ready r;
	char reply[4096], country[PROP_VALUE_MAX] = "";

	memset(&r, 0, sizeof(r));
	snprintf(r.name, sizeof(r.name), "%s", ifname);
	r.index = (int32_t)if_nametoindex(ifname);
	interface_address(r.address);
	/* (the radio's own; where Linux has none for it, what the phone was made for, if it says; else the world's) */
	if (!radio_country(r.country)) {
		__system_property_get("ro.boot.wificountrycode", country);
		r.country[0] = strlen(country) == 2 ? country[0] : '0';
		r.country[1] = strlen(country) == 2 ? country[1] : '0';
	}
	snprintf(r.how, sizeof(r.how), "%s", how);
	/*
	 * the channels the radio may use where it is (its regulatory domain): "Mode[G] Channels:", then a line for each,
	 * " 52 = 5260 MHz (NO_IR) (DFS)" -- (NO_IR) it may only listen there, (DFS) it has to look out for radar too
	 * (wpa_supplicant's ctrl_iface.c, ctrl_iface_get_capability_freq()); the same channel in several modes once
	 */
	if (control("GET_CAPABILITY freq", reply, sizeof(reply)) > 0) {
		for (char *line = reply; line != NULL && *line != 0 && r.channel_count < GSI_WIFI_CHANNELS_MOST;) {
			char *next = strchr(line, '\n');
			int number, f;
			bool known = false;

			if (next != NULL) {
				*next++ = 0;
			}
			if (sscanf(line, " %d = %d MHz", &number, &f) == 2 && f >= 2400 && f < 7200) {
				for (unsigned i = 0; i < r.channel_count; i++) {
					known |= r.channels[i].frequency == f;
				}
				if (!known) {
					r.channels[r.channel_count].frequency = (uint16_t)f;
					r.channels[r.channel_count++].flags = (strstr(line, "(NO_IR)") != NULL ? 1 : 0) |
					    (strstr(line, "(DFS)") != NULL ? 3 : 0);
				}
			}
			line = next;
		}
		/*
		 * (a driver that says nothing of either -- the Snapdragons' does not -- leaves it to what holds nearly everywhere:
		 * the 5 GHz channels between 5250 and 5730 MHz listen for radar)
		 */
		bool flagged = false;

		for (unsigned i = 0; i < r.channel_count; i++) {
			flagged |= r.channels[i].flags != 0;
		}
		for (unsigned i = 0; i < r.channel_count && !flagged; i++) {
			r.channels[i].flags = r.channels[i].frequency > 5250 && r.channels[i].frequency < 5730 ? 3 : 0;
		}
	}
	say("the radio is up (%s): %s, index %d, %u channels\n", how, ifname, r.index, r.channel_count);
	tell(GSI_WIFI_READY, 0, 0, &r, sizeof(r));
}

/* the network of FILE: its name on the first line, its passphrase on the second (none: an open one) */
static bool
network_read(struct gsi_wifi_join *j)
{
	char text[256], *name, *phrase;
	int fd;
	ssize_t n;

	memset(j, 0, sizeof(*j));
	if (network_file == NULL || (fd = open(network_file, O_RDONLY | O_CLOEXEC)) < 0) {
		return false;
	}
	n = read(fd, text, sizeof(text) - 1);
	close(fd);
	if (n <= 0) {
		return false;
	}
	text[n] = 0;
	name = text;
	phrase = strchr(text, '\n');
	if (phrase != NULL) {
		*phrase++ = 0;
		phrase[strcspn(phrase, "\r\n")] = 0;
	}
	name[strcspn(name, "\r")] = 0;
	if (strlen(name) == 0 || strlen(name) > 32 || (phrase != NULL && strlen(phrase) > 64)) {
		wipe(text, sizeof(text));
		return false;
	}
	j->ssid_length = (uint8_t)strlen(name);
	memcpy(j->ssid, name, j->ssid_length);
	if (phrase != NULL && *phrase != 0) {
		j->security = GSI_WIFI_PSK;
		j->passphrase_length = (uint8_t)strlen(phrase);
		memcpy(j->passphrase, phrase, j->passphrase_length);
	}
	wipe(text, sizeof(text));
	return true;
}

/* ---- by hand ---------------------------------------------------------------------------------------------------- */

static int
by_hand_run(void)
{
	struct gsi_wifi_scan everything;
	struct gsi_wifi_join j;
	int error;

	memset(&everything, 0, sizeof(everything));
	error = do_scan(0, &everything);
	say("scan: %d\n", error);
	if (!network_read(&j)) {
		say("no network given (-n FILE): no join\n");
		return 0;
	}
	error = do_join(0, &j);
	wipe(&j, sizeof(j));
	say("join: %d\n", error);
	if (error == GSI_WIFI_E_OK) {
		for (int i = 0; i < 4; i++) {
			struct gsi_wifi_quality q;

			quality_now(&q);
			say("joined: %d dBm (noise %d), %u kbit/s over %u MHz at %u MHz, kind %u\n", q.rssi, q.noise, q.tx_kbps,
			    q.tx_mhz, q.frequency, q.tx_kind);
			sleep(5);
		}
		do_leave();
	}
	return error;
}

/* ---- the whole of it -------------------------------------------------------------------------------------------- */

static bool
bring_up(void)
{
	ifname[0] = 0;
	if (!radio_up()) {
		say("no radio: neither the HAL nor Linux has a Wi-Fi interface\n");
		return false;
	}
	interface_prepare();
	return supplicant_start();
}

static void
on_end(int signal_number)
{
	if (supplicant > 0) {
		kill(supplicant, SIGTERM);
	}
	_exit(128 + signal_number);
}

int
main(int argc, char **argv)
{
	int opt;
	struct gsi_wifi_join standing;

	while ((opt = getopt(argc, argv, "tn:")) != -1) {
		switch (opt) {
		case 't': by_hand = true; break;
		case 'n': network_file = optarg; break;
		default:
			fprintf(stderr, "usage: darwin-wifid [-t] [-n FILE]\n");
			return 2;
		}
	}
	if (network_file == NULL) {
		network_file = getenv("DARWIN_WIFI_NETWORK");  /* (start.sh's, darwin-launcher's environment) */
	}
	signal(SIGPIPE, SIG_IGN);
	/* (its wpa_supplicant ends with it, however it ends: nothing else would end it -- supplicant_stop_stale()) */
	signal(SIGTERM, on_end);
	signal(SIGINT, on_end);
	signal(SIGHUP, on_end);
	if (!by_hand) {
		kernel = GSI_WIFI_WIFID_FD;
		prctl(PR_SET_PDEATHSIG, SIGTERM);
	}
	if (!bring_up()) {
		tell(GSI_WIFI_GONE, 0, 0, NULL, 0);
		/* (nothing more to say: it stays until darwin-launcher ends, so that the kernel does not take its end for a fault) */
		if (!by_hand) {
			char m[64];

			while (recv(kernel, m, sizeof(m), 0) > 0) {
			}
		}
		return 1;
	}
	if (by_hand) {
		int r = by_hand_run();

		supplicant_stop();
		return r;
	}
	ready_tell();
	if (network_read(&standing)) {
		say("a network is given to be joined (%s)\n", network_file);
		tell(GSI_WIFI_STANDING, 0, 0, &standing, sizeof(standing));
		wipe(&standing, sizeof(standing));
	}
	for (;;) {
		struct pollfd p[2] = { { .fd = kernel, .events = POLLIN }, { .fd = event_socket, .events = POLLIN } };
		struct {
			struct gsi_wifi_msg m;
			uint8_t body[GSI_WIFI_BODY_MOST];
		} q;

		if (poll(p, event_socket >= 0 ? 2 : 1, 1000) < 0 && errno != EINTR) {
			break;
		}
		if (p[0].revents & (POLLIN | POLLHUP | POLLERR)) {
			ssize_t n = recv(kernel, &q, sizeof(q), 0);

			if (n <= 0) {
				break;          /* darwin-launcher is gone */
			}
			if ((size_t)n >= sizeof(q.m) && q.m.magic == GSI_WIFI_MAGIC && q.m.length <= (size_t)n - sizeof(q.m)) {
				request(&q.m, q.body);
				memset(&q, 0, sizeof(q));
			}
			wipe(&q, sizeof(q));    /* (a join's has the passphrase) */
		}
		if (event_socket >= 0 && (p[1].revents & POLLIN)) {
			char line[1024];

			while (next_event(line, sizeof(line), 0)) {
				event(line);
			}
		}
		/* the wpa_supplicant ended: started again (a few times, a while apart), and the radio said to be there again */
		if (supplicant > 0 && waitpid(supplicant, NULL, WNOHANG) == supplicant) {
			supplicant = 0;
			say("the wpa_supplicant ended\n");
			supplicant_said();
			supplicant_stop();
			if (joined) {
				joined = false;
				tell(GSI_WIFI_LOST, 0, GSI_WIFI_E_DOWN, NULL, 0);
			}
		}
		if (supplicant == 0 && supplicant_starts < 6 && now_ms() - supplicant_started_at > 10000) {
			if (if_nametoindex(ifname) == 0 && !radio_up()) {
				continue;
			}
			interface_prepare();
			if (supplicant_start()) {
				ready_tell();
			} else if (supplicant_starts >= 6) {
				tell(GSI_WIFI_GONE, 0, 0, NULL, 0);
			}
		}
	}
	supplicant_stop();
	return 0;
}
