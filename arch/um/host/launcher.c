/*
 * Darwin arch/um: the launcher (Documentation/um.md). It makes the machine a kernel built for arch/um runs
 * in, and starts the kernel on its own main thread:
 *  - the memory: a memfd, the machine's "physical" memory (UM_FD_RAM in every process of the system);
 *  - the kernel's part of the address space, 0x10_0000_0000 to 0x60_0000_0000, reserved: the physical aperture
 *    (all of the memory), the static region (the image, then boot_args and the device tree, as the Darwin loader
 *    leaves them on a phone) mapped from the memory's start, the rest for the kernel's own mappings;
 *  - boot_args and an Apple device tree that say what this machine is.
 * A fault in the kernel before it has its own handlers ends here, with the registers and the kernel's symbols.
 *
 *   umk [-m MB] [-c CPUS] [-s STUB] [-r IMAGE] [-R IMAGE] [-d NAME=PATH]... [-D NAME=PATH]... [-F DRM | -F sf | -F auto
 *       | -G] [-S] [-I IDENTITY] [-n] [-g GPUD | -N] [-v HAPTICD | -V] [-w WIFID | -W] [-a AUDIOD | -A] [-k CAMERAD | -K]
 *       KERNEL [BOOT-ARG...]
 *
 * -F: the DRM device whose panel shows the machine's display (/dev/dri/card0 if not given; display.c) -- where there is
 * none, a layer of SurfaceFlinger's (arch/um/sfshow: darwin-sfshow.dex and libdarwin-sfshow.so), else the fbdev
 * framebuffer; -F sf: that layer, whatever else there is; -F auto: that layer first, then /dev/dri/card0, then fbdev
 * (the GSI's: the vendor's composer kept running, which the camera's HAL needs); -G: no panel, the framebuffer is the
 * iPhone X's size and nothing shows it. With DRM's panel, the display's memory (um_boot.h's struct um_display): the
 * window server's frames shown from it as they are, stretched by the panel's plane; with the layer, where the GPU is
 * kgsl's, the same memory is one buffer of Android's (darwin-sfshow's) and a frame is shown as a part of it, the
 * composer stretching it; -S: none, every frame is copied. -I: which iPhone Darwin
 * runs as, a blob of arch/arm64/boot/mkidentity.py --blob (from the IPSW's device tree); identity=<16 hex digits> among
 * the boot-args keeps this unit's serial number and addresses, which otherwise come from this Android's serial number.
 * With a panel the phone's touch screen and keys are the machine's too (input.c), taken from Android; -n leaves them to
 * it.
 *
 * -s: the program every process of the system starts as (arch/um/stub; um-stub beside the launcher if not given).
 * -r: a disk image the kernel has in memory as /dev/md0, its first root (rd=md0 is added to the boot-args unless they
 * have an rd= of their own), as the Darwin loader leaves the RAM disk on a phone. -R: a second one, /dev/md1 (the image
 * that travels with the kernel: init, its jobs; init/stage0.c mounts it on /darwin). -d and -D: a file -- or a block
 * device -- of this Linux the kernel has as /dev/um_NAME (bsd/dev/um/um_disk.c), read only (-d) or written too (-D).
 *
 * -g: the GPU's host (arch/um/gpud; darwin-gpud beside the launcher if not given, where there is one), started before
 * the kernel with the machine's memory (osfmk/um/um_gpu.h); -N: no GPU. Which of its GPUs: the environment's DARWIN_GPU
 * (arcturus: the phone's Adreno through kgsl, for Arcturus Engine, where gpud's table has the chip; else reims-vgpu's
 * device over Vulkan), which the boot-arg arcturus=0 or arcturus=1 overrides. -v: the vibration motor's host
 * (arch/um/hapticd; darwin-hapticd beside the launcher if not given, where there is one), which finds the phone's
 * motor and plays on it what Darwin plays on its actuator (osfmk/um/um_haptic.h); -V: no vibration. -w: the Wi-Fi's
 * host (arch/um/wifid; darwin-wifid beside the launcher if not given, where there is one), which brings the phone's
 * radio up and answers Darwin's station requests through a wpa_supplicant of its own (osfmk/um/um_wifi.h); -W: no
 * Wi-Fi. -a: the sound's host (arch/um/audiod; darwin-audiod beside the launcher if not given, where there is one),
 * which plays what Darwin plays and records what it listens to through Android's AAudio (osfmk/um/um_audio.h); -A:
 * no sound. -k: the cameras' host (arch/um/camerad; darwin-camerad beside the launcher if not given, where there is
 * one), which runs Android's cameras through its camera NDK and gives the kernel their pictures (osfmk/um/um_camera.h);
 * -K: no cameras. -p: the GNSS receiver's host (arch/um/gnssd: darwin-gnssd.dex beside the launcher, else in
 * /system/framework/, run with app_process), which drives Android's GNSS HAL and gives the kernel its fixes
 * (osfmk/um/um_gnss.h); -P: none. -x: the sensors' host (arch/um/sensord: darwin-sensord.dex, found as gnssd's), which
 * reads Android's Sensors HAL -- for now the ambient light, for the automatic brightness (osfmk/um/um_sensors.h); -X:
 * none. -b: the Bluetooth controller's host (arch/um/btd: darwin-btd.dex, found as gnssd's), which initialises Android's
 * Bluetooth HAL and carries HCI's packets between it and the kernel, for bluetoothd (osfmk/um/um_bt.h); -B: none.
 *
 * The phone's heat: a process of umk's own (thermal.c) stops the vendor's thermal daemon and holds the cores back by the
 * SoC's sensors as native Darwin does (boot-args thermal=N, th_trip=N, ...), and gives it all back when umk ends.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/system_properties.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "um_boot.h"
#include "um_gpu.h"
#include "um_audio.h"
#include "um_camera.h"
#include "um_gnss.h"
#include "um_sensors.h"
#include "um_haptic.h"
#include "um_wifi.h"
#include <poll.h>
#include <pthread.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/utsname.h>
#include <sys/wait.h>

#include "clock.h"
#include "display.h"
#include "input.h"
#include "midr.h"
#include "screen.h"
#include "say.h"
#include "thermal.h"

#define PG              16384ULL                /* the kernel's page */
#define ROUND(x)        (((x) + PG - 1) & ~(PG - 1))
#define PA(va)          (UM_PHYS_BASE + ((va) - UM_KERNEL_BASE))
#define PHYSMAP(va)     ((uint8_t *)(uintptr_t)(UM_PHYSMAP_BASE + ((va) - UM_KERNEL_BASE)))
#define GPU_CHANNEL_FD  128                     /* the kernel's ends of the GPU's channels, UMG_CHANNELS from here */
#define HAPTIC_FD       124                     /* the kernel's end of the vibration motor's socket */
#define WIFI_FD         125                     /* the kernel's end of the Wi-Fi's host's socket */
#define AUDIO_FD        126                     /* the kernel's end of the sound's host's socket */
#define CAMERA_FD       127                     /* the kernel's end of the cameras' host's socket */
#define CAMERA_MEM_FD   123                     /* the cameras' pictures (a memfd, the kernel's copy) */
#define GNSS_FD         122                     /* the kernel's end of the GNSS receiver's host's socket */
#define SENSORS_FD      121                     /* the kernel's end of the sensors' host's socket */
#define BT_FD           120                     /* the kernel's end of the Bluetooth controller's host's socket */

/* --- Mach-O (mach-o/loader.h, mach-o/nlist.h) -------------------------------------------- */

#define MH_MAGIC_64     0xFEEDFACFu
#define LC_SYMTAB       0x2
#define LC_UNIXTHREAD   0x5
#define LC_SEGMENT_64   0x19

struct mach_header_64 { uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved; };
struct load_command { uint32_t cmd, cmdsize; };
struct segment_command_64 {
	uint32_t cmd, cmdsize; char segname[16];
	uint64_t vmaddr, vmsize, fileoff, filesize;
	uint32_t maxprot, initprot, nsects, flags;
};
struct section_64 {
	char sectname[16], segname[16];
	uint64_t addr, size;
	uint32_t offset, align, reloff, nreloc, flags, reserved1, reserved2, reserved3;
};
struct symtab_command { uint32_t cmd, cmdsize, symoff, nsyms, stroff, strsize; };
struct nlist_64 { uint32_t n_strx; uint8_t n_type, n_sect; uint16_t n_desc; uint64_t n_value; };

/* --- boot_args (pexpert/pexpert/arm64/boot.h) ------------------------------------------- */

#define BOOT_LINE_LENGTH 1024

struct boot_video { uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth; };
struct boot_args {
	uint16_t revision, version;
	uint64_t virtBase, physBase, memSize, topOfKernelData;
	struct boot_video video;
	uint32_t machineType;
	uint64_t deviceTreeP;
	uint32_t deviceTreeLength;
	char commandLine[BOOT_LINE_LENGTH];
	uint64_t bootFlags, memSizeActual;
};

/* --- the device tree (Apple's format: arch/arm64/boot/src/devicetree.c) ------------------- */

struct dt {
	uint8_t *base, *cur, *end;
	uint32_t *counts[16];
	int depth;
};

