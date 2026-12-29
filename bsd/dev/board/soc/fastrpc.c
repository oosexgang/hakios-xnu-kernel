/*
 * FastRPC with the audio DSP's sensors domain: what Android's sscrpcd ("sscrpcd sensorspd") does, so that the sensor
 * hub (bsd/dev/board/sensors/ssc.c) has its registry and finds its sensors.
 * Boot-arg sensors=1 (with adsp=1): the domain served, and with it the hub's registry and its chips' configuration.
 *
 * The hub runs in a protection domain of its own on the audio DSP ("sensorspd", static: the DSP starts it). What it
 * knows of the phone's sensors -- which chip on which bus, its axes, its calibration -- it reads at start from files
 * of Android's: its registry (/mnt/vendor/persist/sensors/registry/registry/), the chips' configuration (the .json files
 * of /vendor/etc/sensors/config, sns_reg_config) and the board's (/sys/devices/soc0/). It reads them through the application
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
 * The first two are bsd/dev/board/soc/fastrpc_local.c's, with the files.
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
#include <stddef.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/board/audio.h>
#include <sys/board/motion.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "kernel.h"
#include "log.h"
#include "time.h"
#include "cache.h"
#include "board.h"
#include "smmu_space.h"
#include "fastrpc_local.h"

static LCK_GRP_DECLARE(frpc_lock_group, "darwin-fastrpc");

DARWIN_DEFINE_LOG(tell, DARWIN_LOG_BOTH)

/* ---- the DSP's view of our memory: a stream of the SMMU (bsd/dev/board/soc/smmu_space.h) ----------------------------------- */

#define FRPC_STREAM             (darwin_board()->smmu.sensors_stream[0])        /* the SoC file's smmu { } */
#define FRPC_STREAM_MASK        (darwin_board()->smmu.sensors_stream[1])
#define FRPC_STREAM_BITS        ((uint64_t)(FRPC_STREAM & 0xf) << 32)   /* the stream's low bits, where the DSP takes them from */
#define FRPC_ADDRESSES          0x40000000ull   /* where our memory is in the stream's space */
#define POOL_PAGES              1024            /* 4 MB: the calls' arguments, and what the DSP asks for */
#define CALL_BYTES              (512 * 1024)    /* the first of it: one call's arguments at a time */

static struct darwin_smmu_space space = { .who = "fastrpc", .say = tell, .streams = 1 };
static vm_offset_t pool;                /* POOL_PAGES of ours */
static uint32_t pool_used = CALL_BYTES; /* what apps_mem has given the DSP, behind the calls' part */

