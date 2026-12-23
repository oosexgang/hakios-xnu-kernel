/*
 * The kernel's heartbeat (arch/arm64/kernel/heartbeat.c) and the lines about memory it says (arch/arm64/kernel/vm_bsd.c),
 * compiled as they are: when the watchdog is fed, when a line about memory is said, and what a sleeping kernel does of
 * it. The timer and the clock are the test's: the timer goes off when the test says so, ten seconds after the last.
 *
 *   heartbeat_test SCENARIO         one scenario a process
 */
#include "fakekernel.h"
#include <stdatomic.h>
#include <sys/board/loader.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* the kernel's counts, in pages */
unsigned int vm_page_free_count = 1000, vm_page_pageable_external_count = 2000, vm_page_pageable_internal_count = 3000,
    vm_page_wire_count = 4000;
unsigned int memorystatus_available_pages = 10000;
uint32_t c_segment_pages_compressed = 500;
_Atomic uint64_t ramfs_pages_in_use;
#define VM_PAGE_COMPRESSOR_COUNT        600u
uint32_t memorystatus_get_idle_exit_page_shortage_threshold(void) { return 5000; }
uint32_t memorystatus_get_critical_page_shortage_threshold(void) { return 1500; }

/* what the report asks of others */
static uint32_t marked;
void MiniIOSurfaceUsage(uint32_t *count, uint64_t *bytes) { *count = 7, *bytes = 64ull << 20; }
void
MiniIOSurfaceVolatile(uint32_t *idle, uint64_t *idle_bytes, uint32_t *all, uint64_t *all_bytes)
{
	*idle = marked / 2, *idle_bytes = (uint64_t)*idle << 20, *all = marked, *all_bytes = (uint64_t)marked << 20;
}
static unsigned gpu_asked;
void darwin_adreno_minute(void) { gpu_asked++; }
void darwin_kmem_use(uint32_t *own, uint32_t *shared, uint32_t *of) { *own = 1, *shared = 2, *of = 3; }
void darwin_tl(const char *format, ...) { (void)format; }
int darwin_gpu_memory_report(char *out, size_t room) { return snprintf(out, room, "backboardd: 90 MB\nSpringBoard: 40 MB\n"); }

/* the thread and the task that ask (vm_bsd.c) */
static struct { unsigned options; } the_thread;
static struct { uint32_t task_shared_region_slide; } the_task = { 0x1234000 };
#define current_thread()                (&the_thread)
#define current_task()                  (&the_task)
#define TH_OPT_VMPRIV                   0x200
static uint64_t the_time;                 /* the kernel's clock, nanoseconds */
#define mach_absolute_time()            the_time
#define nanoseconds_to_absolutetime(nanoseconds, result) (*(result) = (nanoseconds))

/* the loader's side */
static uint64_t shown;
static bool stop;
uint64_t loader_beat(void) { return ++shown; }
bool loader_stop_asked(void) { return stop; }

/* the console, and the timer */
static char said[8192];
static int
console_printf(const char *format, ...)
{
	const size_t at = strlen(said);
	va_list list;
	int n;

	va_start(list, format);
	n = vsnprintf(said + at, sizeof(said) - at, format, list);
	va_end(list);
	return n;
}
static thread_call_func_t the_timer;
static void timer(thread_call_param_t p0, thread_call_param_t p1) { the_time += 10 * NSEC_PER_SEC; the_timer(p0, p1); }
static unsigned entered;
static uint64_t wanted;
static thread_call_t test_allocate(thread_call_func_t function, thread_call_param_t p0) { (void)p0; the_timer = function; return (thread_call_t)&the_timer; }
static void test_enter(thread_call_t call, uint64_t deadline) { (void)call; entered++, wanted = deadline; }
static void test_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline) { *deadline = (uint64_t)interval * scale; }
#define thread_call_allocate            test_allocate
#define thread_call_enter_delayed       test_enter
#define clock_interval_to_deadline      test_deadline
#define printf                          console_printf
#define STARTUP(phase, rank, function)
#define __startup_func
#undef os_atomic_load
#undef os_atomic_store
#undef os_atomic_xchg
/* (of an _Atomic, which the fake kernel's are not for) */
#define os_atomic_load(pointer, order)  (*(pointer))
#define os_atomic_store(pointer, value, order) atomic_store((pointer), (value))
#define os_atomic_xchg(pointer, value, order) atomic_exchange((pointer), (value))
static unsigned fed;
#define hv_wdt_feed_smc()               (fed++)
#include "../arch/arm64/kernel/vm_bsd.c"
#include "../arch/arm64/kernel/heartbeat.c"
#undef printf

