/*
 * Darwin GSI: the memory management unit and the caches (Documentation/gsi-internals.md).
 *
 * The page tables are the machine's pmap's own (osfmk/arm/pmap): ARMv8 descriptors in the kernel's memory, as
 * on a phone. What makes them the translation is the host's mappings of the memory file.
 *
 * The kernel's are in the launcher's process alone, which every thread of the kernel runs in, and they are
 * the tables themselves: the physical aperture and the static region, which the launcher maps for good, and
 * the kernel's virtual memory, which the pmap's every write of one of its descriptors maps at once
 * (gsi_kernel_pte(), from write_pte_fast()). So an access never misses, a signal's frame always has the kernel
 * stack it is pushed on, and the kernel's TLB has nothing to flush. A fault in the kernel is a real one: a
 * descriptor that is not valid, or does not allow the access.
 *
 * A process of the system's mappings are in that process alone (gsi_user.c), which runs nothing of the
 * kernel's: made on its faults from its pmap's tables, as a TLB's entries are, and taken away by the
 * invalidations of its ASID (arm64/tlb.h).
 */
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <kern/misc_protos.h>
#include <kern/thread.h>
#include <vm/pmap.h>
#include <arm/pmap.h>
#include <arm/cpu_data_internal.h>
#include <arm/caches_internal.h>
#include <arm64/proc_reg.h>
#include <arm64/tlb.h>
#include <mach-o/loader.h>
#include <libkern/kernel_mach_header.h>

#include "gsi_boot.h"
#include "gsi_linux.h"

extern vm_offset_t      static_memory_end;
extern struct gsi_boot  gsi_boot_info;
extern vm_offset_t      physmap_base, physmap_end;
extern pmap_paddr_t     pmap_gsi_walk(pmap_t pmap, vm_map_address_t va, uint64_t *descp);
extern pmap_t           current_pmap(void);

#define GSI_HOST_PAGE   4096ULL         /* (gsi_start() makes sure: the host's page is the hardware's here) */

/* --- the physical aperture ----------------------------------------------------------------- */

/* (arm_vm_init.c's: one linear map of all of the memory, which the launcher made) */
vm_map_address_t
phystokv(pmap_paddr_t pa)
{
	if (__improbable(pa < gPhysBase || pa - gPhysBase >= gPhysSize)) {
		panic("%s: illegal PA: 0x%llx; phys base 0x%llx, size 0x%llx", __func__,
		    (unsigned long long)pa, (unsigned long long)gPhysBase, (unsigned long long)gPhysSize);
	}
	return pa - gPhysBase + physmap_base;
}

vm_map_address_t
phystokv_range(pmap_paddr_t pa, vm_size_t *max_len)
{
	vm_map_address_t va = phystokv(pa);
	vm_size_t len = gPhysSize - (pa - gPhysBase);

	if (*max_len > len) {
		*max_len = len;
	}
	return va;
}

/* a page of the machine's memory in the aperture, or NULL for one that is not memory (the disks' I/O, gsi_disk.c) */
void *gsi_phys_page_kva(ppnum_t pn);
void *
gsi_phys_page_kva(ppnum_t pn)
{
	const pmap_paddr_t pa = ptoa_64(pn);

	if (pa < gPhysBase || pa - gPhysBase >= gPhysSize) {
		return NULL;
	}
	return (void *)(pa - gPhysBase + physmap_base);
}

vm_offset_t
ml_static_vtop(vm_offset_t va)
{
	if (va >= physmap_base && va < physmap_end) {
		return va - physmap_base + gPhysBase;
	}
	if (va >= gVirtBase && va - gVirtBase < gPhysSize) {
		return va - gVirtBase + gPhysBase;
	}
	panic("%s: illegal VA: %p; virt base 0x%llx, size 0x%llx", __func__,
	    (void *)va, (unsigned long long)gVirtBase, (unsigned long long)gPhysSize);
}

/* --- the walk ------------------------------------------------------------------------------ */

/* what the host's mapping of a page under the descriptor may do, for the kernel (EL1) and for a process (EL0) */
int
gsi_prot_el1(uint64_t desc)
{
	int prot = LNX_PROT_READ;

	if (!(desc & ARM_PTE_AF)) {
		return LNX_PROT_NONE;   /* (the access flag's fault: arm_fast_fault()'s to take) */
	}
	if ((desc & ARM_PTE_APMASK) == ARM_PTE_AP(AP_RWNA) || (desc & ARM_PTE_APMASK) == ARM_PTE_AP(AP_RWRW)) {
		prot |= LNX_PROT_WRITE;
	}
	if (!(desc & ARM_PTE_PNX)) {
		prot |= LNX_PROT_EXEC;
	}
	return prot;
}

