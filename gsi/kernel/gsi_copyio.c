/*
 * Darwin GSI: the copies to and from a process's memory that osfmk/arm64/copyio.c calls, as it calls
 * machine_routines_asm.s's on a phone.
 *
 * A process's memory is mapped in that process alone, never in the kernel's (gsi_mmu.c), so the kernel cannot
 * load from a process's address as a phone's copyio does with PAN off. It does what the processor would: it
 * walks the map's pmap for the address and the access (pmap_gsi_pin()), copies through the physical aperture,
 * and where the descriptor does not allow the access it faults as sleh.c's handle_kernel_abort() does for a
 * copyio, which has a recovery (arm_fast_fault(), then vm_fault()): EFAULT when that fails. The copy is a
 * page of the hardware's at a time, and so it works from any of the kernel's threads against any map: the
 * current thread's, which vm_map_switch() sets for a kernel thread too.
 */
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <kern/thread.h>
#include <kern/startup.h>
#include <sys/errno.h>
#include <vm/pmap.h>
#include <vm/vm_fault.h>
#include <vm/vm_map_xnu.h>
#include <arm/pmap.h>
#include <arm/machine_routines.h>
#include <arm/trap_internal.h>
#include <arm64/proc_reg.h>

extern vm_map_address_t pmap_gsi_pin(pmap_t pmap, vm_map_address_t va, bool write, unsigned int *pinp);
extern void             pmap_gsi_unpin(pmap_t pmap, unsigned int pin);
extern pmap_paddr_t     pmap_gsi_walk(pmap_t pmap, vm_map_address_t va, uint64_t *descp);
extern void             handle_kernel_guard_object_fault(vm_offset_t fault_addr, thread_t thread);

/*
 * An address of the kernel's (some callers read the kernel's own memory this way: machine_thread_on_core_
 * allow_invalid() a thread that may be freed) is read where it is, with a recovery (gsi_copyio_asm.s), as on a
 * phone: only a process's memory is not mapped here.
 */
extern int gsi_kcopy(const char *src, char *dst, vm_size_t len);
extern int gsi_kload32(const uint32_t *src, uint32_t *dst);
extern int gsi_kload64(const uint64_t *src, uint64_t *dst);
extern int gsi_kstore32(uint32_t v, uint32_t *dst);
extern int gsi_kstore64(uint64_t v, uint64_t *dst);
extern int gsi_kwait32_if_equals(const uint32_t *src, uint32_t value);

static inline bool
gsi_kernel_address(user_addr_t addr)
{
	return addr >= VM_MIN_KERNEL_ADDRESS;
}

/* the fault the access would have taken (handle_kernel_abort()'s, with a recovery): 0 when the page is there now */
static int
gsi_copy_fault(vm_map_t map, user_addr_t uaddr, bool write)
{
	const vm_prot_t prot = write ? (VM_PROT_READ | VM_PROT_WRITE) : VM_PROT_READ;
	thread_t thread = current_thread();
	kern_return_t kr = KERN_FAILURE;
	uint64_t desc = 0;

	/* (a descriptor that is there but does not allow it: the reference or the modification to note) */
	if (pmap_gsi_walk(map->pmap, uaddr, &desc) != 0) {
		kr = arm_fast_fault(map->pmap, uaddr, prot, !(desc & ARM_PTE_AF), false);
		if (kr == KERN_SUCCESS) {
			return 0;
		}
	}
	if (!ml_get_interrupts_enabled() && startup_phase >= STARTUP_SUB_EARLY_BOOT) {
		return EFAULT;
	}
	if (kr != KERN_PROTECTION_FAILURE) {
		bool const was_recover = thread->recover;

		thread->recover = true;         /* (the VM does not throttle a copyio's fault) */
		kr = vm_fault(map, uaddr, prot, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0);
		thread->recover = was_recover;
		if (kr == KERN_SUCCESS) {
			return 0;
		}
	}
#if CONFIG_MAP_RANGES
	if (kr == KERN_INVALID_ADDRESS && vm_map_in_user_range_voids(map, uaddr, 1)) {
		kr = KERN_INVALID_GUARD_OBJECT_SLOT;
	}
#endif /* CONFIG_MAP_RANGES */
	if (kr == KERN_INVALID_GUARD_OBJECT_SLOT) {
		handle_kernel_guard_object_fault(uaddr, thread);
	}
	return EFAULT;
}

