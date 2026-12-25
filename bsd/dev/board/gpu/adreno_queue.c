/*
 * The GPU kept on, for the system to draw with: what the service DarwinGPU (iokit/Kernel/BoardGPU.cpp) asks of it, from a submission put
 * into the ring to a core that has stopped answering and is started again.
 */
#include "adreno.h"

/* ---- the GPU kept on, for the system to draw with --------------------------------------------------- */

/*
 * With boot-arg adreno_keep=1 the steps are not undone: the GPU block stays as step 21 leaves it,
 * the 3D core powered and taking commands, and the service DarwinGPU (iokit/Kernel/BoardGPU.cpp)
 * hands it to programs through the interface of Linux's msm driver, which is what Mesa's
 * freedreno speaks. That file keeps the buffers and the clients; what is the GPU's is here:
 * addresses in the 3D core's SMMU context, the ring, and the word by which the core says how
 * far it has got (a "fence": a submission's number, written by the core when it is through
 * with it). The caller holds one lock around all of these.
 *
 * A submission the core never finishes does not cost the rest of the run: the core's own half
 * is reset and started again, and what was outstanding is given up (darwin_gpu_recover()
 * below, which says what is done and which source says so). With boot-arg gpu_recover=0 such a
 * submission is only reported, and the GPU stays stopped, as it was when it stopped.
 */
#define GPU_CHIP_ID             (adreno_profile ? (uint64_t)adreno_profile->chip_id : 0x06030500ull)
#define GPU_FENCE_AT            0x40            /* in the scratch page */
#define GPU_TIMES_AT            0x400           /* ... and when the core began and ended each of its last submissions */
#define GPU_TIMES               64

static uint32_t gpu_fence;              /* the number of the last submission */
static uint32_t gpu_timed;              /* ... of the last whose times have been added up */
static uint64_t gpu_ticks;              /* how long the core has worked on the submissions added up */
static uint32_t gpu_timed_count;
static uint32_t gpu_timed_by[7];        /* ... how many of them under 0.1, 0.25, 0.5, 1, 2, 4 ms, and longer */
static uint32_t gpu_exact = 1;          /* boot-arg gpu_exact=0: the core does not wait to be idle before it notes the time */
static uint32_t gpu_recover = 1;        /* boot-arg gpu_recover=0: a core that has stopped answering is left as it is, to be looked at */
#define GPU_RECOVERIES          64                      /* at most in one run: a program that hangs every submission fills no log with this */
static uint32_t gpu_recoveries;         /* ... and how many times that has been done in this run */
uint32_t gpu_log;                       /* boot-arg gpu_log=1: a line for every submission and the time the core spent on it */
/*
 * A run that ends in order -- its time is up, the host asks for the end, five fingers on the
 * screen, a halt: whoever is about to call loader_return() for one of these calls
 * darwin_adreno_stop() first, from a thread that may wait -- gives the GPU back as the steps'
 * own ending does, and the next kernel finds the GPU block as the phone's start leaves it. A
 * panic cannot: it leaves the GPU block running but quiet (darwin_adreno_quiesce()), and the
 * next kernel's step 4 takes it down (adreno_stale_stop()). Boot-arg adreno_dirty=1 makes every ending
 * a panic's in this respect, to see that work.
 */
void
darwin_gpu_stop(void)
{
	if (adreno_far != NULL) {
		adreno_far->stop();
		return;
	}
	if (adreno_is.kept) {
		uint32_t waited = 0;

		adreno_is.kept = false;                       /* (nothing more is taken) */
		adreno_quiet = false;
		/*
		 * What the core has been given, it finishes first: told to slumber in the middle of a
		 * frame, the GMU may not answer. Half a second at the most; then its bus is halted
		 * for good, and its power switched off from here.
		 */
		while (!darwin_gpu_done(gpu_fence) && waited < 5000) {
			sleep_us(100);
			waited++;
		}
		adreno_is.core_stuck = !darwin_gpu_done(gpu_fence);
		printf("adreno: the run is about to end: the GPU is given back (%s after %u us)\n",
		    adreno_is.core_stuck ? "STILL AT WORK" : "it had finished what it was given", 100 * waited);
		adreno_block_stop();
	}
}

