/*
 * Darwin arch/um: darwin-wifid, the Wi-Fi's host (osfmk/um/um_wifi.h). The launcher starts it before the kernel with
 * its end of their socket on UMW_WIFID_FD; it brings the phone's radio up, runs a wpa_supplicant of its own on the
 * radio's interface, and from then on answers the kernel's station requests (bsd/dev/um/um_wifi.c) through it, until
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
 * and the kernel told (UMW_LOST): Darwin decides what to join next. If the wpa_supplicant ends, it is started again,
 * and the kernel told the radio is there again (UMW_READY).
 *
 * What it says goes to stderr, which is umk's (the machine's console): the steps, the outcomes, and the events of the
 * wpa_supplicant by their names -- never a network's name or its passphrase. If the wpa_supplicant does not start,
 * the end of its log (logcat) is said too.
 *
 *   darwin-wifid [-n FILE]                     umk's
 *   darwin-wifid -t [-n FILE]                  by hand, as root, with nothing else using the radio (on a phone's own
 *                                              Android: Wi-Fi switched off first): the radio brought up, a scan, and
 *                                              the network of FILE joined for 20 s, if there is one
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/ethtool.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "um_wifi.h"

#define say(...)                fprintf(stderr, "darwin-wifid: " __VA_ARGS__)
#define HOME                    "/dev/darwin-wifi"
#define AID_WIFI                1010                    /* (system/core/libcutils/include/private/android_filesystem_config.h) */
#define NOISE_FLOOR             (-95)   /* what is said where the radio does not tell its noise (as kernel/lx) */
#define SCAN_FRESH_S            60      /* access points the wpa_supplicant last heard longer ago are not passed on */
#define HEARD_MOST              128     /* (as sta.c's list) */

static char ifname[IFNAMSIZ];
static char how[32] = "?";
static const char *network_file;
static bool by_hand;
static int kernel = -1;                 /* the kernel's socket (UMW_WIFID_FD); -1 by hand */

static uint64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* the milliseconds until UNTIL, none if it has passed */
static int
left_ms(uint64_t until)
{
	const uint64_t now = now_ms();

	return until > now ? (int)(until - now) : 0;
}

/* ---- the Wi-Fi HAL: android.hardware.wifi, stable AIDL, through libbinder_ndk ------------------------------------ */

typedef struct AIBinder AIBinder;
typedef struct AIBinder_Class AIBinder_Class;
typedef struct AParcel AParcel;
typedef struct AStatus AStatus;
typedef bool (*string_allocator)(void *data, int32_t length, char **buffer);

static struct {
	AIBinder *(*check_service)(const char *);
	AIBinder *(*get_service)(const char *);         /* (may be missing: then only check_service) */
	bool (*is_declared)(const char *);
	AIBinder_Class *(*class_define)(const char *, void *(*)(void *), void (*)(void *),
	    int32_t (*)(AIBinder *, uint32_t, const AParcel *, AParcel *));
	bool (*associate_class)(AIBinder *, const AIBinder_Class *);
	void (*dec_strong)(AIBinder *);
	int32_t (*prepare)(AIBinder *, AParcel **);
	int32_t (*transact)(AIBinder *, uint32_t, AParcel **, AParcel **, uint32_t);
	void (*parcel_delete)(AParcel *);
	int32_t (*write_int32)(AParcel *, int32_t);
	int32_t (*read_int32)(const AParcel *, int32_t *);
	int32_t (*read_binder)(const AParcel *, AIBinder **);
	int32_t (*read_string)(const AParcel *, void *, string_allocator);
	int32_t (*get_position)(const AParcel *);
	int32_t (*set_position)(const AParcel *, int32_t);
	int32_t (*read_status)(const AParcel *, AStatus **);
	bool (*status_ok)(const AStatus *);
	int32_t (*status_exception)(const AStatus *);
	int32_t (*status_specific)(const AStatus *);
	int32_t (*status_status)(const AStatus *);
	void (*status_delete)(AStatus *);
} nb;

#define WIFI_SERVICE            "android.hardware.wifi.IWifi/default"
/* the methods (stable AIDL: frozen, in the order of IWifi.aidl, IWifiChip.aidl and IWifiStaIface.aidl, from 1) */
#define W_GET_CHIP              1       /* (int chipId) -> IWifiChip */
#define W_GET_CHIP_IDS          2       /* -> int[] */
#define W_START                 5
#define C_CONFIGURE_CHIP        1       /* (int modeId) */
#define C_CREATE_STA_IFACE      7       /* -> IWifiStaIface */
#define C_GET_AVAILABLE_MODES   13      /* -> ChipMode[] */
#define C_GET_MODE              18      /* -> int; fails while no mode is configured */
#define C_GET_STA_IFACE_NAMES   24      /* -> String[] */
#define S_GET_NAME              1       /* -> String */
#define EX_TRANSACTION_FAILED   (-129)  /* (this file's: the call did not get there) */

static AIBinder_Class *wifi_class, *chip_class, *sta_class;

static void *cls_create(void *args) { return args; }
static void cls_destroy(void *data) { (void)data; }
static int32_t
cls_transact(AIBinder *b, uint32_t code, const AParcel *in, AParcel *out)
{
	(void)b, (void)code, (void)in, (void)out;
	return -38;                             /* STATUS_UNKNOWN_TRANSACTION: no one calls these */
}