int
gsi_prot_el0(uint64_t desc)
{
	int prot = LNX_PROT_READ;

	if (!(desc & ARM_PTE_AF)) {
		return LNX_PROT_NONE;
	}
	switch (desc & ARM_PTE_APMASK) {
	case ARM_PTE_AP(AP_RWRW):
		prot |= LNX_PROT_WRITE;
		break;
	case ARM_PTE_AP(AP_RORO):
		break;
	default:
		return LNX_PROT_NONE;   /* (the kernel's alone) */
	}
	if (!(desc & ARM_PTE_NX)) {
		prot |= LNX_PROT_EXEC;
	}
	return prot;
}

/* (AT S1E1R, S1E1W, S1E0R: the static region and the aperture are mapped for good) */
pmap_paddr_t
mmu_kvtop(vm_offset_t va)
{
	uint64_t desc;
	pmap_paddr_t pa;

	if (va >= physmap_base && va < physmap_end) {
		return va - physmap_base + gPhysBase;
	}
	if (va >= gVirtBase && va < static_memory_end) {
		return va - gVirtBase + gPhysBase;
	}
	pa = pmap_gsi_walk(kernel_pmap, va, &desc);
	return (pa != 0 && gsi_prot_el1(desc) != LNX_PROT_NONE) ? pa : 0;
}

/*
 * A fault of the kernel's at va, as the hardware would see it -- by the kernel's descriptor (the host's syndrome
 * is of the host's tables, which are not these): the fault's status, and the descriptor, if there is one.
 */
uint32_t
gsi_kernel_fsc(vm_map_address_t va, uint64_t *descp)
{
	*descp = 0;
	if (va < VM_MIN_KERNEL_ADDRESS || va > VM_MAX_KERNEL_ADDRESS || pmap_gsi_walk(kernel_pmap, va, descp) == 0) {
		*descp = 0;
		return FSC_TRANSLATION_FAULT_L3;
	}
	if (!(*descp & ARM_PTE_AF)) {
		return FSC_ACCESS_FLAG_FAULT_L3;
	}
	return FSC_PERMISSION_FAULT_L3;
}

pmap_paddr_t
mmu_kvtop_wpreflight(vm_offset_t va)
{
	uint64_t desc;
	pmap_paddr_t pa;

	if ((va >= physmap_base && va < physmap_end) || (va >= gVirtBase && va < static_memory_end)) {
		return mmu_kvtop(va);
	}
	pa = pmap_gsi_walk(kernel_pmap, va, &desc);
	return (pa != 0 && (gsi_prot_el1(desc) & LNX_PROT_WRITE)) ? pa : 0;
}

pmap_paddr_t
mmu_uvtop(vm_offset_t va)
{
	pmap_t pmap = current_pmap();
	uint64_t desc;
	pmap_paddr_t pa;

	if (pmap == NULL || pmap == kernel_pmap) {
		return 0;
	}
	pa = pmap_gsi_walk(pmap, va, &desc);
	return (pa != 0 && gsi_prot_el0(desc) != LNX_PROT_NONE) ? pa : 0;
}

/* (TTBR0_EL1: which process's tables a processor has; the user's half of the machine is gsi_user.c's) */
void
set_mmu_ttb(uint64_t ttb)
{
	getCpuDatap()->gsi_ttb = ttb;
}

/* --- the TLB ----------------------------------------------------------------------------- */

static void
gsi_map_none(uint64_t start, uint64_t end)
{
	/* (not munmap: the range stays the kernel's, which nothing else of the process's may be put in) */
	if (gsi_sys6(LNX_mmap, start, end - start, LNX_PROT_NONE,
	    LNX_MAP_PRIVATE | LNX_MAP_ANONYMOUS | LNX_MAP_FIXED | LNX_MAP_NORESERVE, -1, 0) != (long)start) {
		panic("gsi: unmapping 0x%llx-0x%llx", start, end);
	}
}

/*
 * A write of count consecutive descriptors of the kernel's, from va (write_pte_fast(): the hardware's pages of
 * one of the VM's), which map consecutive pages from the descriptor's: the host's mapping, as of now.
 */