void
darwin_adreno_stop(void)
{
	uint32_t dirty = 0;

	if (adreno_far != NULL || (adreno_is.kept && !(PE_parse_boot_argn("adreno_dirty", &dirty, sizeof(dirty)) && dirty))) {
		DarwinGPUStop();
	}
}

bool
darwin_gpu_ready(void)
{
	return adreno_far != NULL ? adreno_far->ready() : adreno_is.kept;
}

/*
 * The 3D core's clock now, as the SoC's frequency counter measures it, in MHz (28 ms, asleep); 0 when the GPU is
 * not up or its core has no power. For bsd/dev/board/power/thermal.c's lines: the core's speed is the GMU's to set, and a GPU
 * slowed by heat is told apart from a slow frame only so.
 */
uint32_t
darwin_adreno_core_mhz(void)
{
	uint32_t hz;

	if (!adreno_is.kept || !adreno_is.core_on) {
		return 0;
	}
	hz = adreno_measure(GPUCC_DEBUG_GX_GFX3D);
	return hz == MEASURE_FAILED ? 0 : (hz + 500000) / 1000000;
}

/* The answers to msm's GET_PARAM (Linux's adreno_get_param for this GPU; the numbers are msm_drm.h's). */
bool
darwin_gpu_parameter(uint32_t which, uint64_t *value)
{
	if (adreno_far != NULL) {
		/* (0x0e and 0x0f, VA_START and VA_SIZE: the addresses are given out here) */
		return which == 0x0e || which == 0x0f ? adreno_far_range(which == 0x0e, value) : adreno_far->parameter(which, value);
	}
	if (adreno_profile == NULL) { return false; }
	switch (which) {
	case 0x01:                              /* GPU_ID: none, the chip ID says it */
	case 0x06:                              /* GMEM_BASE */
	case 0x08:                              /* PP_PGTABLE */
	case 0x09:                              /* FAULTS */
	case 0x0a:                              /* SUSPENDS */
	case 0x11:                              /* RAYTRACING */
		*value = 0;
		return true;
	case 0x02:                              /* GMEM_SIZE */
		*value = adreno_profile->gmem_bytes;
		return true;
	case 0x03:                              /* CHIP_ID, with the speed bin above it */
		*value = GPU_CHIP_ID | (uint64_t)adreno_speed_bin << 32;
		return true;
	case 0x04:                              /* MAX_FREQ */
		*value = adreno_core_khz * 1000ull;
		return true;
	case 0x05:                              /* TIMESTAMP */
		*value = mach_absolute_time();
		return true;
	case 0x07:                              /* PRIORITIES */
		*value = 1;
		return true;
	case 0x10:                              /* HIGHEST_BANK_BIT */
		*value = adreno_profile->highest_bank_bit;
		return true;
	case 0x12:                              /* UBWC_SWIZZLE */
		*value = 6;
		return true;
	case 0x13:                              /* MACROTILE_MODE */
		*value = 1;
		return true;
	case 0x0e:                              /* VA_START */
	case 0x0f:                              /* VA_SIZE */
		/*
		 * Addresses are ours to give, so without gpu_va these are refused, which is what
		 * Linux's msm does for a client that shares the GPU's own page tables. With the
		 * arg they say what the range the kernel allocates out of is -- see gpu_va above.
		 */
		if (gpu_va == 0) {
			return false;
		}
		*value = which == 0x0e ? GPU_ADDRESSES_START : GPU_ADDRESSES_SIZE;
		return true;
	default:
		return false;
	}
}

/*
 * gpu_fair_ms (iokit/Kernel/BoardGPU.cpp): every program but the window server submits once its last submission is done
 * or that many milliseconds have gone by. 30 by default: Maps panned, A/B in one boot (26.11, fair2/fair3), 60.5 -> 65.2
 * frames a second at 2x samples and 42 -> 50.5 at 4x, the frames over 34 ms 52-61 -> 1-9 a stretch -- Maps handed the
 * GPU frame after frame, 71 a second where the window server showed 54, each of the window server's waiting ~30 ms behind
 * them. Boot-arg gpu_fair_ms=N sets it (0: off); sysctl kern.darwin.gpu_fair_ms changes it in a run.
 */
