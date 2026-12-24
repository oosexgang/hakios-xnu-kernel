/*
 * Darwin GSI: the kernel's start in a Linux process (Documentation/gsi-internals.md). The launcher has made the
 * memory (a memfd mapped twice: the static region at gVirtBase, all of it at the physical aperture), loaded the
 * image into it, written boot_args and the device tree after it as the Darwin loader does on a phone, and calls
 * gsi_start() on its main thread. What follows is arm_init()'s order (osfmk/arm/arm_init.c) without the
 * machine's registers, and arm_vm_init()'s accounts of the memory without its page tables.
 */
#include <debug.h>
#include <kern/misc_protos.h>
#include <kern/thread.h>
#include <kern/timer_queue.h>
#include <kern/processor.h>
#include <kern/startup.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <prng/random.h>
#include <machine/machine_routines.h>
#include <pexpert/arm64/boot.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <arm64/proc_reg.h>
#include <arm/pmap.h>
#include <arm/cpu_internal.h>
#include <arm/cpu_data_internal.h>
#include <arm/misc_protos.h>
#include <arm/machine_cpu.h>
#include <arm/rtclock.h>
#include <vm/vm_map.h>
#include <libkern/kernel_mach_header.h>
#include <libkern/stack_protector.h>
#include <console/serial_protos.h>
#include <arm64/psci_smp.h>
#include <arm64/tlb.h>

#include "gsi_boot.h"
#include "gsi_linux.h"

extern void vm_set_page_size(void);    /* (vm/vm_page_internal.h's) */

extern int      serial_init(void);
extern vm_offset_t intstack_top;
extern vm_offset_t excepstack_top;
extern int      disableConsoleOutput;
extern uint64_t xcall_ack_timeout_abstime;
extern uint64_t gDramBase, gDramSize;
extern ppnum_t  pmap_first_pnum;
extern bool     serial_console_enabled;
extern unsigned int page_shift_user32;
extern int      PAGE_SHIFT_CONST;

extern vm_offset_t gVirtBase, gPhysBase, gPhysSize;
extern vm_offset_t physmap_base, physmap_end, static_memory_end;
extern pmap_paddr_t avail_start, avail_end, first_avail;
extern vm_offset_t segTEXTEXECB, segLINKB, segLOWESTTEXT, segPRELINKTEXTB;
extern unsigned long segSizeTEXTEXEC, segSizePRELINKTEXT;
extern vm_offset_t vm_kernel_slide, vm_kernel_slid_base, vm_kernel_slid_top, vm_kernel_stext, vm_kext_base;
extern pmap_paddr_t arm_vm_kernelcache_phys_start, arm_vm_kernelcache_phys_end;

extern void pmap_bootstrap(vm_offset_t vstart);
extern void gsi_traps_init(void);
extern void gsi_traps_early(void);

/* what the launcher said, kept */
struct gsi_boot gsi_boot_info;

boot_args       const_boot_args;
boot_args       *BootArgs;

#define XCALL_ACK_TIMEOUT_NS ((uint64_t) 6000000000)

/* --- the console before there is one ----------------------------------------------------- */

void gsi_console_flush(void);
bool gsi_console_input(void);

void
gsi_early_puts(const char *s)
{
	size_t n = 0;

	while (s[n]) {
		n++;
	}
	gsi_console_flush();
	gsi_sys3(LNX_write, GSI_FD_LOG, s, n);
}

void
gsi_early_hex(const char *what, uint64_t v)
{
	char buf[19] = "0x";

	for (int i = 0; i < 16; i++) {
		buf[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 0xf];
	}
	buf[18] = 0;
	gsi_early_puts("gsi: ");
	gsi_early_puts(what);
	gsi_early_puts(" ");
	gsi_early_puts(buf);
	gsi_early_puts("\n");
}

void
gsi_die(const char *why)
{
	gsi_early_puts("gsi: ");
	gsi_early_puts(why);
	gsi_early_puts("\n");
	gsi_sys1(LNX_exit_group, 70);
	__builtin_unreachable();
}

