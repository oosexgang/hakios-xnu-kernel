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
#include <sys/board/vm.h>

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

static void
memory_report(void)
{
	char line[256];

	darwin_memory_line(line, sizeof(line));
	printf("%s", line);
	darwin_memory_volatile("");
	darwin_adreno_minute();                /* (and how warm the GPU is, if it is in use) */
	{
		/* (the addresses drivers' buffers come from: with them gone no memory helps, vm_kern.c) */
		extern void darwin_kmem_use(uint32_t *private_mb, uint32_t *shared_mb, uint32_t *of_mb);
		uint32_t own = 0, shared = 0, of = 0;

		darwin_kmem_use(&own, &shared, &of);
		darwin_tl("memory: addresses for buffers: %u and %u of %u MB each\n", own, shared, of);
	}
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
		darwin_memory_short(MEMORY_REPORT_BEATS * HV_WDT_PET_SECONDS);   /* (at most once a report's time) */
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