uint32_t darwin_gpu_fair_ms = 30;
SYSCTL_DECL(_kern_darwin);
SYSCTL_UINT(_kern_darwin, OID_AUTO, gpu_fair_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &darwin_gpu_fair_ms, 0,
    "every program but the window server waits for its last GPU submission, at most this many ms (0: off)");

/*
 * The GPU's programs' buffers given back and kept for the next of the same size (iokit/Kernel/BoardGPU.cpp, struct
 * gpu_kept) are let go once given back longer than this many seconds ago (0: only when their program asks again, as
 * before); sysctl kern.darwin.gpu_kept_seconds. And what every program holds, a line each: sysctl kern.darwin.gpu_memory.
 */
uint32_t darwin_gpu_kept_seconds = 10;
SYSCTL_UINT(_kern_darwin, OID_AUTO, gpu_kept_seconds, CTLFLAG_RW | CTLFLAG_LOCKED, &darwin_gpu_kept_seconds, 0,
    "a GPU buffer kept for its program is let go this many seconds after it was given back (0: never so)");

static int
sysctl_gpu_memory SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const size_t room = 16384;
	char *text = kalloc_data(room, Z_WAITOK | Z_ZERO);
	int n, error;

	if (text == NULL) {
		return ENOMEM;
	}
	n = darwin_gpu_memory_report(text, room);
	error = SYSCTL_OUT(req, text, (size_t)n + 1);
	kfree_data(text, room);
	return error;
}
SYSCTL_PROC(_kern_darwin, OID_AUTO, gpu_memory, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_gpu_memory, "A",
    "what each program of the GPU holds: its own buffers, the surfaces it draws into, what it keeps; and the surfaces");

/* From the steps to the service: nothing submitted yet, the boot-args read, the addresses all free. */
void
adreno_queue_start(void)
{
	bzero((void *)adreno_core_scratch.memory, 4096);
	adreno_to_memory(adreno_core_scratch.memory, 4096);
	PE_parse_boot_argn("gpu_exact", &gpu_exact, sizeof(gpu_exact));
	PE_parse_boot_argn("gpu_log", &gpu_log, sizeof(gpu_log));
	PE_parse_boot_argn("gpu_recover", &gpu_recover, sizeof(gpu_recover));
	adreno_addresses_start();
	adreno_is.kept = true;
}

/* How far the 3D core has got. */
bool
darwin_gpu_done(uint32_t fence)
{
	volatile uint32_t *word = (volatile uint32_t *)(adreno_core_scratch.memory + GPU_FENCE_AT);

	if (adreno_far != NULL) {
		return adreno_far->done(fence);
	}
	adreno_to_memory((vm_offset_t)word, 4);
	return (int32_t)(*word - fence) >= 0;
}

uint32_t
darwin_gpu_last(void)
{
	return adreno_far != NULL ? adreno_far->last() : gpu_fence;
}

/* The core is to write down what time it is: at one end of submission `fence`. */
static void
ring_time(uint32_t fence, uint32_t end)
{
	adreno_ring_command(CP_REG_TO_MEM, 3);
	adreno_ring(CP_ALWAYS_ON_COUNTER | 2u << 18 | 1u << 30);       /* two words, a 64-bit register */
	adreno_ring(CORE_SCRATCH_ADDRESS + GPU_TIMES_AT + 16 * (fence % GPU_TIMES) + 8 * end);
	adreno_ring(0);
}