/* --- the memory --------------------------------------------------------------------------- */

/*
 * arm_vm_init()'s accounts: the memory's size and where it is, the image's segments, what is free; and the
 * kernel's page tables, as far as its pmap wants them made before it can make them itself. The static region
 * (the image, the device tree, boot_args) and the physical aperture need none: they are the launcher's
 * mappings of the memory file, for good (gsi_mmu.c). The kernel's own virtual memory starts after the static
 * region.
 */
#define ARM_DYNAMIC_TABLE_XN (ARM_TTE_TABLE_PXN | ARM_TTE_TABLE_XN)       /* (arm_vm_init.c's) */

static vm_offset_t
gsi_alloc_ptpage(void)
{
	vm_offset_t va = phystokv(avail_start);

	avail_start += ARM_PGBYTES;
	bzero((void *)va, ARM_PGBYTES);
	return va;
}

static tt_entry_t *
gsi_l1e(vm_map_address_t va)
{
	return &cpu_tte[(va & ARM_TT_L1_INDEX_MASK) >> ARM_TT_L1_SHIFT];
}

/* (arm_vm_init()'s init_ptpages(): a level 2 table for every level 1 entry of the range) */
static void
gsi_init_l2(vm_map_address_t start, vm_map_address_t end)
{
	for (vm_map_address_t va = start & ~ARM_TT_L1_OFFMASK; va < end; va += ARM_TT_L1_SIZE) {
		tt_entry_t *l1 = gsi_l1e(va);
		if (*l1 == ARM_TTE_EMPTY) {
			*l1 = (ml_static_vtop(gsi_alloc_ptpage()) & ARM_TTE_TABLE_MASK) | ARM_TTE_TYPE_TABLE | ARM_TTE_VALID |
			    ARM_DYNAMIC_TABLE_XN | ARM_TTE_TABLE_AP(ARM_TTE_TABLE_AP_USER_NA);
		}
	}
}

/* (and its level 3 tables for what is mapped before the VM can give the pmap a page: once pmap_bootstrap() ran) */
static void
gsi_init_l3(vm_map_address_t start, vm_map_address_t end)
{
	for (vm_map_address_t va = start & ~ARM_TT_L2_OFFMASK; va < end; va += ARM_TT_L2_SIZE) {
		tt_entry_t *l2 = (tt_entry_t *)phystokv(*gsi_l1e(va) & ARM_TTE_TABLE_MASK) +
		    ((va & ARM_TT_L2_INDEX_MASK) >> ARM_TT_L2_SHIFT);
		if (*l2 == ARM_TTE_EMPTY) {
			pt_entry_t *ptp = (pt_entry_t *)gsi_alloc_ptpage();
			pmap_init_pte_page(kernel_pmap, ptp, va, 3, TRUE);
			*l2 = (ml_static_vtop((vm_offset_t)ptp) & ARM_TTE_TABLE_MASK) | ARM_TTE_TYPE_TABLE | ARM_TTE_VALID |
			    ARM_DYNAMIC_TABLE_XN;
		}
	}
}

