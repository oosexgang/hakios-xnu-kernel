/*
 * Darwin GSI: the launcher (doc/gsi/gsi-internals.md). It makes the machine a kernel built for the GSI runs
 * in, and starts the kernel on its own main thread:
 *  - the memory: a memfd, the machine's "physical" memory (GSI_FD_RAM in every process of the system);
 *  - the kernel's part of the address space, 0x10_0000_0000 to 0x60_0000_0000, reserved: the physical aperture
 *    (all of the memory), the static region (the image, then boot_args and the device tree, as the Darwin loader
 *    leaves them on a phone) mapped from the memory's start, the rest for the kernel's own mappings;
 *  - boot_args and an Apple device tree that say what this machine is.
 * A fault in the kernel before it has its own handlers ends here, with the registers and the kernel's symbols.
 *
 *   darwin-launcher [-m MB] [-c CPUS] [-s STUB] [-r IMAGE] [-R IMAGE] [-d NAME=PATH]... [-D NAME=PATH]... [-F DRM | -F
 *   sf | -F auto
 *       | -G] [-S] [-I IDENTITY] [-n] [-g GPUD | -N] [-v HAPTICD | -V] [-w WIFID | -W] [-a AUDIOD | -A] [-k CAMERAD | -K]
 *       KERNEL [BOOT-ARG...]
 *
 * -F: the DRM device whose panel shows the machine's display (/dev/dri/card0 if not given; display.c) -- where there is
 * none, a layer of SurfaceFlinger's (gsi/daemons/sfshow: darwin-sfshow.dex and libdarwin-sfshow.so), else the fbdev
 * framebuffer; -F sf: that layer, whatever else there is; -F auto: that layer first, then /dev/dri/card0, then fbdev
 * (the GSI's: the vendor's composer kept running, which the camera's HAL needs); -G: no panel, the framebuffer is the
 * iPhone X's size and nothing shows it. With DRM's panel, the display's memory (gsi_boot.h's struct gsi_display): the
 * window server's frames shown from it as they are, stretched by the panel's plane; with the layer, where the GPU is
 * kgsl's, the same memory is one buffer of Android's (darwin-sfshow's) and a frame is shown as a part of it, the
 * composer stretching it; -S: none, every frame is copied. -I: which iPhone Darwin
 * runs as, a blob of gsi/loader/mkidentity.py --blob (from the IPSW's device tree); identity=<16 hex digits> among
 * the boot-args keeps this unit's serial number and addresses, which otherwise come from this Android's serial number.
 * With a panel the phone's touch screen and keys are the machine's too (input.c), taken from Android; -n leaves them to
 * it.
 *
 * -s: the program every process of the system starts as (gsi/stub; darwin-stub beside the launcher if not given).
 * -r: a disk image the kernel has in memory as /dev/md0, its first root (rd=md0 is added to the boot-args unless they
 * have an rd= of their own), as the Darwin loader leaves the RAM disk on a phone. -R: a second one, /dev/md1 (the image
 * that travels with the kernel: init, its jobs; userland/init/stage0.c mounts it on /darwin). -d and -D: a file -- or a block
 * device -- of this Linux the kernel has as /dev/gsi_NAME (bsd/dev/gsi/gsi_disk.c), read only (-d) or written too (-D).
 *
 * -g: the GPU's host (gsi/gpud; darwin-gpud beside the launcher if not given, where there is one), started before
 * the kernel with the machine's memory (osfmk/gsi/gsi_gpu.h); -N: no GPU. Which of its GPUs: the environment's
 * DARWIN_GPU
 * (arcturus: the phone's Adreno through kgsl, for Arcturus Engine, where gpud's table has the chip; else reims-vgpu's
 * device over Vulkan), which the boot-arg arcturus=0 or arcturus=1 overrides. -v: the vibration motor's host
 * (gsi/daemons/hapticd; darwin-hapticd beside the launcher if not given, where there is one), which finds the phone's
 * motor and plays on it what Darwin plays on its actuator (osfmk/gsi/gsi_haptic.h); -V: no vibration. -w: the Wi-Fi's
 * host (gsi/daemons/wifid; darwin-wifid beside the launcher if not given, where there is one), which brings the phone's
 * radio up and answers Darwin's station requests through a wpa_supplicant of its own (osfmk/gsi/gsi_wifi.h); -W: no
 * Wi-Fi. -a: the sound's host (gsi/daemons/audiod; darwin-audiod beside the launcher if not given, where there is one),
 * which plays what Darwin plays and records what it listens to through Android's AAudio (osfmk/gsi/gsi_audio.h); -A:
 * no sound. -k: the cameras' host (gsi/daemons/camerad; darwin-camerad beside the launcher if not given, where there is
 * one), which runs Android's cameras through its camera NDK and gives the kernel their pictures
 * (osfmk/gsi/gsi_camera.h);
 * -K: no cameras. -p: the GNSS receiver's host (gsi/daemons/gnssd: darwin-gnssd.dex beside the launcher, else in
 * /system/framework/, run with app_process), which drives Android's GNSS HAL and gives the kernel its fixes
 * (osfmk/gsi/gsi_gnss.h); -P: none. -x: the sensors' host (gsi/daemons/sensord: darwin-sensord.dex, found as gnssd's), which
 * reads Android's Sensors HAL -- for now the ambient light, for the automatic brightness (osfmk/gsi/gsi_sensors.h); -X:
 * none. -b: the Bluetooth controller's host (gsi/daemons/btd: darwin-btd.dex, found as gnssd's), which initialises Android's
 * Bluetooth HAL and carries HCI's packets between it and the kernel, for bluetoothd (osfmk/gsi/gsi_bt.h); -B: none.
 *
 * The phone's heat: a process of darwin-launcher's own (thermal.c) stops the vendor's thermal daemon and holds the cores back by the
 * SoC's sensors as native Darwin does (boot-args thermal=N, th_trip=N, ...), and gives it all back when darwin-launcher
 * ends.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "display.h"
#include "fault.h"
#include "hosts.h"
#include "image.h"
#include "input.h"
#include "machine.h"
#include "midr.h"
#include "say.h"
#include "screen.h"
#include "thermal.h"
#include "gsi_boot.h"
#include "gsi_gpu.h"

#define PG              16384ULL                /* the kernel's page */
#define ROUND(x)        (((x) + PG - 1) & ~(PG - 1))
#define PA(va)          (GSI_PHYS_BASE + ((va) - GSI_KERNEL_BASE))
#define PHYSMAP(va)     ((uint8_t *)(uintptr_t)(GSI_PHYSMAP_BASE + ((va) - GSI_KERNEL_BASE)))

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

