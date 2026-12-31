/*
 * What the files of the GPU's driver share (adreno.c says what it does, step by step): the board's profile of the GPU, the log, the
 * registers read and written a step at a time, and each file's part that the others use.
 */
#ifndef DARWIN_ADRENO_H
#define DARWIN_ADRENO_H

#include <sys/sysctl.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/board/display.h>
#include <sys/board/loader.h>
#include <sys/board/drivers.h>
#include <sys/board/gpu.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "kernel.h"
#include "scm.h"
#include "smmu.h"
#include "cache.h"
#include "adreno_profile.h"
#include "adreno_regs.h"

#include "firmware.h"
#include "board.h"
#include "log.h"
#include "time.h"
#include "text.h"

extern const struct adreno_board_profile *adreno_profile;
extern bool adreno_quiet;               /* repeating accesses that have been announced and seen to work: say nothing */

/*
 * The kernel's log reaches the loader when a run is over, and a run that ends in a reset
 * without a word leaves none. The loader also reads a log of the kernel's from another core
 * while it runs (loader_return.c; bench keeps it with BENCH_FOLLOW): every line said here goes there
 * as well, before the next register is touched.
 */

DARWIN_DEFINE_SAY(true)
#define printf say

/* ---- register access ------------------------------------------------------------------------------- */

/* One access is one plain load or store of a general register: board/mmio.h says why. */
#define DARWIN_MMIO_EXACT
#include "mmio.h"

#if defined(DARWIN_MMIO_TEST)
/* (a test's model of the registers answers by words: a byte is taken out of the word it lies in) */
static uint32_t __attribute__((unused))
rd8(vm_offset_t address)
{
	return darwin_test_rd(address & ~(vm_offset_t)3) >> 8 * (address & 3) & 0xff;
}
#else
static uint32_t __attribute__((noinline, unused))
rd8(vm_offset_t address)
{
	uint32_t value;

	__asm__ volatile ("ldrb %w0, [%1]" : "=r" (value) : "r" (address) : "memory");
	return value;
}
#endif

#define BRINGUP_OF              "adreno"
#define BRINGUP_SILENT          adreno_quiet
#define BRINGUP_SHARED          adreno_bringup
#define BRINGUP_WATCH(what, physical)   darwin_mmio_watch((what), (physical))
#define BRINGUP_WATCHED()               darwin_mmio_watch(NULL, 0)
#include "bringup.h"                 /* the steps, and registers read and written in them */

/* Set bits of a register unless they are set. Returns what the register holds afterwards. */
static uint32_t __attribute__((unused))
set(struct block *b, const char *name, uint32_t offset, uint32_t bits)
{
	uint32_t was = get(b, name, offset);

	if ((was & bits) == bits) {
		return was;
	}
	put(b, name, offset, was | bits);
	return get(b, name, offset);
}

/* Look at a register that has been read before until the masked bits have the value, for so many milliseconds. */
static bool __attribute__((unused))
wait_for(struct block *b, uint32_t offset, uint32_t mask, uint32_t value, uint32_t ms)
{
	for (uint32_t i = 0; i < ms * 10; i++) {
		if ((rd(b->base + offset) & mask) == value) {
			return true;
		}
		sleep_us(100);
	}
	return (rd(b->base + offset) & mask) == value;
}

/* How far up the GPU block is: what each step has brought about, and the way back takes down again, in reverse. */
extern struct adreno_is {
	bool    cx_off;                 /* the CX half switched off again by us: nothing of the block is to be touched */
	bool    gmu_space_on;           /* the GMU's context translates (step 13) */
	bool    gmu_running;            /* its processor is out of reset (step 15) */
	bool    gmu_talking;            /* ... and answers on its queues (step 16) */
	bool    rsc_awake;              /* its way to RPMh is ours, not the always-on sequencer's (step 16) */
	bool    core_on;                /* the 3D core's half has power (step 17) */
	bool    core_space_on, second_space_on, second_stream_on;       /* the 3D core's context; its second stream's (step 18) */
	bool    zap_loaded;             /* TrustZone holds the zap shader (step 19) */
	bool    core_running;           /* the 3D core's command processor runs (step 20) */
	bool    core_stuck;             /* it has not finished what it was given, and is not waited for */
	bool    core_lost;              /* its half was found without power or clock: its registers are not touched any more */
	bool    kept;                   /* it stays on, for the system to draw with */
} adreno_is;

/* ---- adreno_clock.c: steps 1 to 5 ---- */

extern struct block adreno_gcc, adreno_gpucc, adreno_qfprom;
extern uint32_t adreno_speed_bin;       /* which of the GPUs of this kind the fuses say this is (step 2) */
extern bool adreno_cx_ours;             /* step 4 switched CX on: to be switched off if a step failed */

/* Where RPMh has a resource (0: nowhere) and, for a rail, the levels it knows. */
uint32_t adreno_rpmh_resource(const char *name, uint16_t *levels, unsigned *level_count);