static void
dt_prop(struct dt *w, const char *name, const void *data, uint32_t len)
{
	uint32_t padded = (len + 3) & ~3u;

	if (w->cur + 36 + padded > w->end) {
		say("umk: the device tree does not fit\n");
		exit(1);
	}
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
 * "common" partition (arch/arm64/boot/src/nvram.c, which is written to be included).
 */
#define NVRAM_BANK_SIZE 0x2000u
static size_t str_len(const char *s) { return strlen(s); }
#include "../../arm64/boot/src/nvram.c"

/*
 * Which iPhone Darwin is told it runs on, and this unit's own serial number, ECID and addresses, as the Darwin loader
 * tells it (arch/arm64/boot/src/run.c), with the loader's own code. The identity is Apple's data and is not built in:
 * -I names the blob made from the user's own IPSW (arch/arm64/boot/mkidentity.py --blob). Without one, a placeholder:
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
	fputs("umk: ", stderr);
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

#include "../../arm64/boot/src/identity_given.c"
#include "../../arm64/boot/src/unit.c"

static struct identity_view id;
static struct unit_identity unit;
static struct input_dev inputs[8];
static int ninputs;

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
 * source of its own may not be for minutes of a boot (Linux 4.4 under QEMU: umk stood here). Then /dev/urandom's,
 * which never waits. 0 when n bytes were had.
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
unit_seed(int argc, char **argv, int first, const char **from)
{
	uint64_t seed = 0;
	char serial[PROP_VALUE_MAX] = "";

	for (int i = first; i < argc; i++) {
		if (unit_seed_from_args(argv[i], &seed)) {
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

static uint64_t
counter_frequency(void)
{
	uint64_t f;

	__asm__ volatile ("mrs %0, CNTFRQ_EL0" : "=r"(f));
	return f;
}

/* the RAM disk (-r) and the disks (-d, -D) */
static uint64_t rd_pa, rd_size;         /* -r: /dev/md0 */
static uint64_t rd1_pa, rd1_size;       /* -R: /dev/md1 */
static struct {
	const char *name;
	uint64_t size;
	int writable;
} disks[UM_DISKS_MAX];
static unsigned ndisks;
static uint64_t gpu_region_size;        /* the GPU's region (gpu_start()); 0: no GPU */
static uint32_t gpu_kind;               /* UMG_KIND_*: what gpud's hello said */
static int haptic_by;                   /* what plays the vibration motor (haptic_answer(): UMH_BY_*); 0: nothing */
static uint32_t audio_can;              /* what the sound's host can do (audio_answer(): UMA_CAN_*); 0: nothing */
static int camera_given;                /* the cameras' host runs, and the kernel has CAMERA_FD and CAMERA_MEM_FD */
static int gnss_given;                  /* the GNSS receiver's host runs, and the kernel has GNSS_FD */
static int sensors_given;               /* the sensors' host runs, and the kernel has SENSORS_FD */
static int bt_given;                    /* the Bluetooth controller's host runs, and the kernel has BT_FD */
static int wifi_given;                  /* darwin-wifid was started, and the kernel has its socket on WIFI_FD */

static uint32_t
build_device_tree(struct dt *w, uint64_t ram_size, unsigned ncpus)
{
	uint8_t seed[64];

	if (random_bytes(seed, sizeof(seed)) != 0) {
		memset(seed, 0x5a, sizeof(seed));
	}
	dt_begin(w, "device-tree");
	/* the iPhone's (model, compatible, target-type ...), which Darwin's user space looks its device up by */
	if (id.given) {
		dt_identity(w, &id.root);
	} else {
		dt_str(w, "compatible", "Darwin,um");
		dt_str(w, "model", "Darwin,um");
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
	dt_u64(w, "dram-base", UM_PHYS_BASE);
	dt_u64(w, "dram-size", ram_size);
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
	if (rd_size != 0) {
		uint64_t rd[2] = { rd_pa, rd_size };    /* "RAMDisk" becomes /dev/md0 (IOFindBSDRoot) */
		dt_prop(w, "RAMDisk", rd, sizeof(rd));
	}
	if (rd1_size != 0) {
		uint64_t rd1[2] = { rd1_pa, rd1_size }; /* "RAMDisk1": /dev/md1, never the root (IOFindBSDRoot) */
		dt_prop(w, "RAMDisk1", rd1, sizeof(rd1));
	}
	dt_end(w);
	dt_end(w);

	if (ndisks != 0) {
		dt_begin(w, "um-disks");
		for (unsigned i = 0; i < ndisks; i++) {
			char name[16];

			snprintf(name, sizeof(name), "disk%u", i);
			dt_begin(w, name);
			dt_str(w, "disk-name", disks[i].name);  /* ("name" is the node's own) */
			dt_u32(w, "fd", UM_FD_DISK0 + i);
			dt_u64(w, "size", disks[i].size);
			dt_u32(w, "writable", (uint32_t)disks[i].writable);
			dt_end(w);
		}
		dt_end(w);
	}

	/* the touch screen and the keys (input.c; bsd/dev/um/um_input.c) */
	if (ninputs != 0) {
		dt_begin(w, "um-input");
		for (int i = 0; i < ninputs; i++) {
			char name[16];

			snprintf(name, sizeof(name), "input%d", i);
			dt_begin(w, name);
			dt_str(w, "input-name", inputs[i].name);
			dt_u32(w, "fd", (uint32_t)inputs[i].fd);
			dt_u32(w, "kind", inputs[i].kind);
			dt_u32(w, "x-min", (uint32_t)inputs[i].x_min);
			dt_u32(w, "x-max", (uint32_t)inputs[i].x_max);
			dt_u32(w, "y-min", (uint32_t)inputs[i].y_min);
			dt_u32(w, "y-max", (uint32_t)inputs[i].y_max);
			dt_end(w);
		}
		dt_end(w);
	}

	/* the GPU (gpu_start(); osfmk/um/um_gpu.h, iokit/Kernel/UmGpu.cpp) */
	if (gpu_region_size != 0) {
		dt_begin(w, "um-gpu");
		dt_u32(w, "channel-fd", GPU_CHANNEL_FD);
		dt_u32(w, "channels", UMG_CHANNELS);
		dt_u64(w, "region-phys", UMG_REGION_PHYS);
		dt_u64(w, "region-size", gpu_region_size);
		dt_u32(w, "kind", gpu_kind);
		dt_end(w);
	}

	/* the vibration motor (haptic_answer(); osfmk/um/um_haptic.h, bsd/dev/um/um_haptic.c) */
	if (haptic_by != UMH_BY_NONE) {
		static const char *const by[] = UMH_BY_NAMES;

		dt_begin(w, "um-haptic");
		dt_u32(w, "fd", HAPTIC_FD);
		dt_str(w, "by", by[haptic_by]);
		dt_end(w);
	}

	/* the sound (audio_answer(); osfmk/um/um_audio.h, bsd/dev/um/um_audio.c) */
	if (audio_can != 0) {
		dt_begin(w, "um-audio");
		dt_u32(w, "fd", AUDIO_FD);
		dt_u32(w, "can", audio_can);
		dt_end(w);
	}

	/* the sensors (java_start(); osfmk/um/um_sensors.h, bsd/dev/um/um_sensors.c) */
	if (sensors_given) {
		dt_begin(w, "um-sensors");
		dt_u32(w, "fd", SENSORS_FD);
		dt_end(w);
	}

	/* the Bluetooth controller (java_start(); osfmk/um/um_bt.h, bsd/dev/um/um_bt.c) */
	if (bt_given) {
		dt_begin(w, "um-bt");
		dt_u32(w, "fd", BT_FD);
		dt_end(w);
	}

	/* the GNSS receiver (java_start(); osfmk/um/um_gnss.h, bsd/dev/um/um_gnss.c) */
	if (gnss_given) {
		dt_begin(w, "um-gnss");
		dt_u32(w, "fd", GNSS_FD);
		dt_end(w);
	}

	/* the cameras (camera_answer(); osfmk/um/um_camera.h, bsd/dev/um/um_camera.c) */
	if (camera_given) {
		dt_begin(w, "um-camera");
		dt_u32(w, "fd", CAMERA_FD);
		dt_u32(w, "mem-fd", CAMERA_MEM_FD);
		dt_end(w);
	}

	/* the Wi-Fi (wifi_start(); osfmk/um/um_wifi.h, bsd/dev/um/um_wifi.c) */
	if (wifi_given) {
		dt_begin(w, "um-wifi");
		dt_u32(w, "fd", WIFI_FD);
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
	if (id.given && sensors_given) {
		dt_begin(w, "camera");
		for (uint32_t i = 0; i < id.camera.count; i++) {
			if (strcmp(id.camera.props[i].name, "flash") == 0) {
				dt_prop(w, "flash", id.camera.data + id.camera.props[i].offset, id.camera.props[i].length);
				say("umk: the camera has a flash (MobileGestalt's camera-flash): the flashlight is darwin-sensord's\n");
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

	uint64_t freq = counter_frequency();
	dt_begin(w, "cpus");
	for (unsigned i = 0; i < ncpus; i++) {
		char name[16];

		snprintf(name, sizeof(name), "cpu%u", i);
		dt_begin(w, name);
		dt_str(w, "device_type", "cpu");
		dt_str(w, "state", i == 0 ? "running" : "waiting");
		dt_u32(w, "reg", i);
		dt_u32(w, "cpu-id", i);
		dt_u64(w, "timebase-frequency", freq);
		dt_u64(w, "fixed-frequency", freq);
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
	dt_str(w, "device_type", "darwin-um-io");
	dt_prop(w, "ranges", ranges, sizeof(ranges));
	dt_u32(w, "#address-cells", 2);
	dt_u32(w, "#size-cells", 2);
	dt_begin(w, "console");
	dt_str(w, "device_type", "serial");
	dt_str(w, "compatible", "darwin,um-console");
	dt_u32(w, "AAPL,phandle", CONSOLE_PHANDLE);
	dt_end(w);
	/*
	 * The cameras, where darwin-camerad runs: the iPhone's ISP node, of its properties only the camera at the back, as
	 * the loader of a phone of Darwin's own leaves it with cam=5 (arch/arm64/boot/src/run.c) -- MobileGestalt looks
	 * there (its still-camera and rear-facing-camera), and SpringBoard shows Camera.app only by them: without it there
	 * was no Camera on the home screen. Neither a compatible nor a device_type: no driver matches it.
	 */
	if (camera_given) {
		dt_begin(w, "isp");
		dt_u32(w, "camera-rear", 1);
		dt_end(w);
	}
	dt_end(w);

	dt_end(w);
	return (uint32_t)(w->cur - w->base);
}

/* --- the kernel's symbols, for a fault's report ----------------------------------------- */

struct sym { uint64_t addr; const char *name; };
static struct sym *syms;
static size_t nsyms;
static uint64_t text_lo, text_hi, static_lo, static_hi;

static int
sym_cmp(const void *a, const void *b)
{
	const struct sym *x = a, *y = b;

	return x->addr < y->addr ? -1 : x->addr > y->addr;
}

static void
load_symbols(const uint8_t *image, const struct symtab_command *st)
{
	const struct nlist_64 *nl = (const void *)(image + st->symoff);
	const char *strs = (const char *)(image + st->stroff);

	syms = calloc(st->nsyms, sizeof(*syms));
	for (uint32_t i = 0; i < st->nsyms; i++) {
		if ((nl[i].n_type & 0xe0) == 0 && (nl[i].n_type & 0x0e) == 0x0e && nl[i].n_strx < st->strsize) {
			syms[nsyms].addr = nl[i].n_value;
			syms[nsyms].name = strs + nl[i].n_strx;
			nsyms++;
		}
	}
	qsort(syms, nsyms, sizeof(*syms), sym_cmp);
}

/* (no libc in what follows: the kernel has the thread pointer, and Bionic's errno lives behind it) */
static long
raw_write(int fd, const void *buf, size_t n)
{
	register long x8 __asm__("x8") = SYS_write;
	register long x0 __asm__("x0") = fd;
	register long x1 __asm__("x1") = (long)buf;
	register long x2 __asm__("x2") = (long)n;

	__asm__ volatile ("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
	return x0;
}

static __attribute__((noreturn)) void
raw_exit(int code)
{
	register long x8 __asm__("x8") = SYS_exit_group;
	register long x0 __asm__("x0") = code;

	__asm__ volatile ("svc #0" :: "r"(x8), "r"(x0) : "memory");
	__builtin_unreachable();
}

static void
out(const char *s)
{
	size_t n = 0;

	while (s[n]) {
		n++;
	}
	raw_write(2, s, n);
}

static void
out_hex(uint64_t v)
{
	char b[19] = "0x";

	for (int i = 0; i < 16; i++) {
		b[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15];
	}
	b[18] = 0;
	out(b);
}

static void
out_sym(uint64_t pc)
{
	size_t lo = 0, hi = nsyms;

	if (pc < static_lo || pc >= static_hi || nsyms == 0) {
		return;
	}
	while (hi - lo > 1) {
		size_t mid = (lo + hi) / 2;
		if (syms[mid].addr <= pc) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	if (syms[lo].addr > pc) {
		return;
	}
	out(" ");
	out(syms[lo].name);
	out("+");
	out_hex(pc - syms[lo].addr);
}

static void
on_fault(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	struct sigcontext *mc = &uc->uc_mcontext;
	static const char *names[] = { [SIGILL] = "SIGILL", [SIGTRAP] = "SIGTRAP", [SIGBUS] = "SIGBUS",
		                       [SIGFPE] = "SIGFPE", [SIGSEGV] = "SIGSEGV", [SIGSYS] = "SIGSYS" };

	out("\numk: ");
	out(sig < (int)(sizeof(names) / sizeof(names[0])) && names[sig] ? names[sig] : "signal");
	out(" at pc ");
	out_hex(mc->pc);
	out_sym(mc->pc);
	out("\n  address ");
	out_hex((uint64_t)si->si_addr);
	out("  lr ");
	out_hex(mc->regs[30]);
	out_sym(mc->regs[30]);
	out("\n  sp ");
	out_hex(mc->sp);
	out("  pstate ");
	out_hex(mc->pstate);
	out("  tpidr ");
	uint64_t tp;
	__asm__ volatile ("mrs %0, TPIDR_EL0" : "=r"(tp));
	out_hex(tp);
	out("\n");
	for (int i = 0; i < 30; i++) {
		char n[8] = "  x00 ";
		n[3] = (char)('0' + i / 10);
		n[4] = (char)('0' + i % 10);
		out(n);
		out_hex(mc->regs[i]);
		if (i % 3 == 2) {
			out("\n");
		}
	}
	/* the frame chain, as far as it stays in the stack it started in */
	uint64_t fp = mc->regs[29], sp = mc->sp;
	out("  frames:\n");
	for (int i = 0; i < 24 && fp >= sp && fp < sp + (8 << 20) && !(fp & 7); i++) {
		uint64_t *f = (uint64_t *)(uintptr_t)fp;
		out("    ");
		out_hex(f[1]);
		out_sym(f[1]);
		out("\n");
		sp = fp;
		fp = f[0];
	}
	/* and, for a frame chain that is no help (a jump to nowhere), what on the stack looks like the kernel's code */
	out("  on the stack:\n");
	sp = mc->sp;
	for (int i = 0, n = 0; i < 512 && n < 16; i++) {
		uint64_t v = ((uint64_t *)(uintptr_t)sp)[i];
		if (v >= text_lo && v < text_hi) {
			out("    sp+");
			out_hex((uint64_t)i * 8);
			out(" ");
			out_hex(v);
			out_sym(v);
			out("\n");
			n++;
		}
	}
	raw_exit(128 + sig);
}

static void
catch_faults(void)
{
	static uint8_t altstack[256 << 10];
	stack_t ss = { .ss_sp = altstack, .ss_size = sizeof(altstack) };
	struct sigaction sa;

	sigaltstack(&ss, NULL);
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_fault;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
	int sigs[] = { SIGILL, SIGTRAP, SIGBUS, SIGFPE, SIGSEGV, SIGSYS };
	for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
		sigaction(sigs[i], &sa, NULL);
	}
}

/* --- the machine -------------------------------------------------------------------------- */

static struct um_boot ub;

static void
die(const char *what)
{
	say("umk: %s: %s\n", what, strerror(errno));
	exit(1);
}

static uint8_t *
read_file(const char *path, size_t *size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	struct stat st;

	if (fd < 0 || fstat(fd, &st) != 0) {
		die(path);
	}
	uint8_t *buf = malloc((size_t)st.st_size);
	size_t got = 0;
	while (got < (size_t)st.st_size) {
		ssize_t n = read(fd, buf + got, (size_t)st.st_size - got);
		if (n <= 0) {
			die(path);
		}
		got += (size_t)n;
	}
	close(fd);
	*size = got;
	return buf;
}

/* the descriptor fd, moved to want (what every process of the system has there) */
static void
fd_to(int fd, int want)
{
	/* (already there -- a descriptor that came close-on-exec, as SCM_RIGHTS' do, kept for the programs started) */
	if (fd == want) {
		(void)fcntl(fd, F_SETFD, 0);
		return;
	}
	if (dup3(fd, want, 0) != want) {
		die("dup3");
	}
	close(fd);
}

/* how long a disk to be written waits for another umk that writes it to end (add_disk) */
#ifndef UM_DISK_WAIT_S
#define UM_DISK_WAIT_S          60
#endif

/* -d / -D NAME=PATH: opened on UM_FD_DISK0 + n, for the kernel's threads alone (close-on-exec) */
static void
add_disk(const char *arg, int writable)
{
	const char *eq = strchr(arg, '=');
	struct stat st;
	uint64_t size;

	if (eq == NULL || eq == arg || eq - arg > 24 || eq[1] == 0) {
		say("umk: -d/-D NAME=PATH, NAME of 1 to 24 characters: %s\n", arg);
		exit(2);
	}
	if (ndisks == UM_DISKS_MAX) {
		say("umk: %u disks at most\n", UM_DISKS_MAX);
		exit(2);
	}
	int fd = open(eq + 1, (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st) != 0) {
		die(eq + 1);
	}
	/*
	 * A disk written is this machine's alone: another umk writing the same file -- one started while the last was still
	 * committing /var as it ended (a kill, then a start a few seconds later) -- would make checkpoints over each other's,
	 * blocks one has given a node the other gives a file's data, and APFS's trees end in garbage ("an inode record that
	 * does not hold together"). An exclusive lock of the open file (flock: it stays with the descriptor dup3 makes and
	 * goes with the process) is waited for until the other has ended, UM_DISK_WAIT_S at most.
	 */
	const int locked = writable ? flock(fd, LOCK_EX | LOCK_NB) : 0, lock_errno = errno;
	if (locked != 0 && lock_errno != EWOULDBLOCK) {
		/* (a file system without locks: written as before, unguarded) */
		say("umk: %s: no lock of it (%s): another umk writing it would not be seen\n", eq + 1, strerror(lock_errno));
	} else if (locked != 0) {
		say("umk: %s is written by another umk: waiting for it to end (%d s at most)\n", eq + 1, UM_DISK_WAIT_S);
		int tenths = 0;
		while (flock(fd, LOCK_EX | LOCK_NB) != 0) {
			if (errno != EWOULDBLOCK) {
				die(eq + 1);
			}
			if (++tenths > UM_DISK_WAIT_S * 10) {
				say("umk: %s is still written by another umk after %d s: not written by two\n", eq + 1, UM_DISK_WAIT_S);
				exit(2);
			}
			struct timespec t = { 0, 100000000 };
			nanosleep(&t, NULL);
		}
		say("umk: %s: the other umk ended after %d.%d s\n", eq + 1, tenths / 10, tenths % 10);
		if (fstat(fd, &st) != 0) {      /* (it may have grown the file as it ended) */
			die(eq + 1);
		}
	}
	if (S_ISBLK(st.st_mode)) {
		if (ioctl(fd, 0x80081272 /* BLKGETSIZE64 */, &size) != 0) {
			die(eq + 1);
		}
	} else {
		size = (uint64_t)st.st_size;
	}
	if (dup3(fd, UM_FD_DISK0 + (int)ndisks, O_CLOEXEC) != UM_FD_DISK0 + (int)ndisks) {
		die("dup3");
	}
	close(fd);
	disks[ndisks].name = strndup(arg, (size_t)(eq - arg));
	disks[ndisks].size = size;
	disks[ndisks].writable = writable;
	ndisks++;
}

/* a RAM disk's image into the memory at *top_va (then past it): its place and size, as the loader leaves them */
static int
load_image(const char *path, uint64_t *top_va, uint64_t ram_size, uint64_t *pa, uint64_t *size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	struct stat st;

	if (fd < 0 || fstat(fd, &st) != 0) {
		die(path);
	}
	*size = ROUND((uint64_t)st.st_size);
	if (*size == 0 || PA(*top_va + *size) - UM_PHYS_BASE + (64ULL << 20) > ram_size) {
		say("umk: %s: %llu MB of memory is too little for it\n", path, (unsigned long long)(ram_size >> 20));
		close(fd);
		return 1;
	}
	*pa = PA(*top_va);
	for (uint64_t got = 0; got < (uint64_t)st.st_size;) {
		ssize_t n = pread(fd, PHYSMAP(*top_va) + got, (size_t)st.st_size - got, (off_t)got);
		if (n <= 0) {
			die(path);
		}
		got += (uint64_t)n;
	}
	close(fd);
	*top_va += *size;
	return 0;
}

/* the first processor's MIDR_EL1 (um_boot's midr): Linux's sysfs (4.7 and later), else /proc/cpuinfo (midr.h); 0 if neither */
static uint64_t
host_midr(void)
{
	unsigned long long v = 0;
	FILE *f = fopen("/sys/devices/system/cpu/cpu0/regs/identification/midr_el1", "re");

	if (f != NULL) {
		const int got = fscanf(f, "%llx", &v);
		fclose(f);
		if (got == 1 && v != 0) {
			return v;
		}
	}
	f = fopen("/proc/cpuinfo", "re");
	if (f == NULL) {
		return 0;
	}
	v = um_cpuinfo_midr(f);
	fclose(f);
	return v;
}

/* whether a processor of the host is a Cortex-A53 (midr.h): each one's sysfs register, else /proc/cpuinfo's processors */
static int
host_a53(void)
{
	const long n = sysconf(_SC_NPROCESSORS_CONF);
	int read = 0;

	for (long c = 0; c < n && c < 1024; c++) {
		char path[96];
		unsigned long long v = 0;
		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%ld/regs/identification/midr_el1", c);
		FILE *f = fopen(path, "re");
		if (f == NULL) {
			continue;
		}
		if (fscanf(f, "%llx", &v) == 1 && v != 0) {
			read++;
			if (um_midr_a53(v)) {
				fclose(f);
				return 1;
			}
		}
		fclose(f);
	}
	if (read == n) {
		return 0;
	}
	FILE *f = fopen("/proc/cpuinfo", "re");
	if (f == NULL) {
		return 0;
	}
	const int a53 = um_cpuinfo_a53(f);
	fclose(f);
	return a53;
}

/*
 * What this phone must have for Darwin, said in the log and, if one of them is missing, on the panel too (and umk stays,
 * for it to be read there: a GSI on a phone nobody has a shell on): on processors with pointer authentication, a Linux
 * that lets a process turn its keys off (5.13 and later: the stub does, arch/um/stub/stub.c, for the system's code is
 * made for a core without it). Said: Linux's page size and memory; whether the processors have ARMv8.1's atomics
 * (without, ARMv8.0's Cortex-A53 to A73: the kernel's are its load- and store-exclusive loops, um_atomics.s, and the
 * system's code, which has no others, has each done by the stub when it traps, arch/um/stub/a64v80.h -- a signal's
 * cost each); and whether Linux answers the processors' ID registers (before 4.11 the kernel makes them of AT_HWCAP).
 */
static int
check_phone(struct display *d)
{
	const unsigned long hwcap = getauxval(AT_HWCAP);
	const long page = sysconf(_SC_PAGESIZE);
	const unsigned long long mb = (unsigned long long)sysconf(_SC_PHYS_PAGES) * (unsigned long long)page >> 20;
	struct utsname u;
	const char *missing = NULL;

	if (uname(&u) != 0) {
		snprintf(u.release, sizeof(u.release), "?");
	}
	/* (PR_PAC_GET_ENABLED_KEYS: Linux that has it has PR_PAC_SET_ENABLED_KEYS too) */
	const int pauth = (hwcap & (1UL << 30)) != 0;    /* HWCAP_PACA */
	const int keys_off = !pauth || prctl(61 /* PR_PAC_GET_ENABLED_KEYS */, 0, 0, 0, 0) >= 0;
	say("umk: this phone: Linux %s, %ld processors (the first's MIDR %#llx%s), %llu MB, pages of %ld bytes, atomics %s, "
	    "ID registers %s, pointer authentication %s\n", u.release, sysconf(_SC_NPROCESSORS_CONF),
	    (unsigned long long)host_midr(), host_a53() ? "; a Cortex-A53 among them: the kernel keeps the system's code off "
	    "its errata 843419 and 835769" : "", mb, page,
	    hwcap & (1UL << 8) ? "yes" : "no (ARMv8.0: the system's are done by the stub when they trap, slower)",
	    hwcap & (1UL << 11) ? "Linux's" : "made of AT_HWCAP (Linux before 4.11)",
	    !pauth ? "no" : keys_off ? "yes (its keys off in every process)" : "yes, and Linux cannot turn it off");
	if (!keys_off) {
		missing = "its processors authenticate pointers and this Linux (older than 5.13) cannot turn that off for a "
			  "process: iOS 27's code here is made for processors without it, and cannot run on this phone";
	}
	if (missing == NULL) {
		return 0;
	}
	say("umk: %s\n", missing);
	if (d == NULL) {
		return -1;
	}
	static struct screen s;
	char line[256];
	screen_init(&s, d);
	screen_title(&s, SCREEN_RED, "Darwin: umk cannot start");
	screen_add(&s, SCREEN_WHITE, missing);
	snprintf(line, sizeof(line), "Linux %s, %ld processors, %llu MB, pages of %ld bytes", u.release,
	    sysconf(_SC_NPROCESSORS_CONF), mb, page);
	screen_add(&s, SCREEN_GRAY, line);
	screen_draw(&s);
	for (;;) {
		pause();
	}
}

/* --- the GPU's host (arch/um/gpud; osfmk/um/um_gpu.h) ------------------------------------------------------ */

/*
 * darwin-gpud started with the machine's memory and its ends of the channels (and the display's memory, which it gives
 * the GPU, where there is any: UM_FD_SCANOUT): what it answers, its region's memfd, becomes UM_FD_GPU. No GPU (and the
 * machine as without one) where it is not there, or it makes no device.
 */
static void
gpu_start(const char *gpud, uint64_t ram_size, uint32_t width, uint32_t height, int scanout, int sfshow)
{
	int setup[2], ch[UMG_CHANNELS][2];

	if (access(gpud, X_OK) != 0) {
		say("umk: no GPU: %s: %s\n", gpud, strerror(errno));
		return;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, setup) != 0) {
		say("umk: no GPU: socketpair: %s\n", strerror(errno));
		return;
	}
	/* (the launcher's end out of the way of UM_FD_GPU and the others the kernel is given by number) */
	const int hi_setup = fcntl(setup[0], F_DUPFD_CLOEXEC, 200);
	close(setup[0]);
	setup[0] = hi_setup;
	for (int i = 0; i < UMG_CHANNELS; i++) {
		if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ch[i]) != 0) {
			die("the GPU's channels");
		}
		/* (the kernel's ends where the device tree says) */
		if (dup3(ch[i][0], GPU_CHANNEL_FD + i, O_CLOEXEC) != GPU_CHANNEL_FD + i) {
			die("the GPU's channels (dup3)");
		}
		close(ch[i][0]);
	}
	char a_ram[24], a_phys[24], a_bytes[24], a_ch[16], a_w[16], a_h[16], a_scan[16];
	snprintf(a_ram, sizeof(a_ram), "%d", UM_FD_RAM);
	snprintf(a_phys, sizeof(a_phys), "0x%llx", (unsigned long long)UM_PHYS_BASE);
	snprintf(a_bytes, sizeof(a_bytes), "0x%llx", (unsigned long long)ram_size);
	snprintf(a_ch, sizeof(a_ch), "%d", UMG_CHANNELS);
	snprintf(a_w, sizeof(a_w), "%u", width);
	snprintf(a_h, sizeof(a_h), "%u", height);
	snprintf(a_scan, sizeof(a_scan), "%d", UM_FD_SCANOUT);
	const pid_t pid = fork();
	if (pid < 0) {
		say("umk: no GPU: fork: %s\n", strerror(errno));
		return;
	}
	if (pid == 0) {
		/* (out of the way first, then where gpud has them: none lands on another's place) */
		int hi_setup = fcntl(setup[1], F_DUPFD, 400);
		int hi[UMG_CHANNELS];
		for (int i = 0; i < UMG_CHANNELS; i++) {
			hi[i] = fcntl(ch[i][1], F_DUPFD, 400);
		}
		/* (and the socket to darwin-sfshow, the layer on SurfaceFlinger, for OpenGL ES's buffers: um_gles.h) */
		const int hi_sf = sfshow >= 0 ? fcntl(sfshow, F_DUPFD, 400) : -1;
		if (hi_setup < 0 || dup2(hi_setup, UMG_GPUD_SETUP_FD) != UMG_GPUD_SETUP_FD) {
			_exit(127);
		}
		if (hi_sf >= 0 && dup2(hi_sf, UMG_GPUD_SFSHOW_FD) != UMG_GPUD_SFSHOW_FD) {
			_exit(127);
		}
		for (int i = 0; i < UMG_CHANNELS; i++) {
			if (hi[i] < 0 || dup2(hi[i], UMG_GPUD_CHANNEL_FD + i) != UMG_GPUD_CHANNEL_FD + i) {
				_exit(127);
			}
		}
		/* (its own process group: Android's kill of umk's leaves it, which then sees the setup socket end) */
		setpgid(0, 0);
		execl(gpud, "darwin-gpud", a_ram, a_phys, a_bytes, a_ch, a_w, a_h, scanout ? a_scan : (char *)NULL, (char *)NULL);
		_exit(127);
	}
	close(setup[1]);
	for (int i = 0; i < UMG_CHANNELS; i++) {
		close(ch[i][1]);
	}
	/* its answer: the device made (a Vulkan driver's start takes a second or two), or not */
	struct pollfd pfd = { .fd = setup[0], .events = POLLIN };
	struct umg_msg m;
	int rfd = -1;
	union {
		struct cmsghdr h;
		char buf[CMSG_SPACE(sizeof(int))];
	} cm;
	struct iovec iov = { .iov_base = &m, .iov_len = sizeof(m) };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cm.buf, .msg_controllen = sizeof(cm.buf) };
	if (poll(&pfd, 1, 30000) != 1 || recvmsg(setup[0], &mh, MSG_CMSG_CLOEXEC) != (ssize_t)sizeof(m) ||
	    m.magic != UMG_MAGIC) {
		say("umk: no GPU: darwin-gpud did not answer\n");
		goto none;
	}
	struct cmsghdr *h = CMSG_FIRSTHDR(&mh);
	if (h != NULL && h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS) {
		memcpy(&rfd, CMSG_DATA(h), sizeof(int));
	}
	if (m.op != UMG_HELLO || rfd < 0 || m.a[0] == 0 || m.a[0] > UMG_REGION_MAX || m.a[0] % PG != 0 ||
	    m.a[2] > UMG_KIND_KBASE) {
		say("umk: no GPU: darwin-gpud made no device (its log says why)\n");
		goto none;
	}
	/* (every process's: the stub maps the region's pages from it) */
	if (rfd == UM_FD_GPU) {
		(void)fcntl(rfd, F_SETFD, 0);
	} else {
		if (dup3(rfd, UM_FD_GPU, 0) != UM_FD_GPU) {
			die("the GPU's region (dup3)");
		}
		close(rfd);
	}
	gpu_region_size = m.a[0];
	gpu_kind = (uint32_t)m.a[2];
	/* (the setup socket stays open, the launcher's, until it ends: gpud then sees its end, and ends too) */
	say("umk: GPU: darwin-gpud %d, %s, region %llu KB at 0x%llx, wire %llu, %d channels\n", pid,
	    gpu_kind == UMG_KIND_KGSL ? "the phone's Adreno through kgsl" :
	    gpu_kind == UMG_KIND_GLES ? "the phone's OpenGL ES" :
	    gpu_kind == UMG_KIND_KBASE ? "the phone's Mali through kbase" : "reims-vgpu's device",
	    (unsigned long long)(gpu_region_size >> 10), (unsigned long long)UMG_REGION_PHYS, (unsigned long long)m.a[1],
	    UMG_CHANNELS);
	return;
none:
	if (rfd >= 0) {
		close(rfd);
	}
	close(setup[0]);
	kill(pid, SIGKILL);
	for (int i = 0; i < UMG_CHANNELS; i++) {
		close(GPU_CHANNEL_FD + i);
	}
}

/* --- the vibration motor's host (arch/um/hapticd; osfmk/um/um_haptic.h) ------------------------------------------ */

static int haptic_setup = -1;           /* (the launcher's end of the socket, until darwin-hapticd has answered) */
static pid_t haptic_pid;

/* darwin-hapticd started with its end of their socket: it looks for the phone's motor while the GPU's host starts */
static void
haptic_start(const char *hapticd)
{
	int sv[2];

	if (access(hapticd, X_OK) != 0) {
		say("umk: no vibration: %s: %s\n", hapticd, strerror(errno));
		return;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		say("umk: no vibration: socketpair: %s\n", strerror(errno));
		return;
	}
	const pid_t pid = fork();
	if (pid < 0) {
		say("umk: no vibration: fork: %s\n", strerror(errno));
		close(sv[0]);
		close(sv[1]);
		return;
	}
	if (pid == 0) {
		/* (nothing of the launcher's but stdin, stdout, stderr and its end, which is UMH_HAPTICD_FD) */
		int hi = fcntl(sv[1], F_DUPFD, 400);

		for (int fd = 3; fd < 400; fd++) {
			close(fd);
		}
		if (hi < 0 || dup2(hi, UMH_HAPTICD_FD) != UMH_HAPTICD_FD) {
			_exit(127);
		}
		close(hi);
		/* (its own process group, as gpud's: it stops the motor itself once it sees umk's end gone) */
		setpgid(0, 0);
		execl(hapticd, "darwin-hapticd", (char *)NULL);
		_exit(127);
	}
	close(sv[1]);
	haptic_setup = fcntl(sv[0], F_DUPFD_CLOEXEC, 200);
	close(sv[0]);
	haptic_pid = pid;
}

/* --- the sound's host (arch/um/audiod; osfmk/um/um_audio.h) ------------------------------------------------------ */

static int audio_setup = -1;            /* (the launcher's end of the socket, until darwin-audiod has answered) */
static pid_t audio_pid;

/* darwin-audiod started with its end of their socket; each end may hold a second of sound on its way */
static void
audio_start(const char *audiod)
{
	const int room = 256 * 1024;
	int sv[2];

	if (access(audiod, X_OK) != 0) {
		say("umk: no sound: %s: %s\n", audiod, strerror(errno));
		return;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		say("umk: no sound: socketpair: %s\n", strerror(errno));
		return;
	}
	(void)setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &room, sizeof(room));
	(void)setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &room, sizeof(room));
	const pid_t pid = fork();
	if (pid < 0) {
		say("umk: no sound: fork: %s\n", strerror(errno));
		close(sv[0]);
		close(sv[1]);
		return;
	}
	if (pid == 0) {
		/* (nothing of the launcher's but stdin, stdout, stderr and its end, which is UMA_AUDIOD_FD) */
		int hi = fcntl(sv[1], F_DUPFD, 400);

		for (int fd = 3; fd < 400; fd++) {
			close(fd);
		}
		if (hi < 0 || dup2(hi, UMA_AUDIOD_FD) != UMA_AUDIOD_FD) {
			_exit(127);
		}
		close(hi);
		/* (its own process group, as gpud's: it stops its streams itself once it sees umk's end gone) */
		setpgid(0, 0);
		execl(audiod, "darwin-audiod", (char *)NULL);
		_exit(127);
	}
	close(sv[1]);
	audio_setup = fcntl(sv[0], F_DUPFD_CLOEXEC, 200);
	close(sv[0]);
	audio_pid = pid;
}

/* its answer, at once: what it can do, and the socket the kernel's (AUDIO_FD); or nothing */
static void
audio_answer(void)
{
	struct pollfd pfd = { .fd = audio_setup, .events = POLLIN };
	struct uma_msg m;

	if (audio_setup < 0) {
		return;
	}
	if (poll(&pfd, 1, 10000) != 1 || recv(audio_setup, &m, sizeof(m), 0) != (ssize_t)sizeof(m) ||
	    m.magic != UMA_MAGIC || m.op != UMA_HELLO) {
		say("umk: no sound: darwin-audiod did not answer\n");
		kill(audio_pid, SIGKILL);
	} else if ((m.a[0] & (UMA_CAN_PLAY | UMA_CAN_LISTEN)) == 0) {
		say("umk: no sound: darwin-audiod can do nothing (its log says why)\n");
	} else if (dup3(audio_setup, AUDIO_FD, O_CLOEXEC) != AUDIO_FD) {
		die("the sound's socket (dup3)");
	} else {
		audio_can = m.a[0] & (UMA_CAN_PLAY | UMA_CAN_LISTEN);
		say("umk: sound: darwin-audiod %d%s%s, through Android's AAudio\n", audio_pid,
		    (audio_can & UMA_CAN_PLAY) ? ", plays" : "", (audio_can & UMA_CAN_LISTEN) ? ", listens" : "");
	}
	close(audio_setup);
	audio_setup = -1;
}

/* --- the GNSS receiver's host (arch/um/gnssd; osfmk/um/um_gnss.h) ------------------------------------------------- */

/*
 * A host in Java -- darwin-gnssd, darwin-sensord: run by app_process with CLASSPATH its dex, as root (the HALs' callbacks
 * come to it through binder and hwbinder) -- with its end of their socket on fd 3; the kernel is given the other
 * (kernel_fd) at once: what the host found, it says later (its HELLO). 1, or 0 where it could not be started.
 */
static int
java_start(const char *what, const char *dex, const char *class_name, int kernel_fd)
{
	extern char **environ;
	int sv[2];

	if (access(dex, R_OK) != 0 || access("/system/bin/app_process", X_OK) != 0) {
		say("umk: no %s: %s or app_process is not there\n", what, dex);
		return 0;
	}
	size_t nenv = 0;
	while (environ[nenv] != NULL) {
		nenv++;
	}
	char **envp = calloc(nenv + 2, sizeof(*envp));
	char *cp = malloc(strlen(dex) + 16);
	if (envp == NULL || cp == NULL || socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		say("umk: no %s: %s\n", what, strerror(errno));
		free(envp);
		free(cp);
		return 0;
	}
	snprintf(cp, strlen(dex) + 16, "CLASSPATH=%s", dex);
	size_t k = 0;
	for (size_t i = 0; i < nenv; i++) {
		if (strncmp(environ[i], "CLASSPATH=", 10) != 0) {
			envp[k++] = environ[i];
		}
	}
	envp[k++] = cp;
	envp[k] = NULL;
	char *const argv[] = { "app_process", "/system/bin", (char *)class_name, NULL };
	const pid_t pid = fork();
	if (pid < 0) {
		say("umk: no %s: fork: %s\n", what, strerror(errno));
		close(sv[0]);
		close(sv[1]);
		free(envp);
		free(cp);
		return 0;
	}
	if (pid == 0) {
		int hi = fcntl(sv[1], F_DUPFD, 400);
		sigset_t none;

		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		for (int fd = 3; fd < 400; fd++) {
			close(fd);
		}
		if (hi < 0 || dup2(hi, 3) != 3) {
			_exit(127);
		}
		close(hi);
		setpgid(0, 0);
		execve("/system/bin/app_process", argv, envp);
		_exit(127);
	}
	free(envp);
	free(cp);
	close(sv[1]);
	if (dup3(sv[0], kernel_fd, O_CLOEXEC) != kernel_fd) {
		die("a Java host's socket (dup3)");
	}
	close(sv[0]);
	say("umk: %s: %s %d\n", what, class_name, pid);
	return 1;
}

/* --- the cameras' host (arch/um/camerad; osfmk/um/um_camera.h) ---------------------------------------------------- */

static int camera_setup = -1, camera_mem = -1;
static pid_t camera_pid;

/* darwin-camerad started with its end of their socket and the pictures' memfd, which the kernel maps too */
static void
camera_start(const char *camerad)
{
	int sv[2];

	if (access(camerad, X_OK) != 0) {
		say("umk: no cameras: %s: %s\n", camerad, strerror(errno));
		return;
	}
	/* (out of the way of UM_FD_GPU and the rest, which are placed by number before camera_answer() takes this: at a low
	 * number it was the GPU's region's place, taken over by it, and then closed as this) */
	const int made = (int)syscall(SYS_memfd_create, "darwin-camera", 1u /* MFD_CLOEXEC */);
	camera_mem = made >= 0 ? fcntl(made, F_DUPFD_CLOEXEC, 200) : -1;
	if (made >= 0) {
		close(made);
	}
	if (camera_mem < 0 || ftruncate(camera_mem, (off_t)UMC_MEM_BYTES) != 0) {
		say("umk: no cameras: the pictures' memfd: %s\n", strerror(errno));
		return;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		say("umk: no cameras: socketpair: %s\n", strerror(errno));
		return;
	}
	const pid_t pid = fork();
	if (pid < 0) {
		say("umk: no cameras: fork: %s\n", strerror(errno));
		close(sv[0]);
		close(sv[1]);
		return;
	}
	if (pid == 0) {
		/* (nothing of the launcher's but stdin, stdout, stderr, its end (UMC_CAMERAD_FD) and the memfd (UMC_MEM_FD)) */
		int hi = fcntl(sv[1], F_DUPFD, 400), mem = fcntl(camera_mem, F_DUPFD, 401);

		for (int fd = 3; fd < 400; fd++) {
			close(fd);
		}
		if (hi < 0 || mem < 0 || dup2(hi, UMC_CAMERAD_FD) != UMC_CAMERAD_FD || dup2(mem, UMC_MEM_FD) != UMC_MEM_FD) {
			_exit(127);
		}
		close(hi);
		close(mem);
		/* (its own process group, as gpud's: it closes the camera itself once it sees umk's end gone) */
		setpgid(0, 0);
		execl(camerad, "darwin-camerad", (char *)NULL);
		_exit(127);
	}
	close(sv[1]);
	camera_setup = fcntl(sv[0], F_DUPFD_CLOEXEC, 200);
	close(sv[0]);
	camera_pid = pid;
}

/* its answer, at once (which cameras there are it tells the kernel itself): the socket and the memfd the kernel's */
static void
camera_answer(void)
{
	struct pollfd pfd = { .fd = camera_setup, .events = POLLIN };
	struct umc_msg m;

	if (camera_setup < 0) {
		return;
	}
	if (poll(&pfd, 1, 10000) != 1 || recv(camera_setup, &m, sizeof(m), 0) != (ssize_t)sizeof(m) ||
	    m.magic != UMC_MAGIC || m.op != UMC_HELLO) {
		say("umk: no cameras: darwin-camerad did not answer\n");
		kill(camera_pid, SIGKILL);
	} else if (dup3(camera_setup, CAMERA_FD, O_CLOEXEC) != CAMERA_FD ||
	    dup3(camera_mem, CAMERA_MEM_FD, O_CLOEXEC) != CAMERA_MEM_FD) {
		die("the cameras' socket and memfd (dup3)");
	} else {
		camera_given = 1;
		say("umk: cameras: darwin-camerad %d, through Android's camera NDK\n", camera_pid);
	}
	close(camera_setup);
	close(camera_mem);
	camera_setup = camera_mem = -1;
}

/*
 * darwin-wifid started with its end of their socket, the kernel given the other (WIFI_FD) at once: the radio takes
 * seconds to come up, and darwin-wifid tells the kernel itself when it has (UMW_READY), or that there is none.
 */
static void
wifi_start(const char *wifid)
{
	int sv[2];

	if (access(wifid, X_OK) != 0) {
		say("umk: no Wi-Fi: %s: %s\n", wifid, strerror(errno));
		return;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		say("umk: no Wi-Fi: socketpair: %s\n", strerror(errno));
		return;
	}
	const pid_t pid = fork();
	if (pid < 0) {
		say("umk: no Wi-Fi: fork: %s\n", strerror(errno));
		close(sv[0]);
		close(sv[1]);
		return;
	}
	if (pid == 0) {
		/* (nothing of the launcher's but stdin, stdout, stderr and its end, which is UMW_WIFID_FD) */
		int hi = fcntl(sv[1], F_DUPFD, 400);

		for (int fd = 3; fd < 400; fd++) {
			close(fd);
		}
		if (hi < 0 || dup2(hi, UMW_WIFID_FD) != UMW_WIFID_FD) {
			_exit(127);
		}
		close(hi);
		/* (its own process group: it stops its wpa_supplicant itself once it sees umk's end gone) */
		setpgid(0, 0);
		execl(wifid, "darwin-wifid", (char *)NULL);
		_exit(127);
	}
	close(sv[1]);
	if (dup3(sv[0], WIFI_FD, O_CLOEXEC) != WIFI_FD) {
		say("umk: no Wi-Fi: dup3: %s\n", strerror(errno));
		kill(pid, SIGKILL);
	} else {
		wifi_given = 1;
		say("umk: Wi-Fi: darwin-wifid %d brings the radio up\n", pid);
	}
	close(sv[0]);
}

/* its answer (the HAL it waits for a few seconds at most): the motor, and the socket the kernel's (HAPTIC_FD); or none */
static void
haptic_answer(void)
{
	static const char *const by[] = UMH_BY_NAMES;
	struct pollfd pfd = { .fd = haptic_setup, .events = POLLIN };
	struct umh_msg m;

	if (haptic_setup < 0) {
		return;
	}
	if (poll(&pfd, 1, 10000) != 1 || recv(haptic_setup, &m, sizeof(m), 0) != (ssize_t)sizeof(m) ||
	    m.magic != UMH_MAGIC || m.op != UMH_HELLO) {
		say("umk: no vibration: darwin-hapticd did not answer\n");
		kill(haptic_pid, SIGKILL);
	} else if (m.a[0] == UMH_BY_NONE || m.a[0] > UMH_BY_TIMED) {
		say("umk: no vibration: darwin-hapticd found no motor (its log says why)\n");
	} else if (dup3(haptic_setup, HAPTIC_FD, O_CLOEXEC) != HAPTIC_FD) {
		die("the motor's socket (dup3)");
	} else {
		haptic_by = (int)m.a[0];
		say("umk: vibration: darwin-hapticd %d, by %s%s%s\n", haptic_pid, by[haptic_by],
		    (m.a[1] & UMH_CAN_EFFECTS) ? ", taps its own effects" : "",
		    (m.a[1] & UMH_CAN_STRENGTH) ? ", strength following Darwin's" : "");
	}
	close(haptic_setup);
	haptic_setup = -1;
}


/* ARG ("NAME=VALUE") at the end of the boot-args LINE, AT long, unless they have a NAME= already; false: no room */
static bool
boot_arg_default(char *line, size_t size, size_t *at, const char *arg)
{
	const size_t n = strlen(arg), name = strcspn(arg, "=") + 1;

	for (const char *p = line; *p != '\0'; p += strcspn(p, " "), p += *p == ' ') {
		if (strncmp(p, arg, name) == 0) {
			return true;
		}
	}
	if (*at + n + 2 > size) {
		say("umk: the boot-args are too long\n");
		return false;
	}
	if (*at) {
		line[(*at)++] = ' ';
	}
	memcpy(line + *at, arg, n + 1);
	*at += n;
	return true;
}

/*
 * The picture on asking, a debug aid: a file fb.req in the launcher's directory is answered, within a second, with
 * fb.bgra there -- the framebuffer as the kernel's display driver drew it, its rows as the display's control says (B, G,
 * R, A, um_display's width, height and stride) -- and fb.req goes. With a panel too: the panel is shown a copy of this
 * framebuffer (display.c), which it is the frame of.
 */
static const uint8_t *dump_fb;
static size_t dump_bytes;
static struct display *dump_display;    /* (the panel's: the picture it shows, which may be of the display's memory) */

static void *
fb_dumper(void *arg)
{
	(void)arg;
	for (;;) {
		sleep(1);
		if (access("fb.req", F_OK) != 0) {
			continue;
		}
		const int fd = open("fb.bgra.part", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
		uint8_t *picture = dump_display != NULL ? calloc(1, dump_bytes) : NULL;
		if (picture != NULL) {
			display_picture(dump_display, picture);
		}
		const uint8_t *from = picture != NULL ? picture : dump_fb;
		if (fd >= 0) {
			size_t done = 0;
			while (done < dump_bytes) {
				const ssize_t n = write(fd, from + done, dump_bytes - done);
				if (n <= 0) {
					break;
				}
				done += (size_t)n;
			}
			close(fd);
			(void)rename("fb.bgra.part", "fb.bgra");
		}
		free(picture);
		(void)unlink("fb.req");
	}
	return NULL;
}

static void
fb_dumper_start(const uint8_t *fb, size_t bytes, struct display *d)
{
	pthread_t th;
	pthread_attr_t attr;
	sigset_t all, old;

	dump_fb = fb;
	dump_bytes = bytes;
	dump_display = d;
	/* (its thread takes no signal: those are the machine's processors') */
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	(void)pthread_create(&th, &attr, fb_dumper, NULL);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
}


/*
 * The processes of the system are the launcher's children (the kernel starts their stubs): this thread takes their
 * ends, and says those the kernel did not ask for -- an end by a signal other than SIGKILL (the kernel's), or with a
 * status not 0 (the stub's die(), which says why first) -- which the kernel sees only as a process gone, its thread's
 * Linux thread no longer there (um_user.c, um_user_lost()). A child is a zombie until this takes it: the kernel's
 * kill(pid, 0) still finds it meanwhile, and takes it for alive a moment longer.
 */
static void *
reaper(void *arg)
{
	(void)arg;
	for (;;) {
		siginfo_t si;

		memset(&si, 0, sizeof(si));
		if (waitid(P_ALL, 0, &si, WEXITED | WNOWAIT) != 0) {
			if (errno != EINTR) {
				sleep(1);       /* (ECHILD: none yet) */
			}
			continue;
		}
		char path[64], name[32] = "?";
		snprintf(path, sizeof(path), "/proc/%d/comm", (int)si.si_pid);
		const int fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd >= 0) {
			const ssize_t n = read(fd, name, sizeof(name) - 1);
			name[n > 0 ? n : 0] = 0;
			if (n > 0 && name[n - 1] == '\n') {
				name[n - 1] = 0;
			}
			close(fd);
		}
		siginfo_t taken;
		memset(&taken, 0, sizeof(taken));
		(void)waitid(P_PID, (id_t)si.si_pid, &taken, WEXITED);
		if ((si.si_code == CLD_KILLED || si.si_code == CLD_DUMPED) && si.si_status != SIGKILL) {
			say("umk: process %d (%s) ended by signal %d (%s)%s\n", (int)si.si_pid, name, si.si_status,
			    strsignal(si.si_status), si.si_code == CLD_DUMPED ? ", dumped" : "");
		} else if (si.si_code == CLD_EXITED && si.si_status != 0) {
			say("umk: process %d (%s) exited with status %d\n", (int)si.si_pid, name, si.si_status);
		}
	}
	return NULL;
}

/*
 * On a kernel with schedtune (Android's EAS kernels of 4.x: /dev/stune), the machine and every process it starts go
 * into the top-app's group, as Android puts the app on the screen. That group has prefer_idle, so a thread woken goes
 * to an idle processor rather than queue behind another. On the Galaxy M21 (Exynos 9611, 4.14), in the root group, a
 * GPU call's answer took 2.4 ms on average to reach the processor waiting for it and 12% took over 5 ms. Metal drew 8
 * to 10 frames a second as the home screen was swiped, and the framebuffer's driver spent 30 ms on each.
 *
 * In top-app the answer takes 1.1 ms on average, with 5% over 5 ms. Metal draws 14 to 18 frames a second, the driver
 * spends 14 ms on each, and in the boots measured the home screen came about 70 s sooner (180 s against 250).
 *
 * Only schedtune moves. The cpuset and the cpu group stay as they are: on a Snapdragon 778G, in Android's top-app
 * groups, nothing was drawn in 5 minutes (arch/um/gsi/start.sh), and that phone's 5.4 kernel has no schedtune. Without
 * schedtune, or without the right to move, nothing changes.
 */
static void
top_app(void)
{
	char pid[16];
	const int fd = open("/dev/stune/top-app/cgroup.procs", O_WRONLY | O_CLOEXEC);

	if (fd < 0) {
		return;
	}
	const int n = snprintf(pid, sizeof(pid), "%d\n", (int)getpid());
	if (write(fd, pid, (size_t)n) != n) {
		say("umk: schedtune's top-app group: %s\n", strerror(errno));
	} else {
		say("umk: in schedtune's top-app group\n");
	}
	close(fd);
}

int
main(int argc, char **argv)
{
	uint64_t ram_mb = 0;    /* (0: from the host's, below) */
	unsigned ncpus = (unsigned)sysconf(_SC_NPROCESSORS_ONLN);
	const char *ramdisk = NULL, *ramdisk1 = NULL;
	int opt;
	const char *stub = NULL;
	static char stub_path[PATH_MAX];
	static const char usage[] =
	    "usage: umk [-m MB] [-c CPUS] [-s STUB] [-r IMAGE] [-R IMAGE] [-d NAME=PATH]... [-D NAME=PATH]... "
	    "[-F DRM | -F sf | -F auto | -G] "
	    "[-I IDENTITY] [-n] [-g GPUD | -N] [-v HAPTICD | -V] [-w WIFID | -W] [-a AUDIOD | -A] [-k CAMERAD | -K] [-p GNSSD.DEX | -P] [-x SENSORD.DEX | -X] [-b BTD.DEX | -B] KERNEL [BOOT-ARG...]\n";
	const char *drm = "/dev/dri/card0";
	const char *identity = NULL;
	int no_input = 0;
	const char *gpud = NULL;
	int no_gpu = 0;
	int no_scanout = 0;
	static char gpud_path[PATH_MAX];
	const char *hapticd = NULL;
	int no_haptic = 0;
	static char hapticd_path[PATH_MAX];
	const char *wifid = NULL;
	int no_wifi = 0;
	static char wifid_path[PATH_MAX];
	const char *audiod = NULL;
	int no_audio = 0;
	static char audiod_path[PATH_MAX];
	const char *camerad = NULL;
	int no_camera = 0;
	static char camerad_path[PATH_MAX];
	const char *gnssd = NULL;
	int no_gnss = 0;
	static char gnssd_path[PATH_MAX];
	const char *sensord = NULL;
	int no_sensors = 0;
	static char sensord_path[PATH_MAX];
	const char *btd = NULL;
	int no_bt = 0;
	static char btd_path[PATH_MAX];

	/* (umk's own process that keeps the phone from getting hot: thermal.c) */
	if (argc >= 2 && strcmp(argv[1], "--thermal") == 0) {
		return thermal_main(argc - 2, argv + 2);
	}
	say_to_kmsg();
	while ((opt = getopt(argc, argv, "+m:c:s:r:R:d:D:F:GSI:ng:Nv:Vw:Wa:Ak:Kp:Px:Xb:B")) != -1) {
		switch (opt) {
		case 'g': gpud = optarg; break;
		case 'N': no_gpu = 1; break;
		case 'v': hapticd = optarg; break;
		case 'V': no_haptic = 1; break;
		case 'w': wifid = optarg; break;
		case 'W': no_wifi = 1; break;
		case 'a': audiod = optarg; break;
		case 'A': no_audio = 1; break;
		case 'k': camerad = optarg; break;
		case 'K': no_camera = 1; break;
		case 'p': gnssd = optarg; break;
		case 'P': no_gnss = 1; break;
		case 'x': sensord = optarg; break;
		case 'X': no_sensors = 1; break;
		case 'b': btd = optarg; break;
		case 'B': no_bt = 1; break;
		case 'I': identity = optarg; break;
		case 'n': no_input = 1; break;
		case 'F': drm = optarg; break;
		case 'G': drm = NULL; break;
		case 'S': no_scanout = 1; break;
		case 'm': ram_mb = strtoull(optarg, NULL, 0); break;
		case 'c': ncpus = (unsigned)strtoul(optarg, NULL, 0); break;
		case 's': stub = optarg; break;
		case 'r': ramdisk = optarg; break;
		case 'R': ramdisk1 = optarg; break;
		case 'd': add_disk(optarg, 0); break;
		case 'D': add_disk(optarg, 1); break;
		default:
			fputs(usage, stderr);
			return 2;
		}
	}
	if (optind >= argc) {
		fputs(usage, stderr);
		return 2;
	}
	if (ncpus < 1) {
		ncpus = 1;
	}
	/* the stub: the kernel starts it by its full path, from wherever the launcher was started */
	if (stub == NULL) {
		const char *slash = strrchr(argv[0], '/');
		snprintf(stub_path, sizeof(stub_path), "%.*sum-stub", slash != NULL ? (int)(slash - argv[0] + 1) : 0, argv[0]);
		stub = stub_path;
	}
	if (realpath(stub, stub_path) == NULL || access(stub_path, X_OK) != 0) {
		say("umk: the stub %s: %s (-s)\n", stub, strerror(errno));
		return 2;
	}
	/* (before it starts any process of its own: each inherits the group) */
	top_app();
	/* the phone kept from getting hot as native Darwin keeps it, Android's vendor's daemon stopped (boot-arg thermal=0:
	 * Android's) */
	thermal_start(argc - optind - 1, argv + optind + 1);
	/* (the processes of the system are the launcher's children: reaper() takes their ends) */
	{
		pthread_t th;
		pthread_attr_t attr;

		pthread_attr_init(&attr);
		pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
		if (pthread_create(&th, &attr, reaper, NULL) != 0) {
			signal(SIGCHLD, SIG_IGN);
		}
		pthread_attr_destroy(&attr);
	}
	if (ram_mb == 0) {
		/* 45% of the host's, between 1.5 and 3 GB: Android's own services keep running beside it */
		const uint64_t host_mb = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE) >> 20;
		ram_mb = host_mb * 45 / 100;
		ram_mb = ram_mb < 1536 ? 1536 : ram_mb > 3072 ? 3072 : ram_mb;
		ram_mb &= ~255ULL;
	}
	uint64_t ram_size = ram_mb << 20;
	if (ram_mb < 256 || ram_size > UM_KERNEL_BASE - UM_PHYSMAP_BASE || (ram_mb & 1)) {
		say("umk: -m: from 256 MB to 64 GB, in 2 MB steps\n");
		return 2;
	}

	/* the kernel's part of the address space, before anything else can take some of it */
	void *win = mmap((void *)UM_PHYSMAP_BASE, UM_KERNEL_END - UM_PHYSMAP_BASE, PROT_NONE,
	    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
	if (win != (void *)UM_PHYSMAP_BASE) {
		die("the kernel's part of the address space (0x1000000000..0x6000000000) is not free");
	}

	/* the image */
	size_t isize;
	uint8_t *image = read_file(argv[optind], &isize);
	const struct mach_header_64 *mh = (const void *)image;
	if (isize < sizeof(*mh) || mh->magic != MH_MAGIC_64) {
		say("umk: %s is not a 64-bit Mach-O\n", argv[optind]);
		return 1;
	}
	uint64_t entry = 0, img_hi = 0, gate_lo = 0, gate_hi = 0;
	const struct symtab_command *symtab = NULL;
	const uint8_t *lc = image + sizeof(*mh);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc += ((const struct load_command *)lc)->cmdsize) {
		const struct load_command *c = (const void *)lc;
		if (c->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *s = (const void *)lc;
			if (s->vmsize == 0) {
				continue;
			}
			if (s->vmaddr < UM_KERNEL_LINK || s->vmaddr + s->vmsize > UM_DYNAMIC_END) {
				say("umk: segment %.16s at 0x%llx is outside the static region\n", s->segname,
				    (unsigned long long)s->vmaddr);
				return 1;
			}
			if (s->vmaddr + s->vmsize > img_hi) {
				img_hi = s->vmaddr + s->vmsize;
			}
			if (!strncmp(s->segname, "__TEXT_EXEC", 16)) {
				text_lo = s->vmaddr;
				text_hi = s->vmaddr + s->vmsize;
			}
			const struct section_64 *sec = (const void *)(s + 1);
			for (uint32_t k = 0; k < s->nsects; k++) {
				if (!strncmp(sec[k].sectname, "__um_gate", 16)) {
					gate_lo = sec[k].addr;
					gate_hi = sec[k].addr + sec[k].size;
				}
			}
		} else if (c->cmd == LC_UNIXTHREAD) {
			/* arm_thread_state64: x0..x28, fp, lr, sp, pc, after cmd, cmdsize, flavor, count */
			memcpy(&entry, lc + 16 + 32 * 8, 8);
		} else if (c->cmd == LC_SYMTAB) {
			symtab = (const void *)lc;
		}
	}
	if (entry == 0 || text_lo == 0 || gate_lo == 0) {
		say("umk: the image has no entry, __TEXT_EXEC or __um_gate: not an arch/um kernel\n");
		return 1;
	}

	/*
	 * the display: the panel's size is the framebuffer's (the kernel's display driver scales the iPhone's picture to
	 * it); without one, the iPhone X's, shown nowhere
	 */
	static struct display disp;
	if (drm != NULL) {
		/* (a GSI's debug log on the panel lets go of it when it reads this: arch/um/gsi/klog.c -s) */
		int kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
		static const char takes[] = "darwin: umk takes the panel\n";
		if (kmsg >= 0) {
			const ssize_t w = write(kmsg, takes, sizeof(takes) - 1);
			(void)w;        /* (no matter if not) */
			close(kmsg);
		}
	}
	/* (-F auto: a layer of SurfaceFlinger's first, then /dev/dri/card0, then fbdev) */
	const int sf_first = drm != NULL && strcmp(drm, "auto") == 0;
	const int panel = drm != NULL && (strcmp(drm, "sf") == 0 ? display_open(&disp, NULL, DISPLAY_SF) :
	    display_open(&disp, sf_first ? "/dev/dri/card0" : drm,
	    DISPLAY_DRM | DISPLAY_SF | DISPLAY_FBDEV | (sf_first ? DISPLAY_SF_FIRST : 0))) == 0;
	if (check_phone(panel ? &disp : NULL) != 0) {
		return 1;
	}
	const uint32_t fb_width = panel ? disp.width : 1125, fb_height = panel ? disp.height : 2436;
	const uint32_t fb_stride = (fb_width * 4 + 63) & ~63u;
	const uint64_t fb_bytes = ROUND((uint64_t)fb_stride * fb_height);

	/* the memory: the machine's, then the framebuffer and its page (struct um_display) */
	int ram = (int)syscall(SYS_memfd_create, "darwin-ram", 0);
	if (ram < 0 || ftruncate(ram, (off_t)(ram_size + fb_bytes + PG)) != 0) {
		die("the memory (memfd)");
	}
	int log = dup(2);
	int hi_ram = fcntl(ram, F_DUPFD, 16), hi_log = fcntl(log, F_DUPFD, 16);
	close(ram);
	close(log);
	fd_to(hi_ram, UM_FD_RAM);
	fd_to(hi_log, UM_FD_LOG);

	if (mmap((void *)UM_PHYSMAP_BASE, ram_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, UM_FD_RAM, 0) !=
	    (void *)UM_PHYSMAP_BASE) {
		die("the physical aperture");
	}

	lc = image + sizeof(*mh);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc += ((const struct load_command *)lc)->cmdsize) {
		const struct segment_command_64 *s = (const void *)lc;
		if (s->cmd == LC_SEGMENT_64 && s->vmsize != 0 && s->filesize != 0) {
			memcpy(PHYSMAP(s->vmaddr), image + s->fileoff, s->filesize);
		}
	}

	/* after the image: boot_args, the device tree, then the RAM disk (as the loader leaves them) */
	uint64_t args_va = ROUND(img_hi), dt_va = args_va + PG, top_va = ROUND(dt_va + (1 << 20));
	if (ramdisk != NULL && load_image(ramdisk, &top_va, ram_size, &rd_pa, &rd_size) != 0) {
		return 1;
	}
	if (ramdisk1 != NULL && load_image(ramdisk1, &top_va, ram_size, &rd1_pa, &rd1_size) != 0) {
		return 1;
	}
	/* the touch screen and keys: with the panel, unless -n (without one, Android keeps them) */
	if (panel && !no_input) {
		ninputs = input_probe(inputs, (int)(sizeof(inputs) / sizeof(inputs[0])), disp.width, disp.height);
	}
	/* the vibration motor's host, looking for the motor while the GPU's starts: darwin-hapticd beside the launcher unless
	 * -v or -V */
	if (!no_haptic) {
		if (hapticd == NULL) {
			const char *slash = strrchr(argv[0], '/');
			snprintf(hapticd_path, sizeof(hapticd_path), "%.*sdarwin-hapticd",
			    slash != NULL ? (int)(slash - argv[0] + 1) : 0, argv[0]);
			hapticd = hapticd_path;
		}
		haptic_start(hapticd);
	}
	/* the sound's host: darwin-audiod beside the launcher unless -a or -A */
	if (!no_audio) {
		if (audiod == NULL) {
			const char *slash = strrchr(argv[0], '/');
			snprintf(audiod_path, sizeof(audiod_path), "%.*sdarwin-audiod",
			    slash != NULL ? (int)(slash - argv[0] + 1) : 0, argv[0]);
			audiod = audiod_path;
		}
		audio_start(audiod);
	}
	/* the cameras' host: darwin-camerad beside the launcher unless -k or -K */
	if (!no_camera) {
		if (camerad == NULL) {
			const char *slash = strrchr(argv[0], '/');
			snprintf(camerad_path, sizeof(camerad_path), "%.*sdarwin-camerad",
			    slash != NULL ? (int)(slash - argv[0] + 1) : 0, argv[0]);
			camerad = camerad_path;
		}
		camera_start(camerad);
	}
	/* the GNSS receiver's host: darwin-gnssd.dex beside the launcher, else the system's, unless -p or -P */
	if (!no_gnss) {
		if (gnssd == NULL) {
			const char *slash = strrchr(argv[0], '/');
			snprintf(gnssd_path, sizeof(gnssd_path), "%.*sdarwin-gnssd.dex",
			    slash != NULL ? (int)(slash - argv[0] + 1) : 0, argv[0]);
			gnssd = access(gnssd_path, R_OK) == 0 ? gnssd_path : "/system/framework/darwin-gnssd.dex";
		}
		gnss_given = java_start("GNSS receiver", gnssd, "darwin.Gnssd", GNSS_FD);
	}
	/* the sensors' host: darwin-sensord.dex likewise, unless -x or -X */
	if (!no_sensors) {
		if (sensord == NULL) {
			const char *slash = strrchr(argv[0], '/');
			snprintf(sensord_path, sizeof(sensord_path), "%.*sdarwin-sensord.dex",
			    slash != NULL ? (int)(slash - argv[0] + 1) : 0, argv[0]);
			sensord = access(sensord_path, R_OK) == 0 ? sensord_path : "/system/framework/darwin-sensord.dex";
		}
		sensors_given = java_start("sensors", sensord, "darwin.Sensord", SENSORS_FD);
	}
	/* the Bluetooth controller's host: darwin-btd.dex likewise, unless -b or -B */
	if (!no_bt) {
		if (btd == NULL) {
			const char *slash = strrchr(argv[0], '/');
			snprintf(btd_path, sizeof(btd_path), "%.*sdarwin-btd.dex",
			    slash != NULL ? (int)(slash - argv[0] + 1) : 0, argv[0]);
			btd = access(btd_path, R_OK) == 0 ? btd_path : "/system/framework/darwin-btd.dex";
		}
		bt_given = java_start("Bluetooth controller", btd, "darwin.Btd", BT_FD);
	}
	/* the Wi-Fi's host, bringing the radio up while the rest starts: darwin-wifid beside the launcher unless -w or -W */
	if (!no_wifi) {
		if (wifid == NULL) {
			const char *slash = strrchr(argv[0], '/');
			snprintf(wifid_path, sizeof(wifid_path), "%.*sdarwin-wifid", slash != NULL ? (int)(slash - argv[0] + 1) : 0,
			    argv[0]);
			wifid = wifid_path;
		}
		wifi_start(wifid);
	}
	/*
	 * The display's memory (um_boot.h's struct um_display), before the GPU's host, which gives it the GPU too: room for
	 * four of the window server's frames, at most the panel's size each (MiniIOSurfaceSetScanout() lays them out: a
	 * page, 256-byte rows, 64 KB to spare), every process's at UM_FD_SCANOUT.
	 */
	uint64_t scan_bytes = 0;
	if (panel && !no_scanout && !disp.fbdev && !disp.sf) {
		const uint64_t frame = PG + ROUND((uint64_t)((fb_width * 4 + 255) & ~255u) * fb_height + 65536);
		const int sfd = display_memory(&disp, 4 * frame);
		if (sfd >= 0) {
			fd_to(sfd, UM_FD_SCANOUT);
			scan_bytes = 4 * frame;
		}
	} else if (panel && !no_scanout && !no_gpu && disp.sf) {
		/*
		 * (a layer of SurfaceFlinger's: the memory one buffer of darwin-sfshow's, its frames shown as parts of it -- the
		 * same four, each on the buffer's rows, which may be wider than the 256-byte ones and put a piece up to a megabyte
		 * further on: MiniIOSurfaceSetScanout())
		 */
		const uint64_t frame = PG + ROUND((uint64_t)((fb_width * 4 + 511) & ~255u) * fb_height + 65536) + 64 * PG;
		const int sfd = display_memory_sf(&disp, 4 * frame);
		if (sfd >= 0) {
			fd_to(sfd, UM_FD_SCANOUT);
			/* (in the kernel's pages: the buffer's rows need not end on one, and a page past its end is no memory) */
			scan_bytes = disp.scan_bytes & ~(PG - 1);
		}
	}
	/* the GPU, before the device tree that says it is there: darwin-gpud beside the launcher unless -g or -N */
	for (int i = optind + 1; i < argc; i++) {
		if (strcmp(argv[i], "arcturus=0") == 0 || strcmp(argv[i], "arcturus=1") == 0) {
			if (argv[i][9] == '1')
				setenv("DARWIN_GPU", "arcturus", 1);
			else
				unsetenv("DARWIN_GPU");
			say("umk: GPU: %s (boot-arg %s)\n", argv[i][9] == '1' ?
			    "Arcturus Engine's, through kgsl, where gpud has the chip" : "reims-vgpu's", argv[i]);
		}
	}
	if (!no_gpu) {
		if (gpud == NULL) {
			const char *slash = strrchr(argv[0], '/');
			snprintf(gpud_path, sizeof(gpud_path), "%.*sdarwin-gpud", slash != NULL ? (int)(slash - argv[0] + 1) : 0,
			    argv[0]);
			gpud = gpud_path;
		}
		gpu_start(gpud, ram_size, fb_width, fb_height, scan_bytes != 0, panel && disp.sf ? disp.sf_gpu : -1);
	}
	/* (the socket between gpud and the layer: gpud's now, where its GPU is OpenGL ES; of no use otherwise) */
	if (panel && disp.sf && disp.sf_gpu >= 0) {
		disp.gpu_buffers = gpu_kind == UMG_KIND_GLES;
		close(disp.sf_gpu);
		disp.sf_gpu = -1;
	}
	/*
	 * (the display's memory is of use only where the window server's frames are made in it: kgsl's GPU draws them there,
	 * which gpud gave it; reims-vgpu's bundle writes them there as it copies each back from its block. OpenGL ES's are
	 * buffers of their own, and with no GPU the frames are drawn into the framebuffer)
	 */
	if (scan_bytes != 0 && (gpu_region_size == 0 || gpu_kind == UMG_KIND_GLES)) {
		close(UM_FD_SCANOUT);
		display_memory_drop(&disp);
		scan_bytes = 0;
		say("umk: display: its memory given back: %s, the frames are copied\n",
		    gpu_region_size == 0 ? "no GPU" : "the GPU's frames are buffers of their own");
	}
	haptic_answer();
	audio_answer();
	camera_answer();
	/* who the machine is: the iPhone (-I) and this unit */
	size_t identity_size = 0;
	uint8_t *identity_blob = identity != NULL ? read_file(identity, &identity_size) : NULL;
	identity_choose(identity_blob, (uint32_t)identity_size, &id);
	if (!id.given) {
		print("identity: none given (-I): Darwin will wait for ever for its device's identifier\n");
	}
	const char *seed_from = "";
	unit_from_seed(unit_seed(argc, argv, optind + 1, &seed_from), &unit);
	print("identity: serial number %s, ECID %x (%s)\n", unit.serial, unit.ecid, seed_from);
	struct dt w = { .base = PHYSMAP(dt_va), .cur = PHYSMAP(dt_va), .end = PHYSMAP(dt_va) + (1 << 20) };
	uint32_t dt_len = build_device_tree(&w, ram_size, ncpus);
	if (ramdisk == NULL && ramdisk1 == NULL) {
		top_va = ROUND(dt_va + dt_len);
	}
	if (PA(top_va) - UM_PHYS_BASE + (64ULL << 20) > ram_size) {
		say("umk: %llu MB of memory is too little for this image\n", (unsigned long long)ram_mb);
		return 1;
	}

	struct boot_args *ba = (struct boot_args *)PHYSMAP(args_va);
	memset(ba, 0, sizeof(*ba));
	ba->revision = 2;
	ba->version = 2;
	ba->virtBase = UM_KERNEL_BASE;
	ba->physBase = UM_PHYS_BASE;
	ba->memSize = ram_size;
	ba->memSizeActual = ram_size;
	ba->topOfKernelData = PA(top_va);
	ba->deviceTreeP = dt_va;
	ba->deviceTreeLength = dt_len;
	/* the framebuffer, as a phone's boot loader leaves one (pexpert/arm/pe_init.c): 32 bits a pixel, upright, 1x */
	ba->video.v_baseAddr = UM_PHYS_BASE + ram_size;
	ba->video.v_display = 1;
	ba->video.v_rowBytes = fb_stride;
	ba->video.v_width = fb_width;
	ba->video.v_height = fb_height;
	ba->video.v_depth = 32;
	size_t at = 0;
	for (int i = optind + 1; i < argc; i++) {
		size_t n = strlen(argv[i]);
		if (at + n + 2 > sizeof(ba->commandLine)) {
			say("umk: the boot-args are too long\n");
			return 1;
		}
		if (at) {
			ba->commandLine[at++] = ' ';
		}
		memcpy(ba->commandLine + at, argv[i], n);
		at += n;
	}
	/* the root is the RAM disk unless the boot-args say otherwise (arch/arm64/boot/src/run.c does the same) */
	if (rd_size != 0 && !boot_arg_default(ba->commandLine, sizeof(ba->commandLine), &at, "rd=md0")) {
		return 1;
	}
	/*
	 * No machine timeouts (osfmk/kern/machine.c: wdt=-1) unless the boot-args say otherwise. They time the kernel's
	 * processors, which here are threads Linux runs when it will: a spin lock's holder that Linux kept off a core for
	 * 0.6 s on a busy phone -- or that waits, holding a process's lock, for that process's stub (um_user.c,
	 * um_proc_request()) -- had the spinning processor panic ("Spinlock ... timeout", um_user_run()).
	 */
	if (!boot_arg_default(ba->commandLine, sizeof(ba->commandLine), &at, "wdt=-1")) {
		return 1;
	}

	/*
	 * the static region: writable, and the image's code executable too -- as on a phone before the kernel's
	 * lockdown, when it patches its own code (static_if); arm_vm_prot_finalize() takes the writing away
	 */
	if (mmap((void *)UM_KERNEL_BASE, top_va - UM_KERNEL_BASE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
	    UM_FD_RAM, 0) != (void *)UM_KERNEL_BASE) {
		die("the static region");
	}
	if (mprotect((void *)text_lo, text_hi - text_lo, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
		die("the image's code");
	}
	__builtin___clear_cache((char *)text_lo, (char *)text_hi);
	static_lo = UM_KERNEL_BASE;
	static_hi = top_va;
	if (symtab != NULL) {
		load_symbols(image, symtab);
	}

	ub.magic = UM_BOOT_MAGIC;
	ub.boot_args = args_va;
	ub.phys_base = UM_PHYS_BASE;
	ub.ram_size = ram_size;
	ub.virt_base = UM_KERNEL_BASE;
	ub.physmap_base = UM_PHYSMAP_BASE;
	ub.gate_start = gate_lo;
	ub.gate_end = gate_hi;
	ub.stub_path = (uint64_t)(uintptr_t)stub_path;
	ub.ncpus = ncpus;
	ub.host_page_size = (uint32_t)sysconf(_SC_PAGESIZE);
	ub.hwcap = (uint32_t)getauxval(AT_HWCAP);
	ub.midr = host_midr();
	ub.errata = host_a53() ? UM_ERRATA_A53 : 0;
	ub.ram_fd = UM_FD_RAM;
	ub.log_fd = UM_FD_LOG;
	ub.launcher_pid = getpid();
	ub.fault_report = (uint64_t)(uintptr_t)on_fault;

	uint8_t *fb = mmap(NULL, fb_bytes + PG, PROT_READ | PROT_WRITE, MAP_SHARED, UM_FD_RAM, (off_t)ram_size);
	if (fb == MAP_FAILED) {
		die("the framebuffer");
	}
	struct um_display *fb_ctl = (struct um_display *)(fb + fb_bytes);
	fb_ctl->width = fb_width;
	fb_ctl->height = fb_height;
	fb_ctl->stride = fb_stride;
	ub.fb_phys = UM_PHYS_BASE + ram_size;
	ub.fb_size = fb_bytes;
	ub.fb_ctl = (uint64_t)(uintptr_t)fb_ctl;
	ub.gpu_phys = gpu_region_size != 0 ? UMG_REGION_PHYS : 0;
	ub.gpu_size = gpu_region_size;
	ub.scanout_phys = scan_bytes != 0 ? UM_SCANOUT_PHYS : 0;
	ub.scanout_size = scan_bytes;
	if (panel) {
		(void)display_start(&disp, fb_ctl, fb);
	}
	fb_dumper_start(fb, fb_bytes, panel ? &disp : NULL);

	say("umk: %s: entry 0x%llx, static region to 0x%llx, %llu MB, %u cpus, timebase %llu Hz, \"%s\"\n",
	    argv[optind], (unsigned long long)entry, (unsigned long long)top_va, (unsigned long long)ram_mb, ncpus,
	    (unsigned long long)counter_frequency(), ba->commandLine);
	catch_faults();
	((void (*)(struct um_boot *))(uintptr_t)entry)(&ub);
	return 1;
}