static bool
hal_library(void)
{
	void *lib = dlopen("libbinder_ndk.so", RTLD_NOW);

	if (lib == NULL) {
		say("hal: no libbinder_ndk: %s\n", dlerror());
		return false;
	}
#define SYM(field, name) (*(void **)&nb.field = dlsym(lib, name))
	SYM(check_service, "AServiceManager_checkService");
	SYM(get_service, "AServiceManager_getService");
	SYM(is_declared, "AServiceManager_isDeclared");
	SYM(class_define, "AIBinder_Class_define");
	SYM(associate_class, "AIBinder_associateClass");
	SYM(dec_strong, "AIBinder_decStrong");
	SYM(prepare, "AIBinder_prepareTransaction");
	SYM(transact, "AIBinder_transact");
	SYM(parcel_delete, "AParcel_delete");
	SYM(write_int32, "AParcel_writeInt32");
	SYM(read_int32, "AParcel_readInt32");
	SYM(read_binder, "AParcel_readStrongBinder");
	SYM(read_string, "AParcel_readString");
	SYM(get_position, "AParcel_getDataPosition");
	SYM(set_position, "AParcel_setDataPosition");
	SYM(read_status, "AParcel_readStatusHeader");
	SYM(status_ok, "AStatus_isOk");
	SYM(status_exception, "AStatus_getExceptionCode");
	SYM(status_specific, "AStatus_getServiceSpecificError");
	SYM(status_status, "AStatus_getStatus");
	SYM(status_delete, "AStatus_delete");
#undef SYM
	if (!nb.check_service || !nb.is_declared || !nb.class_define || !nb.associate_class || !nb.dec_strong ||
	    !nb.prepare || !nb.transact || !nb.parcel_delete || !nb.write_int32 || !nb.read_int32 || !nb.read_binder ||
	    !nb.read_string || !nb.get_position || !nb.set_position || !nb.read_status || !nb.status_ok ||
	    !nb.status_exception || !nb.status_specific || !nb.status_status || !nb.status_delete) {
		say("hal: libbinder_ndk lacks what is needed\n");
		return false;
	}
	wifi_class = nb.class_define("android.hardware.wifi.IWifi", cls_create, cls_destroy, cls_transact);
	chip_class = nb.class_define("android.hardware.wifi.IWifiChip", cls_create, cls_destroy, cls_transact);
	sta_class = nb.class_define("android.hardware.wifi.IWifiStaIface", cls_create, cls_destroy, cls_transact);
	return wifi_class != NULL && chip_class != NULL && sta_class != NULL;
}

/*
 * One call of the binder's method CODE, with up to one int argument (HAS_ARG): 0 if it was done, with the reply's
 * parcel in *reply (the caller's to delete) where reply is not NULL; else what the HAL answered, said in *why.
 */
static int32_t
call(AIBinder *binder, uint32_t code, bool has_arg, int32_t arg, AParcel **reply, char *why, size_t room)
{
	AParcel *in = NULL, *out = NULL;
	AStatus *status = NULL;
	int32_t r;

	if ((r = nb.prepare(binder, &in)) != 0) {
		snprintf(why, room, "prepare %d", r);
		return EX_TRANSACTION_FAILED;
	}
	if (has_arg && nb.write_int32(in, arg) != 0) {
		nb.parcel_delete(in);
		snprintf(why, room, "write");
		return EX_TRANSACTION_FAILED;
	}
	if ((r = nb.transact(binder, code, &in, &out, 0)) != 0) {
		snprintf(why, room, "transact %d", r);
		return EX_TRANSACTION_FAILED;
	}
	if (nb.read_status(out, &status) != 0 || status == NULL) {
		nb.parcel_delete(out);
		snprintf(why, room, "no status");
		return EX_TRANSACTION_FAILED;
	}
	if (nb.status_ok(status)) {
		r = 0;
	} else {
		r = nb.status_exception(status);
		snprintf(why, room, "exception %d, service error %d, status %d", r, nb.status_specific(status),
		    nb.status_status(status));
		r = r != 0 ? r : EX_TRANSACTION_FAILED;
	}
	nb.status_delete(status);
	if (r == 0 && reply != NULL) {
		*reply = out;
	} else {
		nb.parcel_delete(out);
	}
	return r;
}

struct sbuf {
	char text[IFNAMSIZ + 16];
};

static bool
sbuf_take(void *data, int32_t length, char **buffer)
{
	struct sbuf *s = data;

	if (length < 0) {
		*buffer = NULL;         /* (a null string) */
		return true;
	}
	if ((size_t)length >= sizeof(s->text)) {
		return false;
	}
	*buffer = s->text;
	return true;
}

/* a binder the reply holds, of CLS */
static AIBinder *
reply_binder(AParcel *reply, const AIBinder_Class *cls)
{
	AIBinder *b = NULL;

	if (nb.read_binder(reply, &b) != 0 || b == NULL) {
		return NULL;
	}
	if (!nb.associate_class(b, cls)) {
		nb.dec_strong(b);
		return NULL;
	}
	return b;
}

