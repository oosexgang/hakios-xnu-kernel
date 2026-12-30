/*
 * FastRPC with the audio DSP's sensors domain: what Android's sscrpcd ("sscrpcd sensorspd") does, so that the sensor
 * hub (board/ssc.c) has its registry and finds its sensors.
 * Boot-arg sensors=1 (with adsp=1): the domain served, and with it the hub's registry and its chips' configuration.
 *
 * The hub runs in a protection domain of its own on the audio DSP ("sensorspd", static: the DSP starts it). What it
 * knows of the phone's sensors -- which chip on which bus, its axes, its calibration -- it reads at start from files
 * of Android's: its registry (/mnt/vendor/persist/sensors/registry/registry/), the chips' configuration (/vendor/etc/
 * sensors/config/*.json, sns_reg_config) and the board's (/sys/devices/soc0/). It reads them through the application
 * processor: the DSP calls back into us over FastRPC, and we answer as a file system. Without that the hub is up
 * (QMI service 400, its resampler) and has no sensor at all -- which is how it was found.
 *
 * FastRPC (Linux: drivers/misc/fastrpc.c; the user side as the open hexagonrpcd has it) on the GLINK channel
 * "fastrpcglink-apps-dsp", which the DSP opens: a call is a 40-byte message {process, thread, context, handle,
 * scalars, the address and size of its arguments}; the context's low bits say the domain (2: sensors); the answer is
 * 16 bytes {context, value}. The arguments lie in memory of ours that the DSP reads and writes through the SMMU
 * (stream 0x1803: dt qcom,msm_fastrpc_compute_cb10 iommus, Linux's compute-cb@3), at an address whose bits 32 up are
 * that stream's low bits: a table of each argument's place and length, then the arguments, 128-aligned.
 *
 * What we say, in order (hexagonrpcd's rpcd.c and listener.c):
 *   handle 1, method 0 (attach): to the sensors domain, with our process number
 *   handle 0 (remotectl), method 0: open "adsp_default_listener" -> a handle; method 0 of it: register
 *   handle 3 (adsp_listener), method 3: init2; then method 4, next2, again and again: it returns the DSP's next call
 *   into us (its handle, scalars and input buffers) and takes the answer to the one before
 * and the DSP's calls into us are to three interfaces of ours, by the handle remotectl gave it for their names:
 *   0 remotectl (open, close), 1 apps_std (fopen_with_env, fread, fseek, fclose, fflush, opendir, readdir,
 *   closedir, stat: files read only), 2 apps_mem (request_map64: memory of ours given to the DSP).
 * The files are in the system image under /fw/sensors/ at Android's paths (firmware/redwood/fw/sensors: taken from
 * the phone, never published), listed in /fw/sensors/manifest.
 *
 * One thread does all of it; one call is outstanding at a time.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <stddef.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/board/audio.h>
#include <sys/board/motion.h>
#include "board.h"
#include "adsp_sm8650.h"
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

extern kern_return_t thread_terminate(thread_t thread);
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern lck_mtx_t hakios_smmu_lock;
extern void loader_log_putc(char c);

static LCK_GRP_DECLARE(frpc_lock_group, "hakios-fastrpc");
static LCK_MTX_DECLARE(tell_lock, &frpc_lock_group);

static int tell(const char *format, ...) __printflike(1, 2);

static int
tell(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	lck_mtx_lock(&tell_lock);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
	lck_mtx_unlock(&tell_lock);
	return length;
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

/* ---- the DSP's view of our memory: stream 0x1803 of the SMMU (board/sound.c's way, for another stream) ---- */

struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};
static struct block apps_smmu = { "apps smmu", 0x15000000, 0x2000, 0 };
static struct block apps_smmu_second = { "apps smmu", 0, 0x1000, 0 };
static struct block apps_smmu_context = { "apps smmu, the sensors' context", 0, 0x1000, 0 };