/*
 * The kernel's side of a piece of a copy, touched before the process's page is pinned: a fault there, which
 * may wait for the page, must not come with the pin held. (Written by an atomic add of nothing: a write
 * that changes no byte another thread may be writing. Volatile, which the compiler may not make a load of;
 * gsi_atomics.s's, which is ARMv8.1's STADDB where the processor has it.)
 */
static void
gsi_copy_touch(const char *kaddr, vm_size_t len, bool write)
{
	vm_offset_t p = (vm_offset_t)kaddr, end = (vm_offset_t)kaddr + len;

	while (p < end) {
		if (write) {
			(void)__atomic_fetch_add((volatile char *)p, 0, __ATOMIC_RELAXED);
		} else {
			(void)*(volatile const char *)p;
		}
		p = trunc_page(p) + PAGE_SIZE;
	}
}

/* the page of uaddr pinned for one access of the process's (pmap_gsi_pin()), or the fault's error */
static int
gsi_copy_pin(vm_map_t map, user_addr_t uaddr, bool write, vm_map_address_t *kvap, unsigned int *pinp)
{
	for (;;) {
		int err;

		*kvap = pmap_gsi_pin(map->pmap, uaddr, write, pinp);
		if (*kvap != 0) {
			return 0;
		}
		if ((err = gsi_copy_fault(map, uaddr, write)) != 0) {
			return err;
		}
	}
}

static int
gsi_copy(vm_map_t map, user_addr_t uaddr, char *kaddr, vm_size_t len, bool out)
{
	while (len > 0) {
		vm_size_t n = MIN(len, ARM_PGBYTES - (uaddr & ARM_PGMASK));
		vm_map_address_t kva;
		unsigned int pin;
		int err;

		gsi_copy_touch(kaddr, n, !out);
		if ((err = gsi_copy_pin(map, uaddr, out, &kva, &pin)) != 0) {
			return err;
		}
		if (out) {
			memcpy((void *)kva, kaddr, n);
		} else {
			memcpy(kaddr, (const void *)kva, n);
		}
		pmap_gsi_unpin(map->pmap, pin);
		uaddr += n;
		kaddr += n;
		len -= n;
	}
	return 0;
}

int
_bcopyin(const user_addr_t src, char *dst, vm_size_t len)
{
	if (gsi_kernel_address(src)) {
		return gsi_kcopy((const char *)src, dst, len);
	}
	return gsi_copy(current_thread()->map, src, dst, len, false);
}

int
_bcopyout(const char *src, user_addr_t dst, vm_size_t len)
{
	if (gsi_kernel_address(dst)) {
		return gsi_kcopy(src, (char *)dst, len);
	}
	return gsi_copy(current_thread()->map, dst, (char *)(uintptr_t)src, len, true);
}

/* the string with its NUL: 0, ENAMETOOLONG when max bytes have none (*actual = max), EFAULT */
int
_bcopyinstr(const user_addr_t src, char *dst, vm_size_t max, vm_size_t *actual)
{
	vm_map_t map = current_thread()->map;
	user_addr_t uaddr = src;
	vm_size_t done = 0;

	if (gsi_kernel_address(src)) {
		for (; done < max; done++) {
			if (gsi_kcopy((const char *)src + done, dst + done, 1) != 0) {
				*actual = done;
				return EFAULT;
			}
			if (dst[done] == '\0') {
				*actual = done + 1;
				return 0;
			}
		}
		*actual = done;
		return ENAMETOOLONG;
	}
	while (done < max) {
		vm_size_t n = MIN(max - done, ARM_PGBYTES - (uaddr & ARM_PGMASK));
		vm_map_address_t kva;
		unsigned int pin;
		int err;

		gsi_copy_touch(dst + done, n, true);
		if ((err = gsi_copy_pin(map, uaddr, false, &kva, &pin)) != 0) {
			*actual = done;
			return err;
		}
		for (vm_size_t i = 0; i < n; i++) {
			const char c = ((const char *)kva)[i];

			dst[done++] = c;
			if (c == '\0') {
				pmap_gsi_unpin(map->pmap, pin);
				*actual = done;
				return 0;
			}
		}
		pmap_gsi_unpin(map->pmap, pin);
		uaddr += n;
	}
	*actual = done;
	return ENAMETOOLONG;
}