void
gsi_kernel_pte(vm_map_address_t va, pt_entry_t pte, unsigned int count)
{
	const uint64_t len = (uint64_t)count * ARM_PGBYTES;
	int prot = LNX_PROT_NONE;

	if (va < static_memory_end || va + len > GSI_KERNEL_END) {
		panic("gsi: a descriptor of the kernel's for 0x%llx, outside its virtual memory", (uint64_t)va);
	}
	if ((pte & ARM_PTE_TYPE_VALID) == ARM_PTE_TYPE_VALID) {
		prot = gsi_prot_el1(pte);
	}
	if (prot == LNX_PROT_NONE) {
		gsi_map_none(va, va + len);
		return;
	}
	const pmap_paddr_t pa = pte & ARM_PTE_PAGE_MASK;
	/* (the framebuffer: memory of the file too, past the machine's -- boot_args' Video) */
	const bool fb = gsi_boot_info.fb_size != 0 && pa >= gsi_boot_info.fb_phys &&
	    pa + len <= gsi_boot_info.fb_phys + gsi_boot_info.fb_size;
	/* (the GPU's region: memory of its own file, gsi_gpu.h) */
	const bool gpu = gsi_boot_info.gpu_size != 0 && pa >= gsi_boot_info.gpu_phys &&
	    pa + len <= gsi_boot_info.gpu_phys + gsi_boot_info.gpu_size;
	/* (the display's memory: a dma-buf of Android's, gsi_boot.h's struct gsi_display) */
	const bool scan = gsi_boot_info.scanout_size != 0 && pa >= gsi_boot_info.scanout_phys &&
	    pa + len <= gsi_boot_info.scanout_phys + gsi_boot_info.scanout_size;
	if (!fb && !gpu && !scan && (pa < gPhysBase || pa - gPhysBase + len > gPhysSize)) {
		/* (no device's registers here: a machine of memory alone) */
		panic("gsi: a mapping of 0x%llx, not memory, at 0x%llx", (uint64_t)pa, (uint64_t)va);
	}
	if (gsi_sys6(LNX_mmap, va, len, prot, LNX_MAP_SHARED | LNX_MAP_FIXED, gpu ? GSI_FD_GPU : scan ? GSI_FD_SCANOUT : GSI_FD_RAM,
	    gpu ? pa - gsi_boot_info.gpu_phys : scan ? pa - gsi_boot_info.scanout_phys : pa - gPhysBase) != (long)va) {
		panic("gsi: mapping 0x%llx at 0x%llx", (uint64_t)pa, (uint64_t)va);
	}
}

/*
 * The processes' TLBs: a process's mappings are in its own process (gsi_user.c), which there is none of yet.
 * Until there is, a flush of the processes' half finds nothing to take away. (The kernel's half: nothing, ever.)
 */
static void
gsi_tlb_flush_user(uint64_t asid __unused, bool all_asids __unused, uint64_t start __unused, uint64_t end __unused)
{
}

void
gsi_tlb_flush_all(void)
{
	gsi_tlb_flush_user(0, true, 0, VM_MIN_KERNEL_ADDRESS);
}

void
gsi_tlb_flush_asid(uint64_t asid)
{
	gsi_tlb_flush_user(asid, false, 0, VM_MIN_KERNEL_ADDRESS);
}

void
gsi_tlb_flush_va(uint64_t asid, bool all_asids, uint64_t start, uint64_t end)
{
	if (start < VM_MIN_KERNEL_ADDRESS) {
		gsi_tlb_flush_user(asid, all_asids, start, MIN(end, VM_MIN_KERNEL_ADDRESS));
	}
}

/* --- the caches ---------------------------------------------------------------------------- */

/*
 * Coherent, as the host's are; what is left is the instruction cache's coherence with the data's, for code the
 * kernel writes, and the point of coherence for whoever reads the memory without the caches (a device, the
 * GPU). The instructions by address are a process's to use (SCTLR_EL1.UCI, UCT: Linux's, or its emulation of
 * them); by set and way there are none, nor any need on a machine whose caches the host keeps.
 */
#define GSI_CLINE       64ULL

#define GSI_CACHE_LOOP(insn, va, length) do { \
	uint64_t _a = (uint64_t)(va) & ~(GSI_CLINE - 1); \
	const uint64_t _e = (uint64_t)(va) + (uint64_t)(length); \
	for (; _a < _e; _a += GSI_CLINE) { \
	        __asm__ volatile (insn ", %0" : : "r"(_a) : "memory"); \
	} \
} while (0)

void
CleanPoC_DcacheRegion(vm_offset_t va, size_t length)
{
	GSI_CACHE_LOOP("dc cvac", va, length);
	__builtin_arm_dsb(DSB_SY);
}

void
CleanPoC_DcacheRegion_Force(vm_offset_t va, size_t length)
{
	CleanPoC_DcacheRegion(va, length);
}

void
CleanPoC_DcacheRegion_Force_nopreempt_nohid(vm_offset_t va, size_t length)
{
	CleanPoC_DcacheRegion(va, length);
}

void
CleanPoU_DcacheRegion(vm_offset_t va, size_t length)
{
	GSI_CACHE_LOOP("dc cvau", va, length);
	__builtin_arm_dsb(DSB_ISH);
}

void
FlushPoC_DcacheRegion(vm_offset_t va, size_t length)
{
	GSI_CACHE_LOOP("dc civac", va, length);
	__builtin_arm_dsb(DSB_SY);
}

