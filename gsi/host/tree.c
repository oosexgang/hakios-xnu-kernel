/*
 * Darwin GSI: the machine's device tree, in Apple's format (boot/loader/src/devicetree.c), and the iPhone and the
 * unit of it the machine says it is (machine.h).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include "clock.h"
#include "machine.h"
#include "say.h"
#include "gsi_audio.h"
#include "gsi_gpu.h"
#include "gsi_haptic.h"

struct dt {
	uint8_t *base, *cur, *end;
	uint32_t *counts[16];
	int depth;
};

/* the end, unless n bytes more fit */
static void
dt_room(const struct dt *w, size_t n)
{
	if ((size_t)(w->end - w->cur) < n) {
		say("darwin-launcher: the device tree does not fit\n");
		exit(1);
	}
}

static void
dt_prop(struct dt *w, const char *name, const void *data, uint32_t len)
{
	uint32_t padded = (len + 3) & ~3u;

	dt_room(w, 36 + (size_t)padded);
	memset(w->cur, 0, 36 + padded);
	strncpy((char *)w->cur, name, 31);
	memcpy(w->cur + 32, &len, 4);
	memcpy(w->cur + 36, data, len);
	w->cur += 36 + padded;
	w->counts[w->depth - 1][0]++;
}

static void dt_str(struct dt *w, const char *name, const char *v) { dt_prop(w, name, v, (uint32_t)strlen(v) + 1); }
static void dt_u32(struct dt *w, const char *name, uint32_t v) { dt_prop(w, name, &v, 4); }
static void dt_u64(struct dt *w, const char *name, uint64_t v) { dt_prop(w, name, &v, 8); }

static void
dt_begin(struct dt *w, const char *name)
{
	if (w->depth > 0) {
		w->counts[w->depth - 1][1]++;
	}
	dt_room(w, 8);
	w->counts[w->depth++] = (uint32_t *)w->cur;
	memset(w->cur, 0, 8);
	w->cur += 8;
	dt_str(w, "name", name);
}

static void dt_end(struct dt *w) { w->depth--; }

#define CONSOLE_PHANDLE 1
#define SOC_BASE        0x200000000ULL          /* (no device is there: pexpert wants a SoC's base that is not 0) */

/*
 * The NVRAM the kernel is given (IODTNVRAM, from /chosen): the loader's image, a valid header and an empty
 * "common" partition (gsi/loader/nvram.c, which is written to be included).
 */
#define NVRAM_BANK_SIZE 0x2000u
static size_t str_len(const char *s) { return strlen(s); }
#include "../../gsi/loader/nvram.c"

/*
 * Which iPhone Darwin is told it runs on, and this unit's own serial number, ECID and addresses, as the Darwin loader
 * tells it (boot/loader/src/run.c), with the loader's own code. The identity is Apple's data and is not built in:
 * -I names the blob made from the user's own IPSW (gsi/loader/mkidentity.py --blob). Without one, a placeholder:
 * the kernel starts, but MobileGestalt has no device identifier and waits for ever -- and lsd, backboardd and the
 * first frame with it.
 */
struct identity_prop { const char *name; unsigned offset, length; };
#define IDENTITY_PLATFORM_NAME  "unknown"
#define IDENTITY_SCREEN_WIDTH   1125
#define IDENTITY_SCREEN_HEIGHT  2436
#define IDENTITY_SCREEN_SCALE   3
static const struct identity_prop identity_root[] = { { "darwin-placeholder", 0, 0 } };
static const struct identity_prop identity_product[] = { { "darwin-placeholder", 0, 0 } };
static const struct identity_prop identity_haptics[] = { { "darwin-placeholder", 0, 0 } };
static const struct identity_prop identity_camera[] = { { "darwin-placeholder", 0, 0 } };
static const unsigned char identity_root_data[] = { 0 }, identity_product_data[] = { 0 }, identity_haptics_data[] = { 0 },
    identity_camera_data[] = { 0 };

/* the loader's print(): %s, and %d %u %x of 64-bit values */
static void
print(const char *format, ...)
{
	va_list ap;

	va_start(ap, format);
	fputs("darwin-launcher: ", stderr);
	for (const char *c = format; *c != '\0'; c++) {
		if (*c != '%' || c[1] == '\0') {
			fputc(*c, stderr);
			continue;
		}
		switch (*++c) {
		case 's': fputs(va_arg(ap, const char *), stderr); break;
		case 'd':
		case 'u': fprintf(stderr, "%llu", (unsigned long long)va_arg(ap, uint64_t)); break;
		case 'x': fprintf(stderr, "%llx", (unsigned long long)va_arg(ap, uint64_t)); break;
		default: fputc('%', stderr); fputc(*c, stderr); break;
		}
	}
	va_end(ap);
}