static unsigned
times(const char *text)
{
	unsigned n = 0;

	for (const char *at = said; (at = strstr(at, text)) != NULL; at++) {
		n++;
	}
	return n;
}

/* every ten seconds, for ever; the watchdog only when the loader has armed it; memory once a minute */
static void
beating(void)
{
	boot_args = "hv_wdt_pet=1";
	hv_wdt_pet_init();
	CHECK(shown == 1 && entered == 1 && wanted == 10 * NSEC_PER_SEC, "%llu beats, %u timers, %llu ns", (unsigned long long)shown, entered,
	    (unsigned long long)wanted);
	for (unsigned i = 1; i < 18; i++) {
		timer(NULL, NULL);
	}
	CHECK(shown == 18 && entered == 18 && fed == 18, "%llu, %u, %u", (unsigned long long)shown, entered, fed);
	CHECK(times("memory: free") == 3 && gpu_asked == 3, "%u, %u: %s", times("memory: free"), gpu_asked, said);
	CHECK(times("volatile") == 0 && times("short") == 0, "%s", said);
}

static void
not_armed(void)
{
	hv_wdt_pet_init();
	timer(NULL, NULL);
	CHECK(fed == 0 && shown == 2, "%u", fed);
}

/* the line's figures are megabytes, of pages of whatever size this machine has */
static void
figures(void)
{
	char line[256], expected[256];

#define MEGABYTES(pages)        ((unsigned)(((uint64_t)(pages) * PAGE_SIZE) >> 20))
	ramfs_pages_in_use = 800;
	darwin_memory_line(line, sizeof(line));
	snprintf(expected, sizeof(expected), "memory: free %u, files %u, programs %u, wired %u (7 surfaces 64, ramfs %u), compressor %u (holding "
	    "%u) MB; available %u, kills below %u (the idle) and %u (anybody)\n", MEGABYTES(1000), MEGABYTES(2000), MEGABYTES(3000),
	    MEGABYTES(4000), MEGABYTES(800), MEGABYTES(600), MEGABYTES(500), MEGABYTES(10000), MEGABYTES(5000), MEGABYTES(1500));
	CHECK(strcmp(line, expected) == 0, "\n%s%s", line, expected);
}

/* short between two reports: said at once, with what the GPU's programs hold, and not again for a minute */
static void
memory_runs_short(void)
{
	hv_wdt_pet_init();
	memorystatus_available_pages = 0;               /* not counted yet */
	timer(NULL, NULL);
	CHECK(times("memory short") == 0, "%s", said);
	memorystatus_available_pages = 4999;
	marked = 4;
	timer(NULL, NULL);                              /* the third beat */
	CHECK(times("memory short: memory: free") == 1 && times("memory short: backboardd: 90 MB\nmemory short: SpringBoard: 40 MB\n") == 1 && times("4 surfaces marked volatile, 4 MB, still wired; 2 of them idle, 2 MB (memory short)") == 1, "%s",
	    said);
	for (unsigned i = 4; i < 9; i++) {
		timer(NULL, NULL);
	}
	CHECK(times("memory short: memory: free") == 1 && times("memory: free") == 2, "%s", said);
	timer(NULL, NULL);                              /* the ninth */
	CHECK(times("memory short: memory: free") == 2, "%s", said);
}

/* what the file systems and errtrace ask of the thread and the task they run on */
static void
the_asking_thread(void)
{
	CHECK(!darwin_vm_privileged(), "an ordinary thread");
	the_thread.options = TH_OPT_VMPRIV | 1;
	CHECK(darwin_vm_privileged(), "the pageout daemon");
	CHECK(darwin_task_slide() == 0x1234000, "%#x", darwin_task_slide());
}

/* asleep no timer runs: the boot processor does the feeding itself, and learns that the host wants the end */
static void
asleep(void)
{
	boot_args = "hv_wdt_pet=1";
	hv_wdt_pet_init();
	CHECK(!darwin_sleep_alive(true) && fed == 2 && shown == 2, "%u, %llu", fed, (unsigned long long)shown);
	stop = true;
	CHECK(darwin_sleep_alive(false) && fed == 2 && shown == 2, "%u, %llu", fed, (unsigned long long)shown);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "beating", beating }, { "not_armed", not_armed }, { "figures", figures }, { "memory_runs_short", memory_runs_short },
		{ "the_asking_thread", the_asking_thread }, { "asleep", asleep },
	};

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	return argc < 2 ? 0 : 2;
}
