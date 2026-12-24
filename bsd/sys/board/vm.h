/*
 * What a part of the kernel outside osfmk asks of memory and the VM, where Apple's headers have no word for it:
 * osfmk/arm64/vm_bsd.c answers.
 */
#ifndef _SYS_BOARD_VM_H_
#define _SYS_BOARD_VM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/cdefs.h>

__BEGIN_DECLS
/*
 * The current thread is one the VM lets take its reserve (the pageout daemon and its kin): it must not wait for a lock
 * whose holder may itself be waiting for memory.
 */
bool darwin_vm_privileged(void);
/* Where the current task's shared cache is, against where it was linked: for a report that names code by it. */
uint32_t darwin_task_slide(void);
/* The pages the file system in memory holds (bsd/miscfs/ramfs), for the heartbeat's line about memory. */
extern _Atomic uint64_t ramfs_pages_in_use;

/* ---- where the memory is, for the log ---- */

/* One line, in megabytes, into BUF. */
void darwin_memory_line(char *buf, size_t len);
/* The surfaces their makers marked volatile, said once there are any; WHEN ends the line. */
void darwin_memory_volatile(const char *when);
/* When memory is short: the line, the volatile surfaces and what each of the GPU's programs holds, at most every GAP seconds. */
void darwin_memory_short(uint32_t gap);
__END_DECLS

#endif /* _SYS_BOARD_VM_H_ */