/* The pool, made once and kept, behind FRPC_ADDRESSES. With darwin_smmu_lock held. */
static bool
pool_shown(void)
{
	if (FRPC_STREAM == 0) {
		tell("fastrpc: the SoC file does not say which stream of the SMMU the audio DSP comes in on (smmu { } sensors-stream)\n");
		return false;
	}
	space.stream[0].id = FRPC_STREAM;
	space.stream[0].mask = FRPC_STREAM_MASK;
	if (pool == 0 && kmem_alloc(kernel_map, &pool, POOL_PAGES * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		pool = 0;
		return false;
	}
	return darwin_smmu_map_kernel(&space, FRPC_ADDRESSES, pool, POOL_PAGES * 4096, SMMU_MEMORY) && darwin_smmu_find(&space) &&
	       darwin_smmu_on(&space);
}

/* Where an address of the pool is for the DSP. */
static uint64_t
dsp_address(vm_offset_t at)
{
	return FRPC_STREAM_BITS | (FRPC_ADDRESSES + (at - pool));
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
darwin_fastrpc_input(const uint8_t *data, uint32_t length)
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

	if (n > FRPC_MAX_ARGS) {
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
	darwin_cache_flush(pool, pool + at);
	frpc.sequence = frpc.sequence >= 255 ? 1 : frpc.sequence + 1;
	frpc.context = (uint64_t)frpc.sequence << 4 | SENSORS_PD;
	frpc.answered = false;
	message = (struct frpc_message){
		.process = kernel ? 0 : OUR_PROCESS, .thread = OUR_PROCESS + 1, .context = frpc.context, .handle = handle,
		.scalars = scalars, .address = dsp_address(pool), .size = (at + 4095) & ~(size_t)4095,
	};
	frpc.calls++;
	error = darwin_adsp_fastrpc_send(&message, sizeof(message));
	if (error != 0) {
		return error;
	}
	while (!frpc.answered) {
		if (!frpc.wanted || !darwin_adsp_fastrpc_open()) {
			return ECANCELED;
		}
		sleep_ms(1);
	}
	darwin_cache_flush(pool, pool + at);
	for (uint32_t i = SCALARS_IN(scalars); i < n; i++) {
		uint64_t *remote = (uint64_t *)(base + 16 * i);

		if (args[i].length != 0 && remote[0] != 0) {
			memcpy(args[i].data, base + (remote[0] - dsp_address(pool)), args[i].length);
		}
	}
	*value = frpc.answer;
	return 0;
}

/*
 * ---- the DSP's calls into us (bsd/dev/board/soc/fastrpc_local.h): memory for it, here, since it is a call to the DSP of its own ---------
 */

static uint32_t refused;                /* what it asked of us and was not given (the files' own: darwin_frpc_counts()) */

/* apps_mem: request_map64 (2): {heap, local flags, remote flags, -, vin, length} -> {vapps, vadsp} */
static uint32_t
apps_mem(uint32_t method, const struct frpc_buffers *in, uint8_t *const *out, const uint32_t *out_length)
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
	uint32_t rflags = darwin_frpc_word(in, 8);
	struct frpc_arg args[3];
	int32_t value = -1;
	int error;

	if (method != 2 || out_length[0] < 16) {
		if (refused++ < 16) {
			tell("fastrpc: the DSP asks apps_mem for method %u: not served\n", method);
		}
		return AEE_EUNSUPPORTED;
	}
	if (in->n > 0 && in->b[0].length >= 32) {
		memcpy(&length, in->b[0].data + 24, 8);
	}
	/* (compared before it is rounded up: the DSP's number may be one that wraps) */
	if (!(rflags & 0x1000) || length == 0 || length > POOL_PAGES * 4096ull - pool_used) {
		tell("fastrpc: the DSP asks for %llu bytes (flags %#x): %s\n", length, rflags, !(rflags & 0x1000) ? "not a request for pages, "
		    "not served" : "more than there is");
		return AEE_ENOMEMORY;
	}
	length = (length + 4095) & ~4095ull;    /* (what is left of the pool is whole pages) */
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

#define NEXT_IN                 4096            /* the most of the DSP's input buffers one call of its brings */
#define NEXT_OUT                (68 * 1024)     /* the most our answer's output buffers take, packed */

static void
say_counts(const char *when, uint32_t calls)
{
	const struct frpc_counts files = darwin_frpc_counts();

	tell("fastrpc: the sensors' domain, %s: %u calls of the DSP's served: %u files opened, %u reads, %u not here, %u refused\n", when, calls,
	    files.opens, files.reads, files.missing, files.refused + refused);
}

static void
frpc_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint8_t *in_packed = NULL, *out_packed = NULL, *out[FRPC_MAX_ARGS] = { NULL };
	uint32_t out_length[FRPC_MAX_ARGS] = { 0 }, packed_length = 0, prev_context = 0, prev_result = 0xffffffffu, calls = 0;
	uint32_t listener = 0, handle_out = 0;
	char error_text[256];
	struct frpc_arg args[FRPC_MAX_ARGS];
	int32_t value = 0;
	int error;
	unsigned waited;

	for (waited = 0; waited < 15000 && frpc.wanted && !darwin_adsp_fastrpc_open(); waited += 10) {
		sleep_ms(10);
	}
	if (!darwin_adsp_fastrpc_open()) {
		tell("fastrpc: the DSP's channel \"fastrpcglink-apps-dsp\" is not open: the sensors' domain is not served\n");
		goto out;
	}
	if (!darwin_frpc_files_open(darwin_board()->adsp.firmware)) {
		tell("fastrpc: no /fw/sensors/manifest in the image: the sensors' domain has no files to read\n");
	}
	lck_mtx_lock(&darwin_smmu_lock);
	error = pool_shown() ? 0 : ENOMEM;
	lck_mtx_unlock(&darwin_smmu_lock);
	if (error != 0) {
		tell("fastrpc: no memory the DSP can see: the sensors' domain is not served\n");
		goto out;
	}
	in_packed = kalloc_data(NEXT_IN, Z_WAITOK | Z_ZERO);
	out_packed = kalloc_data(NEXT_OUT, Z_WAITOK | Z_ZERO);
	if (in_packed == NULL || out_packed == NULL) {
		goto out;
	}
	for (unsigned i = 0; i < FRPC_MAX_ARGS; i++) {
		out[i] = kalloc_data(64 * 1024 + 264, Z_WAITOK | Z_ZERO);
		if (out[i] == NULL) {
			goto out;
		}
	}

	/* attach to the sensors' domain: {our process} */
	{
		int32_t process = OUR_PROCESS;

		args[0] = (struct frpc_arg){ &process, sizeof(process) };
		error = frpc_call(HANDLE_PROCESS, SCALARS(0, 1, 0), args, true, &value);
		tell("fastrpc: attach to the sensors' domain: %s (the DSP says %d)\n", error ? "NOT ANSWERED" : value ? "REFUSED" : "done",
		    value);
		(void)darwin_smmu_faults(&space, "after the attach");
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
		uint32_t sc, method, count_out, sizes[FRPC_MAX_ARGS];
		struct frpc_buffers in;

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
		if (!darwin_frpc_unpack(in_packed, MIN(prim_out[3], NEXT_IN), SCALARS_IN(sc), &in) || SCALARS_HANDLES(sc) != 0) {
			prev_result = AEE_EBADPARM;
			continue;
		}
		if (method == 31 && in.n > 0 && in.b[0].length >= 4) {
			memcpy(&method, in.b[0].data, 4);
			in.b[0].data += 4;              /* (the method's own words after its number) */
			in.b[0].length -= 4;
		}
		if (!darwin_frpc_out_sizes(handle_out, method, &in, count_out, sizes)) {
			if (refused++ < 16) {
				tell("fastrpc: the DSP calls our handle %u method %u (scalars %#x): not served\n", handle_out, method, sc);
			}
			prev_result = AEE_EUNSUPPORTED;
			continue;
		}
		for (uint32_t i = 0; i < count_out; i++) {
			out_length[i] = sizes[i];
			bzero(out[i], sizes[i]);
		}
		prev_result = handle_out == FRPC_APPS_MEM ? apps_mem(method, &in, out, out_length) :
		    darwin_frpc_local_call(handle_out, method, &in, out, out_length);
		packed_length = darwin_frpc_pack(out_packed, NEXT_OUT, out, out_length, count_out);
		if (calls == 1 || calls % 200 == 0) {
			say_counts("so far", calls);
		}
	}
out:
	say_counts("over", calls);
	darwin_frpc_files_close();
	for (unsigned i = 0; i < FRPC_MAX_ARGS; i++) {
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
darwin_fastrpc_dsp_up(void)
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
darwin_fastrpc_dsp_down(void)
{
	frpc.wanted = false;
	for (unsigned ms = 0; ms < 2000 && frpc.runs; ms += 10) {
		sleep_ms(10);
	}
	lck_mtx_lock(&darwin_smmu_lock);
	darwin_smmu_off(&space);
	lck_mtx_unlock(&darwin_smmu_lock);
}
