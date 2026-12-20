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

#endif /* _ARM64_A64EMU_H_ */
