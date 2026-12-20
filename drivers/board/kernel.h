/*
 * What of the kernel the drivers use that its headers do not offer to a file of bsd/dev: mapping
 * registers and memory, a physical address, a thread's name and end, what the processors do, the
 * RAM disk. Declared once here, as XNU defines them.
 */
#ifndef _DARWIN_KERNEL_H
#define _DARWIN_KERNEL_H

#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <stdbool.h>
#include <sys/types.h>
#include <sys/board/loader.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_static_ptovirt(vm_offset_t paddr);   /* (the kernel's static memory: what the loader left below topOfKernelData) */
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
/*
 * What ml_io_map_unmappable() has mapped, taken down: ml_io_unmap() wants the whole pages it lies in, and the address it gave is where the
 * registers are in the first of them. (What ml_io_map() maps stays for good.)
 */
static inline void __attribute__((unused))
darwin_io_unmap(vm_offset_t address, vm_size_t size)
{
	const vm_offset_t first = address & ~(vm_offset_t)PAGE_MASK;

	ml_io_unmap(first, ((address + size + PAGE_MASK) & ~(vm_offset_t)PAGE_MASK) - first);
}
extern uint64_t kvtophys(vm_offset_t va);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
extern kern_return_t thread_terminate(thread_t thread);
extern void thread_set_thread_name(thread_t thread, const char *name);
extern void IOSleep(unsigned int milliseconds);
/* whether the kernel hands this memory out: not a carve-out of the firmware's, nor a device's registers */
extern boolean_t pmap_valid_page(ppnum_t pn);
extern boolean_t pmap_valid_address(uint64_t addr);
/* how long a processor has been idle, as the scheduler counts it (patches/0002): false for one that is not up */
extern bool ml_cpu_idle_time(int cpu_id, uint64_t *idle);
/* which processors the scheduler is to use; it gives every one back by itself to a real-time thread that would wait */
extern void sched_perfcontrol_update_recommended_cores(uint32_t recommended_cores);
extern boolean_t ml_set_interrupts_enabled(boolean_t enable);
/* FUNC on every processor that is up, this one too if asked, in an interrupt's context there; how many were asked */
extern unsigned int cpu_broadcast_xcall(uint32_t *synch, boolean_t self_xcall, void (*func)(void *), void *parm);
extern dev_t mdevlookup(int devid);
extern int mdevgetkernelrange(dev_t dev, vm_offset_t *base, uint64_t *size);

/* how many elements an array has */
#ifndef countof
#define countof(array)          (sizeof(array) / sizeof((array)[0]))
#endif

#endif /* _DARWIN_KERNEL_H */
