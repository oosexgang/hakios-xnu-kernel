/*
 * The few instructions of ARMv8.3 and later that programs are built with and this processor lacks, done for it
 * (a64emu.c): from the undefined-instruction trap (sleh.c).
 */
#ifndef _ARM64_A64EMU_H_
#define _ARM64_A64EMU_H_

#include <mach/arm/thread_status.h>
#include <stdbool.h>

/* The instruction CONTEXT, a program's, stopped at was one of them: done, and its pc is at the next. false: it was not. */
bool darwin_a64emu(arm_context_t *context);

/* The current program's instruction at PC, as the processor fetches it (an execute-only page's too). 0, or -1: none. */
int darwin_a64emu_fetch(uint64_t pc, uint32_t *instr);

#endif /* _ARM64_A64EMU_H_ */