/* the radio up through the HAL; its station interface's name into ifname. false: not done (said why) */
static bool
hal_up(void)
{
	char why[96] = "";
	AIBinder *wifi = NULL, *chip = NULL, *sta = NULL;
	AParcel *reply = NULL;
	int32_t n = 0, id = 0, modes[8], mode_count = 0, r;
	struct sbuf name = { "" };
	bool done = false;

	if (!hal_library()) {
		return false;
	}
	if (!nb.is_declared(WIFI_SERVICE)) {
		say("hal: the vendor declares no %s (an older vendor's HAL is HIDL)\n", WIFI_SERVICE);
		return false;
	}
	/*
	 * (a vendor's HAL may be a lazy one, started when it is first asked for: getService() has init start it and waits a
	 * few seconds; checkService() only looks)
	 */
	for (int tries = 0; wifi == NULL && tries < 150; tries++) {
		if (tries != 0) {
			usleep(100000);
		}
		wifi = tries % 50 == 0 && nb.get_service != NULL ? nb.get_service(WIFI_SERVICE) : nb.check_service(WIFI_SERVICE);
	}
	if (wifi == NULL || !nb.associate_class(wifi, wifi_class)) {
		say("hal: %s is not there after 15 s\n", WIFI_SERVICE);
		goto out;
	}
	const uint64_t began = now_ms();
	if ((r = call(wifi, W_START, false, 0, NULL, why, sizeof(why))) != 0) {
		say("hal: start(): %s\n", why);
		goto out;
	}
	say("hal: start() in %llu ms\n", (unsigned long long)(now_ms() - began));
	if (call(wifi, W_GET_CHIP_IDS, false, 0, &reply, why, sizeof(why)) != 0 || nb.read_int32(reply, &n) != 0 || n < 1 ||
	    nb.read_int32(reply, &id) != 0) {
		say("hal: no chip (%s)\n", why);
		goto out;
	}
	nb.parcel_delete(reply);
	reply = NULL;
	if (call(wifi, W_GET_CHIP, true, id, &reply, why, sizeof(why)) != 0 || (chip = reply_binder(reply, chip_class)) == NULL) {
		say("hal: chip %d cannot be had (%s)\n", id, why);
		goto out;
	}
	nb.parcel_delete(reply);
	reply = NULL;
	/* a station interface the chip has already (a HAL started before, by this or by Android's framework) */
	if (call(chip, C_GET_STA_IFACE_NAMES, false, 0, &reply, why, sizeof(why)) == 0 && nb.read_int32(reply, &n) == 0 &&
	    n > 0 && nb.read_string(reply, &name, sbuf_take) == 0 && name.text[0] != 0) {
		snprintf(ifname, sizeof(ifname), "%s", name.text);
		snprintf(how, sizeof(how), "the HAL's, as it was");
		done = true;
		goto out;
	}
	if (reply != NULL) {
		nb.parcel_delete(reply);
		reply = NULL;
	}
	/* the chip in a mode: the one it is in, or the first of those it has that takes a station */
	if (call(chip, C_GET_MODE, false, 0, &reply, why, sizeof(why)) != 0) {
		if (call(chip, C_GET_AVAILABLE_MODES, false, 0, &reply, why, sizeof(why)) != 0 || nb.read_int32(reply, &n) != 0) {
			say("hal: the chip's modes cannot be had (%s)\n", why);
			goto out;
		}
		/* (ChipMode[]: each a non-null mark, then the parcelable: its size, its id, the rest) */
		for (int32_t i = 0; i < n && mode_count < 8; i++) {
			int32_t mark = 0, start, size = 0, mode = 0;

			if (nb.read_int32(reply, &mark) != 0 || mark == 0) {
				break;
			}
			start = nb.get_position(reply);
			if (nb.read_int32(reply, &size) != 0 || size < 8 || nb.read_int32(reply, &mode) != 0) {
				break;
			}
			modes[mode_count++] = mode;
			nb.set_position(reply, start + size);
		}
		nb.parcel_delete(reply);
		reply = NULL;
		r = -1;
		for (int32_t i = 0; i < mode_count && r != 0; i++) {
			const uint64_t at = now_ms();

			if ((r = call(chip, C_CONFIGURE_CHIP, true, modes[i], NULL, why, sizeof(why))) == 0) {
				say("hal: the chip configured in mode %d in %llu ms\n", modes[i], (unsigned long long)(now_ms() - at));
			} else {
				say("hal: configureChip(%d): %s\n", modes[i], why);
			}
		}
		if (r != 0) {
			say("hal: the chip takes none of its %d modes\n", mode_count);
			goto out;
		}
	} else {
		nb.parcel_delete(reply);
		reply = NULL;
	}
	if (call(chip, C_CREATE_STA_IFACE, false, 0, &reply, why, sizeof(why)) != 0 ||
	    (sta = reply_binder(reply, sta_class)) == NULL) {
		say("hal: createStaIface(): %s\n", why);
		goto out;
	}
	nb.parcel_delete(reply);
	reply = NULL;
	if (call(sta, S_GET_NAME, false, 0, &reply, why, sizeof(why)) != 0 || nb.read_string(reply, &name, sbuf_take) != 0 ||
	    name.text[0] == 0) {
		say("hal: the station interface has no name (%s)\n", why);
		goto out;
	}
	snprintf(ifname, sizeof(ifname), "%s", name.text);
	snprintf(how, sizeof(how), "the vendor's Wi-Fi HAL");
	done = true;
out:
	if (reply != NULL) {
		nb.parcel_delete(reply);
	}
	if (sta != NULL) {
		nb.dec_strong(sta);
	}
	if (chip != NULL) {
		nb.dec_strong(chip);
	}
	if (wifi != NULL) {
		nb.dec_strong(wifi);
	}
	return done;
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

static bool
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

/* Linux out of the way on the interface (see the top of osfmk/um/um_wifi.h), and the interface up */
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

static pid_t supplicant;
static int command_socket = -1, event_socket = -1;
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
		kill(supplicant, SIGTERM);
		for (int i = 0; i < 30 && waitpid(supplicant, NULL, WNOHANG) == 0; i++) {
			usleep(100000);
		}
		kill(supplicant, SIGKILL);
		waitpid(supplicant, NULL, WNOHANG);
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
		for (int i = 0; i < 30 && kill(pid, 0) == 0; i++) {
			usleep(100000);
		}
		kill(pid, SIGKILL);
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

/* a command on the control interface, its reply into REPLY (NUL-ended); its length, or -1 */
static int
control(const char *command, char *reply, size_t room)
{
	struct pollfd p = { .fd = command_socket, .events = POLLIN };
	ssize_t n;

	if (command_socket < 0 || send(command_socket, command, strlen(command), 0) < 0) {
		return -1;
	}
	if (poll(&p, 1, 10000) != 1 || (n = recv(command_socket, reply, room - 1, 0)) < 0) {
		reply[0] = 0;
		return -1;
	}
	reply[n] = 0;
	return (int)n;
}

static bool
control_ok(const char *command)
{
	char reply[64];

	return control(command, reply, sizeof(reply)) >= 2 && strncmp(reply, "OK", 2) == 0;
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

/* ---- what the wpa_supplicant says --------------------------------------------------------------------------------- */

/* the value of KEY= in a reply of lines KEY=VALUE, into OUT; false where there is no such line */
static bool
value_of(const char *text, const char *key, char *out, size_t room)
{
	const size_t k = strlen(key);

	for (const char *line = text; line != NULL && *line != 0; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
		if (strncmp(line, key, k) == 0 && line[k] == '=') {
			const char *v = line + k + 1, *end = strchr(v, '\n');
			size_t n = end != NULL ? (size_t)(end - v) : strlen(v);

			n = n < room - 1 ? n : room - 1;
			memcpy(out, v, n);
			out[n] = 0;
			return true;
		}
	}
	return false;
}

static long
number_of(const char *text, const char *key, long otherwise)
{
	char v[32];

	return value_of(text, key, v, sizeof(v)) ? strtol(v, NULL, 0) : otherwise;
}

static bool
address_from(const char *text, uint8_t out[6])
{
	unsigned b[6];

	if (sscanf(text, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
		return false;
	}
	for (int i = 0; i < 6; i++) {
		out[i] = (uint8_t)b[i];
	}
	return true;
}

static int
hex_digit(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* (BSS's fields: id, bssid, freq, beacon_int, capabilities, level, age, ie, ssid) */
#define BSS_MASK                "0x169f"

/* one access point as the wpa_supplicant has it (a reply of BSS); false if it is not one */
static bool
bss_from(const char *text, struct umw_bss *b)
{
	char v[UMW_ELEMENTS_MOST * 2 + 8];
	unsigned n = 0;

	memset(b, 0, sizeof(*b));
	if (!value_of(text, "bssid", v, sizeof(v)) || !address_from(v, b->bssid)) {
		return false;
	}
	b->frequency = (uint16_t)number_of(text, "freq", 0);
	b->beacon_interval = (uint16_t)number_of(text, "beacon_int", 100);
	b->capability = (uint16_t)number_of(text, "capabilities", 0);
	b->rssi = (int16_t)number_of(text, "level", -100);
	b->age_ms = (uint32_t)number_of(text, "age", 0) * 1000;
	/* (the elements in hex: a reply cut short at the end of its room is cut at a whole element below) */
	if (value_of(text, "ie", v, sizeof(v))) {
		for (const char *p = v; p[0] != 0 && p[1] != 0 && n < UMW_ELEMENTS_MOST; p += 2) {
			const int hi = hex_digit(p[0]), lo = hex_digit(p[1]);

			if (hi < 0 || lo < 0) {
				break;
			}
			b->elements[n++] = (uint8_t)(hi << 4 | lo);
		}
	}
	/* whole elements only, and the name from the first (element 0), as the beacon has it */
	unsigned whole = 0;
	while (whole + 2 <= n && whole + 2 + b->elements[whole + 1] <= n) {
		if (b->elements[whole] == 0 && b->ssid_length == 0 && b->elements[whole + 1] <= 32) {
			b->ssid_length = b->elements[whole + 1];
			memcpy(b->ssid, &b->elements[whole + 2], b->ssid_length);
		}
		whole += 2 + b->elements[whole + 1];
	}
	b->elements_length = (uint16_t)whole;
	return true;
}

/* the next event within TIMEOUT_MS, its "<N>" taken off, into LINE; false: none (or the wpa_supplicant is gone) */
static bool
next_event(char *line, size_t room, int timeout_ms)
{
	struct pollfd p = { .fd = event_socket, .events = POLLIN };
	char text[1024];
	ssize_t n;

	if (event_socket < 0 || poll(&p, 1, timeout_ms) != 1 || (n = recv(event_socket, text, sizeof(text) - 1, 0)) <= 0) {
		return false;
	}
	text[n] = 0;
	const char *s = text[0] == '<' && strchr(text, '>') != NULL ? strchr(text, '>') + 1 : text;
	snprintf(line, room, "%s", s);
	return true;
}

/* the event's name and nothing of what follows it (a network's name may) */
static void
event_said(const char *line)
{
	static unsigned said;
	char name[64];
	const char *reason = strstr(line, "reason=");
	size_t n = strcspn(line, " ");

	/*
	 * (not the ones that come all the time: the states it goes through, what it hears, and the "connection ... completed
	 * (auth)" Android's wpa_supplicant sends again on every SIGNAL_POLL)
	 */
	if (strncmp(line, "CTRL-EVENT-", 11) != 0 || strncmp(line, "CTRL-EVENT-BSS-", 15) == 0 ||
	    strncmp(line, "CTRL-EVENT-SCAN-", 16) == 0 || strncmp(line, "CTRL-EVENT-STATE-CHANGE", 23) == 0 ||
	    strncmp(line, "CTRL-EVENT-DSCP-POLICY", 22) == 0 || strncmp(line, "CTRL-EVENT-SUBNET-STATUS", 24) == 0 ||
	    strncmp(line, "CTRL-EVENT-NETWORK-ADDED", 24) == 0 || strstr(line, "completed (auth)") != NULL || said++ > 400) {
		return;
	}
	snprintf(name, sizeof(name), "%.*s", (int)(n < 60 ? n : 60), line);
	if (reason != NULL) {
		say("%s (%.*s)\n", name, (int)strcspn(reason, " "), reason);
	} else {
		say("%s\n", name);
	}
}

/* ---- the kernel's requests -------------------------------------------------------------------------------------- */

static bool joined, leaving;
static uint8_t joined_bssid[6];
static struct umw_joined current;

static void
tell(uint32_t op, uint32_t seq, int32_t a0, const void *body, uint32_t length)
{
	struct {
		struct umw_msg m;
		uint8_t body[UMW_BODY_MOST];
	} q;

	if (kernel < 0) {
		return;
	}
	memset(&q.m, 0, sizeof(q.m));
	q.m = (struct umw_msg){ .magic = UMW_MAGIC, .op = op, .seq = seq, .length = length, .a = { a0 } };
	if (length > 0) {
		memcpy(q.body, body, length);
	}
	if (send(kernel, &q, sizeof(q.m) + length, MSG_NOSIGNAL) < 0 && errno == EPIPE) {
		exit(0);
	}
}

static int
radio_kind(const struct umw_bss *b, const char *width)
{
	int kind = UMW_RATE_LEGACY;

	if (strstr(width, "no HT") != NULL) {
		return UMW_RATE_LEGACY;
	}
	for (unsigned at = 0; at + 2 <= b->elements_length; at += 2 + b->elements[at + 1]) {
		const uint8_t id = b->elements[at];

		if (id == 255 && b->elements[at + 1] >= 1 && b->elements[at + 2] == 35) {
			return UMW_RATE_HE;
		}
		if (id == 191 && kind < UMW_RATE_VHT) {
			kind = UMW_RATE_VHT;
		} else if (id == 45 && kind < UMW_RATE_HT) {
			kind = UMW_RATE_HT;
		}
	}
	return kind;
}

static void
quality_now(struct umw_quality *q)
{
	char reply[512], width[32] = "";
	long noise;

	memset(q, 0, sizeof(*q));
	if (control("SIGNAL_POLL", reply, sizeof(reply)) <= 0 || strncmp(reply, "FAIL", 4) == 0) {
		*q = current.quality;
		return;
	}
	q->rssi = (int16_t)number_of(reply, "RSSI", current.quality.rssi);
	noise = number_of(reply, "NOISE", 9999);
	q->noise = (int16_t)(noise < 0 && noise > -150 ? noise : NOISE_FLOOR);
	q->tx_kbps = (uint32_t)number_of(reply, "LINKSPEED", 0) * 1000;
	q->frequency = (uint16_t)number_of(reply, "FREQUENCY", current.bss.frequency);
	value_of(reply, "WIDTH", width, sizeof(width));
	q->tx_mhz = (uint16_t)(atoi(width) > 0 ? atoi(width) : 20);
	q->tx_kind = (uint8_t)radio_kind(&current.bss, width);
}

/* what the network joined is, from the wpa_supplicant: the access point, and how it is heard */
static void
joined_now(void)
{
	char reply[4096], v[32], command[64];

	if (control("STATUS", reply, sizeof(reply)) > 0 && value_of(reply, "bssid", v, sizeof(v))) {
		address_from(v, joined_bssid);
	}
	snprintf(command, sizeof(command), "BSS %02x:%02x:%02x:%02x:%02x:%02x MASK=" BSS_MASK, joined_bssid[0],
	    joined_bssid[1], joined_bssid[2], joined_bssid[3], joined_bssid[4], joined_bssid[5]);
	if (control(command, reply, sizeof(reply)) <= 0 || !bss_from(reply, &current.bss)) {
		memcpy(current.bss.bssid, joined_bssid, 6);
	}
	quality_now(&current.quality);
	current.bss.rssi = current.quality.rssi;
}

static int
do_power(bool on)
{
	if (!on) {
		if (joined) {
			leaving = true;
			control_ok("DISCONNECT");
		}
		control_ok("REMOVE_NETWORK all");
		joined = false;
		return interface_flags(false) ? UMW_E_OK : UMW_E_IO;
	}
	return interface_flags(true) ? UMW_E_OK : UMW_E_IO;
}

static void
hex_of(char *out, const uint8_t *bytes, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		sprintf(out + 2 * i, "%02x", bytes[i]);
	}
	out[2 * n] = 0;
}

static int
do_scan(uint32_t seq, const struct umw_scan *s)
{
	char command[512], reply[4096], line[1024];
	int at;
	unsigned count = 0;
	uint64_t until;
	bool done = false;

	at = snprintf(command, sizeof(command), "SCAN");
	if (s->frequency_count > 0) {
		at += snprintf(command + at, sizeof(command) - at, " freq=");
		for (unsigned i = 0; i < s->frequency_count && i < 64 && at < (int)sizeof(command) - 80; i++) {
			at += snprintf(command + at, sizeof(command) - at, "%s%u", i ? "," : "", s->frequencies[i]);
		}
	}
	if (s->passive) {
		at += snprintf(command + at, sizeof(command) - at, " passive=1");
	}
	if (s->ssid_length > 0 && s->ssid_length <= 32) {
		at += snprintf(command + at, sizeof(command) - at, " ssid ");
		hex_of(command + at, s->ssid, s->ssid_length);
	}
	if (control(command, reply, sizeof(reply)) < 0) {
		return UMW_E_DOWN;
	}
	if (strncmp(reply, "FAIL-BUSY", 9) != 0 && strncmp(reply, "OK", 2) != 0 && control("SCAN", reply, sizeof(reply)) >= 0 &&
	    strncmp(reply, "FAIL-BUSY", 9) != 0 && strncmp(reply, "OK", 2) != 0) {
		say("a scan is refused (%.40s)\n", reply);
		return UMW_E_IO;
	}
	for (until = now_ms() + 20000; !done && now_ms() < until;) {
		if (!next_event(line, sizeof(line), left_ms(until))) {
			continue;
		}
		if (strncmp(line, "CTRL-EVENT-SCAN-RESULTS", 23) == 0) {
			done = true;
		} else if (strncmp(line, "CTRL-EVENT-SCAN-FAILED", 22) == 0) {
			say("a scan failed (%.60s)\n", line);
			return UMW_E_IO;
		}
	}
	if (!done) {
		return UMW_E_TIMEOUT;
	}
	/* every access point it knows of, one at a time (a reply has 4096 bytes of room) */
	snprintf(command, sizeof(command), "BSS FIRST MASK=" BSS_MASK);
	while (count < HEARD_MOST && control(command, reply, sizeof(reply)) > 0 && reply[0] != 0 &&
	    strncmp(reply, "FAIL", 4) != 0) {
		struct umw_bss b;
		const long id = number_of(reply, "id", -1);

		if (bss_from(reply, &b) && b.age_ms <= SCAN_FRESH_S * 1000) {
			tell(UMW_BSS, seq, 0, &b, (uint32_t)(sizeof(b) - UMW_ELEMENTS_MOST + b.elements_length));
			count++;
		}
		if (id < 0) {
			break;
		}
		snprintf(command, sizeof(command), "BSS NEXT-%ld MASK=" BSS_MASK, id);
	}
	if (by_hand) {
		say("a scan: %u access points\n", count);
	}
	return UMW_E_OK;
}

static int
do_join(uint32_t seq, const struct umw_join *j)
{
	char command[256], reply[64], line[1024], hex[80];
	int error = UMW_E_TIMEOUT;
	unsigned rejected = 0, not_found = 0;
	long id;

	if (j->ssid_length == 0 || j->ssid_length > 32 || j->passphrase_length > 64) {
		return UMW_E_INVALID;
	}
	leaving = true;
	control_ok("DISCONNECT");
	control_ok("REMOVE_NETWORK all");
	joined = leaving = false;
	if (control("ADD_NETWORK", reply, sizeof(reply)) <= 0 || (id = strtol(reply, NULL, 10)) < 0 || !isdigit((unsigned char)reply[0])) {
		return UMW_E_IO;
	}
	hex_of(hex, j->ssid, j->ssid_length);
	snprintf(command, sizeof(command), "SET_NETWORK %ld ssid %s", id, hex);
	bool ok = control_ok(command);
	snprintf(command, sizeof(command), "SET_NETWORK %ld scan_ssid 1", id);
	ok &= control_ok(command);
	if (memcmp(j->bssid, "\0\0\0\0\0\0", 6) != 0) {
		snprintf(command, sizeof(command), "SET_NETWORK %ld bssid %02x:%02x:%02x:%02x:%02x:%02x", id, j->bssid[0],
		    j->bssid[1], j->bssid[2], j->bssid[3], j->bssid[4], j->bssid[5]);
		ok &= control_ok(command);
	}
	if (j->security == UMW_OPEN) {
		snprintf(command, sizeof(command), "SET_NETWORK %ld key_mgmt NONE", id);
		ok &= control_ok(command);
	} else if (j->passphrase_length >= 8 && j->passphrase_length <= 63) {
		/* (WPA3 too: SAE takes the passphrase itself; where the driver has no SAE it is left out) */
		snprintf(command, sizeof(command), "SET_NETWORK %ld key_mgmt WPA-PSK WPA-PSK-SHA256 SAE", id);
		if (!control_ok(command)) {
			snprintf(command, sizeof(command), "SET_NETWORK %ld key_mgmt WPA-PSK WPA-PSK-SHA256", id);
			ok &= control_ok(command);
		}
		snprintf(command, sizeof(command), "SET_NETWORK %ld psk \"%.*s\"", id, j->passphrase_length, j->passphrase);
		ok &= control_ok(command);
		snprintf(command, sizeof(command), "SET_NETWORK %ld sae_password \"%.*s\"", id, j->passphrase_length,
		    j->passphrase);
		(void)control_ok(command);
		snprintf(command, sizeof(command), "SET_NETWORK %ld ieee80211w 1", id);
		(void)control_ok(command);
	} else if (j->has_pmk || j->passphrase_length == 64) {
		char key[65];

		if (j->has_pmk) {
			hex_of(key, j->pmk, 32);
		} else {
			snprintf(key, sizeof(key), "%.64s", j->passphrase);
		}
		snprintf(command, sizeof(command), "SET_NETWORK %ld key_mgmt WPA-PSK WPA-PSK-SHA256", id);
		ok &= control_ok(command);
		snprintf(command, sizeof(command), "SET_NETWORK %ld psk %s", id, key);
		ok &= control_ok(command);
		snprintf(command, sizeof(command), "SET_NETWORK %ld ieee80211w 1", id);
		(void)control_ok(command);
		memset(key, 0, sizeof(key));
	} else {
		ok = false;
	}
	memset(command, 0, sizeof(command));
	snprintf(command, sizeof(command), "SELECT_NETWORK %ld", id);
	if (!ok || !control_ok(command)) {
		control_ok("REMOVE_NETWORK all");
		return ok ? UMW_E_IO : UMW_E_INVALID;
	}
	for (uint64_t until = now_ms() + 40000; now_ms() < until;) {
		if (!next_event(line, sizeof(line), left_ms(until))) {
			if (supplicant > 0 && waitpid(supplicant, NULL, WNOHANG) == supplicant) {
				supplicant = 0;
				return UMW_E_DOWN;
			}
			continue;
		}
		event_said(line);
		if (strncmp(line, "CTRL-EVENT-CONNECTED", 20) == 0) {
			error = UMW_E_OK;
			break;
		}
		if (strncmp(line, "CTRL-EVENT-SSID-TEMP-DISABLED", 29) == 0) {
			error = strstr(line, "reason=WRONG_KEY") != NULL ? UMW_E_KEY : UMW_E_REFUSED;
			break;
		}
		if ((strncmp(line, "CTRL-EVENT-ASSOC-REJECT", 23) == 0 || strncmp(line, "CTRL-EVENT-AUTH-REJECT", 22) == 0) &&
		    ++rejected >= 3) {
			error = UMW_E_REFUSED;
			break;
		}
		if (strncmp(line, "CTRL-EVENT-NETWORK-NOT-FOUND", 28) == 0 && ++not_found >= 3) {
			error = UMW_E_NOTFOUND;
			break;
		}
	}
	if (error != UMW_E_OK) {
		control_ok("REMOVE_NETWORK all");
		return error;
	}
	joined = true;
	joined_now();
	tell(UMW_JOINED, seq, 0, &current, sizeof(current));
	return UMW_E_OK;
}

static int
do_leave(void)
{
	leaving = true;
	control_ok("DISCONNECT");
	control_ok("REMOVE_NETWORK all");
	joined = false;
	return UMW_E_OK;
}

static void do_country(uint32_t seq, int32_t asked);

static void
request(const struct umw_msg *m, const uint8_t *body)
{
	struct umw_quality q;
	int error;

	switch (m->op) {
	case UMW_POWER:
		tell(UMW_DONE, m->seq, do_power(m->a[0] != 0), NULL, 0);
		break;
	case UMW_SCAN:
		error = m->length >= sizeof(struct umw_scan) ? do_scan(m->seq, (const struct umw_scan *)(const void *)body) :
		    UMW_E_INVALID;
		tell(UMW_DONE, m->seq, error, NULL, 0);
		break;
	case UMW_JOIN:
		error = m->length >= sizeof(struct umw_join) ? do_join(m->seq, (const struct umw_join *)(const void *)body) :
		    UMW_E_INVALID;
		say("a join: %d\n", error);
		tell(UMW_DONE, m->seq, error, NULL, 0);
		break;
	case UMW_LEAVE:
		tell(UMW_DONE, m->seq, do_leave(), NULL, 0);
		break;
	case UMW_COUNTRY:
		do_country(m->seq, m->a[0]);
		break;
	case UMW_QUALITY:
		if (joined) {
			quality_now(&q);
			current.quality = q;
		} else {
			memset(&q, 0, sizeof(q));
		}
		tell(UMW_DONE, m->seq, UMW_E_OK, &q, sizeof(q));
		break;
	default:
		tell(UMW_DONE, m->seq, UMW_E_INVALID, NULL, 0);
		break;
	}
}

/* an event that came while nothing was asked */
static void
event(const char *line)
{
	event_said(line);
	if (strncmp(line, "CTRL-EVENT-DISCONNECTED", 23) == 0) {
		if (joined && !leaving) {
			/* (forgotten: what is joined next is Darwin's to say, not the wpa_supplicant's) */
			joined = false;
			control_ok("REMOVE_NETWORK all");
			tell(UMW_LOST, 0, UMW_E_RESET, NULL, 0);
		}
		leaving = false;
	} else if (strncmp(line, "CTRL-EVENT-CONNECTED", 20) == 0 && joined) {
		/*
		 * Another access point of the network (a roam): what is joined told again. The access point is the event's own
		 * ("... onnection to <bssid> completed"), not asked for: Android's wpa_supplicant answers every SIGNAL_POLL
		 * (joined_now()) with a "CTRL-EVENT-CONNECTED - connection to ... completed (auth)" -- asked on each, it was a
		 * loop that never let go, the kernel's requests unanswered.
		 */
		const char *to = strstr(line, "onnection to ");
		uint8_t now[6];

		if (to != NULL && address_from(to + 13, now) && memcmp(now, joined_bssid, 6) != 0) {
			joined_now();
			tell(UMW_JOINED, 0, 0, &current, sizeof(current));
		}
	}
}

/* ---- the radio's regulatory country, as Linux has it ------------------------------------------------------------ */

static void
nl_put(char *at, unsigned *used, uint16_t type, const void *data, uint16_t length)
{
	struct nlattr *a = (struct nlattr *)(void *)(at + *used);

	a->nla_type = type;
	a->nla_len = (uint16_t)(NLA_HDRLEN + length);
	memcpy(at + *used + NLA_HDRLEN, data, length);
	*used += NLA_ALIGN(a->nla_len);
}

/* One generic netlink request and the first message of its answer: its attributes' start and length, or -1 */
static int
nl_ask(int fd, uint16_t family, uint8_t command, const char *attributes, unsigned length, char *reply, size_t room,
    char **first)
{
	struct {
		struct nlmsghdr n;
		struct genlmsghdr g;
		char attributes[64];
	} q;
	struct nlmsghdr *n = (struct nlmsghdr *)(void *)reply;
	ssize_t got;

	memset(&q, 0, sizeof(q));
	q.n.nlmsg_len = (uint32_t)(NLMSG_LENGTH(GENL_HDRLEN) + length);
	q.n.nlmsg_type = family;
	q.n.nlmsg_flags = NLM_F_REQUEST;
	q.n.nlmsg_seq = 1;
	q.g.cmd = command;
	q.g.version = 1;
	memcpy(q.attributes, attributes, length);
	if (send(fd, &q, q.n.nlmsg_len, 0) < 0 || (got = recv(fd, reply, room, 0)) < (ssize_t)NLMSG_LENGTH(GENL_HDRLEN) ||
	    !NLMSG_OK(n, (unsigned)got) || n->nlmsg_type == NLMSG_ERROR) {
		return -1;
	}
	*first = (char *)NLMSG_DATA(n) + GENL_HDRLEN;
	return (int)(n->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN));
}

static const struct nlattr *
nl_find(const char *at, int length, uint16_t type)
{
	while (length >= NLA_HDRLEN) {
		const struct nlattr *a = (const struct nlattr *)(const void *)at;

		if (a->nla_len < NLA_HDRLEN || a->nla_len > length) {
			break;
		}
		if ((a->nla_type & NLA_TYPE_MASK) == type) {
			return a;
		}
		at += NLA_ALIGN(a->nla_len);
		length -= NLA_ALIGN(a->nla_len);
	}
	return NULL;
}

/*
 * The country whose rules the radio keeps to: nl80211's GET_REG asked of the radio's own wiphy, which a radio with rules
 * of its own (the Snapdragons' is "self-managed") keeps apart from the world's "00" that Linux has otherwise -- as
 * `iw reg get` shows it. Android's Wi-Fi sets it from the cell network and where the phone is; the radio keeps it until
 * it is set again. Two capitals, or false (no wiphy, no rules of its own, or the world's).
 */
static bool
radio_country(char out[2])
{
	char path[96], text[16], reply[4096], attributes[32], *first;
	unsigned used = 0;
	uint32_t phy;
	uint16_t family;
	const struct nlattr *a;
	struct timeval wait = { .tv_sec = 2 };
	int fd, length;
	bool found = false;
	FILE *f;

	snprintf(path, sizeof(path), "/sys/class/net/%s/phy80211/index", ifname);
	if ((f = fopen(path, "re")) == NULL) {
		return false;
	}
	if (fgets(text, sizeof(text), f) == NULL) {
		fclose(f);
		return false;
	}
	fclose(f);
	phy = (uint32_t)strtoul(text, NULL, 10);
	if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC)) < 0) {
		return false;
	}
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
	nl_put(attributes, &used, CTRL_ATTR_FAMILY_NAME, "nl80211", sizeof("nl80211"));
	length = nl_ask(fd, GENL_ID_CTRL, CTRL_CMD_GETFAMILY, attributes, used, reply, sizeof(reply), &first);
	if (length > 0 && (a = nl_find(first, length, CTRL_ATTR_FAMILY_ID)) != NULL) {
		memcpy(&family, (const char *)a + NLA_HDRLEN, sizeof(family));
		used = 0;
		nl_put(attributes, &used, NL80211_ATTR_WIPHY, &phy, sizeof(phy));
		length = nl_ask(fd, family, NL80211_CMD_GET_REG, attributes, used, reply, sizeof(reply), &first);
		if (length > 0 && (a = nl_find(first, length, NL80211_ATTR_REG_ALPHA2)) != NULL && a->nla_len >= NLA_HDRLEN + 2) {
			const char *code = (const char *)a + NLA_HDRLEN;

			if (isupper((unsigned char)code[0]) && isupper((unsigned char)code[1])) {
				out[0] = code[0];
				out[1] = code[1];
				found = true;
			}
		}
	}
	close(fd);
	return found;
}