static void
gsi_vm_init(uint64_t memory_size, boot_args *args)
{
	unsigned long size;

	gVirtBase = args->virtBase;
	gPhysBase = args->physBase;
	gPhysSize = mem_size = ((gPhysBase + args->memSize) & ~PAGE_MASK) - gPhysBase;
	mem_actual = args->memSizeActual ? args->memSizeActual : mem_size;
	if (memory_size != 0 && mem_size > memory_size) {
		mem_size = memory_size;
		max_mem_actual = memory_size;
	} else {
		max_mem_actual = mem_actual;
	}
	physmap_base = gsi_boot_info.physmap_base;
	physmap_end = physmap_base + gPhysSize;

	segTEXTEXECB = (vm_offset_t)getsegdatafromheader(&_mh_execute_header, "__TEXT_EXEC", &size);
	segSizeTEXTEXEC = size;
	segLINKB = (vm_offset_t)getsegdatafromheader(&_mh_execute_header, "__LINKEDIT", &size);
	segPRELINKTEXTB = (vm_offset_t)getsegdatafromheader(&_mh_execute_header, "__PRELINK_TEXT", &size);
	segSizePRELINKTEXT = size;
	vm_kext_base = segPRELINKTEXTB;

	vm_offset_t text = (vm_offset_t)getsegdatafromheader(&_mh_execute_header, "__TEXT", &size);
	segLOWESTTEXT = text;
	vm_kernel_stext = text;
	vm_kernel_slide = 0;
	vm_kernel_slid_base = text;
	vm_kernel_slid_top = (vm_offset_t)getlastaddr(&_mh_execute_header);

	/*
	 * (arm_vm_init()'s: page_size, page_mask and page_shift, the variables, which IOKit reads where the rest reads
	 * PAGE_SIZE. Left 0 here, every page-aligned IOBufferMemoryDescriptor was taken for one "aligned past a page" and
	 * made physically contiguous -- a full-screen IOSurface found no 6 MB in one piece once the memory was used, and
	 * backboardd's surfaces failed by the thousand -- and an IOMemoryDescriptor of memory not aligned to a page, a
	 * process's buffer, was counted a page short, its offset in its first page taken for 0.)
	 */
	vm_set_page_size();

	static_memory_end = round_page(gVirtBase + (args->topOfKernelData - gPhysBase));
	arm_vm_kernelcache_phys_start = gPhysBase + (text - gVirtBase);
	arm_vm_kernelcache_phys_end = gPhysBase + (round_page(vm_kernel_slid_top) - gVirtBase);

	first_avail = avail_start = round_page(args->topOfKernelData);
	avail_end = gPhysBase + mem_size;

	/* (TTBR1_EL1's, which no processor has: the kernel's pmap's root) */
	cpu_tte = (tt_entry_t *)gsi_alloc_ptpage();
	cpu_ttep = ml_static_vtop((vm_offset_t)cpu_tte);
	gsi_init_l2(static_memory_end, VM_MAX_KERNEL_ADDRESS);

	sane_size = mem_size - (avail_start - gPhysBase);
	max_mem = mem_size;

	pmap_bootstrap(static_memory_end);

	/* (arm_vm_init()'s: the early allocations' -- 2 MB, and 10 MB a 256 MB of memory -- and the CPUs' copy windows') */
	disable_preemption();
	gsi_init_l3(static_memory_end, static_memory_end + ((2 + ((mem_size + 0x0FFFFFFF) >> 28) * 10) << 20));
	gsi_init_l3((VM_MAX_KERNEL_ADDRESS & CPUWINDOWS_BASE_MASK) - PE_EARLY_BOOT_VA, VM_MAX_KERNEL_ADDRESS);
	avail_start = round_page(avail_start);
	first_avail = avail_start;
	enable_preemption();
}

/* --- the start ------------------------------------------------------------------------------ */

void gsi_start(struct gsi_boot *ub) __attribute__((noreturn));
extern uint8_t __aarch64_have_lse_atomics;      /* gsi_atomics.s */

