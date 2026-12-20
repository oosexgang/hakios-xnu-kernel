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

#endif /* DARWIN_ADRENO_H */