/* (copyio.c has checked that these are aligned: one access of the memory each, as on a phone) */
int
_copyin_atomic32(const user_addr_t src, uint32_t *dst)
{
	vm_map_t map = current_thread()->map;
	vm_map_address_t kva;
	unsigned int pin;
	uint32_t v;
	int err;
	if (gsi_kernel_address(src)) {
		return gsi_kload32((const uint32_t *)src, dst);
	}

	if ((err = gsi_copy_pin(map, src, false, &kva, &pin)) != 0) {
		return err;
	}
	v = os_atomic_load((uint32_t *)kva, relaxed);
	pmap_gsi_unpin(map->pmap, pin);
	*dst = v;
	return 0;
}

int
_copyin_atomic64(const user_addr_t src, uint64_t *dst)
{
	vm_map_t map = current_thread()->map;
	vm_map_address_t kva;
	unsigned int pin;
	uint64_t v;
	int err;
	if (gsi_kernel_address(src)) {
		return gsi_kload64((const uint64_t *)src, dst);
	}

	if ((err = gsi_copy_pin(map, src, false, &kva, &pin)) != 0) {
		return err;
	}
	v = os_atomic_load((uint64_t *)kva, relaxed);
	pmap_gsi_unpin(map->pmap, pin);
	*dst = v;
	return 0;
}

/*
 * 0 after a wait for an event if the word is still value, ESTALE if it is not. The exclusive monitor is armed
 * on the page's physical address, which the process's stores reach as well: a store of the process's to it
 * ends the wait, as on a phone (and Linux's event stream, every 100 us, ends it anyway).
 */
int
_copyin_atomic32_wait_if_equals(const user_addr_t src, uint32_t value)
{
	vm_map_t map = current_thread()->map;
	vm_map_address_t kva;
	unsigned int pin;
	uint32_t v;
	int err;
	if (gsi_kernel_address(src)) {
		return gsi_kwait32_if_equals((const uint32_t *)src, value);
	}

	if ((err = gsi_copy_pin(map, src, false, &kva, &pin)) != 0) {
		return err;
	}
	__asm__ volatile ("ldxr %w0, [%1]" : "=r"(v) : "r"(kva) : "memory");
	if (v == value) {
		__asm__ volatile ("wfe" : : : "memory");
		err = 0;
	} else {
		err = ESTALE;
	}
	__asm__ volatile ("clrex" : : : "memory");
	pmap_gsi_unpin(map->pmap, pin);
	return err;
}

int
_copyout_atomic32(uint32_t u32, user_addr_t dst)
{
	vm_map_t map = current_thread()->map;
	vm_map_address_t kva;
	unsigned int pin;
	int err;
	if (gsi_kernel_address(dst)) {
		return gsi_kstore32(u32, (uint32_t *)dst);
	}

	if ((err = gsi_copy_pin(map, dst, true, &kva, &pin)) != 0) {
		return err;
	}
	os_atomic_store((uint32_t *)kva, u32, relaxed);
	pmap_gsi_unpin(map->pmap, pin);
	return 0;
}

int
_copyout_atomic64(uint64_t u64, user_addr_t dst)
{
	vm_map_t map = current_thread()->map;
	vm_map_address_t kva;
	unsigned int pin;
	int err;
	if (gsi_kernel_address(dst)) {
		return gsi_kstore64(u64, (uint64_t *)dst);
	}

	if ((err = gsi_copy_pin(map, dst, true, &kva, &pin)) != 0) {
		return err;
	}
	os_atomic_store((uint64_t *)kva, u64, relaxed);
	pmap_gsi_unpin(map->pmap, pin);
	return 0;
}

/*
 * The fixed top of a frame (16 bytes; 8 of an AArch32 process's), for a backtrace: of the kernel's stacks, or
 * of the current thread's process.
 */
int
copyinframe(vm_address_t frame_addr, char *frame_buf, boolean_t is64bit)
{
	const vm_size_t len = is64bit ? 16 : 8;

	if (frame_addr >= VM_MIN_KERNEL_ADDRESS) {
		if (!is64bit) {
			return EFAULT;
		}
		return gsi_kcopy((const char *)frame_addr, frame_buf, len);
	}
	if (is64bit && (frame_addr & ARM_TBI_USER_MASK)) {
		return EFAULT;
	}
	return gsi_copy(current_thread()->map, frame_addr, frame_buf, len, false);
}