bool adreno_gpucc_answers(void);        /* the GPU's clock controller has the clock its registers need */
bool adreno_cx_ready(void);             /* CX is on, with the clocks of the register bus and the GMU: else it says what is missing */
bool adreno_gmu_clocks_run(void);       /* the same without a word, for a block an earlier kernel left */
bool adreno_cx_power_off(void);         /* true: it is off */
void adreno_gcc_clocks_back(void);      /* what step 5 turned on outside the block, off again */

/* What a clock runs at, Hz, by the SoC's frequency counter (a GPUCC_DEBUG_ of adreno_regs.h); MEASURE_FAILED. */
uint32_t adreno_measure(uint32_t select);
uint32_t adreno_measure_quietly(uint32_t select);

bool adreno_step_outside(void);
bool adreno_step_fuses(void);
bool adreno_step_gpucc(void);
bool adreno_step_cx_power(void);
bool adreno_step_clocks(void);

/* ---- adreno_memory.c: steps 8 and 9, and what every later step stands on ---- */

/* an entry of the page tables */
#define PTE_TABLE               3ull
#define PTE_PAGE                3ull
#define PTE_CACHED              (1ull << 2)     /* memory attribute 1 of SMMU_MAIR0; without it 0, uncached */
#define PTE_UNPRIVILEGED        (1ull << 6)     /* the 3D core's accesses are; the GMU's are not */
#define PTE_SHARED              (2ull << 8)
#define PTE_ACCESSED            (1ull << 10)
#define PTE_NOT_GLOBAL          (1ull << 11)
#define PTE_ADDRESS             0x0000fffffffff000ull
#define PTE_GMU                 (PTE_SHARED | PTE_ACCESSED | PTE_NOT_GLOBAL)

/*
 * The most tables a space has: enough for every address below 4 GB, where all of them are (GPU_ADDRESSES_START and _SIZE):
 * the root, one a gigabyte and one every 2 MB. There were 1024, for 2 GB: once more was in use, whatever a program asked
 * for next was refused, and the window server with it (seen on the POCO X5 Pro, iOS 27 with a gallery of wallpapers open).
 */
#define SPACE_LAST_TABLES       2048u
#define SPACE_TABLES            (1 + 4 + SPACE_LAST_TABLES)

/* Addresses of the GPU block's own, behind one context of the SMMU: page tables of ours. */
struct gpu_space {
	const char *name;
	uint32_t context;               /* which of the SMMU's */
	uint32_t control;               /* bits of its control register besides the usual */
	uint32_t table_count;
	uint64_t *root;
	struct {
		uint64_t phys;
		uint64_t *table;
		bool changed;           /* since it was last written out of this processor's cache (space_commit()) */
	} tables[SPACE_TABLES];
	uint16_t last_level[SPACE_LAST_TABLES]; /* the table of the pages of each 2 MB below 4 GB: its place in tables[]; 0 is the root's: none */
};

/* Memory of ours that the GPU block sees at an address of its own. */
struct gpu_block {
	uint64_t address;               /* the GPU's */
	uint32_t size;
	vm_offset_t memory;             /* ours */
};

extern struct block adreno_smmu;

bool adreno_smmu_layout(void);          /* the SMMU's registers are laid out as the SoC file says: asked before any of these */
uint32_t adreno_smmu_context(const struct gpu_space *space);    /* where that context's registers are */

/* What this processor has written there, for the GPU block to read. */
void adreno_to_memory(vm_offset_t start, vm_size_t size);

/* A space's pages (with neither PHYS nor ATTRIBUTES the page is taken away), and its tables out to memory after a change of them. */
uint64_t *adreno_space_new_table(struct gpu_space *space);
void adreno_space_commit(struct gpu_space *space);
bool adreno_space_map(struct gpu_space *space, uint64_t address, uint64_t phys, uint64_t attributes);
/* Memory of ours in a space; and a second view of it, of one page, without this processor's cache in between. */
bool adreno_block_new(struct gpu_space *space, struct gpu_block *block, uint64_t address, uint32_t size, uint64_t attributes);
vm_offset_t adreno_block_uncached(const struct gpu_block *block);
/* The context on, with a stream through it (MATCH: the stream table's entry to use), one stream more, and off again. */
bool adreno_space_on(struct gpu_space *space, uint32_t match, uint32_t stream);
bool adreno_space_stream(struct gpu_space *space, uint32_t match, uint32_t stream);
void adreno_space_off(struct gpu_space *space, uint32_t match);
void adreno_stream_off(uint32_t match);
void adreno_stream_cut(uint32_t match); /* both at once and without a word: the kernel is going back to the loader */
void adreno_space_cut(const struct gpu_space *space, uint32_t match);
void adreno_smmu_off(uint32_t count);   /* the first COUNT contexts and entries, whoever left them */
bool adreno_space_faulted(const struct gpu_space *space);       /* says what the SMMU refused; false: nothing */

