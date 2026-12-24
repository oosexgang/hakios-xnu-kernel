/*
 * darwin-wifid: the phone's radio brought up through the vendor's Wi-Fi HAL, as Android's framework does it (wifid.c has the
 * steps, and what is done where there is no such HAL).
 */
#include <dlfcn.h>
#include <string.h>
#include <unistd.h>

#include "wifid.h"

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
bool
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