/* Add up the times of the submissions the core has finished since this was last done. */
static void
gpu_times(void)
{
	volatile uint64_t *times = (volatile uint64_t *)(adreno_core_scratch.memory + GPU_TIMES_AT);
	uint32_t done;

	adreno_to_memory(adreno_core_scratch.memory, 4096);
	done = *(volatile uint32_t *)(adreno_core_scratch.memory + GPU_FENCE_AT);
	if (done - gpu_timed > GPU_TIMES) {
		gpu_timed = done - GPU_TIMES;           /* (the older ones have been written over) */
	}
	while (gpu_timed != done) {
		uint32_t slot = ++gpu_timed % GPU_TIMES;

		if (gpu_timed != 0 && times[2 * slot + 1] > times[2 * slot]) {
			static const uint32_t under[6] = { 1920, 4800, 9600, 19200, 38400, 76800 };     /* (19.2 ticks a microsecond) */
			uint64_t ticks = times[2 * slot + 1] - times[2 * slot];
			unsigned by = 0;

			if (gpu_log) {
				/* "tl: q FENCE took US from US": what the core spent on that submission, and when it began by the
				 * GPU's always-on counter (19.2 MHz, as the processor's; from another origin, some 21525 s from mach
				 * time on redwood, so against iokit/Kernel/BoardGPU.cpp's tl: Q, when it was given, the gaps
				 * between submissions are what compare) */
				darwin_tl("tl: q %u took %llu from %llu\n", gpu_timed, ticks * 10 / 192, times[2 * slot] * 10 / 192);
			}

			while (by < 6 && ticks >= under[by]) {
				by++;
			}
			gpu_timed_by[by]++;
			gpu_ticks += ticks;
			gpu_timed_count++;
		}
	}
}

/*
 * How long the 3D core has worked since this was last asked, on how many submissions, and how
 * many of those took it under 0.1, 0.25, 0.5, 1, 2, 4 milliseconds and longer.
 */
void
darwin_gpu_worked(uint64_t *microseconds, uint32_t *submissions, uint32_t by[7])
{
	if (adreno_far != NULL) {
		adreno_far->worked(microseconds, submissions, by);
		return;
	}
	gpu_times();
	*microseconds = gpu_ticks * 10 / 192;
	*submissions = gpu_timed_count;
	memcpy(by, gpu_timed_by, sizeof(gpu_timed_by));
	bzero(gpu_timed_by, sizeof(gpu_timed_by));
	gpu_ticks = 0;
	gpu_timed_count = 0;
}

/*
 * Whether the 3D core's half (GX) has power and its clock, by the GMU's word for it (the CX half, ours for the whole run):
 * Linux's a6xx_gmu_gx_is_on(). A register of the 3D core read or written while GX has neither is a bus access nobody
 * answers, and that does not stop at the core that made it -- the register bus behind it stops, and with it every core
 * of the SoC, the loader's too, without a word. So every register of the 3D core touched after the steps is touched
 * only once this has said yes; the first no is said, with what the GMU and the core's power switch say, and the GPU is
 * then given nothing more (adreno_is.core_lost; nor is it looked at or halted when it is given back). It is a guard, not the
 * cause of the runs that stop dead on a submission never seen done (userland/darwin/tools/gpuhang.py): one did, at 550 MHz,
 * with it in place and never having said no.
 */

static bool
gx_on(const char *when)
{
	uint32_t status;

	if (adreno_is.core_lost) {
		return false;
	}
	status = rd(adreno_gmu.base + GMU_SPTPRAC_PWR_CLK_STATUS);
	if ((status & 0xc0) == 0) {
		return true;
	}
	/* (a moment's gap -- the GMU's own clock gating, if it does that -- is waited out, 50 ms at most, and said) */
	for (int i = 0; i < 5000; i++) {
		uint32_t again;

		spin_us(10);
		again = rd(adreno_gmu.base + GMU_SPTPRAC_PWR_CLK_STATUS);
		if ((again & 0xc0) == 0) {
			printf("adreno: gpu: the 3D core was without power or clock for a moment (%s, submission %u): sptprac %#x, "
			    "back after %d us\n", when, gpu_fence, status, 10 * (i + 1));
			return true;
		}
	}
	adreno_is.core_lost = true;
	printf("adreno: gpu: THE 3D CORE HAS LOST ITS POWER OR CLOCK (%s, submission %u, the core has done %u): sptprac %#x "
	    "(bit 6 power, 7 clock), gx_gdscr %#x, rpmh_power_state %#x, cx_busy %#x, gmu2host %#x, fence status %#x, fw_init "
	    "%#x: nothing of it is touched again, nothing more is given it\n", when, gpu_fence,
	    *(volatile uint32_t *)(adreno_core_scratch.memory + GPU_FENCE_AT), status, rd(adreno_gpucc.base + GPUCC_GX_GDSCR),
	    rd(adreno_gmu.base + GMU_RPMH_POWER_STATE), rd(adreno_gmu.base + GMU_AO_GPU_CX_BUSY_STATUS), rd(adreno_gmu.base + GMU_GMU2HOST_INTR_INFO),
	    rd(adreno_gmu.base + GMU_AHB_FENCE_STATUS), rd(adreno_gmu.base + GMU_CM3_FW_INIT_RESULT));
	return false;
}