/*
 * The country Darwin's locale settled on, for the radio (UMW_COUNTRY): asked of the radio's driver as Android's Wi-Fi asks
 * it (the wpa_supplicant's DRIVER COUNTRY, which the Snapdragons' and Broadcom's drivers take; else nl80211's request
 * of the world's rules, SET country), then the radio's country read back until it is the one asked for, a second at most.
 * The answer's body: what the radio keeps to now.
 */
static void
do_country(uint32_t seq, int32_t asked)
{
	char code[3] = { (char)(asked >> 8 & 0xff), (char)(asked & 0xff), 0 }, command[32], now[2] = { 0, 0 };
	int error = UMW_E_IO;

	if (!isupper((unsigned char)code[0]) || !isupper((unsigned char)code[1])) {
		tell(UMW_DONE, seq, UMW_E_INVALID, NULL, 0);
		return;
	}
	if (radio_country(now) && memcmp(now, code, 2) == 0) {
		tell(UMW_DONE, seq, UMW_E_OK, now, sizeof(now));
		return;
	}
	snprintf(command, sizeof(command), "DRIVER COUNTRY %s", code);
	if (!control_ok(command)) {
		snprintf(command, sizeof(command), "SET country %s", code);
		(void)control_ok(command);
	}
	for (int i = 0; i < 10; i++) {
		if (radio_country(now) && memcmp(now, code, 2) == 0) {
			error = UMW_E_OK;
			break;
		}
		usleep(100 * 1000);
	}
	say("the country asked for: %s; the radio keeps to %c%c\n", error == UMW_E_OK ? "taken" : "NOT taken",
	    now[0] != 0 ? now[0] : '?', now[1] != 0 ? now[1] : '?');
	tell(UMW_DONE, seq, error, now[0] != 0 ? now : NULL, now[0] != 0 ? sizeof(now) : 0);
}