void
InvalidatePoU_IcacheRegion(vm_offset_t va, size_t length)
{
	/* (the data's to the point of unification first: what invalidating the instructions is for) */
	CleanPoU_DcacheRegion(va, length);
	GSI_CACHE_LOOP("ic ivau", va, length);
	__builtin_arm_dsb(DSB_ISH);
	__builtin_arm_isb(ISB_SY);
}

void
CleanPoC_Dcache(void)
{
	__builtin_arm_dsb(DSB_SY);
}

void
CleanPoU_Dcache(void)
{
	__builtin_arm_dsb(DSB_ISH);
}

void
FlushPoC_Dcache(void)
{
	__builtin_arm_dsb(DSB_SY);
}

void
FlushPoU_Dcache(void)
{
	__builtin_arm_dsb(DSB_ISH);
}

void
InvalidatePoU_Icache(void)
{
	/* (the whole of it: an instruction of EL1's. The regions' are what the kernel's code uses for code) */
	__builtin_arm_dsb(DSB_ISH);
	__builtin_arm_isb(ISB_SY);
}

void
flush_dcache64(addr64_t addr, unsigned count, int phys)
{
	FlushPoC_DcacheRegion(phys ? phystokv((pmap_paddr_t)addr) : (vm_offset_t)addr, count);
}

void
invalidate_icache(vm_offset_t addr, unsigned cnt, int phys)
{
	InvalidatePoU_IcacheRegion(phys ? phystokv((pmap_paddr_t)addr) : addr, cnt);
}

void
invalidate_icache64(addr64_t addr, unsigned cnt, int phys)
{
	invalidate_icache((vm_offset_t)addr, cnt, phys);
}

/* (bzero_phys()'s and fillPage()'s: DC ZVA and non-temporal stores, the same to a machine without its own memory) */
void
fill32_dczva(addr64_t addr, vm_size_t length)
{
	bzero((void *)addr, length);
}

void
fill32_nt(addr64_t addr, vm_size_t length, uint32_t pattern)
{
	uint32_t *p = (uint32_t *)addr;

	for (vm_size_t i = 0; i < length / sizeof(uint32_t); i++) {
		p[i] = pattern;
	}
}

/* --- the kernel's own protections ---------------------------------------------------------- */

static void
gsi_segment(const char *name, vm_offset_t *startp, unsigned long *sizep)
{
	*startp = (vm_offset_t)getsegdatafromheader(&_mh_execute_header, name, sizep);
	if (*startp == 0) {
		*sizep = 0;
	}
}

bool
kernel_text_contains(vm_offset_t addr)
{
	static const char *const segs[] = { "__TEXT", "__TEXT_EXEC", "__DATA_CONST" };
	vm_offset_t start;
	unsigned long size;

	for (unsigned int i = 0; i < sizeof(segs) / sizeof(segs[0]); i++) {
		gsi_segment(segs[i], &start, &size);
		if (addr >= start && addr - start < size) {
			return true;
		}
	}
	return false;
}

static void
gsi_protect(const char *seg, int prot)
{
	vm_offset_t start;
	unsigned long size;

	gsi_segment(seg, &start, &size);
	if (size != 0 && gsi_sys3(LNX_mprotect, start, size, prot) != 0) {
		panic("gsi: mprotect of %s", seg);
	}
}

/*
 * The static region's protections, as arm_vm_init() and arm_vm_prot_finalize() leave the kernel's segments:
 * the launcher maps the image writable, which the static ifs' patching wants until here. (The memory before
 * the image, the low globals' page, the launcher leaves alone: it stays the kernel's.)
 */
void
arm_vm_prot_finalize(boot_args *args __unused)
{
	gsi_protect("__TEXT", LNX_PROT_READ);
	gsi_protect("__TEXT_EXEC", LNX_PROT_READ | LNX_PROT_EXEC);
	gsi_protect("__DATA_CONST", LNX_PROT_READ);
}

/* ml_static_protect()'s, in the GSI: the host's protections, which are the static region's TLB */
kern_return_t
gsi_static_protect(vm_offset_t vaddr, vm_size_t size, vm_prot_t prot)
{
	int lprot = LNX_PROT_READ;

	if (prot & VM_PROT_WRITE) {
		lprot |= LNX_PROT_WRITE;
	}
	if (prot & VM_PROT_EXECUTE) {
		lprot |= LNX_PROT_EXEC;
	}
	/* (the static region and the aperture are the launcher's mappings, protected as they are; the rest, the tables') */
	if (!(vaddr >= gVirtBase && vaddr + size <= static_memory_end) &&
	    !(vaddr >= physmap_base && vaddr + size <= physmap_end)) {
		return KERN_FAILURE;
	}
	return gsi_sys3(LNX_mprotect, vaddr, size, lprot) == 0 ? KERN_SUCCESS : KERN_FAILURE;
}