void
gsi_start(struct gsi_boot *ub)
{
	unsigned int    maxmem;
	uint32_t        memsize;
	uint64_t        xmaxmem;
	thread_t        thread;
	DTEntry         chosen = NULL;
	unsigned int    dt_entry_size = 0;
	boot_args       *args;

	/* (the launcher's thread pointer, Bionic's: not a thread of the kernel's) */
	__asm__ volatile ("msr TPIDR_EL0, xzr");
	if (ub->magic != GSI_BOOT_MAGIC) {
		gsi_die("the launcher is not this kernel's (GSI_BOOT_MAGIC)");
	}
	gsi_boot_info = *ub;
	gsi_traps_early();
	/* (the kernel's atomics take ARMv8.1's instructions from here on where the processors have them, gsi_atomics.s) */
	__aarch64_have_lse_atomics = (ub->hwcap & GSI_HWCAP_ATOMICS) != 0;
	gsi_early_puts("gsi: the kernel starts\n");
	if (ub->host_page_size != ARM_PGBYTES) {
		/* (the host's mappings are the TLB's entries: one of them per page of the tables', gsi_mmu.c) */
		gsi_early_hex("the host's page", ub->host_page_size);
		gsi_die("the GSI wants the host's page to be the machine's (4 KB)");
	}

	args = (boot_args *)ub->boot_args;
	/* (the code's static_if keys, set from the boot's arguments: its text is still writable, the launcher's) */
	static_if_init(args->CommandLine);
	const_boot_args = *args;
	BootArgs = args = &const_boot_args;

	cpu_data_init(&BootCpuData);
	PE_init_platform(FALSE, args);
	gsi_early_puts("gsi: past PE_init_platform\n");

	/* the VM's page: 16 KB above 1 GB of memory, as on the phones (arm_init.c) */
	PAGE_SHIFT_CONST = args->memSize > 1ULL * 1024 * 1024 * 1024 ? PAGE_MAX_SHIFT : ARM_PGSHIFT;
	page_shift_user32 = PAGE_MAX_SHIFT;

	ml_parse_cpu_topology();
	boot_cpu_id = ml_get_boot_cpu_number();
	BootCpuData.cpu_number = (unsigned short)boot_cpu_id;
	BootCpuData.intstack_top = (vm_offset_t)&intstack_top;
	BootCpuData.istackptr = &intstack_top;
	BootCpuData.excepstack_top = (vm_offset_t)&excepstack_top;
	BootCpuData.excepstackptr = &excepstack_top;
	CpuDataEntries[boot_cpu_id].cpu_data_vaddr = &BootCpuData;
	CpuDataEntries[boot_cpu_id].cpu_data_paddr = (void *)((uintptr_t)args->physBase +
	    ((uintptr_t)&BootCpuData - (uintptr_t)args->virtBase));

	thread = thread_bootstrap();
	thread->machine.CpuDatap = &BootCpuData;
	thread->machine.pcpu_data_base_and_cpu_number = ml_make_pcpu_base_and_cpu_number(0, BootCpuData.cpu_number);
	machine_set_current_thread(thread);
	thread->machine.preemption_count = 0;
	gsi_early_puts("gsi: the first thread\n");

	cpu_bootstrap();
	rtclock_early_init();
	kernel_startup_bootstrap();
	gsi_early_puts("gsi: past kernel_startup_bootstrap\n");
	timer_call_init();
	cpu_init();
	processor_bootstrap();

	/* maxmem=MB: at most so much memory used, as in any XNU (xmaxmem); without it, as much as hw.memsize says */
	if (PE_parse_boot_argn("maxmem", &maxmem, sizeof(maxmem))) {
		xmaxmem = (uint64_t)maxmem * (1024 * 1024);
	} else if (PE_get_default("hw.memsize", &memsize, sizeof(memsize))) {
		xmaxmem = (uint64_t)memsize;
	} else {
		xmaxmem = 0;
	}
	nanoseconds_to_absolutetime(XCALL_ACK_TIMEOUT_NS, &xcall_ack_timeout_abstime);

	unsigned long const *dram_base;
	unsigned long const *dram_size;
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "dram-base", (void const **)&dram_base, &dt_entry_size) != kSuccess ||
	    SecureDTGetProperty(chosen, "dram-size", (void const **)&dram_size, &dt_entry_size) != kSuccess) {
		gsi_die("no /chosen dram-base and dram-size in the device tree");
	}
	gDramBase = *dram_base;
	gDramSize = *dram_size;
	pmap_first_pnum = (ppnum_t)atop(gDramBase);

	gsi_vm_init(xmaxmem, args);
	gsi_early_puts("gsi: past gsi_vm_init\n");

	const unsigned int serial_exists = serial_init();
	kernel_startup_initialize_upto(STARTUP_SUB_KPRINTF);
	kprintf("kprintf initialized\n");
	/* the console is the launcher's own output and input, there on every host: a serial console unless serial= says not */
	serialmode = SERIALMODE_OUTPUT | (gsi_console_input() ? SERIALMODE_INPUT : 0);
	if (PE_parse_boot_argn("serial", &serialmode, sizeof(serialmode))) {
		disable_iolog_serial_output = (serialmode & SERIALMODE_NO_IOLOG) != 0;
	}
	if ((serialmode & SERIALMODE_OUTPUT) && serial_exists) {
		serial_console_enabled = true;
		(void)switch_to_serial_console();
		disableConsoleOutput = FALSE;
	}
	PE_create_console();
	PE_init_printf(FALSE);

	cpu_machine_idle_init(TRUE);
	PE_init_platform(TRUE, &BootCpuData);
	cpu_timebase_init(TRUE);
	PE_init_cpu();
	gsi_traps_init();

	__stack_chk_guard = (unsigned long)early_random();
	__stack_chk_guard &= ~(0xFFULL << 8);
	kprintf("gsi: machine_startup\n");
	machine_startup(args);
	gsi_die("machine_startup returned");
}

