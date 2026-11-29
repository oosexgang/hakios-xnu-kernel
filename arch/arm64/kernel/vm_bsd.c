/*
 * What the BSD half needs of the VM that its headers do not give it: for ramfs (bsd/miscfs/ramfs), whose file
 * contents are pageable kernel memory, the compressor's to take when they lie cold.
 *
 *   hakios_vm_privileged()        the current thread is one the VM lets take its reserve (the pageout daemon and
 *                                 its kin): one that must not wait for a lock held by a thread that may itself be
 *                                 waiting for memory
 */
#include <kern/thread.h>
#include <kern/task.h>
#include <vm/vm_kern_xnu.h>

bool hakios_vm_privileged(void);

bool
hakios_vm_privileged(void)
{
	return (current_thread()->options & TH_OPT_VMPRIV) != 0;
}


/* the shared cache's slide in the current task, for a report that names code by it (errtrace in the BSD side, which
 * does not see the task's insides) */
uint32_t
hakios_task_slide(void)
{
	return current_task()->task_shared_region_slide;
}