#include "../../gsi/loader/identity_given.c"
#include "../../gsi/loader/unit.c"

static struct identity_view id;
static struct unit_identity unit;

/* the properties of one of the identity's sections; the screen is the framebuffer's: sRGB (devicetree.c dt_identity) */
static void
dt_identity(struct dt *w, const struct identity_set *s)
{
	for (uint32_t i = 0; i < s->count; i++) {
		if (strcmp(s->props[i].name, "artwork-display-gamut") == 0) {
			dt_prop(w, s->props[i].name, "sRGB", 5);
			continue;
		}
		dt_prop(w, s->props[i].name, s->data + s->props[i].offset, s->props[i].length);
	}
}

/* a string in a field of fixed size, the rest zeros */
static void
dt_padded(struct dt *w, const char *name, const char *value, uint32_t size)
{
	uint8_t field[64];

	memset(field, 0, sizeof(field));
	memcpy(field, value, strnlen(value, sizeof(field)));
	dt_prop(w, name, field, size);
}

/*
 * Random bytes, without waiting: getrandom() waits for Linux's pool to be ready, which a Linux before 5.4 with no
 * source of its own may not be for minutes of a boot (Linux 4.4 under QEMU: darwin-launcher stood here). Then
 * /dev/urandom's, which never waits. 0 when n bytes were had.
 */
static int
random_bytes(void *buf, size_t n)
{
	if (getrandom(buf, n, GRND_NONBLOCK) == (ssize_t)n) {
		return 0;
	}
	const int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	size_t got = 0;
	if (fd >= 0) {
		while (got < n) {
			const ssize_t r = read(fd, (uint8_t *)buf + got, n - got);
			if (r <= 0) {
				break;
			}
			got += (size_t)r;
		}
		close(fd);
	}
	return got == n ? 0 : -1;
}

/*
 * The seed of this unit's identity: identity=<16 hex digits> among the boot-args (as on a phone); else one from this
 * Android's serial number, so that the system is the same device at every start; else a random one.
 */
static uint64_t
unit_seed(int nargs, char **args, const char **from)
{
	uint64_t seed = 0;
	char serial[PROP_VALUE_MAX] = "";

	for (int i = 0; i < nargs; i++) {
		if (unit_seed_from_args(args[i], &seed)) {
			*from = "identity=";
			return seed;
		}
	}
	if (__system_property_get("ro.serialno", serial) > 0 || __system_property_get("ro.boot.serialno", serial) > 0) {
		seed = 0xcbf29ce484222325ULL;   /* FNV-1a, then the identity's own SplitMix64 spreads it */
		for (const char *c = serial; *c != '\0'; c++) {
			seed = (seed ^ (uint8_t)*c) * 0x100000001b3ULL;
		}
		*from = "this Android's serial number";
		return seed;
	}
	if (random_bytes(&seed, sizeof(seed)) != 0) {
		seed = (uint64_t)time(NULL) * 0x9e3779b97f4a7c15ULL;
	}
	*from = "a random one: another device at every start";
	return seed;
}

void
tree_identity(const uint8_t *blob, uint32_t size, int nargs, char **args)
{
	const char *seed_from = "";

	identity_choose(blob, size, &id);
	if (!id.given) {
		print("identity: none given (-I): Darwin will wait for ever for its device's identifier\n");
	}
	unit_from_seed(unit_seed(nargs, args, &seed_from), &unit);
	print("identity: serial number %s, ECID %x (%s)\n", unit.serial, unit.ecid, seed_from);
}