static bool
need(struct block *b)
{
	if (b->base == 0 && b->phys != 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	return b->base != 0;
}

static uint32_t
get(struct block *b, uint32_t offset)
{
	if (!need(b)) {
		return 0;
	}
	return *(volatile uint32_t *)(b->base + offset);
}

static void
put(struct block *b, uint32_t offset, uint32_t value)
{
	if (!need(b)) {
		return;
	}
	*(volatile uint32_t *)(b->base + offset) = value;
	__asm__ volatile ("dsb sy");
}

#define SMMU_SCR0               0x000
#define SMMU_IDR0               0x020
#define SMMU_IDR1               0x024
#define SMMU_SGFSR              0x048
#define SMMU_SMR(n)             (0x800 + 4 * (n))
#define SMMU_S2CR(n)            (0xc00 + 4 * (n))
#define SMMU_CBAR(n)            (4 * (n))
#define SMMU_CBAR_STAGE_1       (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R(n)           (0x800 + 4 * (n))
#define SMMU_CBA2R_64_BIT       1
#define SMMU_CB_SCTLR           0x00
#define SMMU_CB_TCR2            0x10
#define SMMU_CB_TTBR0           0x20
#define SMMU_CB_TTBR1           0x28
#define SMMU_CB_TCR             0x30
#define SMMU_CB_MAIR0           0x38
#define SMMU_CB_MAIR1           0x3c
#define SMMU_CB_FSR             0x58
#define SMMU_CB_FAR             0x60
#define SMMU_CB_FSYNR0          0x68
#define SMMU_CB_TLBIASID        0x610
#define SMMU_CB_TLBSYNC         0x7f0
#define SMMU_CB_TLBSTATUS       0x7f4
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define SMMU_TCR_39_BITS        (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2               (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0              0xf404ff44
#define SMMU_FSR_ALL            0xc00001fe
#define PTE                     (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)       /* as board/sound.c's */


static bool
frpc_is_sm8650(void)
{
	return hakios_board_has(HAKIOS_HAS_ADSP_SM8650);
}

static uint32_t
frpc_stream(void)
{
	return frpc_is_sm8650() ? 0x1004u : 0x1803u;
}

static uint32_t
frpc_stream_mask(void)
{
	return frpc_is_sm8650() ? 0x80u : 0u;
}

static uint64_t
frpc_stream_bits(void)
{
	return (uint64_t)(frpc_stream() & 0xfu) << 32;
}

static bool
frpc_open(void)
{
	return frpc_is_sm8650() ? hakios_adsp_sm8650_fastrpc_open() : hakios_adsp_fastrpc_open();
}

static const uint8_t *
frpc_fw_file(const char *name, uint64_t *size)
{
	return frpc_is_sm8650() ? hakios_tar_image_file(name, size) : hakios_adsp_fw_file(name, size);
}

static void
frpc_fw_free(const uint8_t *data, uint64_t size)
{
	if (!frpc_is_sm8650()) {
		frpc_fw_free(data, size);
	}
}

#define FRPC_STREAM             0x1803
#define FRPC_STREAM_BITS        (3ull << 32)    /* the stream's low bits (0x1803 & 0xf), where the DSP takes them from */
#define FRPC_ADDRESSES          0x40000000ull   /* where our memory is in the stream's space */
#define POOL_PAGES              1024            /* 4 MB: the calls' arguments, and what the DSP asks for */
#define CALL_BYTES              (512 * 1024)    /* the first of it: one call's arguments at a time */

static struct {
	bool found, on;
	uint32_t page, pages, match, context, old_smr, old_s2cr, old_sctlr;
	vm_offset_t tables;             /* the root, one of the second level, POOL_PAGES / 512 of the third */
} space;
static vm_offset_t pool;                /* POOL_PAGES of ours */
static uint32_t pool_used = CALL_BYTES; /* what apps_mem has given the DSP, behind the calls' part */

static bool
space_find(void)
{
	bool used[256] = { false };
	uint32_t scr0 = get(&apps_smmu, SMMU_SCR0), idr0 = get(&apps_smmu, SMMU_IDR0), idr1 = get(&apps_smmu, SMMU_IDR1);
	uint32_t matches = idr0 & 0xff, contexts = idr1 & 0xff;

	if (scr0 & 1u << 3) {
		tell("fastrpc: this SMMU numbers its streams with 16 bits, which nothing here is written for\n");
		return false;
	}
	space.page = idr1 >> 31 ? 0x10000 : 0x1000;
	space.pages = 2u << (idr1 >> 28 & 7);
	if (2 * space.pages * space.page != 0x100000) {
		tell("fastrpc: the SMMU's layout is not a megabyte: its contexts are not looked for\n");
		return false;
	}
	space.match = ~0u;
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = get(&apps_smmu, SMMU_SMR(n)), s2cr = get(&apps_smmu, SMMU_S2CR(n));
		uint32_t stream = smr & 0x7fff, mask = smr >> 16 & 0x7fff;

		if (smr >> 31) {
			used[s2cr & 0xff] = true;
			if (((stream ^ frpc_stream()) & ~mask & ~frpc_stream_mask()) == 0) {
				tell("fastrpc: match register %u covers stream %#x already (stream %#x mask %#x, s2cr %#x): it is "
				    "somebody's, and is left alone\n", n, frpc_stream(), stream, mask, s2cr);
				return false;
			}
		} else if (space.match == ~0u) {
			space.match = n;
			space.old_smr = smr;
			space.old_s2cr = s2cr;
		}
	}
	for (space.context = 0; space.context < contexts && used[space.context]; space.context++) {
	}
	if (space.match == ~0u || space.context >= contexts) {
		tell("fastrpc: the SMMU has no match register or no context left\n");
		return false;
	}
	apps_smmu_second.phys = apps_smmu.phys + space.page;
	apps_smmu_context.phys = apps_smmu.phys + (space.pages + space.context) * space.page;
	space.old_sctlr = get(&apps_smmu_context, SMMU_CB_SCTLR);
	if (space.old_sctlr & 1) {
		tell("fastrpc: context %u is switched on although no stream goes through it: left alone\n", space.context);
		return false;
	}
	space.found = true;
	return true;
}

static bool
space_on(void)
{
	uint64_t *root, *second, table_root;
	uint32_t thirds = POOL_PAGES / 512, smr = SMMU_SMR(space.match), s2cr = SMMU_S2CR(space.match);

	if (kmem_alloc(kernel_map, &space.tables, (2 + thirds) * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		space.tables = 0;
		return false;
	}
	root = (uint64_t *)space.tables;
	second = (uint64_t *)(space.tables + 4096);
	root[FRPC_ADDRESSES >> 30 & 0x1ff] = kvtophys((vm_offset_t)second) | 3;
	for (uint32_t t = 0; t < thirds; t++) {
		uint64_t *third = (uint64_t *)(space.tables + (2 + t) * 4096);

		second[((FRPC_ADDRESSES >> 21) & 0x1ff) + t] = kvtophys((vm_offset_t)third) | 3;
		for (unsigned page = 0; page < 512; page++) {
			third[page] = kvtophys(pool + 4096 * (512 * t + page)) | PTE;
		}
	}
	for (vm_offset_t line = space.tables; line < space.tables + (2 + thirds) * 4096; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
	table_root = kvtophys(space.tables) | (uint64_t)space.context << 48;
	put(&apps_smmu_context, SMMU_CB_SCTLR, 0);
	put(&apps_smmu_second, SMMU_CBA2R(space.context), SMMU_CBA2R_64_BIT);
	put(&apps_smmu_second, SMMU_CBAR(space.context), SMMU_CBAR_STAGE_1);
	put(&apps_smmu_context, SMMU_CB_TCR2, SMMU_TCR2);
	put(&apps_smmu_context, SMMU_CB_TCR, SMMU_TCR_39_BITS);
	put(&apps_smmu_context, SMMU_CB_TTBR0, (uint32_t)table_root);
	put(&apps_smmu_context, SMMU_CB_TTBR0 + 4, (uint32_t)(table_root >> 32));
	put(&apps_smmu_context, SMMU_CB_TTBR1, 0);
	put(&apps_smmu_context, SMMU_CB_TTBR1 + 4, 0);
	put(&apps_smmu_context, SMMU_CB_MAIR0, SMMU_MAIR0);
	put(&apps_smmu_context, SMMU_CB_MAIR1, 0);
	put(&apps_smmu_context, SMMU_CB_FSR, SMMU_FSR_ALL);
	put(&apps_smmu_context, SMMU_CB_TLBIASID, space.context);
	put(&apps_smmu_context, SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; get(&apps_smmu_context, SMMU_CB_TLBSTATUS) & 1; ms++) {
		if (ms == 100) {
			tell("fastrpc: the SMMU does not finish forgetting old translations\n");
			return false;
		}
		sleep_ms(1);
	}
	put(&apps_smmu_context, SMMU_CB_SCTLR, SMMU_SCTLR_ON);
	space.on = true;
	put(&apps_smmu, s2cr, space.context);
	put(&apps_smmu, smr, 1u << 31 | (frpc_stream_mask() << 16) | frpc_stream());
	if (get(&apps_smmu, smr) != (1u << 31 | (frpc_stream_mask() << 16) | frpc_stream()) || (get(&apps_smmu, s2cr) & 0x300ff) != space.context ||
	    !(get(&apps_smmu_context, SMMU_CB_SCTLR) & 1)) {
		tell("fastrpc: THE SMMU DID NOT TAKE WHAT WAS WRITTEN: stream %#x is not going through context %u\n", frpc_stream(),
		    space.context);
		return false;
	}
	tell("fastrpc: stream %#x goes through context %u of the SMMU (match register %u): %u KB of ours at %#llx for the DSP\n",
	    frpc_stream(), space.context, space.match, POOL_PAGES * 4, FRPC_ADDRESSES);
	return true;
}

static void
space_faults(const char *when)
{
	uint32_t status, global;

	if (!space.on) {
		return;
	}
	status = get(&apps_smmu_context, SMMU_CB_FSR);
	global = get(&apps_smmu, SMMU_SGFSR);
	if ((status & SMMU_FSR_ALL) != 0 || global != 0) {
		tell("fastrpc: %s: THE SMMU REFUSED THE DSP: context %u fsr %#x, far %#x%08x, fsynr0 %#x; sgfsr %#x\n", when, space.context,
		    status, get(&apps_smmu_context, SMMU_CB_FAR + 4), get(&apps_smmu_context, SMMU_CB_FAR),
		    get(&apps_smmu_context, SMMU_CB_FSYNR0), global);
		put(&apps_smmu_context, SMMU_CB_FSR, status);
	}
}

static void
space_off(void)
{
	if (!space.on) {
		return;
	}
	space_faults("at the end");
	put(&apps_smmu, SMMU_SMR(space.match), space.old_smr);
	put(&apps_smmu, SMMU_S2CR(space.match), space.old_s2cr);
	put(&apps_smmu_context, SMMU_CB_SCTLR, space.old_sctlr);
	space.on = false;
}

/* Where an address of the pool is for the DSP. */
static uint64_t
dsp_address(vm_offset_t at)
{
	return frpc_stream_bits() | (FRPC_ADDRESSES + (at - pool));
}

static void
flush(vm_offset_t from, size_t length)
{
	for (vm_offset_t line = from & ~(vm_offset_t)63; line < from + length; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
}

/* ---- calls into the DSP --------------------------------------------------------------------------------- */

#define SCALARS(method, in, out)        ((uint32_t)(method) << 24 | (uint32_t)(in) << 16 | (uint32_t)(out) << 8)
#define SCALARS_METHOD(sc)              ((sc) >> 24 & 0x1f)
#define SCALARS_IN(sc)                  ((sc) >> 16 & 0xff)
#define SCALARS_OUT(sc)                 ((sc) >> 8 & 0xff)
#define SCALARS_HANDLES(sc)             ((sc) & 0xff)

#define HANDLE_REMOTECTL        0
#define HANDLE_PROCESS          1
#define HANDLE_LISTENER         3
#define SENSORS_PD              2
#define OUR_PROCESS             0x5a5a          /* the process number the DSP knows our calls by */
#define MAX_ARGS                8

#define AEE_EFAILED             1
#define AEE_ENOMEMORY           2
#define AEE_EBADPARM            14
#define AEE_EUNSUPPORTED        20

struct frpc_message {
	int32_t process, thread;
	uint64_t context;
	uint32_t handle, scalars;
	uint64_t address, size;
};

struct frpc_arg {
	void *data;
	uint32_t length;
};

static struct {
	volatile bool wanted, runs;
	volatile bool answered;
	volatile uint64_t answer_context;
	volatile int32_t answer;
	uint64_t context;               /* the call outstanding */
	uint32_t sequence;
	uint32_t calls, answers, strays;
} frpc;

/* An answer from the DSP {context, value}. From the DSP link's thread. */
void
hakios_fastrpc_input(const uint8_t *data, uint32_t length)
{
	uint64_t context;
	int32_t value;

	if (length < 12) {
		return;
	}
	memcpy(&context, data, 8);
	memcpy(&value, data + 8, 4);
	if (context == frpc.context && !frpc.answered) {
		frpc.answer = value;
		frpc.answer_context = context;
		frpc.answers++;
		__asm__ volatile ("dmb ish");
		frpc.answered = true;
	} else if (frpc.strays++ < 8) {
		tell("fastrpc: an answer for context %#llx (value %d) while %#llx is outstanding\n", context, value, frpc.context);
	}
}

/*
 * One call: HANDLE's method by SCALARS, with its input buffers then its output buffers in ARGS (counts from SCALARS);
 * KERNEL: a call of the process itself (attach, memory), which the DSP takes as from process 0. The value the DSP
 * answered in *VALUE. 0, or an errno for a call that was not made or not answered.
 */
static int
frpc_call(uint32_t handle, uint32_t scalars, struct frpc_arg *args, bool kernel, int32_t *value)
{
	uint32_t n = SCALARS_IN(scalars) + SCALARS_OUT(scalars);
	size_t meta = (16 + 8 + 16) * (size_t)n + 8 * 16 + 4 * 64 + 4;
	size_t at = (meta + 127) & ~(size_t)127;
	uint8_t *base = (uint8_t *)pool;
	struct frpc_message message;
	int error;

	if (n > MAX_ARGS) {
		return EINVAL;
	}
	bzero(base, at);
	for (uint32_t i = 0; i < n; i++) {
		uint64_t *remote = (uint64_t *)(base + 16 * i);
		uint32_t *list = (uint32_t *)(base + 16 * n + 8 * i);
		uint64_t *page = (uint64_t *)(base + 24 * n + 16 * i);
		uint64_t address;

		list[1] = i;
		if (args[i].length == 0) {
			continue;
		}
		at = (at + 127) & ~(size_t)127;
		if (at + args[i].length > CALL_BYTES) {
			return EMSGSIZE;
		}
		address = dsp_address((vm_offset_t)(base + at));
		remote[0] = address;
		remote[1] = args[i].length;
		list[0] = 1;
		page[0] = address & ~0xfffull;
		page[1] = (((address + args[i].length - 1) & ~0xfffull) - page[0]) + 4096;
		if (i < SCALARS_IN(scalars)) {
			memcpy(base + at, args[i].data, args[i].length);
		} else {
			bzero(base + at, args[i].length);
		}
		at += args[i].length;
	}
	flush(pool, at);
	frpc.sequence = frpc.sequence >= 255 ? 1 : frpc.sequence + 1;
	frpc.context = (uint64_t)frpc.sequence << 4 | SENSORS_PD;
	frpc.answered = false;
	message = (struct frpc_message){
		.process = kernel ? 0 : OUR_PROCESS, .thread = OUR_PROCESS + 1, .context = frpc.context, .handle = handle,
		.scalars = scalars, .address = dsp_address(pool), .size = (at + 4095) & ~(size_t)4095,
	};
	frpc.calls++;
	error = frpc_is_sm8650() ? hakios_adsp_sm8650_fastrpc_send(message.process, message.thread, message.context, message.handle, message.scalars, message.address, message.size) : hakios_adsp_fastrpc_send(&message, sizeof(message));
	if (error != 0) {
		return error;
	}
	while (!frpc.answered) {
		if (!frpc.wanted || !frpc_open()) {
			return ECANCELED;
		}
		sleep_ms(1);
	}
	flush(pool, at);
	for (uint32_t i = SCALARS_IN(scalars); i < n; i++) {
		uint64_t *remote = (uint64_t *)(base + 16 * i);

		if (args[i].length != 0 && remote[0] != 0) {
			memcpy(args[i].data, base + (remote[0] - dsp_address(pool)), args[i].length);
		}
	}
	*value = frpc.answer;
	return 0;
}

/* ---- the files: /fw/sensors/ at Android's paths ----------------------------------------------------------- */

#define FILES                   16
static char *manifest;                  /* /fw/sensors/manifest: a path a line, relative to /fw/sensors/ */
static uint64_t manifest_size;

#define RAM_FILES               256
#define RAM_MAX_BYTES           65536u
struct frpc_ram_file {
	bool used;
	char path[160];
	uint8_t *data;
	uint64_t size, cap;
};
static struct frpc_ram_file ram_files[RAM_FILES];
static uint32_t ram_opens, ram_writes;

static struct {
	bool used, dir;
	uint32_t ram_idx;               /* 0: read-only image file; 1..RAM_FILES: ram_files[ram_idx - 1] */
	uint32_t ram_at;                /* a directory's cursor into ram_files[] after manifest */
	const uint8_t *data;            /* a file's bytes, whole */
	uint64_t size, at;              /* its size and our place in it; a directory's: the place in the manifest */
	char path[160];                 /* a directory's, with its slash */
} files[FILES];

static int
ram_find(const char *path)
{
	for (int i = 0; i < RAM_FILES; i++) {
		if (ram_files[i].used && strcmp(ram_files[i].path, path) == 0) {
			return i;
		}
	}
	return -1;
}

static int
ram_create(const char *path, bool truncate)
{
	int i = ram_find(path);

	if (i >= 0) {
		if (truncate) {
			ram_files[i].size = 0;
		}
		return i;
	}
	for (i = 0; i < RAM_FILES; i++) {
		if (!ram_files[i].used) {
			ram_files[i].used = true;
			strlcpy(ram_files[i].path, path, sizeof(ram_files[i].path));
			ram_files[i].data = NULL;
			ram_files[i].size = 0;
			ram_files[i].cap = 0;
			return i;
		}
	}
	return -1;
}

static bool
ram_is_dir(const char *dir)
{
	size_t n = strlen(dir);

	if (strncmp(dir, "mnt/vendor/persist/sensors/", MIN(n, 27u)) == 0 && n <= 44u) {
		return true;
	}
	for (int i = 0; i < RAM_FILES; i++) {
		if (ram_files[i].used && strncmp(ram_files[i].path, dir, n) == 0) {
			return true;
		}
	}
	return false;
}

static void
ram_free_all(void)
{
	for (int i = 0; i < RAM_FILES; i++) {
		if (ram_files[i].data != NULL) {
			kfree_data(ram_files[i].data, ram_files[i].cap);
		}
		bzero(&ram_files[i], sizeof(ram_files[i]));
	}
}

/* The DSP's path as ours: relative to /fw/sensors/, Android's names for the same places taken to one. */
static bool
our_path(const char *theirs, char *ours, size_t room)
{
	const char *p = theirs;

	while (*p == '/') {
		p++;
	}
	if (strncmp(p, "persist/", 8) == 0) {
		snprintf(ours, room, "mnt/vendor/%s", p);
	} else if (strncmp(p, "system/vendor/", 14) == 0) {
		snprintf(ours, room, "%s", p + 7);
	} else if (strncmp(p, "odm/", 4) == 0) {
		snprintf(ours, room, "vendor/%s", p + 4);
	} else {
		snprintf(ours, room, "%s", p);
	}
	return strnstr(ours, "..", room) == NULL;
}

static int
file_slot(void)
{
	for (int i = 0; i < FILES; i++) {
		if (!files[i].used) {
			return i;
		}
	}
	return -1;
}

static const uint8_t *
file_bytes(const char *path, uint64_t *size)
{
	char name[200];

	snprintf(name, sizeof(name), "sensors/%s", path);
	return frpc_fw_file(name, size);
}

/* Whether a directory of that name (with its slash) has anything in the manifest. */
static bool
is_dir(const char *dir)
{
	size_t n = strlen(dir);

	for (const char *line = manifest; line != NULL && line < manifest + manifest_size;) {
		if (strncmp(line, dir, n) == 0) {
			return true;
		}
		line = memchr(line, '\n', (size_t)(manifest + manifest_size - line));
		line = line != NULL ? line + 1 : NULL;
	}
	return false;
}

static void
file_close(uint32_t fd)
{
	if (fd >= FILES || !files[fd].used) {
		return;
	}
	if (files[fd].data != NULL && files[fd].ram_idx == 0) {
		frpc_fw_free(files[fd].data, files[fd].size);
	}
	bzero(&files[fd], sizeof(files[fd]));
}

/* ---- the DSP's calls into us -------------------------------------------------------------------------------- */

struct buffers {
	uint32_t n;
	struct {
		const uint8_t *data;
		uint32_t length;
	} b[MAX_ARGS];
};

static uint32_t opens, reads, refusals, missing;

static uint32_t
word(const struct buffers *in, uint32_t at)
{
	uint32_t w = 0;

	if (in->n > 0 && at + 4 <= in->b[0].length) {
		memcpy(&w, in->b[0].data + at, 4);
	}
	return w;
}

/* A string argument (input buffer N), as a C string in TO; false if it is not one. */
static bool
string_arg(const struct buffers *in, uint32_t n, char *to, size_t room)
{
	if (n >= in->n || in->b[n].length == 0 || in->b[n].length > room || in->b[n].data[in->b[n].length - 1] != 0) {
		return false;
	}
	memcpy(to, in->b[n].data, in->b[n].length);
	return true;
}

/* remotectl: open (method 0) a local interface by name, close (1). */
static uint32_t
remotectl(uint32_t method, const struct buffers *in, uint8_t **out, const uint32_t *out_length)
{
	char name[64];
	uint32_t handle = 0;
	int32_t error = 0;

	if (method == 1) {
		if (out_length[0] >= 4) {
			bzero(out[0], 4);
		}
		return 0;
	}
	if (method != 0 || !string_arg(in, 1, name, sizeof(name)) || out_length[0] < 8) {
		return AEE_EBADPARM;
	}
	if (strcmp(name, "apps_std") == 0) {
		handle = 1;
	} else if (strcmp(name, "apps_mem") == 0) {
		handle = 2;
	} else {
		error = -5;
	}
	memcpy(out[0], &handle, 4);
	memcpy(out[0] + 4, &error, 4);
	tell("fastrpc: the DSP opens our \"%s\": %s\n", name, error == 0 ? "given" : "WE HAVE NO SUCH INTERFACE");
	return error == 0 ? 0 : (uint32_t)error;
}

static uint32_t
apps_std(uint32_t method, const struct buffers *in, uint8_t **out, const uint32_t *out_length)
{
	char theirs[200], ours[200], mode[8];
	uint32_t fd;
	int slot;

	switch (method) {
	case 2:         /* fflush */
		return 0;
	case 3:         /* fclose */
		file_close(word(in, 0));
		return 0;
	case 4: {       /* fread: {fd, size} -> {read, eof}, the bytes */
		uint32_t size = word(in, 4), n;

		fd = word(in, 0);
		if (fd >= FILES || !files[fd].used || files[fd].dir || out_length[0] < 8 || out_length[1] < size) {
			return AEE_EBADPARM;
		}
		const uint8_t *src = files[fd].ram_idx != 0 ? ram_files[files[fd].ram_idx - 1].data : files[fd].data;
		uint64_t fsz = files[fd].ram_idx != 0 ? ram_files[files[fd].ram_idx - 1].size : files[fd].size;
		n = (src == NULL || files[fd].at >= fsz) ? 0 : (uint32_t)MIN((uint64_t)size, fsz - files[fd].at);
		if (n != 0) {
			memcpy(out[1], src + files[fd].at, n);
		}
		files[fd].at += n;
		memcpy(out[0], &n, 4);
		n = n < size;
		memcpy(out[0] + 4, &n, 4);
		reads++;
		return 0;
	}
	case 5: {       /* fwrite: {fd, len} + bytes -> {written, eof} (SM8650 RAM-only persist registry) */
		uint32_t len = in->n > 1 ? in->b[1].length : 0;
		uint32_t written = 0, eof = 0;

		fd = word(in, 0);
		if (ram_writes < 8) {
			tell("fastrpc: fwrite fd=%u in_n=%u b0=%u b1=%u out0=%u\n", fd, in->n,
			    in->n > 0 ? in->b[0].length : 0, len, out_length[0]);
		}
		if (!frpc_is_sm8650() || fd >= FILES || !files[fd].used || files[fd].dir || files[fd].ram_idx == 0) {
			return AEE_EUNSUPPORTED;
		}
		if (out_length[0] < 8) {
			return AEE_EBADPARM;
		}
		struct frpc_ram_file *rf = &ram_files[files[fd].ram_idx - 1];
		if (len != 0) {
			uint64_t end = files[fd].at + len;
			if (end > RAM_MAX_BYTES) {
				eof = 1;
				len = files[fd].at < RAM_MAX_BYTES ? (uint32_t)(RAM_MAX_BYTES - files[fd].at) : 0;
				end = files[fd].at + len;
			}
			if (end > rf->cap) {
				uint64_t ncap = MAX(4096u, rf->cap * 2u);
				while (ncap < end) {
					ncap *= 2u;
				}
				ncap = MIN(ncap, (uint64_t)RAM_MAX_BYTES);
				uint8_t *nb = kalloc_data((size_t)ncap, Z_WAITOK | Z_ZERO);
				if (nb == NULL) {
					return AEE_ENOMEMORY;
				}
				if (rf->data != NULL) {
					if (rf->size != 0) {
						memcpy(nb, rf->data, (size_t)rf->size);
					}
					kfree_data(rf->data, (size_t)rf->cap);
				}
				rf->data = nb;
				rf->cap = ncap;
			}
			if (len != 0) {
				memcpy(rf->data + files[fd].at, in->b[1].data, len);
				files[fd].at += len;
				if (files[fd].at > rf->size) {
					rf->size = files[fd].at;
				}
				written = len;
			}
		}
		ram_writes++;
		memcpy(out[0], &written, 4);
		memcpy(out[0] + 4, &eof, 4);
		return 0;
	}
	case 9: {       /* fseek: {fd, offset, whence} */
		int32_t offset = (int32_t)word(in, 4);
		uint32_t whence = word(in, 8);
		int64_t to;

		fd = word(in, 0);
		if (fd >= FILES || !files[fd].used || files[fd].dir) {
			return AEE_EBADPARM;
		}
		uint64_t fsz = files[fd].ram_idx != 0 ? ram_files[files[fd].ram_idx - 1].size : files[fd].size;
		to = (whence == 0 ? 0 : whence == 1 ? (int64_t)files[fd].at : (int64_t)fsz) + offset;
		if (to < 0 || whence > 2) {
			return AEE_EBADPARM;
		}
		files[fd].at = (uint64_t)to;
		return 0;
	}
	case 19: {      /* fopen_with_env: the variable, the delimiter, the name, the mode -> fd */
		char variable[32];

		if (!string_arg(in, 1, variable, sizeof(variable)) || !string_arg(in, 3, theirs, sizeof(theirs)) ||
		    !string_arg(in, 4, mode, sizeof(mode)) || out_length[0] < 4) {
			return AEE_EBADPARM;
		}
		opens++;
		if (mode[0] == 'w' || mode[0] == 'a' || strchr(mode, '+') != NULL) {
			if (frpc_is_sm8650() && our_path(theirs, ours, sizeof(ours)) &&
			    strncmp(ours, "mnt/vendor/persist/sensors/", 27) == 0 && (slot = file_slot()) >= 0) {
				int ri = ram_create(ours, mode[0] == 'w');
				if (ri < 0) {
					return AEE_ENOMEMORY;
				}
				bzero(&files[slot], sizeof(files[slot]));
				files[slot].used = true;
				files[slot].ram_idx = (uint32_t)(ri + 1);
				files[slot].at = mode[0] == 'a' ? ram_files[ri].size : 0;
				if (strnstr(ours, "fstempfile", sizeof(ours)) == NULL && ram_opens++ < 16) {
					tell("fastrpc: RAM open \"%s\" (\"%s\") -> fd %d (slot %d)\n", theirs, mode, slot, ri);
				}
				fd = (uint32_t)slot;
				memcpy(out[0], &fd, 4);
				return 0;
			}
			refusals++;
			tell("fastrpc: the DSP opens \"%s\" to write (\"%s\"): refused, files are read only here\n", theirs, mode);
			return AEE_EUNSUPPORTED;
		}
		if (theirs[0] != '/') {
			/* (a name on a search path: the DSP's libraries, ADSP_LIBRARY_PATH, or the audio's, ADSP_AVS_CFG_PATH) */
			char joined[200];

			snprintf(joined, sizeof(joined), "%s%s", strcmp(variable, "ADSP_AVS_CFG_PATH") == 0 ? "/vendor/etc/acdbdata/" :
			    "/usr/lib/qcom/adsp/", theirs);
			strlcpy(theirs, joined, sizeof(theirs));
		}
		if (!our_path(theirs, ours, sizeof(ours)) || (slot = file_slot()) < 0) {
			return AEE_EFAILED;
		}
		{
			int ri = frpc_is_sm8650() ? ram_find(ours) : -1;
			if (ri >= 0) {
				bzero(&files[slot], sizeof(files[slot]));
				files[slot].used = true;
				files[slot].ram_idx = (uint32_t)(ri + 1);
				files[slot].at = 0;
				fd = (uint32_t)slot;
				memcpy(out[0], &fd, 4);
				return 0;
			}
		}
		files[slot].data = file_bytes(ours, &files[slot].size);
		if (files[slot].data == NULL) {
			if (missing++ < 24) {
				tell("fastrpc: the DSP opens \"%s\": not here\n", theirs);
			}
			return AEE_EFAILED;
		}
		files[slot].used = true;
		files[slot].at = 0;
		fd = (uint32_t)slot;
		memcpy(out[0], &fd, 4);
		return 0;
	}
	case 26: {      /* opendir: the name -> a directory (u64) */
		uint64_t dir;

		if (!string_arg(in, 1, theirs, sizeof(theirs)) || out_length[0] < 8 || !our_path(theirs, ours, sizeof(ours) - 1)) {
			return AEE_EBADPARM;
		}
		if (ours[0] != 0 && ours[strlen(ours) - 1] != '/') {
			strlcat(ours, "/", sizeof(ours));
		}
		if ((!is_dir(ours) && !(frpc_is_sm8650() && ram_is_dir(ours))) || (slot = file_slot()) < 0) {
			if (missing++ < 24) {
				tell("fastrpc: the DSP opens the directory \"%s\": not here\n", theirs);
			}
			return AEE_EFAILED;
		}
		files[slot].used = true;
		files[slot].dir = true;
		files[slot].at = 0;
		strlcpy(files[slot].path, ours, sizeof(files[slot].path));
		dir = (uint64_t)slot;
		memcpy(out[0], &dir, 8);
		tell("fastrpc: the DSP lists \"%s\"\n", theirs);
		return 0;
	}
	case 27: {      /* closedir */
		uint64_t dir = 0;

		if (in->n > 0 && in->b[0].length >= 8) {
			memcpy(&dir, in->b[0].data, 8);
		}
		file_close((uint32_t)dir);
		return 0;
	}
	case 28: {      /* readdir: a directory -> {inode, name[256], eof} */
		uint64_t dir = 0;
		size_t n;
		uint32_t eof = 0;

		if (in->n > 0 && in->b[0].length >= 8) {
			memcpy(&dir, in->b[0].data, 8);
		}
		if (dir >= FILES || !files[dir].used || !files[dir].dir || out_length[0] < 264) {
			return AEE_EBADPARM;
		}
		bzero(out[0], 264);
		n = strlen(files[dir].path);
		/* the next line of the manifest in that directory, itself (a file) or the first part of its path (a directory
		 * under it): each name once (the manifest's lines are sorted, so a directory's files are together) */
		for (;;) {
			const char *line = manifest + files[dir].at, *end, *slash;
			char name[256];
			size_t k;

			if (files[dir].at >= manifest_size) {
				bool got = false;
				while (frpc_is_sm8650() && files[dir].ram_at < RAM_FILES) {
					struct frpc_ram_file *rf = &ram_files[files[dir].ram_at++];
					if (!rf->used || strlen(rf->path) <= n || strncmp(rf->path, files[dir].path, n) != 0) {
						continue;
					}
					const char *sl = strchr(rf->path + n, '/');
					size_t rk = sl != NULL ? (size_t)(sl - (rf->path + n)) : strlen(rf->path + n);
					if (rk == 0 || rk >= sizeof(name)) {
						continue;
					}
					memcpy(name, rf->path + n, rk);
					name[rk] = 0;
					memcpy(out[0] + 4, name, rk + 1);
					got = true;
					break;
				}
				if (!got) {
					eof = 1;
				}
				break;
			}
			end = memchr(line, '\n', (size_t)(manifest_size - files[dir].at));
			end = end != NULL ? end : manifest + manifest_size;
			files[dir].at = (uint64_t)(end - manifest) + 1;
			if ((size_t)(end - line) <= n || strncmp(line, files[dir].path, n) != 0) {
				continue;
			}
			slash = memchr(line + n, '/', (size_t)(end - line - (ptrdiff_t)n));
			k = (size_t)((slash != NULL ? slash : end) - (line + n));
			if (k == 0 || k >= sizeof(name)) {
				continue;
			}
			memcpy(name, line + n, k);
			name[k] = 0;
			if (slash != NULL) {
				/* (a directory under it: said once, at its first file; its other files are skipped) */
				const char *next = end + 1;

				while (next < manifest + manifest_size && strncmp(next, line, (size_t)(slash - line) + 1) == 0) {
					const char *e = memchr(next, '\n', (size_t)(manifest + manifest_size - next));

					next = e != NULL ? e + 1 : manifest + manifest_size;
				}
				files[dir].at = (uint64_t)(next - manifest);
			}
			memcpy(out[0] + 4, name, k + 1);
			break;
		}
		memcpy(out[0] + 260, &eof, 4);
		return 0;
	}
	case 31: {      /* stat (an extended method: its number first): the name -> {..., mode at 24, size at 40, ...} */
		uint64_t size = 0;
		const uint8_t *data;
		uint32_t mode_bits;

		if (!string_arg(in, 1, theirs, sizeof(theirs)) || out_length[0] < 96) {
			return AEE_EBADPARM;
		}
		if (theirs[0] != '/') {
			char joined[200];

			snprintf(joined, sizeof(joined), "/usr/lib/qcom/adsp/%s", theirs);
			strlcpy(theirs, joined, sizeof(theirs));
		}
		if (!our_path(theirs, ours, sizeof(ours))) {
			return AEE_EFAILED;
		}
		bzero(out[0], 96);
		int ri = frpc_is_sm8650() ? ram_find(ours) : -1;
		if (ri >= 0) {
			size = ram_files[ri].size;
			mode_bits = 0100644;
		} else if ((data = file_bytes(ours, &size)) != NULL) {
			frpc_fw_free(data, size);
			mode_bits = 0100444;
		} else {
			strlcat(ours, "/", sizeof(ours));
			if (!is_dir(ours) && !(frpc_is_sm8650() && ram_is_dir(ours))) {
				if (missing++ < 24) {
					tell("fastrpc: the DSP asks after \"%s\": not here\n", theirs);
				}
				return AEE_EFAILED;
			}
			mode_bits = 040555;
		}
		memcpy(out[0] + 24, &mode_bits, 4);
		mode_bits = 1;
		memcpy(out[0] + 28, &mode_bits, 4);
		memcpy(out[0] + 40, &size, 8);
		return 0;
	}
	default:
		if (refusals++ < 16) {
			tell("fastrpc: the DSP asks apps_std for method %u (in_n=%u b0=%u b1=%u out0=%u): not served\n", method, in->n,
			    in->n > 0 ? in->b[0].length : 0, in->n > 1 ? in->b[1].length : 0, out_length[0]);
		}
		return AEE_EUNSUPPORTED;
	}
}

/* apps_mem: request_map64 (2): {heap, local flags, remote flags, -, vin, length} -> {vapps, vadsp} */
static uint32_t
apps_mem(uint32_t method, const struct buffers *in, uint8_t **out, const uint32_t *out_length)
{
	struct {
		int32_t process;
		uint32_t flags;
		uint64_t vaddr;
		int32_t num;
		int32_t pad;
	} request;
	struct {
		uint64_t address, size;
	} pages;
	uint64_t answer = 0, length = 0, zero = 0;
	uint32_t rflags = word(in, 8);
	struct frpc_arg args[3];
	int32_t value = -1;
	int error;

	if (method != 2 || out_length[0] < 16) {
		if (refusals++ < 16) {
			tell("fastrpc: the DSP asks apps_mem for method %u: not served\n", method);
		}
		return AEE_EUNSUPPORTED;
	}
	if (in->n > 0 && in->b[0].length >= 32) {
		memcpy(&length, in->b[0].data + 24, 8);
	}
	length = (length + 4095) & ~4095ull;
	if (!(rflags & 0x1000) || length == 0 || pool_used + length > POOL_PAGES * 4096ull) {
		tell("fastrpc: the DSP asks for %llu bytes (flags %#x): %s\n", length, rflags, !(rflags & 0x1000) ? "not a request for pages, "
		    "not served" : "more than there is");
		return AEE_ENOMEMORY;
	}
	bzero(&request, sizeof(request));
	request.process = OUR_PROCESS;
	request.flags = 0x1000;
	request.num = sizeof(pages);
	pages.address = dsp_address(pool + pool_used);
	pages.size = length;
	args[0] = (struct frpc_arg){ &request, sizeof(request) };
	args[1] = (struct frpc_arg){ &pages, sizeof(pages) };
	args[2] = (struct frpc_arg){ &answer, sizeof(answer) };
	error = frpc_call(HANDLE_PROCESS, SCALARS(4, 2, 1), args, true, &value);
	if (error != 0 || value != 0) {
		tell("fastrpc: %llu bytes for the DSP: the mapping failed (%d, the DSP's %d)\n", length, error, value);
		return AEE_EFAILED;
	}
	pool_used += (uint32_t)length;
	memcpy(out[0], &zero, 8);
	answer &= 0xffffffffull;
	memcpy(out[0] + 8, &answer, 8);
	tell("fastrpc: %llu KB of ours given to the DSP, at its %#llx\n", length / 1024, answer);
	return 0;
}

/* The DSP's call: its input buffers as next2 packed them {length, to 8, the bytes} each. */
static bool
unpack(const uint8_t *data, uint32_t length, uint32_t count, struct buffers *in)
{
	uint32_t at = 0;

	in->n = 0;
	for (uint32_t i = 0; i < count; i++) {
		uint32_t n;

		if (i >= MAX_ARGS || at + 4 > length) {
			return false;
		}
		memcpy(&n, data + at, 4);
		at += 4;
		if (n != 0) {
			at = (at + 7) & ~7u;
		}
		if (at + n > length) {
			return false;
		}
		in->b[i].data = data + at;
		in->b[i].length = n;
		at += n;
		in->n++;
	}
	return true;
}

/* Our answer's output buffers, packed the same way into TO (ROOM bytes); its length. */
static uint32_t
pack(uint8_t *to, uint32_t room, uint8_t **out, const uint32_t *out_length, uint32_t count)
{
	uint32_t at = 0;

	for (uint32_t i = 0; i < count; i++) {
		if (at + 4 + 8 + out_length[i] > room) {
			return 0;
		}
		memcpy(to + at, &out_length[i], 4);
		at += 4;
		if (out_length[i] != 0) {
			uint32_t aligned = (at + 7) & ~7u;

			bzero(to + at, aligned - at);
			at = aligned;
			memcpy(to + at, out[i], out_length[i]);
			at += out_length[i];
		}
	}
	return at;
}

/*
 * The sizes of the output buffers a method of ours fills, from its input (QAIC's layout: the first is our "primary"
 * words, the others the sequences whose lengths the primary input gives).
 */
static bool
out_sizes(uint32_t handle, uint32_t method, const struct buffers *in, uint32_t count, uint32_t *sizes)
{
	bzero(sizes, sizeof(uint32_t) * MAX_ARGS);
	if (count > MAX_ARGS) {
		return false;
	}
	if (handle == 0 && method == 0 && count == 2) {         /* remotectl open: {handle, error}, the error text */
		sizes[0] = 8;
		sizes[1] = word(in, 4);
	} else if (handle == 0 && method == 1 && count == 2) {  /* close: {error}, the error text */
		sizes[0] = 4;
		sizes[1] = word(in, 4);
	} else if (handle == 1 && method == 4 && count == 2) {  /* fread: {read, eof}, the bytes */
		sizes[0] = 8;
		sizes[1] = word(in, 4);
	} else if (handle == 1 && method == 5 && count == 1) {  /* fwrite: {written, eof} */
		sizes[0] = 8;
	} else if (handle == 1 && (method == 19) && count == 1) {
		sizes[0] = 4;
	} else if (handle == 1 && method == 26 && count == 1) {
		sizes[0] = 8;
	} else if (handle == 1 && method == 28 && count == 1) {
		sizes[0] = 264;
	} else if (handle == 1 && method == 31 && count == 1) {
		sizes[0] = 96;
	} else if (handle == 2 && method == 2 && count == 1) {
		sizes[0] = 16;
	} else {
		return count == 0;
	}
	return sizes[1] <= 64 * 1024;
}

#define NEXT_IN                 4096            /* the most of the DSP's input buffers one call of its brings */
#define NEXT_OUT                (68 * 1024)     /* the most our answer's output buffers take, packed */

static void
frpc_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint8_t *in_packed = NULL, *out_packed = NULL, *out[MAX_ARGS] = { NULL };
	uint32_t out_length[MAX_ARGS] = { 0 }, packed_length = 0, prev_context = 0, prev_result = 0xffffffffu, calls = 0;
	uint32_t listener = 0, handle_out = 0;
	char error_text[256];
	struct frpc_arg args[MAX_ARGS];
	int32_t value = 0;
	int error;
	unsigned waited;

	for (waited = 0; waited < 15000 && frpc.wanted && !frpc_open(); waited += 10) {
		sleep_ms(10);
	}
	if (!frpc_open()) {
		tell("fastrpc: the DSP's channel \"fastrpcglink-apps-dsp\" is not open: the sensors' domain is not served\n");
		goto out;
	}
	manifest = (char *)(uintptr_t)frpc_fw_file("sensors/manifest", &manifest_size);
	if (manifest == NULL) {
		tell("fastrpc: no /fw/sensors/manifest in the image: the sensors' domain has no files to read\n");
	}
	lck_mtx_lock(&hakios_smmu_lock);
	if (kmem_alloc(kernel_map, &pool, POOL_PAGES * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		pool = 0;
	}
	error = pool != 0 && space_find() && space_on() ? 0 : ENOMEM;
	lck_mtx_unlock(&hakios_smmu_lock);
	if (error != 0) {
		tell("fastrpc: no memory the DSP can see: the sensors' domain is not served\n");
		goto out;
	}
	in_packed = kalloc_data(NEXT_IN, Z_WAITOK | Z_ZERO);
	out_packed = kalloc_data(NEXT_OUT, Z_WAITOK | Z_ZERO);
	for (unsigned i = 0; i < MAX_ARGS; i++) {
		out[i] = kalloc_data(64 * 1024 + 264, Z_WAITOK | Z_ZERO);
	}
	if (in_packed == NULL || out_packed == NULL || out[MAX_ARGS - 1] == NULL) {
		goto out;
	}

	/* attach to the sensors' domain: {our process} */
	{
		int32_t process = OUR_PROCESS;

		args[0] = (struct frpc_arg){ &process, sizeof(process) };
		error = frpc_call(HANDLE_PROCESS, SCALARS(0, 1, 0), args, true, &value);
		tell("fastrpc: attach to the sensors' domain: %s (the DSP says %d)\n", error ? "NOT ANSWERED" : value ? "REFUSED" : "done",
		    value);
		space_faults("after the attach");
		if (error != 0 || value != 0) {
			goto out;
		}
	}
	/* remotectl open "adsp_default_listener": {name's length, error's room}, the name -> {handle, dl error}, the error */
	{
		static const char name[] = "adsp_default_listener";
		uint32_t prim_in[2] = { sizeof(name), sizeof(error_text) }, prim_out[2] = { 0, 0 };

		bzero(error_text, sizeof(error_text));
		args[0] = (struct frpc_arg){ prim_in, sizeof(prim_in) };
		args[1] = (struct frpc_arg){ (void *)(uintptr_t)name, sizeof(name) };
		args[2] = (struct frpc_arg){ prim_out, sizeof(prim_out) };
		args[3] = (struct frpc_arg){ error_text, sizeof(error_text) };
		error = frpc_call(HANDLE_REMOTECTL, SCALARS(0, 2, 2), args, false, &value);
		error_text[sizeof(error_text) - 1] = 0;
		tell("fastrpc: open \"%s\": %s (the DSP says %d, handle %u, error %u \"%s\")\n", name, error ? "NOT ANSWERED" : "answered",
		    value, prim_out[0], prim_out[1], error_text);
		if (error != 0 || value != 0 || prim_out[1] != 0) {
			goto out;
		}
		listener = prim_out[0];
	}
	error = frpc_call(listener, SCALARS(0, 0, 0), args, false, &value);
	tell("fastrpc: our listener registered: %s (the DSP says %d)\n", error ? "NOT ANSWERED" : "answered", value);
	if (error != 0 || value != 0) {
		goto out;
	}
	error = frpc_call(HANDLE_LISTENER, SCALARS(3, 0, 0), args, false, &value);
	tell("fastrpc: the listener's init2: %s (the DSP says %d); now serving the sensors' domain\n", error ? "NOT ANSWERED" : "answered",
	    value);
	if (error != 0 || value != 0) {
		goto out;
	}

	while (frpc.wanted) {
		uint32_t prim_in[4] = { prev_context, prev_result, packed_length, NEXT_IN }, prim_out[4] = { 0, 0, 0, 0 };
		uint32_t sc, method, count_out, sizes[MAX_ARGS];
		struct buffers in;

		args[0] = (struct frpc_arg){ prim_in, sizeof(prim_in) };
		args[1] = (struct frpc_arg){ out_packed, packed_length };
		args[2] = (struct frpc_arg){ prim_out, sizeof(prim_out) };
		args[3] = (struct frpc_arg){ in_packed, NEXT_IN };
		error = frpc_call(HANDLE_LISTENER, SCALARS(4, 2, 2), args, false, &value);
		if (error != 0 || value != 0) {
			tell("fastrpc: next2: %s (the DSP says %d): the sensors' domain is no longer served\n", error ? "NOT ANSWERED" : "refused",
			    value);
			break;
		}
		prev_context = prim_out[0];
		handle_out = prim_out[1];
		sc = prim_out[2];
		method = SCALARS_METHOD(sc);
		count_out = SCALARS_OUT(sc);
		packed_length = 0;
		calls++;
		if (!unpack(in_packed, MIN(prim_out[3], NEXT_IN), SCALARS_IN(sc), &in) || SCALARS_HANDLES(sc) != 0) {
			prev_result = AEE_EBADPARM;
			continue;
		}
		if (method == 31 && in.n > 0 && in.b[0].length >= 4) {
			memcpy(&method, in.b[0].data, 4);
			in.b[0].data += 4;              /* (the method's own words after its number) */
			in.b[0].length -= 4;
		}
		if (!out_sizes(handle_out, method, &in, count_out, sizes)) {
			if (refusals++ < 16) {
				tell("fastrpc: the DSP calls our handle %u method %u (scalars %#x): not served\n", handle_out, method, sc);
			}
			prev_result = AEE_EUNSUPPORTED;
			continue;
		}
		for (uint32_t i = 0; i < count_out; i++) {
			out_length[i] = sizes[i];
			bzero(out[i], sizes[i]);
		}
		prev_result = handle_out == 0 ? remotectl(method, &in, out, out_length) :
		    handle_out == 1 ? apps_std(method, &in, out, out_length) :
		    handle_out == 2 ? apps_mem(method, &in, out, out_length) : AEE_EUNSUPPORTED;
		packed_length = pack(out_packed, NEXT_OUT, out, out_length, count_out);
		if (calls == 1 || calls % 200 == 0) {
			tell("fastrpc: %u calls of the DSP's served: %u files opened, %u reads, %u not here, %u refused\n", calls, opens, reads,
			    missing, refusals);
		}
	}
out:
	tell("fastrpc: the sensors' domain served for %u calls: %u files opened, %u reads, %u not here, %u refused\n", calls, opens, reads,
	    missing, refusals);
	for (unsigned i = 0; i < FILES; i++) {
		file_close(i);
	}
	ram_free_all();
	for (unsigned i = 0; i < MAX_ARGS; i++) {
		if (out[i] != NULL) {
			kfree_data(out[i], 64 * 1024 + 264);
		}
	}
	if (in_packed != NULL) {
		kfree_data(in_packed, NEXT_IN);
	}
	if (out_packed != NULL) {
		kfree_data(out_packed, NEXT_OUT);
	}
	frpc.runs = false;
	thread_terminate(current_thread());
}

void
hakios_fastrpc_dsp_up(void)
{
	uint32_t on = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("sensors", &on, sizeof(on)) || on == 0 || frpc.runs) {
		return;
	}
	frpc.wanted = true;
	frpc.runs = true;
	if (kernel_thread_start(frpc_thread, NULL, &thread) != KERN_SUCCESS) {
		frpc.runs = false;
		return;
	}
	thread_deallocate(thread);
}

void
hakios_fastrpc_dsp_down(void)
{
	frpc.wanted = false;
	for (unsigned ms = 0; ms < 2000 && frpc.runs; ms += 10) {
		sleep_ms(10);
	}
	lck_mtx_lock(&hakios_smmu_lock);
	space_off();
	lck_mtx_unlock(&hakios_smmu_lock);
}