/*
 * A processor other than the boot processor, on the thread psci_smp_start_cpu() (gsi_smp.c) made for it: what
 * arm_init_cpu() does (osfmk/arm/arm_init.c) for a core out of reset, in its order, without the machine.
 */
extern void gsi_first_thread(thread_t thread);
extern void kptimer_curcpu_up(void);

void
gsi_start_cpu(cpu_data_t *cdp)
{
	__asm__ volatile ("msr TPIDR_EL0, xzr");        /* (the thread that cloned this one's, until the first thread's) */
	os_atomic_andnot(&cdp->cpu_flags, SleepState, relaxed);
	gsi_first_thread(cdp->cpu_active_thread);
	psci_smp_cpu_reached(PSCI_SMP_CPU_IN_KERNEL);

	wfe_timeout_init();
	pmap_clear_user_ttb();
	flush_mmu_tlb();
	cpu_machine_idle_init(FALSE);
	cpu_init();
	cpu_timebase_init(FALSE);
#if KPERF
	kptimer_curcpu_up();
#endif /* KPERF */
	PE_init_cpu();
	cdp->rtcPop = EndOfAllTime;
	timer_resync_deadlines();

	if (processor_should_kprintf(PERCPU_GET_RELATIVE(processor, cpu_data, cdp), true)) {
		kprintf("gsi_start_cpu(): cpu %d online\n", cdp->cpu_number);
	}
	secondary_cpu_main(NULL);
	gsi_die("secondary_cpu_main returned");
}

/*
 * Where the memory is, in the log, as a phone's loader heartbeat has its kernel say it (arm64/loader_return.c, which
 * this machine does not build): the line every minute, and once memory is short, at once (looked at every second) and
 * at most every GSI_MEMORY_SHORT_GAP seconds, with what each of the GPU's programs holds (vm_bsd.c).
 */
#define GSI_MEMORY_EVERY        60
#define GSI_MEMORY_SHORT_GAP    10

extern void darwin_memory_line(char *buf, size_t len);
extern void darwin_memory_volatile(const char *when);
extern void darwin_memory_short(uint32_t gap);

static thread_call_t gsi_memory_call;

static void
gsi_memory_look(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	static uint32_t seconds;
	uint64_t deadline;

	if (++seconds % GSI_MEMORY_EVERY == 0) {
		char line[256];

		darwin_memory_line(line, sizeof(line));
		printf("%s", line);
		darwin_memory_volatile("");
	} else {
		darwin_memory_short(GSI_MEMORY_SHORT_GAP);
	}
	clock_interval_to_deadline(1, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(gsi_memory_call, deadline);
}

__startup_func
static void
gsi_memory_init(void)
{
	uint64_t deadline;

	gsi_memory_call = thread_call_allocate_with_options(gsi_memory_look, NULL, THREAD_CALL_PRIORITY_KERNEL, 0);
	clock_interval_to_deadline(1, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(gsi_memory_call, deadline);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, gsi_memory_init);