uint32_t
tree_build(const struct machine *m, uint8_t *place, size_t room)
{
	struct dt tree = { .base = place, .cur = place, .end = place + room }, *const w = &tree;
	uint8_t seed[64];

	if (random_bytes(seed, sizeof(seed)) != 0) {
		memset(seed, 0x5a, sizeof(seed));
	}
	dt_begin(w, "device-tree");
	/* the iPhone's (model, compatible, target-type ...), which Darwin's user space looks its device up by */
	if (id.given) {
		dt_identity(w, &id.root);
	} else {
		dt_str(w, "compatible", "Darwin,gsi");
		dt_str(w, "model", "Darwin,gsi");
	}
	dt_str(w, "platform-name", id.platform);
	dt_padded(w, "serial-number", unit.serial, 32);
	dt_padded(w, "mlb-serial-number", unit.mlb, 32);
	dt_padded(w, "model-number", "MQAC2", 32);
	dt_padded(w, "region-info", "LL/A", 32);
	dt_padded(w, "regulatory-model-number", "A1865", 32);
	dt_u32(w, "#address-cells", 2);
	dt_u32(w, "#size-cells", 2);

	dt_begin(w, "chosen");
	dt_prop(w, "random-seed", seed, sizeof(seed));
	dt_u64(w, "dram-base", GSI_PHYS_BASE);
	dt_u64(w, "dram-size", m->ram_size);
	dt_u32(w, "debug-enabled", 1);
	/* the iPhone's screen: what MobileGestalt answers its scale from, and the size the kernel's display reports */
	dt_u32(w, "display-scale", id.scale);
	uint32_t display_size[2] = { id.width, id.height };
	dt_prop(w, "display-size", display_size, sizeof(display_size));
	dt_u32(w, "display-rotation", 0);
	/* the time now: the kernel has no clock of its own (clock.c) */
	const long now = clock_start();
	if (now > 0) {
		dt_u64(w, "boot-epoch", (uint64_t)now);
	}
	/*
	 * What iBoot reports about the phone, as the loader has it (run.c): MobileGestalt builds the device's
	 * identifier from the serial number, the chip ID and the two addresses, and without one waits for ever
	 */
	static const uint8_t no_behavior[16];
	dt_u64(w, "unique-chip-id", unit.ecid);
	dt_u32(w, "chip-id", 0x8015);
	dt_u32(w, "board-id", 0x06);
	dt_prop(w, "mac-address-wifi0", unit.wifi_address, sizeof(unit.wifi_address));
	dt_prop(w, "mac-address-bluetooth0", unit.bluetooth_address, sizeof(unit.bluetooth_address));
	dt_prop(w, "boot-manifest-hash", unit.manifest_hash, sizeof(unit.manifest_hash));
	dt_prop(w, "software-behavior", no_behavior, sizeof(no_behavior));
	dt_str(w, "firmware-version", "iBoot-8422.100.650");
	dt_u32(w, "certificate-production-status", 1);
	dt_u32(w, "certificate-security-mode", 1);
	dt_u32(w, "effective-production-status-ap", 1);
	dt_u32(w, "effective-security-mode-ap", 1);
	dt_u32(w, "secure-boot", 1);
	dt_str(w, "crypto-hash-method", "sha2-384");
	dt_u32(w, "security-domain", 1);
	dt_u32(w, "production-cert", 1);
	dt_u32(w, "development-cert", 0);
	if (m->modem_given) {
		dt_u32(w, "cellular-capable", 1);
	}
	static uint8_t nvram_image[NVRAM_BANK_SIZE];
	build_nvram_image(nvram_image);
	dt_u32(w, "nvram-bank-size", NVRAM_BANK_SIZE);
	dt_u32(w, "nvram-bank-count", 1);
	dt_u32(w, "nvram-current-bank", 0);
	dt_prop(w, "nvram-proxy-data", nvram_image, sizeof(nvram_image));
	/* (libimage4 opens it as it starts, and stops its program without it: run.c) */
	dt_begin(w, "manifest-properties");
	dt_end(w);
	dt_begin(w, "memory-map");
	if (m->rd_size != 0) {
		uint64_t rd[2] = { m->rd_pa, m->rd_size }; /* "RAMDisk" becomes /dev/md0 (IOFindBSDRoot) */
		dt_prop(w, "RAMDisk", rd, sizeof(rd));
	}
	if (m->rd1_size != 0) {
		uint64_t rd1[2] = { m->rd1_pa, m->rd1_size }; /* "RAMDisk1": /dev/md1, never the root (IOFindBSDRoot) */
		dt_prop(w, "RAMDisk1", rd1, sizeof(rd1));
	}
	dt_end(w);
	dt_end(w);

	if (m->ndisks != 0) {
		dt_begin(w, "gsi-disks");
		for (unsigned i = 0; i < m->ndisks; i++) {
			char name[16];

			snprintf(name, sizeof(name), "disk%u", i);
			dt_begin(w, name);
			dt_str(w, "disk-name", m->disks[i].name);  /* ("name" is the node's own) */
			dt_u32(w, "fd", GSI_FD_DISK0 + i);
			dt_u64(w, "size", m->disks[i].size);
			dt_u32(w, "writable", (uint32_t)m->disks[i].writable);
			dt_end(w);
		}
		dt_end(w);
	}

	/* the touch screen and the keys (input.c; bsd/dev/gsi/gsi_input.c) */
	if (m->ninputs != 0) {
		dt_begin(w, "gsi-input");
		for (int i = 0; i < m->ninputs; i++) {
			char name[16];

			snprintf(name, sizeof(name), "input%d", i);
			dt_begin(w, name);
			dt_str(w, "input-name", m->inputs[i].name);
			dt_u32(w, "fd", (uint32_t)m->inputs[i].fd);
			dt_u32(w, "kind", m->inputs[i].kind);
			dt_u32(w, "x-min", (uint32_t)m->inputs[i].x_min);
			dt_u32(w, "x-max", (uint32_t)m->inputs[i].x_max);
			dt_u32(w, "y-min", (uint32_t)m->inputs[i].y_min);
			dt_u32(w, "y-max", (uint32_t)m->inputs[i].y_max);
			dt_end(w);
		}
		dt_end(w);
	}

	/* the GPU (gpu_start(); osfmk/gsi/gsi_gpu.h, iokit/Kernel/GsiGpu.cpp) */
	if (m->gpu_region_size != 0) {
		dt_begin(w, "gsi-gpu");
		dt_u32(w, "channel-fd", GPU_CHANNEL_FD);
		dt_u32(w, "channels", GSI_GPU_CHANNELS);
		dt_u64(w, "region-phys", GSI_GPU_REGION_PHYS);
		dt_u64(w, "region-size", m->gpu_region_size);
		dt_u32(w, "kind", m->gpu_kind);
		dt_end(w);
	}

	/* the vibration motor (haptic_answer(); osfmk/gsi/gsi_haptic.h, bsd/dev/gsi/gsi_haptic.c) */
	if (m->haptic_by != GSI_HAPTIC_BY_NONE) {
		static const char *const by[] = GSI_HAPTIC_BY_NAMES;

		dt_begin(w, "gsi-haptic");
		dt_u32(w, "fd", HAPTIC_FD);
		dt_str(w, "by", by[m->haptic_by]);
		dt_end(w);
	}

	/* the sound (audio_answer(); osfmk/gsi/gsi_audio.h, bsd/dev/gsi/gsi_audio.c) */
	if (m->audio_can != 0) {
		dt_begin(w, "gsi-audio");
		dt_u32(w, "fd", AUDIO_FD);
		dt_u32(w, "can", m->audio_can);
		dt_end(w);
	}

	/* the sensors (java_start(); osfmk/gsi/gsi_sensors.h, bsd/dev/gsi/gsi_sensors.c) */
	if (m->sensors_given) {
		dt_begin(w, "gsi-sensors");
		dt_u32(w, "fd", SENSORS_FD);
		dt_end(w);
	}

	/* the Bluetooth controller (java_start(); osfmk/gsi/gsi_bt.h, bsd/dev/gsi/gsi_bt.c) */
	if (m->bt_given) {
		dt_begin(w, "gsi-bt");
		dt_u32(w, "fd", BT_FD);
		dt_end(w);
	}

	/* the GNSS receiver (java_start(); osfmk/gsi/gsi_gnss.h, bsd/dev/gsi/gsi_gnss.c) */
	if (m->gnss_given) {
		dt_begin(w, "gsi-gnss");
		dt_u32(w, "fd", GNSS_FD);
		dt_end(w);
	}

	/* the cameras (camera_answer(); osfmk/gsi/gsi_camera.h, bsd/dev/gsi/gsi_camera.c) */
	if (m->camera_given) {
		dt_begin(w, "gsi-camera");
		dt_u32(w, "fd", CAMERA_FD);
		dt_u32(w, "mem-fd", CAMERA_MEM_FD);
		dt_end(w);
	}

	/* the Wi-Fi (wifi_start(); osfmk/gsi/gsi_wifi.h, bsd/dev/gsi/gsi_wifi.c) */
	if (m->wifi_given) {
		dt_begin(w, "gsi-wifi");
		dt_u32(w, "fd", WIFI_FD);
		dt_end(w);
	}

	/* the cellular modem (modem_start(); osfmk/gsi/gsi_modem.h, bsd/dev/gsi/gsi_modem.c) */
	if (m->modem_given) {
		dt_begin(w, "gsi-modem");
		dt_u32(w, "fd", MODEM_FD);
		dt_end(w);

		dt_begin(w, "baseband");
		dt_str(w, "compatible", "apple,baseband-gsi");
		dt_prop(w, "local-mac-address", unit.wifi_address, sizeof(unit.wifi_address));
		dt_end(w);
	}

	dt_begin(w, "defaults");
	dt_u32(w, "kern.vm_compressor", 2);     /* the compressor, as on a phone (run.c) */
	dt_u32(w, "serial-device", CONSOLE_PHANDLE);
	dt_end(w);

	/* the product: screen class, artwork scale, name ... and its haptics, as on the iPhone */
	dt_begin(w, "product");
	if (id.given) {
		dt_identity(w, &id.product);
		dt_begin(w, "haptics");
		dt_identity(w, &id.haptics);
		dt_end(w);
	}
	/*
	 * and its camera's flash, where darwin-sensord runs, which sets the camera server's torch (/dev/darwin-torch): with
	 * it MobileGestalt's camera-flash, and Control Center's flashlight (run.c's, with torch=N)
	 */
	if (id.given && m->sensors_given) {
		dt_begin(w, "camera");
		for (uint32_t i = 0; i < id.camera.count; i++) {
			if (strcmp(id.camera.props[i].name, "flash") == 0) {
				dt_prop(w, "flash", id.camera.data + id.camera.props[i].offset, id.camera.props[i].length);
				say("darwin-launcher: the camera has a flash (MobileGestalt's camera-flash): the flashlight is darwin-sensord's\n");
			}
		}
		dt_end(w);
	}
	dt_end(w);

	/* no home button but the gesture (MobileGestalt's HomeButtonType; run.c) */
	dt_begin(w, "buttons");
	dt_u32(w, "home-button-type", 2);
	dt_u32(w, "opposed-power-vol-buttons", 1);
	dt_end(w);

	dt_begin(w, "options");
	dt_end(w);

	dt_begin(w, "cpus");
	for (unsigned i = 0; i < m->ncpus; i++) {
		char name[16];

		snprintf(name, sizeof(name), "cpu%u", i);
		dt_begin(w, name);
		dt_str(w, "device_type", "cpu");
		dt_str(w, "state", i == 0 ? "running" : "waiting");
		dt_u32(w, "reg", i);
		dt_u32(w, "cpu-id", i);
		dt_u64(w, "timebase-frequency", m->timebase);
		dt_u64(w, "fixed-frequency", m->timebase);
		dt_u64(w, "clock-frequency", 2000000000ULL);
		dt_u64(w, "bus-frequency", 100000000ULL);
		dt_u64(w, "memory-frequency", 100000000ULL);
		dt_u64(w, "peripheral-frequency", 24000000ULL);
		dt_u32(w, "cluster-type", 'P');
		dt_end(w);
	}
	dt_end(w);

	uint64_t ranges[3] = { 0, SOC_BASE, 0x10000000ULL };
	dt_begin(w, "arm-io");
	dt_str(w, "device_type", "darwin-gsi-io");
	dt_prop(w, "ranges", ranges, sizeof(ranges));
	dt_u32(w, "#address-cells", 2);
	dt_u32(w, "#size-cells", 2);
	dt_begin(w, "console");
	dt_str(w, "device_type", "serial");
	dt_str(w, "compatible", "darwin,gsi-console");
	dt_u32(w, "AAPL,phandle", CONSOLE_PHANDLE);
	dt_end(w);
	/*
	 * The cameras, where darwin-camerad runs: the iPhone's ISP node, of its properties only the camera at the back, as
	 * the loader of a phone of Darwin's own leaves it with cam=5 (boot/loader/src/run.c) -- MobileGestalt looks
	 * there (its still-camera and rear-facing-camera), and SpringBoard shows Camera.app only by them: without it there
	 * was no Camera on the home screen. Neither a compatible nor a device_type: no driver matches it.
	 */
	if (m->camera_given) {
		dt_begin(w, "isp");
		dt_u32(w, "camera-rear", 1);
		dt_end(w);
	}
	dt_end(w);

	dt_end(w);
	return (uint32_t)(w->cur - w->base);
}