bool adreno_step_smmu(void);
bool adreno_step_smmu_context(void);

/* ---- adreno_firmware.c: steps 11, 12 and 19 ---- */

/* DIRECTORY/NAME of the small image, in place: NULL, and a line that says what is to be done about it, if it is not there. */
const uint8_t *adreno_image_file(const char *directory, const char *name, uint64_t *size);
bool adreno_image_is_there(const char *directory, const char *name);    /* the same without a word */

bool adreno_zap_unload(void);           /* TrustZone gives the zap shader up: the next kernel loads its own */

bool adreno_step_trustzone(void);
bool adreno_step_zap_signature(void);
bool adreno_step_zap_load(void);

/* ---- adreno_gmu.c: steps 6, 7, 10 and 13 to 17 ---- */

extern struct block adreno_gmu, adreno_gbif, adreno_cx_misc, adreno_rscc, adreno_pdc;
extern struct block adreno_core;        /* the 3D core's registers: they answer once step 17 has given it power */
extern struct gpu_space adreno_gmu_space;       /* what the GMU's firmware reaches of our memory */
/*
 * The GPU elsewhere (darwin_gpu_elsewhere(): a Linux under this kernel drives it, the GSI): its calls, or NULL where
 * this kernel has the GPU itself. adreno_far_range(): the addresses that one gives, for the client's own space.
 */
extern const struct darwin_gpu_far *adreno_far;
bool adreno_far_range(bool start, uint64_t *value);
#define GMU_MATCH               1               /* ... by this entry of the stream table; 0 is kept for the 3D core */
extern uint32_t adreno_core_khz;        /* the speed the GMU was asked to run the 3D core at */

/* The way back, each as far as the GMU is up: the core given back and the GMU into reset; its votes in RPMh dropped. */
void adreno_gmu_slumber(void);
void adreno_gmu_rpmh_sleep(void);
void adreno_gmu_stale_stop(void);       /* both, for a GMU that an earlier kernel left running */

bool adreno_step_first_words(void);
bool adreno_step_rscc(void);
bool adreno_step_gmu_memory(void);
bool adreno_step_gmu_space(void);
bool adreno_step_gmu_firmware(void);
bool adreno_step_gmu_start(void);
bool adreno_step_gmu_queues(void);
bool adreno_step_core_power(void);

/* ---- adreno_core.c: steps 18 and 20 to 22 ---- */

extern struct gpu_space adreno_core_space;      /* context 0: everything the 3D core reads and writes */
#define PTE_CORE                (PTE_GMU | PTE_UNPRIVILEGED)
#define PTE_READ_ONLY           (1ull << 7)     /* Linux gives the core its microcode so (MSM_BO_GPU_READONLY) */

extern struct gpu_block adreno_core_scratch;    /* a page the core writes words into for us */
#define CORE_SCRATCH_ADDRESS    0x01200000u

/*
 * The ring the core's command processor reads: words put into it, whole commands and registers written by command, and then the core told
 * that they are there. adreno_ring_at is where the next word goes, adreno_ring_sent up to where the core has been told.
 */
#define CORE_RING_SIZE          0x8000u         /* Linux's; 8192 words */
#define RING_WORDS              (CORE_RING_SIZE / 4)
extern uint32_t adreno_ring_at, adreno_ring_sent;
void adreno_ring(uint32_t word);
void adreno_ring_command(uint32_t command, uint32_t words);
void adreno_ring_register(uint32_t number, uint32_t value);
void adreno_ring_send(void);

/* The way back: the block's bus halted (FOR_GOOD: the core's own side as well, and left so), the core's streams taken off the SMMU. */
bool adreno_core_bus_halt(bool for_good);
void adreno_core_space_off(void);
void adreno_core_space_cut(void);       /* at once and without a word */

bool adreno_step_core_space(void);
bool adreno_step_core_start(void);
bool adreno_step_core_commands(void);
bool adreno_step_frame(void);

/* ---- adreno_address.c (what it has for the service DarwinGPU is in sys/board/gpu.h) ---- */

#define GPU_ADDRESSES_START     0x20000000ull   /* above everything the steps use; below 4 GB, as Linux keeps them */
#define GPU_ADDRESSES_SIZE      0xe0000000ull
void adreno_addresses_start(void);      /* all of them free: once, before any client exists */

/* ---- adreno_queue.c (the rest of it is in sys/board/gpu.h) ---- */

void adreno_queue_start(void);          /* the steps are over and the GPU is the system's */

/* ---- adreno.c ---- */

/* Everything the steps have started stopped again, in reverse, and the CX half switched off. */
void adreno_block_stop(void);
/* What step 4 does when it finds the GPU block running: an earlier kernel's is stopped in the same way. */
void adreno_stale_stop(void);

#endif /* DARWIN_ADRENO_H */
