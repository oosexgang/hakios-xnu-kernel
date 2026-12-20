/*
 * What a part of the kernel outside osfmk asks of memory and the VM, where Apple's headers have no word for it:
 * arch/arm64/kernel/vm_bsd.c answers.
 */
#ifndef _SYS_BOARD_VM_H_
#define _SYS_BOARD_VM_H_

#include <stdbool.h>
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
/* The pages the file system in memory holds (fs/ramfs), for the heartbeat's line about memory. */
extern _Atomic uint64_t ramfs_pages_in_use;
__END_DECLS

#endif /* _SYS_BOARD_VM_H_ */