/*
 * Command buffers for the 3D core to run, in order: each an address and a count of words. As
 * Linux's a6xx_submit puts them in the ring. Returns the submission's number; 0: the ring is
 * full and the core is not reading it.
 */
uint32_t
darwin_gpu_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count)
{
	uint32_t wanted, room = 0;

	if (adreno_far != NULL) {
		return adreno_far->submit(addresses, words, count);
	}
	if (count > RING_WORDS / 4) {
		return 0;               /* (more than the ring holds: and 26 + 4 x count wraps from 2^30 on) */
	}
	wanted = 26 + 4 * count;

	/*
	 * (the run is ending, or has given the GPU back: its core has no power, and a register of it would hang the bus. The
	 * caller holds the lock darwin_gpu_stop() is called under, so what it sees here stays so until it lets go; a
	 * submission that looked before taking the lock -- BoardGPU.cpp's externalMethod -- is turned away here.)
	 */
	if (!adreno_is.kept || !gx_on("a submission")) {
		return 0;
	}

	for (int i = 0; i < 20000; i++) {
		room = (rd(adreno_core.base + CP_RB_RPTR) + RING_WORDS - adreno_ring_at - 1) % RING_WORDS;
		if (room >= wanted) {
			break;
		}
		sleep_us(100);
	}
	if (room < wanted) {
		return 0;
	}
	gpu_times();
	if (++gpu_fence == 0) {
		gpu_fence = 1;
	}
	ring_time(gpu_fence, 0);
	adreno_ring_command(CP_EVENT_WRITE, 1);
	adreno_ring(EVENT_INVALIDATE_DEPTH);
	adreno_ring_command(CP_EVENT_WRITE, 1);
	adreno_ring(EVENT_INVALIDATE_COLOR);
	for (uint32_t i = 0; i < count; i++) {
		adreno_ring_command(CP_INDIRECT_BUFFER, 3);
		adreno_ring((uint32_t)addresses[i]);
		adreno_ring((uint32_t)(addresses[i] >> 32));
		adreno_ring(words[i]);
	}
	if (gpu_exact) {
		adreno_ring_command(CP_WAIT_FOR_IDLE, 0);      /* the time is the pipeline's, not the command processor's, which is ahead of it */
	}
	ring_time(gpu_fence, 1);
	adreno_ring_register(CP_SCRATCH_REG2, gpu_fence);
	adreno_ring_command(CP_EVENT_WRITE, 4);
	adreno_ring(EVENT_CACHE_FLUSH);
	adreno_ring(CORE_SCRATCH_ADDRESS + GPU_FENCE_AT);
	adreno_ring(0);
	adreno_ring(gpu_fence);
	adreno_ring_send();
	return gpu_fence;
}

/*
 * where the command processor is in its two levels of command buffers (the GPU's addresses; 0: in none). Of a GPU
 * elsewhere, whose registers are not ours to read, the command buffer of the oldest submission not done, and its words.
 */
