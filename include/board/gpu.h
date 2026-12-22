/*
 * The GPU kept on (boot-arg adreno_keep=1): what its driver does for drivers/iokit/BoardGPU.cpp, which has the programs' side of it --
 * their buffers, their submissions, the fences they wait for. See drivers/gpu/adreno_queue.c. One caller at a time.
 */
#ifndef _SYS_BOARD_GPU_H_
#define _SYS_BOARD_GPU_H_

#include <stdbool.h>
#include <stdint.h>
#include <sys/board/uapi/gpu.h>
#include <sys/cdefs.h>
#include <stddef.h>

__BEGIN_DECLS
/* ---- drivers/gpu/adreno_queue.c, adreno_address.c ---- */

bool darwin_gpu_ready(void);
/* Linux's MSM_PARAM_*; false: a parameter it does not know. */
bool darwin_gpu_parameter(uint32_t which, uint64_t *value);

/* Its addresses: a run of them for a buffer, 0 when there is none; given back; and how they stand. */
uint64_t darwin_gpu_address(uint64_t size);
void darwin_gpu_address_free(uint64_t address, uint64_t size);
void darwin_gpu_space(uint64_t *used, uint32_t *live, uint64_t *largest, unsigned *holes, unsigned *most, uint64_t *lost, uint32_t *refused);
extern uint32_t gpu_va;                 /* boot-arg gpu_va: 0 as before, 1 describe the addresses, 2 also guard them */

/* A page put at an address, and after the last of a buffer's the tables made seen. */
bool darwin_gpu_map(uint64_t address, uint64_t phys, bool read_only);
void darwin_gpu_mapped(void);
/* false: the SMMU's TLB did not say it had forgotten them -- the pages are to stay the GPU's, not go back */
bool darwin_gpu_unmap(uint64_t address, uint64_t size);
/* What this processor has written, out of its cache. */
void darwin_gpu_to_memory(void *start, uint64_t size);

/* COUNT command buffers, run in order, each an address and a count of words: the fence passed when they are done; 0: not taken. */
uint32_t darwin_gpu_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count);
bool darwin_gpu_done(uint32_t fence);
uint32_t darwin_gpu_last(void);
extern uint32_t gpu_log;                /* boot-arg gpu_log=1: a line for every submission and the time the core spent on it */
extern uint32_t darwin_gpu_fair_ms;     /* sysctl kern.darwin.gpu_fair_ms: how long a program waits for its last submission at most; 0: not */
extern uint32_t darwin_gpu_kept_seconds; /* sysctl kern.darwin.gpu_kept_seconds: how long an unused buffer is kept; 0: for good */

/* How long it has worked since this was last asked, on how many submissions, and how many took under 0.1, 0.25, 0.5, 1, 2, 4 ms and longer. */
void darwin_gpu_worked(uint64_t *microseconds, uint32_t *submissions, uint32_t by[7]);
/* When a submission does not come back: where it is in its two levels of command buffers, all it has to say to the log, and a new start. */
void darwin_gpu_ib(uint64_t ib[2]);
void darwin_gpu_report(const char *why);
bool darwin_gpu_recover(void);
void darwin_gpu_stop(void);
/* Its clock as its own counter measures it, 0 while it is not up; and, once a minute, a line about how warm it is, if it is in use. */
uint32_t darwin_adreno_core_mhz(void);
void darwin_adreno_minute(void);

/* ---- drivers/iokit/BoardGPU.cpp ---- */

void DarwinGPUStart(void);
void DarwinGPUStop(void);               /* takes the clients' lock, then calls darwin_gpu_stop() */
/* Who holds how much of the memory, in words. Returns their length. */
int darwin_gpu_memory_report(char *out, size_t room);
/* What nobody has used for a while given back to the system; how many bytes that was. */
uint64_t darwin_gpu_trim_all(void);
__END_DECLS

#endif /* _SYS_BOARD_GPU_H_ */
