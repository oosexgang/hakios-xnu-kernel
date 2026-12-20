/*
 * What the BSD half needs of the VM that its headers do not give it (sys/board/vm.h): for the file systems, whose
 * contents are pageable kernel memory, the compressor's to take when they lie cold, and for errtrace
 * (bsd/dev/arm/systemcalls.c), which does not see the task's insides.
 */
#include <kern/thread.h>
#include <kern/task.h>
#include <vm/vm_kern_xnu.h>
#include <sys/board/vm.h>

bool
darwin_vm_privileged(void)
{
	return (current_thread()->options & TH_OPT_VMPRIV) != 0;
}

uint32_t
darwin_task_slide(void)
{
	return current_task()->task_shared_region_slide;
}