void
darwin_gpu_ib(uint64_t ib[2], uint32_t *words)
{
	*words = 0;
	if (adreno_far != NULL) {
		ib[0] = ib[1] = 0;
		if (adreno_far->oldest != NULL && !adreno_far->oldest(&ib[0], words)) {
			ib[0] = 0;
		}
		return;
	}
	if (!adreno_is.kept || !gx_on("where the command processor is")) {
		ib[0] = ib[1] = 0;
		return;
	}
	ib[0] = rd(adreno_core.base + CP_IB1_REM_SIZE) != 0 ? (uint64_t)rd(adreno_core.base + CP_IB1_BASE + 4) << 32 | rd(adreno_core.base + CP_IB1_BASE) : 0;
	ib[1] = rd(adreno_core.base + CP_IB2_REM_SIZE) != 0 ? (uint64_t)rd(adreno_core.base + CP_IB2_BASE + 4) << 32 | rd(adreno_core.base + CP_IB2_BASE) : 0;
}

/* A submission does not come back: what the 3D core and its SMMU context say. */
void
darwin_gpu_report(const char *why)
{
	uint32_t context;

	if (adreno_far != NULL) {
		adreno_far->report(why);
		return;
	}
	context = adreno_smmu_context(&adreno_core_space);
	if (!adreno_is.kept) {
		printf("adreno: gpu: %s: the GPU has been given back: nothing of it is read\n", why);
		return;
	}
	if (!gx_on(why)) {
		return;
	}

	printf("adreno: gpu: %s: submission %u is the last, the core has done %u; ring: read up to %u, written up to %u; status "
	    "%#x, interrupts %#x; command processor: fault %#x, interrupts %#x, protection %#x\n", why, gpu_fence,
	    *(volatile uint32_t *)(adreno_core_scratch.memory + GPU_FENCE_AT), rd(adreno_core.base + CP_RB_RPTR), adreno_ring_at,
	    rd(adreno_core.base + RBBM_STATUS), rd(adreno_core.base + RBBM_INT_0_STATUS), rd(adreno_core.base + CP_HW_FAULT),
	    rd(adreno_core.base + CP_INTERRUPT_STATUS), rd(adreno_core.base + CP_PROTECT_STATUS));
	printf("adreno: gpu:   in the first command buffer at %#llx, %u words to go; in the second at %#llx, %u to go\n",
	    (uint64_t)rd(adreno_core.base + CP_IB1_BASE + 4) << 32 | rd(adreno_core.base + CP_IB1_BASE), rd(adreno_core.base + CP_IB1_REM_SIZE),
	    (uint64_t)rd(adreno_core.base + CP_IB2_BASE + 4) << 32 | rd(adreno_core.base + CP_IB2_BASE), rd(adreno_core.base + CP_IB2_REM_SIZE));
	bringup.step = 0;
	if (adreno_space_faulted(&adreno_core_space)) {
		wr(adreno_smmu.base + context + SMMU_CB_FSR, SMMU_FSR_ALL);    /* so that the next one shows */
	}
}

