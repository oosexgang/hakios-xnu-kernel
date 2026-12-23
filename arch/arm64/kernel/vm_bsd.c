/*
 * What the BSD half needs of the VM that its headers do not give it (sys/board/vm.h): for the file systems, whose
 * contents are pageable kernel memory, the compressor's to take when they lie cold, and for errtrace
 * (bsd/dev/arm/systemcalls.c), which does not see the task's insides. And where the memory is, for the log of either
 * port: a phone's heartbeat (heartbeat.c) says it, and arch/um's own timer (arch/um/kernel/um_start.c).
 */
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <machine/atomic.h>
#include <string.h>
#include <sys/board/gpu.h>
#include <sys/board/services.h>
#include <sys/board/vm.h>
#include <vm/vm_compressor_xnu.h>  /* xnu-12377 split */
#include <vm/vm_kern_xnu.h>
#include <vm/vm_page.h>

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

extern unsigned int memorystatus_available_pages;
/* (bsd/kern/kern_memorystatus.c, whose header is the BSD half's) */
extern uint32_t memorystatus_get_idle_exit_page_shortage_threshold(void);
extern uint32_t memorystatus_get_critical_page_shortage_threshold(void);
extern uint32_t c_segment_pages_compressed;

/*
 * Where the memory is, in megabytes: for reading a session's log afterwards. "available" is what
 * the kernel's own count says (free and file-backed): below the first threshold it kills idle
 * daemons, and once none is left and it is below the second, whatever is next in line -- the
 * window server included.
 */
void
darwin_memory_line(char *buf, size_t len)
{
#define MB(pages)       ((unsigned int)(((uint64_t)(pages) * PAGE_SIZE) >> 20))
	uint32_t surfaces = 0;
	uint64_t surface_bytes = 0;

	MiniIOSurfaceUsage(&surfaces, &surface_bytes);
	snprintf(buf, len, "memory: free %u, files %u, programs %u, wired %u (%u surfaces %u, ramfs %u), compressor %u "
	    "(holding %u) MB; available %u, kills below %u (the idle) and %u (anybody)\n",
	    MB(vm_page_free_count), MB(vm_page_pageable_external_count), MB(vm_page_pageable_internal_count),
	    MB(vm_page_wire_count), surfaces, (unsigned int)(surface_bytes >> 20),
	    MB(os_atomic_load(&ramfs_pages_in_use, relaxed)),
	    MB(VM_PAGE_COMPRESSOR_COUNT), MB(c_segment_pages_compressed),
	    MB(memorystatus_available_pages),
	    MB(memorystatus_get_idle_exit_page_shortage_threshold()),
	    MB(memorystatus_get_critical_page_shortage_threshold()));
#undef MB
}

/*
 * The surfaces their makers marked volatile, which are kept wired all the same (MiniIOSurface.cpp says why they are only
 * counted): said with the memory line once there are any, so a session's log shows whether giving them back would matter
 * -- above all when memory is short, which is when it would.
 */
void
darwin_memory_volatile(const char *when)
{
	uint32_t idle, marked;
	uint64_t idle_bytes, marked_bytes;

	MiniIOSurfaceVolatile(&idle, &idle_bytes, &marked, &marked_bytes);
	if (marked != 0) {
		printf("memory: %u surfaces marked volatile, %u MB, still wired; %u of them idle, %u MB%s\n", marked,
		    (unsigned int)(marked_bytes >> 20), idle, (unsigned int)(idle_bytes >> 20), when);
	}
}

/*
 * Memory short: below the first threshold, where the kernel starts killing idle daemons. The memory line, the volatile
 * surfaces and what each program of the GPU holds (sysctl kern.darwin.gpu_memory's lines: a program's buffers are
 * wired), at once, at most every GAP seconds, so that a session that thrashes shows what was held when it did. (The
 * report's text in a buffer of its own, not one asked of a VM that is short; a second caller while it is in use says
 * nothing.)
 */
void
darwin_memory_short(uint32_t gap)
{
	static uint64_t said_at;
	static char gpu[8192];
	static _Atomic bool busy;
	uint64_t now = mach_absolute_time(), gap_abs;
	char line[256];
	int n;

	/* (0 available: not counted yet, early in the boot) */
	if (memorystatus_available_pages == 0 ||
	    memorystatus_available_pages >= memorystatus_get_idle_exit_page_shortage_threshold()) {
		return;
	}
	nanoseconds_to_absolutetime((uint64_t)gap * NSEC_PER_SEC, &gap_abs);
	if ((said_at != 0 && now - said_at < gap_abs) || os_atomic_xchg(&busy, true, acquire)) {
		return;
	}
	said_at = now;
	darwin_memory_line(line, sizeof(line));
	printf("memory short: %s", line);
	darwin_memory_volatile(" (memory short)");
	n = darwin_gpu_memory_report(gpu, sizeof(gpu));
	gpu[n > 0 ? n : 0] = '\0';
	for (char *at = gpu, *nl; *at != '\0'; at = *nl != '\0' ? nl + 1 : nl) {
		nl = strchr(at, '\n');
		if (nl == NULL) {
			nl = at + strlen(at);
		}
		printf("memory short: %.*s\n", (int)(nl - at), at);
	}
	os_atomic_store(&busy, false, release);
}