/* ---- the radio, said to the kernel ------------------------------------------------------------------------------- */

static void
ready_tell(void)
{
	struct umw_ready r;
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
		for (char *line = reply; line != NULL && *line != 0 && r.channel_count < UMW_CHANNELS_MOST;) {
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
	tell(UMW_READY, 0, 0, &r, sizeof(r));
}

/* the network of FILE: its name on the first line, its passphrase on the second (none: an open one) */
static bool
network_read(struct umw_join *j)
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
		memset(text, 0, sizeof(text));
		return false;
	}
	j->ssid_length = (uint8_t)strlen(name);
	memcpy(j->ssid, name, j->ssid_length);
	if (phrase != NULL && *phrase != 0) {
		j->security = UMW_PSK;
		j->passphrase_length = (uint8_t)strlen(phrase);
		memcpy(j->passphrase, phrase, j->passphrase_length);
	}
	memset(text, 0, sizeof(text));
	return true;
}

/* ---- by hand ---------------------------------------------------------------------------------------------------- */

static int
by_hand_run(void)
{
	struct umw_scan everything;
	struct umw_join j;
	int error;

	memset(&everything, 0, sizeof(everything));
	error = do_scan(0, &everything);
	say("scan: %d\n", error);
	if (!network_read(&j)) {
		say("no network given (-n FILE): no join\n");
		return 0;
	}
	error = do_join(0, &j);
	memset(&j, 0, sizeof(j));
	say("join: %d\n", error);
	if (error == UMW_E_OK) {
		for (int i = 0; i < 4; i++) {
			struct umw_quality q;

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
	struct umw_join standing;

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
		network_file = getenv("DARWIN_WIFI_NETWORK");  /* (start.sh's, umk's environment) */
	}
	signal(SIGPIPE, SIG_IGN);
	/* (its wpa_supplicant ends with it, however it ends: nothing else would end it -- supplicant_stop_stale()) */
	signal(SIGTERM, on_end);
	signal(SIGINT, on_end);
	signal(SIGHUP, on_end);
	if (!by_hand) {
		kernel = UMW_WIFID_FD;
		prctl(PR_SET_PDEATHSIG, SIGTERM);
	}
	if (!bring_up()) {
		tell(UMW_GONE, 0, 0, NULL, 0);
		/* (nothing more to say: it stays until umk ends, so that the kernel does not take its end for a fault) */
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
		tell(UMW_STANDING, 0, 0, &standing, sizeof(standing));
		memset(&standing, 0, sizeof(standing));
	}
	for (;;) {
		struct pollfd p[2] = { { .fd = kernel, .events = POLLIN }, { .fd = event_socket, .events = POLLIN } };
		struct {
			struct umw_msg m;
			uint8_t body[UMW_BODY_MOST];
		} q;

		if (poll(p, event_socket >= 0 ? 2 : 1, 1000) < 0 && errno != EINTR) {
			break;
		}
		if (p[0].revents & (POLLIN | POLLHUP | POLLERR)) {
			ssize_t n = recv(kernel, &q, sizeof(q), 0);

			if (n <= 0) {
				break;          /* umk is gone */
			}
			if ((size_t)n >= sizeof(q.m) && q.m.magic == UMW_MAGIC && q.m.length <= (size_t)n - sizeof(q.m)) {
				request(&q.m, q.body);
				memset(&q, 0, sizeof(q));
			}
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
				tell(UMW_LOST, 0, UMW_E_DOWN, NULL, 0);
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
				tell(UMW_GONE, 0, 0, NULL, 0);
			}
		}
	}
	supplicant_stop();
	return 0;
}