/*
 * The 3D core is put back where step 20 and step 21 left it, and
 * everything it had been given is given up, so that the next submission is its own again.
 * Returns whether that worked; with boot-arg gpu_recover=0, false at once and nothing is touched.
 *
 * Why it is worth doing: one submission the core never finishes otherwise costs the rest of the
 * run. gpuWait() (iokit/Kernel/BoardGPU.cpp) stops waiting for good after the first such
 * submission, and from then on every wait says at once that the GPU is not done -- so every
 * later submission "succeeds" and writes nothing, which reads like a measurement and is not
 * one. With this, a core that hangs costs one submission.
 *
 * What is done, and who says so (Linux, drivers/gpu/drm/msm/adreno/a6xx_gpu.c unless said
 * otherwise):
 *
 *   - the command processor is halted first, so that nothing more of the ring is fetched while
 *     the rest of this happens (a6xx_recover: "Halt SQE first", cp_sqe_cntl = 3; step 20 starts
 *     it with 1, and bit 0 is what runs it);
 *   - the GMU is told to keep the core powered whatever it makes of what follows (Linux sets
 *     the same word when its hang interrupt is about to look at a core that has stopped:
 *     a6xx_fault_detect_irq. Nothing has set it here, there being no interrupt of ours);
 *   - what the core has under way on the bus is let finish and nothing new is taken
 *     (a6xx_bus_clear_pending_transactions with gx_off, which a6xx_recover calls before it
 *     pulls the reset line: core_bus_halt(true) here, which also halts the core's own side);
 *   - the reset line of the core's own half (GX) is pulled and let go (a6xx_gpu_sw_reset, whose
 *     timings and read in between these are: the line is held for 100 us). Everything that was
 *     wedged is in that half -- the shader cores, the depth and colour pipeline, the caches,
 *     the command processor. The CX half is not reset, so the SMMU keeps its tables and the
 *     core's memory stays where it was mapped; nothing of ours has to be made again;
 *   - the ring is put back to where the core says it reads from, with nothing to read;
 *   - and the core is started again exactly as the steps start it: step 20's registers, its
 *     command processor, "initialize"; then step 21, out of secure mode and a word written to
 *     memory on command, which is that step's own proof that the core does as it is told. The
 *     zap shader stays where TrustZone put it -- Linux does not load it again either
 *     (a6xx_zap_shader_init keeps a flag) and asks the core to leave secure mode after every
 *     reset just the same.
 *
 * Not Linux's, and the reason this was behind a boot-arg at first: Linux never lets go of that reset line
 * on a part whose GMU runs firmware of its own. a6xx_recover() does the reset only for the a6xx
 * parts whose "GMU" is a wrapper with no firmware; on a part like this one it takes the whole
 * CX half's power away instead and starts from nothing, because its GMU is set up afresh every
 * time the GPU is woken. The one place Linux resets GX on a part with a real GMU is
 * a6xx_gmu_force_off() (a6xx_gmu.c), and there it pulls the line and leaves it pulled -- the CX
 * half is about to lose power anyway. Here the GMU is set up once, by steps 15 to 17, and never
 * spoken to again, so there is nothing of its state that a submission depends on; but whether a
 * GMU that was told none of this goes on believing it owns a core that has just been reset is a
 * question the phone answered, not the sources: on the POCO X5 Pro (2026-12-25, iOS 27, a pass
 * that stops the core each time an icon is drawn) the core came back every time, six times
 * within a minute of the log, 80 ms after it was given up, and the interface went on.
 *
 * Steps 20 and 21 are called as they are rather than copied, so that there is one list of the
 * core's registers and not two. That costs their two cx_ready() calls, which measure the
 * register bus's clock (some 28 ms each) and leave `quiet` false, so the recovery says every
 * register it writes. Once per hang, that is evidence rather than noise.
 */