static uint64_t
counter_frequency(void)
{
	uint64_t f;

	__asm__ volatile ("mrs %0, CNTFRQ_EL0" : "=r"(f));
	return f;
}

/* --- the machine -------------------------------------------------------------------------- */

static struct gsi_boot ub;
static struct machine machine;

static void
die(const char *what)
{
	say("darwin-launcher: %s: %s\n", what, strerror(errno));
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

/* how long a disk to be written waits for another darwin-launcher that writes it to end (add_disk) */
#ifndef GSI_DISK_WAIT_S
#define GSI_DISK_WAIT_S         60
#endif

/* -d / -D NAME=PATH: opened on GSI_FD_DISK0 + n, for the kernel's threads alone (close-on-exec) */
static void
add_disk(const char *arg, int writable)
{
	const char *eq = strchr(arg, '=');
	struct stat st;
	uint64_t size;

	if (eq == NULL || eq == arg || eq - arg > 24 || eq[1] == 0) {
		say("darwin-launcher: -d/-D NAME=PATH, NAME of 1 to 24 characters: %s\n", arg);
		exit(2);
	}
	if (machine.ndisks == GSI_DISKS_MAX) {
		say("darwin-launcher: %u disks at most\n", GSI_DISKS_MAX);
		exit(2);
	}
	int fd = open(eq + 1, (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st) != 0) {
		die(eq + 1);
	}
	/*
	 * A disk written is this machine's alone: another darwin-launcher writing the same file -- one started while the last was still
	 * committing /var as it ended (a kill, then a start a few seconds later) -- would make checkpoints over each other's,
	 * blocks one has given a node the other gives a file's data, and APFS's trees end in garbage ("an inode record that
	 * does not hold together"). An exclusive lock of the open file (flock: it stays with the descriptor dup3 makes and
	 * goes with the process) is waited for until the other has ended, GSI_DISK_WAIT_S at most.
	 */
	const int locked = writable ? flock(fd, LOCK_EX | LOCK_NB) : 0, lock_errno = errno;
	if (locked != 0 && lock_errno != EWOULDBLOCK) {
		/* (a file system without locks: written as before, unguarded) */
		say("darwin-launcher: %s: no lock of it (%s): another darwin-launcher writing it would not be seen\n", eq + 1, strerror(lock_errno));
	} else if (locked != 0) {
		say("darwin-launcher: %s is written by another darwin-launcher: waiting for it to end (%d s at most)\n", eq + 1, GSI_DISK_WAIT_S);
		int tenths = 0;
		while (flock(fd, LOCK_EX | LOCK_NB) != 0) {
			if (errno != EWOULDBLOCK) {
				die(eq + 1);
			}
			if (++tenths > GSI_DISK_WAIT_S * 10) {
				say("darwin-launcher: %s is still written by another darwin-launcher after %d s: not written by two\n", eq + 1, GSI_DISK_WAIT_S);
				exit(2);
			}
			struct timespec t = { 0, 100000000 };
			nanosleep(&t, NULL);
		}
		say("darwin-launcher: %s: the other darwin-launcher ended after %d.%d s\n", eq + 1, tenths / 10, tenths % 10);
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
	if (dup3(fd, GSI_FD_DISK0 + (int)machine.ndisks, O_CLOEXEC) != GSI_FD_DISK0 + (int)machine.ndisks) {
		die("dup3");
	}
	close(fd);
	machine.disks[machine.ndisks].name = strndup(arg, (size_t)(eq - arg));
	machine.disks[machine.ndisks].size = size;
	machine.disks[machine.ndisks].writable = writable;
	machine.ndisks++;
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
	if (*size == 0 || PA(*top_va + *size) - GSI_PHYS_BASE + (64ULL << 20) > ram_size) {
		say("darwin-launcher: %s: %llu MB of memory is too little for it\n", path, (unsigned long long)(ram_size >> 20));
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

/* the first processor's MIDR_EL1 (gsi_boot's midr): Linux's sysfs (4.7 and later), else /proc/cpuinfo (midr.h); 0 if neither */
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
	v = gsi_cpuinfo_midr(f);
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
			if (gsi_midr_a53(v)) {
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
	const int a53 = gsi_cpuinfo_a53(f);
	fclose(f);
	return a53;
}

/*
 * What this phone must have for Darwin, said in the log and, if one of them is missing, on the panel too (and darwin-launcher stays,
 * for it to be read there: a GSI on a phone nobody has a shell on): on processors with pointer authentication, a Linux
 * that lets a process turn its keys off (5.13 and later: the stub does, gsi/stub/stub.c, for the system's code is
 * made for a core without it). Said: Linux's page size and memory; whether the processors have ARMv8.1's atomics
 * (without, ARMv8.0's Cortex-A53 to A73: the kernel's are its load- and store-exclusive loops, gsi_atomics.s, and the
 * system's code, which has no others, has each done by the stub when it traps, gsi/stub/a64v80.h -- a signal's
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
	say("darwin-launcher: this phone: Linux %s, %ld processors (the first's MIDR %#llx%s), %llu MB, pages of %ld bytes, atomics %s, "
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
	say("darwin-launcher: %s\n", missing);
	if (d == NULL) {
		return -1;
	}
	static struct screen s;
	char line[256];
	screen_init(&s, d);
	screen_title(&s, SCREEN_RED, "Darwin: darwin-launcher cannot start");
	screen_add(&s, SCREEN_WHITE, missing);
	snprintf(line, sizeof(line), "Linux %s, %ld processors, %llu MB, pages of %ld bytes", u.release,
	    sysconf(_SC_NPROCESSORS_CONF), mb, page);
	screen_add(&s, SCREEN_GRAY, line);
	screen_draw(&s);
	for (;;) {
		pause();
	}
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
		say("darwin-launcher: the boot-args are too long\n");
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
 * R, A, gsi_display's width, height and stride) -- and fb.req goes. With a panel too: the panel is shown a copy of this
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
		size_t done = 0;
		while (fd >= 0 && done < dump_bytes) {
			const ssize_t n = write(fd, from + done, dump_bytes - done);
			if (n <= 0) {
				break;
			}
			done += (size_t)n;
		}
		if (fd >= 0) {
			close(fd);
		}
		/* (all of it or none: a disk that is full leaves no picture that ends half way down) */
		if (done == dump_bytes) {
			(void)rename("fb.bgra.part", "fb.bgra");
		} else {
			say("darwin-launcher: fb.req: the picture could not be written: %s\n", strerror(errno));
			(void)unlink("fb.bgra.part");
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
 * Linux thread no longer there (gsi_user.c, gsi_user_lost()). A child is a zombie until this takes it: the kernel's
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
			say("darwin-launcher: process %d (%s) ended by signal %d (%s)%s\n", (int)si.si_pid, name, si.si_status,
			    strsignal(si.si_status), si.si_code == CLD_DUMPED ? ", dumped" : "");
		} else if (si.si_code == CLD_EXITED && si.si_status != 0) {
			say("darwin-launcher: process %d (%s) exited with status %d\n", (int)si.si_pid, name, si.si_status);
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
 * groups, nothing was drawn in 5 minutes (gsi/image/start.sh), and that phone's 5.4 kernel has no schedtune. Without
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
		say("darwin-launcher: schedtune's top-app group: %s\n", strerror(errno));
	} else {
		say("darwin-launcher: in schedtune's top-app group\n");
	}
	close(fd);
}

/*
 * The programs darwin-launcher starts beside itself for the phone's devices: which is asked for by its letter (-g PATH), none by its
 * other one (-N), else the one of its name in darwin-launcher's own directory. Those in Java are in the system's too,
 * in a GSI.
 */
enum { GPUD, HAPTICD, WIFID, MODEMD, AUDIOD, CAMERAD, GNSSD, SENSORD, BTD, HOSTS };
static struct host {
	const char      with, without;
	const char      *name, *in_system;
	const char      *path;
	bool            off;
	char            beside[PATH_MAX];
} hosts[HOSTS] = {
	[GPUD] = { .with = 'g', .without = 'N', .name = "darwin-gpud" },
	[HAPTICD] = { .with = 'v', .without = 'V', .name = "darwin-hapticd" },
	[WIFID] = { .with = 'w', .without = 'W', .name = "darwin-wifid" },
	[MODEMD] = { .with = 'y', .without = 'Y', .name = "darwin-modemd" },
	[AUDIOD] = { .with = 'a', .without = 'A', .name = "darwin-audiod" },
	[CAMERAD] = { .with = 'k', .without = 'K', .name = "darwin-camerad" },
	[GNSSD] = { .with = 'p', .without = 'P', .name = "darwin-gnssd.dex", .in_system = "/system/framework/darwin-gnssd.dex" },
	[SENSORD] = { .with = 'x', .without = 'X', .name = "darwin-sensord.dex",
		.in_system = "/system/framework/darwin-sensord.dex" },
	[BTD] = { .with = 'b', .without = 'B', .name = "darwin-btd.dex", .in_system = "/system/framework/darwin-btd.dex" },
};

/* a file in darwin-launcher's own directory, as darwin-launcher was started: into path */
static const char *
beside(char *path, size_t size, const char *launcher, const char *name)
{
	const char *slash = strrchr(launcher, '/');

	snprintf(path, size, "%.*s%s", slash != NULL ? (int)(slash - launcher + 1) : 0, launcher, name);
	return path;
}

/* an option of a host's: false, it is none */
static bool
host_option(int opt, const char *path)
{
	for (struct host *h = hosts; h < hosts + HOSTS; h++) {
		if (opt == h->with || opt == h->without) {
			h->path = opt == h->with ? path : h->path;
			h->off |= opt == h->without;
			return true;
		}
	}
	return false;
}

/* where the host is; NULL: it was asked for that there be none */
static const char *
host_path(struct host *h, const char *launcher)
{
	if (h->off || h->path != NULL) {
		return h->off ? NULL : h->path;
	}
	(void)beside(h->beside, sizeof(h->beside), launcher, h->name);
	return h->in_system != NULL && access(h->beside, R_OK) != 0 ? h->in_system : h->beside;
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
	    "usage: darwin-launcher [-m MB] [-c CPUS] [-s STUB] [-r IMAGE] [-R IMAGE] [-d NAME=PATH]... [-D NAME=PATH]... "
	    "[-F DRM | -F sf | -F auto | -G] "
	    "[-I IDENTITY] [-n] [-g GPUD | -N] [-v HAPTICD | -V] [-w WIFID | -W] [-y MODEMD | -Y] [-a AUDIOD | -A] [-k CAMERAD | -K] [-p GNSSD.DEX | -P] [-x SENSORD.DEX | -X] [-b BTD.DEX | -B] KERNEL [BOOT-ARG...]\n";
	const char *drm = "/dev/dri/card0";
	const char *identity = NULL;
	int no_input = 0;
	int no_scanout = 0;
	const char *path;

	/* (darwin-launcher's own process that keeps the phone from getting hot: thermal.c) */
	if (argc >= 2 && strcmp(argv[1], "--thermal") == 0) {
		return thermal_main(argc - 2, argv + 2);
	}
	say_to_kmsg();
	/* (Linux ends a sleep up to 50 us late by itself: as long as the kernel's shortest waits. Every thread and process started
	 * from here on has the launcher's slack.) */
	(void)prctl(PR_SET_TIMERSLACK, 1UL, 0, 0, 0);
	while ((opt = getopt(argc, argv, "+m:c:s:r:R:d:D:F:GSI:ng:Nv:Vw:Wy:Ya:Ak:Kp:Px:Xb:B")) != -1) {
		switch (opt) {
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
			if (host_option(opt, optarg)) {
				break;
			}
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
		stub = beside(stub_path, sizeof(stub_path), argv[0], "darwin-stub");
	}
	if (realpath(stub, stub_path) == NULL || access(stub_path, X_OK) != 0) {
		say("darwin-launcher: the stub %s: %s (-s)\n", stub, strerror(errno));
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
		/*
		 * 48% of the host's RAM, clamped to 1.5..3.5 GB (leaving >=3.2 GB on 7+ GB phones for Android,
		 * SurfaceFlinger, darwin-gpud, and Linux page cache so Linux does not thrash).
		 */
		const uint64_t host_mb = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE) >> 20;
		ram_mb = host_mb * 48 / 100;
		if (host_mb > 3584 && host_mb - ram_mb < 2560) {
			ram_mb = host_mb - 2560;
		}
		ram_mb = ram_mb < 1536 ? 1536 : ram_mb > 3584 ? 3584 : ram_mb;
		ram_mb &= ~255ULL;
	}
	uint64_t ram_size = ram_mb << 20;
	if (ram_mb < 256 || ram_size > GSI_KERNEL_BASE - GSI_PHYSMAP_BASE || (ram_mb & 1)) {
		say("darwin-launcher: -m: from 256 MB to 64 GB, in 2 MB steps\n");
		return 2;
	}

	/* the kernel's part of the address space, before anything else can take some of it */
	void *win = mmap((void *)GSI_PHYSMAP_BASE, GSI_KERNEL_END - GSI_PHYSMAP_BASE, PROT_NONE,
	    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
	if (win != (void *)GSI_PHYSMAP_BASE) {
		die("the kernel's part of the address space (0x1000000000..0x6000000000) is not free");
	}

	/* the image */
	size_t isize;
	uint8_t *image = read_file(argv[optind], &isize);
	static struct kernel_image img;
	if (!image_read(&img, image, isize, argv[optind])) {
		return 1;
	}

	/*
	 * the display: the panel's size is the framebuffer's (the kernel's display driver scales the iPhone's picture to
	 * it); without one, the iPhone X's, shown nowhere
	 */
	static struct display disp;
	if (drm != NULL) {
		/* (a GSI's debug log on the panel lets go of it when it reads this: gsi/image/klog.c -s) */
		int kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
		static const char takes[] = "darwin: darwin-launcher takes the panel\n";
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
	machine.ram_size = ram_size;
	machine.ncpus = ncpus;
	machine.timebase = counter_frequency();
	if (check_phone(panel ? &disp : NULL) != 0) {
		return 1;
	}
	const uint32_t fb_width = panel ? disp.width : 1125, fb_height = panel ? disp.height : 2436;
	const uint32_t fb_stride = (fb_width * 4 + 63) & ~63u;
	const uint64_t fb_bytes = ROUND((uint64_t)fb_stride * fb_height);

	/* the memory: the machine's, then the framebuffer and its page (struct gsi_display) */
	int ram = (int)syscall(SYS_memfd_create, "darwin-ram", 0);
	if (ram < 0 || ftruncate(ram, (off_t)(ram_size + fb_bytes + PG)) != 0) {
		die("the memory (memfd)");
	}
	int log = dup(2);
	int hi_ram = fcntl(ram, F_DUPFD, 16), hi_log = fcntl(log, F_DUPFD, 16);
	close(ram);
	close(log);
	fd_to(hi_ram, GSI_FD_RAM);
	fd_to(hi_log, GSI_FD_LOG);

	if (mmap((void *)GSI_PHYSMAP_BASE, ram_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, GSI_FD_RAM, 0) !=
	    (void *)GSI_PHYSMAP_BASE) {
		die("the physical aperture");
	}
#ifdef MADV_HUGEPAGE
	(void)madvise((void *)GSI_PHYSMAP_BASE, ram_size, MADV_HUGEPAGE);
#endif

	if (PA(img.hi) - GSI_PHYS_BASE + (64ULL << 20) > ram_size) {
		say("darwin-launcher: %llu MB of memory is too little for this image\n", (unsigned long long)ram_mb);
		return 1;
	}
	image_place(&img, PHYSMAP(GSI_KERNEL_BASE));

	/* after the image: boot_args, the device tree, then the RAM disk (as the loader leaves them) */
	uint64_t args_va = ROUND(img.hi), dt_va = args_va + PG, top_va = ROUND(dt_va + (1 << 20));
	if (ramdisk != NULL && load_image(ramdisk, &top_va, ram_size, &machine.rd_pa, &machine.rd_size) != 0) {
		return 1;
	}
	if (ramdisk1 != NULL && load_image(ramdisk1, &top_va, ram_size, &machine.rd1_pa, &machine.rd1_size) != 0) {
		return 1;
	}
	/* the touch screen and keys: with the panel, unless -n (without one, Android keeps them) */
	if (panel && !no_input) {
		machine.ninputs = input_probe(machine.inputs, (int)(sizeof(machine.inputs) / sizeof(machine.inputs[0])),
		    disp.width, disp.height);
	}
	/* the vibration motor's, looking for the motor while the GPU's starts */
	if ((path = host_path(&hosts[HAPTICD], argv[0])) != NULL) {
		haptic_start(path);
	}
	if ((path = host_path(&hosts[AUDIOD], argv[0])) != NULL) {
		audio_start(path);
	}
	if ((path = host_path(&hosts[CAMERAD], argv[0])) != NULL) {
		camera_start(path);
	}
	if ((path = host_path(&hosts[GNSSD], argv[0])) != NULL) {
		machine.gnss_given = java_start("GNSS receiver", path, "darwin.Gnssd", GNSS_FD);
	}
	if ((path = host_path(&hosts[SENSORD], argv[0])) != NULL) {
		machine.sensors_given = java_start("sensors", path, "darwin.Sensord", SENSORS_FD);
	}
	if ((path = host_path(&hosts[BTD], argv[0])) != NULL) {
		machine.bt_given = java_start("Bluetooth controller", path, "darwin.Btd", BT_FD);
	}
	/* the Wi-Fi's, bringing the radio up while the rest starts */
	if ((path = host_path(&hosts[WIFID], argv[0])) != NULL) {
		wifi_start(&machine, path);
	}
	/* the cellular modem's, bridging RIL/netdev state into XNU */
	if ((path = host_path(&hosts[MODEMD], argv[0])) != NULL) {
		modem_start(&machine, path);
	}
	/*
	 * The display's memory (gsi_boot.h's struct gsi_display), before the GPU's host, which gives it the GPU too: room for
	 * four of the window server's frames, at most the panel's size each (MiniIOSurfaceSetScanout() lays them out: a
	 * page, 256-byte rows, 64 KB to spare), every process's at GSI_FD_SCANOUT.
	 */
	uint64_t scan_bytes = 0;
	if (panel && !no_scanout && !disp.fbdev && !disp.sf) {
		const uint64_t frame = PG + ROUND((uint64_t)((fb_width * 4 + 255) & ~255u) * fb_height + 65536);
		const int sfd = display_memory(&disp, 4 * frame);
		if (sfd >= 0) {
			fd_to(sfd, GSI_FD_SCANOUT);
			scan_bytes = 4 * frame;
		}
	} else if (panel && !no_scanout && !hosts[GPUD].off && disp.sf) {
		/*
		 * (a layer of SurfaceFlinger's: the memory one buffer of darwin-sfshow's, its frames shown as parts of it -- the
		 * same four, each on the buffer's rows, which may be wider than the 256-byte ones and put a piece up to a megabyte
		 * further on: MiniIOSurfaceSetScanout())
		 */
		const uint64_t frame = PG + ROUND((uint64_t)((fb_width * 4 + 511) & ~255u) * fb_height + 65536) + 64 * PG;
		const int sfd = display_memory_sf(&disp, 4 * frame);
		if (sfd >= 0) {
			fd_to(sfd, GSI_FD_SCANOUT);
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
			say("darwin-launcher: GPU: %s (boot-arg %s)\n", argv[i][9] == '1' ?
			    "Arcturus Engine's, through kgsl, where gpud has the chip" : "reims-vgpu's", argv[i]);
		}
	}
	if ((path = host_path(&hosts[GPUD], argv[0])) != NULL) {
		gpu_start(&machine, path, fb_width, fb_height, scan_bytes != 0, panel && disp.sf ? disp.sf_gpu : -1);
	}
	/* (the socket between gpud and the layer: gpud's now, where its GPU is OpenGL ES; of no use otherwise) */
	if (panel && disp.sf && disp.sf_gpu >= 0) {
		disp.gpu_buffers = machine.gpu_kind == GSI_GPU_KIND_GLES;
		close(disp.sf_gpu);
		disp.sf_gpu = -1;
	}
	/*
	 * (the display's memory is of use only where the window server's frames are made in it: kgsl's GPU draws them there,
	 * which gpud gave it; reims-vgpu's bundle writes them there as it copies each back from its block. OpenGL ES's are
	 * buffers of their own, and with no GPU the frames are drawn into the framebuffer)
	 */
	if (scan_bytes != 0 && (machine.gpu_region_size == 0 || machine.gpu_kind == GSI_GPU_KIND_GLES)) {
		close(GSI_FD_SCANOUT);
		display_memory_drop(&disp);
		scan_bytes = 0;
		say("darwin-launcher: display: its memory given back: %s, the frames are copied\n",
		    machine.gpu_region_size == 0 ? "no GPU" : "the GPU's frames are buffers of their own");
	}
	haptic_answer(&machine);
	audio_answer(&machine);
	camera_answer(&machine);
	/* who the machine is: the iPhone (-I) and this unit */
	size_t identity_size = 0;
	uint8_t *identity_blob = identity != NULL ? read_file(identity, &identity_size) : NULL;
	tree_identity(identity_blob, (uint32_t)identity_size, argc - optind - 1, argv + optind + 1);
	uint32_t dt_len = tree_build(&machine, PHYSMAP(dt_va), 1 << 20);
	if (ramdisk == NULL && ramdisk1 == NULL) {
		top_va = ROUND(dt_va + dt_len);
	}
	if (PA(top_va) - GSI_PHYS_BASE + (64ULL << 20) > ram_size) {
		say("darwin-launcher: %llu MB of memory is too little for this image\n", (unsigned long long)ram_mb);
		return 1;
	}

	struct boot_args *ba = (struct boot_args *)PHYSMAP(args_va);
	memset(ba, 0, sizeof(*ba));
	ba->revision = 2;
	ba->version = 2;
	ba->virtBase = GSI_KERNEL_BASE;
	ba->physBase = GSI_PHYS_BASE;
	ba->memSize = ram_size;
	ba->memSizeActual = ram_size;
	ba->topOfKernelData = PA(top_va);
	ba->deviceTreeP = dt_va;
	ba->deviceTreeLength = dt_len;
	/* the framebuffer, as a phone's boot loader leaves one (pexpert/arm/pe_init.c): 32 bits a pixel, upright, 1x */
	ba->video.v_baseAddr = GSI_PHYS_BASE + ram_size;
	ba->video.v_display = 1;
	ba->video.v_rowBytes = fb_stride;
	ba->video.v_width = fb_width;
	ba->video.v_height = fb_height;
	ba->video.v_depth = 32;
	size_t at = 0;
	for (int i = optind + 1; i < argc; i++) {
		size_t n = strlen(argv[i]);
		if (at + n + 2 > sizeof(ba->commandLine)) {
			say("darwin-launcher: the boot-args are too long\n");
			return 1;
		}
		if (at) {
			ba->commandLine[at++] = ' ';
		}
		memcpy(ba->commandLine + at, argv[i], n);
		at += n;
	}
	/* the root is the RAM disk unless the boot-args say otherwise (boot/loader/src/run.c does the same) */
	if (machine.rd_size != 0 && !boot_arg_default(ba->commandLine, sizeof(ba->commandLine), &at, "rd=md0")) {
		return 1;
	}
	/*
	 * No machine timeouts (osfmk/kern/machine.c: wdt=-1) unless the boot-args say otherwise. They time the kernel's
	 * processors, which here are threads Linux runs when it will: a spin lock's holder that Linux kept off a core for
	 * 0.6 s on a busy phone -- or that waits, holding a process's lock, for that process's stub (gsi_user.c,
	 * gsi_proc_request()) -- had the spinning processor panic ("Spinlock ... timeout", gsi_user_run()).
	 */
	if (!boot_arg_default(ba->commandLine, sizeof(ba->commandLine), &at, "wdt=-1")) {
		return 1;
	}

	/*
	 * the static region: writable, and the image's code executable too -- as on a phone before the kernel's
	 * lockdown, when it patches its own code (static_if); arm_vm_prot_finalize() takes the writing away
	 */
	if (mmap((void *)GSI_KERNEL_BASE, top_va - GSI_KERNEL_BASE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
	    GSI_FD_RAM, 0) != (void *)GSI_KERNEL_BASE) {
		die("the static region");
	}
	if (mprotect((void *)img.text_lo, img.text_hi - img.text_lo, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
		die("the image's code");
	}
	__builtin___clear_cache((char *)img.text_lo, (char *)img.text_hi);
	fault_symbols(&img, GSI_KERNEL_BASE, top_va);

	ub.magic = GSI_BOOT_MAGIC;
	ub.boot_args = args_va;
	ub.phys_base = GSI_PHYS_BASE;
	ub.ram_size = ram_size;
	ub.virt_base = GSI_KERNEL_BASE;
	ub.physmap_base = GSI_PHYSMAP_BASE;
	ub.gate_start = img.gate_lo;
	ub.gate_end = img.gate_hi;
	ub.stub_path = (uint64_t)(uintptr_t)stub_path;
	ub.ncpus = ncpus;
	ub.host_page_size = (uint32_t)sysconf(_SC_PAGESIZE);
	ub.hwcap = (uint32_t)getauxval(AT_HWCAP);
	ub.midr = host_midr();
	ub.errata = host_a53() ? GSI_ERRATA_A53 : 0;
	ub.ram_fd = GSI_FD_RAM;
	ub.log_fd = GSI_FD_LOG;
	ub.launcher_pid = getpid();
	ub.fault_report = (uint64_t)(uintptr_t)fault_report;

	uint8_t *fb = mmap(NULL, fb_bytes + PG, PROT_READ | PROT_WRITE, MAP_SHARED, GSI_FD_RAM, (off_t)ram_size);
	if (fb == MAP_FAILED) {
		die("the framebuffer");
	}
	struct gsi_display *fb_ctl = (struct gsi_display *)(fb + fb_bytes);
	fb_ctl->width = fb_width;
	fb_ctl->height = fb_height;
	fb_ctl->stride = fb_stride;
	ub.fb_phys = GSI_PHYS_BASE + ram_size;
	ub.fb_size = fb_bytes;
	ub.fb_ctl = (uint64_t)(uintptr_t)fb_ctl;
	ub.gpu_phys = machine.gpu_region_size != 0 ? GSI_GPU_REGION_PHYS : 0;
	ub.gpu_size = machine.gpu_region_size;
	ub.scanout_phys = scan_bytes != 0 ? GSI_SCANOUT_PHYS : 0;
	ub.scanout_size = scan_bytes;
	if (panel) {
		(void)display_start(&disp, fb_ctl, fb);
	}
	fb_dumper_start(fb, fb_bytes, panel ? &disp : NULL);

	say("darwin-launcher: %s: entry 0x%llx, static region to 0x%llx, %llu MB, %u cpus, timebase %llu Hz, \"%s\"\n",
	    argv[optind], (unsigned long long)img.entry, (unsigned long long)top_va, (unsigned long long)ram_mb, ncpus,
	    (unsigned long long)counter_frequency(), ba->commandLine);
	fault_catch();
	((void (*)(struct gsi_boot *))(uintptr_t)img.entry)(&ub);
	return 1;
}
