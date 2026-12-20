/*
 * The kernel's heartbeat: every ten seconds the hypervisor's watchdog is fed, a loader that watches from another core is
 * shown that the kernel lives, and, once a minute or when it runs short, a line says where the memory is.
 */
#include <mach/mach_types.h>
#include <machine/atomic.h>
#include <kern/clock.h>
#include <kern/startup.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <sys/board/cpu.h>
#include <sys/board/gpu.h>
#include <sys/board/loader.h>
#include <sys/board/services.h>
#include <sys/board/vm.h>
#include <vm/vm_page.h>
#include <vm/vm_compressor_xnu.h>  /* xnu-12377 split */

/*
 * boot-arg hv_wdt_pet=1: the loader has armed the Qualcomm hypervisor's
 * virtual watchdog (it resets the phone when a kernel hangs, so that test
 * runs need nobody at the device). Its timeout is at most 65 seconds; feed
 * it from a timer so that a healthy kernel can run for as long as it likes.
 */
#define VIRT_WDT_PET            0x86000007u
#define HV_WDT_PET_SECONDS      10

static thread_call_t hv_wdt_call;
static uint32_t hv_wdt_enabled;
static uint64_t beats;                  /* how many so far */

#define MEMORY_REPORT_BEATS     6               /* a line about memory every so many heartbeats */

extern unsigned int memorystatus_available_pages;
/* xnu-12377 keeps the jetsam thresholds behind these; the old memorystatus_available_pages_critical
 * names are only this port's stand-ins for the closed KernelSupport library and stay 0. */
extern uint32_t memorystatus_get_idle_exit_page_shortage_threshold(void);
extern uint32_t memorystatus_get_critical_page_shortage_threshold(void);
extern uint32_t c_segment_pages_compressed;

/*
 * Where the memory is, in megabytes: for reading a session's log afterwards. "available" is what
 * the kernel's own count says (free and file-backed): below the first threshold it kills idle
 * daemons, and once none is left and it is below the second, whatever is next in line -- the
 * window server included.
 */
static void
memory_line(char *buf, size_t len)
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
static void
memory_volatile_surfaces(const char *when)
{
	uint32_t idle, marked;
	uint64_t idle_bytes, marked_bytes;

	MiniIOSurfaceVolatile(&idle, &idle_bytes, &marked, &marked_bytes);
	if (marked != 0) {
		printf("memory: %u surfaces marked volatile, %u MB, still wired; %u of them idle, %u MB%s\n", marked,
		    (unsigned int)(marked_bytes >> 20), idle, (unsigned int)(idle_bytes >> 20), when);
	}
}

static void
memory_report(void)
{
	char line[256];

	memory_line(line, sizeof(line));
	printf("%s", line);
	memory_volatile_surfaces("");
	darwin_adreno_minute();                /* (and how warm the GPU is, if it is in use) */
	{
		/* (the addresses drivers' buffers come from: with them gone no memory helps, vm_kern.c) */
		extern void darwin_kmem_use(uint32_t *private_mb, uint32_t *shared_mb, uint32_t *of_mb);
		uint32_t own = 0, shared = 0, of = 0;

		darwin_kmem_use(&own, &shared, &of);
		darwin_tl("memory: addresses for buffers: %u and %u of %u MB each\n", own, shared, of);
	}
}

/*
 * Memory short between two reports: below the first threshold, where the kernel starts killing idle daemons. The memory
 * line and the volatile surfaces then, at once, at most once a report's time, so that a session that thrashes shows what
 * was held when it did.
 */
static void
memory_short(void)
{
	static uint64_t said_at;
	char line[256];

	/* (0 available: not counted yet, early in the boot) */
	if (memorystatus_available_pages == 0 || memorystatus_available_pages >= memorystatus_get_idle_exit_page_shortage_threshold() ||
	    (said_at != 0 && beats - said_at < MEMORY_REPORT_BEATS)) {
		return;
	}
	said_at = beats;
	memory_line(line, sizeof(line));
	printf("memory short: %s", line);
	memory_volatile_surfaces(" (memory short)");
}

#ifndef hv_wdt_feed_smc                 /* (a test has no hypervisor: it counts) */
static void
hv_wdt_feed_smc(void)
{
	register uint64_t x0 __asm__("x0") = VIRT_WDT_PET;
	register uint64_t x1 __asm__("x1") = 0;
	register uint64_t x2 __asm__("x2") = 0;
	register uint64_t x3 __asm__("x3") = 0;

	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
	    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
}
#endif

static void
hv_wdt_feed(void)
{
	if (hv_wdt_enabled) {
		hv_wdt_feed_smc();
	}
}

/*
 * For the boot processor while the system sleeps (psci_smp_sleep_boot_cpu()), when no thread call runs: the watchdog fed
 * and the heartbeat raised (FEED), as hv_wdt_pet() does, so that neither the hypervisor nor a watching loader takes a
 * sleeping kernel for a hung one. Says whether the host has asked for the run to end: the system wakes for that.
 */
bool
darwin_sleep_alive(bool feed)
{
	if (feed) {
		hv_wdt_feed();
		beats = loader_beat();
	}
	return loader_stop_asked();
}

/* Every HV_WDT_PET_SECONDS: feed the watchdog if there is one, and show any watching loader a sign of life. */
static void
hv_wdt_pet(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t deadline;

	hv_wdt_feed();
	beats = loader_beat();
	if (beats % MEMORY_REPORT_BEATS == 0) {
		memory_report();
	} else {
		memory_short();
	}
#if HAS_STD_PAC
	if (beats == 1) {
		extern void darwin_pac_key_report(const char *where);
		darwin_pac_key_report("first heartbeat");
	}
#endif

	clock_interval_to_deadline(HV_WDT_PET_SECONDS, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(hv_wdt_call, deadline);
}

__startup_func
static void
hv_wdt_pet_init(void)
{
	PE_parse_boot_argn("hv_wdt_pet", &hv_wdt_enabled, sizeof(hv_wdt_enabled));
	hv_wdt_call = thread_call_allocate(hv_wdt_pet, NULL);
	hv_wdt_pet(NULL, NULL);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hv_wdt_pet_init);