bool
darwin_gpu_recover(void)
{
	uint32_t fence_status;

	if (adreno_far != NULL) {
		return adreno_far->recover();
	}
	if (!adreno_is.kept || !gpu_recover || adreno_is.core_lost) {
		return false;
	}
	if (gpu_recoveries >= GPU_RECOVERIES) {
		printf("adreno: gpu: the 3D core has been recovered %u times in this run already: no more\n", gpu_recoveries);
		return false;
	}
	gpu_recoveries++;
	bringup.step = 0;                               /* (the steps are over: no line of theirs waits for the loader any more) */
	bringup.new_from = ~0u;

	wr(adreno_core.base + CP_SQE_CNTL, 3);
	wr(adreno_gmu.base + GMU_PWR_COL_KEEPALIVE, 1);
	if (!adreno_core_bus_halt(true)) {
		/* (a reset pulled while the bus still has the core's transactions under way leaves the SMMU waiting for good) */
		printf("adreno: gpu: the core's bus did not say it had halted: not reset, the GPU is not waited for again\n");
		wr(adreno_gmu.base + GMU_PWR_COL_KEEPALIVE, 0);        /* (so that the slumber at the end is not refused for it) */
		return false;
	}
	wr(adreno_core.base + RBBM_SW_RESET_CMD, 1);
	rd(adreno_core.base + RBBM_SW_RESET_CMD);       /* (Linux reads it back and waits, to be sure of the order) */
	sleep_us(101);
	wr(adreno_core.base + RBBM_SW_RESET_CMD, 0);
	rd(adreno_core.base + RBBM_SW_RESET_CMD);
	sleep_us(1);
	/*
	 * Whatever the GMU dropped of writes of ours while the core was wedged is forgotten, and its
	 * fence is put back where it lets them through -- Linux does both before it resets a core
	 * (a6xx_gmu_force_off, a6xx_gmu.c; nothing here has ever written the fence's control word, so
	 * zero is what it already holds). A fence gone to dropping writes would swallow every
	 * register step 20 writes below, silently, and the failure would then read as a core that
	 * does not start rather than as writes that never arrived. Hence also the status word in the
	 * line below: its bits are exactly those writes.
	 */
	fence_status = rd(adreno_gmu.base + GMU_AHB_FENCE_STATUS);
	wr(adreno_gmu.base + GMU_AHB_FENCE_STATUS_CLR, 7);
	wr(adreno_gmu.base + GMU_AO_AHB_FENCE_CTRL, 0);
	/*
	 * Where the ring stands is the core's word for it: a position left over from before would
	 * have it fetch words it has run already, or words of a submission that is being given up.
	 * The two positions are made equal, whatever it says, so there is nothing to fetch until
	 * something is submitted; step 20 then writes the ring's address and size again itself.
	 */
	adreno_ring_at = adreno_ring_sent = rd(adreno_core.base + CP_RB_RPTR) % RING_WORDS;
	wr(adreno_core.base + CP_RB_WPTR, adreno_ring_at);
	wr(adreno_core.base + RBBM_INT_CLEAR_CMD, rd(adreno_core.base + RBBM_INT_0_STATUS));    /* so that what is reported next is this core's */
	printf("adreno: gpu: the 3D core's half has been reset: status %#x, interrupts %#x, ring at %u; the GMU sees it busy: "
	    "%#x, and powered: %#x (bits 6 and 7 clear); it had dropped writes of ours: %#x\n", rd(adreno_core.base + RBBM_STATUS),
	    rd(adreno_core.base + RBBM_INT_0_STATUS), adreno_ring_at, rd(adreno_gmu.base + GMU_AO_GPU_CX_BUSY_STATUS),
	    rd(adreno_gmu.base + GMU_SPTPRAC_PWR_CLK_STATUS), fence_status);

	if (!adreno_step_core_start() || !adreno_step_core_commands()) {
		printf("adreno: gpu: THE 3D CORE DOES NOT TAKE COMMANDS AGAIN after the reset: it is given up for this run, as it "
		    "would have been with gpu_recover=0\n");
		wr(adreno_gmu.base + GMU_PWR_COL_KEEPALIVE, 0);
		adreno_quiet = true;
		return false;
	}
	wr(adreno_gmu.base + GMU_PWR_COL_KEEPALIVE, 0);
	adreno_quiet = true;                           /* (cx_ready() measures a clock, and measure_quietly() ends by clearing this) */

	/*
	 * And everything the core had been given is given up: the word by which it says how far it
	 * has got is set to the last submission's number, so that every wait outstanding ends. The
	 * submission that hung, and whatever was behind it in the ring, did not run and now never
	 * will; calling them done is what Linux does with the ring's fence when it recovers
	 * (msm_gpu.c, recover_worker: "advance the fence by one more to clear the faulting
	 * submit"), and it is the only answer that lets the waiters go. Their times go with them:
	 * a submission that did not run is not counted among those the core worked on.
	 */
	bzero((void *)adreno_core_scratch.memory, 4096);
	*(volatile uint32_t *)(adreno_core_scratch.memory + GPU_FENCE_AT) = gpu_fence;
	adreno_to_memory(adreno_core_scratch.memory, 4096);
	gpu_timed = gpu_fence;
	printf("adreno: gpu: THE 3D CORE IS RECOVERED (%u time%s in this run); submissions up to %u are given up as done\n",
	    gpu_recoveries, gpu_recoveries == 1 ? "" : "s", gpu_fence);
	return true;
}
