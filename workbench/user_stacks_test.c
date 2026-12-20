/*
 * Where a program's threads are (arch/arm64/kernel/user_stacks.c), compiled as it is. The threads' registers are the test's,
 * the program's memory is an array that vm_map_read_user() reads -- with an end, behind which nothing is mapped -- and the
 * loader's log is the fake kernel's (log_text).
 *
 *   user_stacks_test SCENARIO       one scenario a process
 */
#include "fakekernel.h"
#include "mach/arm/thread_status.h"

typedef struct queue_entry {
	struct queue_entry *next, *prev;
} queue_head_t, queue_chain_t;
#define queue_iterate(head, elt, type, field) \
	for ((elt) = (type)(void *)(head)->next; (void *)(elt) != (void *)(head); (elt) = (type)(void *)(elt)->field.next)

#define USER_BASE               0x100000000ull
typedef struct fake_map {
	uint8_t memory[2 * 16384];      /* (whole pages of either size) */
} *vm_map_t;
typedef uint64_t vm_map_address_t;
struct fake_thread {
	queue_chain_t task_threads;
	uint64_t thread_id;
	arm_saved_state_t state;
	bool without_state;
};
struct fake_task {
	queue_chain_t tasks;
	queue_head_t threads;
	vm_map_t map;
	uint32_t task_shared_region_slide;
	uint64_t all_image_info_addr;
	const char *name;
	int references;
};
#define TASK_NULL               ((task_t)NULL)
static struct fake_map the_map;
static struct fake_task one, other;
static struct fake_thread threads_of_one[100], *now;
queue_head_t tasks = { &tasks, &tasks };
lck_mtx_t tasks_threads_lock = { PTHREAD_MUTEX_INITIALIZER };
static int locked;
#undef current_thread
#undef current_task
#define current_thread()        now
#define current_task()          (&one)
static arm_saved_state_t *find_user_regs(thread_t thread) { return thread->without_state ? NULL : &thread->state; }
static uint64_t get_saved_state_far(const arm_saved_state_t *state) { (void)state; return 0xfa0; }
static uint32_t get_saved_state_esr(const arm_saved_state_t *state) { (void)state; return 0x92000007; }
static void task_lock(task_t task) { (void)task; locked++; }
static void task_unlock(task_t task) { (void)task; locked--; }
static void task_reference(task_t task) { task->references++; }
static void task_deallocate(task_t task) { task->references--; }
static void *get_bsdtask_info(task_t task) { return (void *)(uintptr_t)task->name; }
static char *proc_name_address(void *p) { return p; }

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static int
vm_map_read_user(vm_map_t map, vm_map_address_t from, void *to, size_t size)
{
	CHECK(locked == 0, "the program's memory is read under its lock: the read may wait for the storage");
	if (from < USER_BASE || from - USER_BASE > sizeof(map->memory) || size > sizeof(map->memory) - (from - USER_BASE)) {
		return KERN_FAILURE;
	}
	memcpy(to, map->memory + (from - USER_BASE), size);
	return KERN_SUCCESS;
}

static char *
test_strnstr(const char *haystack, const char *needle, size_t length)
{
	const size_t n = strlen(needle);

	for (size_t i = 0; i + n <= length && haystack[i] != 0; i++) {
		if (strncmp(haystack + i, needle, n) == 0) {
			return (char *)(uintptr_t)(haystack + i);
		}
	}
	return NULL;
}
#define strnstr test_strnstr

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat"
#include "../arch/arm64/kernel/user_stacks.c"
#pragma GCC diagnostic pop

/* ---- the program ---- */

static void
put(uint64_t at, const void *data, size_t size)
{
	memcpy(the_map.memory + (at - USER_BASE), data, size);
}

/* a frame at AT: the next one's address, and where it returns to */
static void
frame(uint64_t at, uint64_t next, uint64_t from)
{
	put(at, (uint64_t[]){ next, from }, 16);
}

static void
thread_add(task_t task, thread_t thread, uint64_t id, uint64_t fp)
{
	queue_head_t *head = &task->threads;

	thread->thread_id = id;
	thread->state.pc = 0x100004000 + id;
	thread->state.x[30] = 0xab00000100005000 + id;         /* (signed: the top bits are not the address's) */
	thread->state.x[29] = fp;
	thread->task_threads = (queue_chain_t){ head, head->prev };
	head->prev->next = &thread->task_threads;
	head->prev = &thread->task_threads;
}

static void
task_add(task_t task, const char *name)
{
	*task = (struct fake_task){ .map = &the_map, .name = name, .task_shared_region_slide = 0x1234000 };
	task->threads = (queue_head_t){ &task->threads, &task->threads };
	task->tasks = (queue_chain_t){ &tasks, tasks.prev };
	tasks.prev->next = &task->tasks;
	tasks.prev = &task->tasks;
}

/* the library I of dyld's list at LIST: its load address and its path */
static void
image(uint64_t list, unsigned i, uint64_t address, uint64_t path_at, const char *path)
{
	put(list + 24 * i, (uint64_t[]){ address, path_at, 0 }, 24);
	if (path != NULL) {
		put(path_at, path, strlen(path) + 1);
	}
}

/* a program with two frames on its first thread's stack and four libraries: in the cache, ours, not ours, and one with a bad name */
static void
program(void)
{
	const uint64_t infos = USER_BASE + 0x400, list = USER_BASE + 0x500;

	task_add(&one, "SpringBoard");
	thread_add(&one, &threads_of_one[0], 1, USER_BASE + 0x100);
	frame(USER_BASE + 0x100, USER_BASE + 0x200, 0xcd00000100006000);
	frame(USER_BASE + 0x200, 0, 0x100007000);
	one.all_image_info_addr = infos;
	put(infos, (uint32_t[]){ 15, 4 }, 8);
	put(infos + 8, &list, 8);
	image(list, 0, 0x190000000, USER_BASE + 0x700, "/usr/lib/in_the_cache.dylib");
	image(list, 1, 0x104000000, USER_BASE + 0x800, "/darwin/lib/libMetal.dylib");
	image(list, 2, 0x105000000, USER_BASE + 0x900, "/private/var/app/Game.app/Game");
	image(list, 3, 0x106000000, USER_BASE + 0xa00, "/darwin/lib/x\ndarwin: crash launchd[1]");
	now = &threads_of_one[0];
}

extern char log_text[];
static const char *said = log_text;     /* what the log has from here on */
#define LOG_HAS(text)           CHECK(strstr(said, (text)) != NULL, "no %s in:\n%s", (text), said)
#define LOG_HAS_NOT(text)       CHECK(strstr(said, (text)) == NULL, "%s in:\n%s", (text), said)

static void
crash(void)
{
	program();
	threads_of_one[0].state.x[8] = 0x88;
	darwin_crash_report("SpringBoard", 42, 11);
	LOG_HAS("darwin: crash SpringBoard[42] signal 11 pc 100004001 lr 100005001 sp 0 far fa0 esr 92000007 slide 1234000\n"
	    "darwin:   x0 0 x1 0 x2 0 x3 0 x8 88 x16 0\ndarwin:   frame 0: 100006000\ndarwin:   frame 1: 100007000\n"
	    "darwin:   frame image 104000000 /darwin/lib/libMetal.dylib\n");
	LOG_HAS_NOT("in_the_cache");
	LOG_HAS_NOT("Game.app");
	LOG_HAS("darwin:   frame image 106000000 /darwin/lib/x\n");        /* (a program writes no lines of the kernel's) */
	LOG_HAS_NOT("launchd[1]");
}

/* stacks that lead nowhere: past the end of memory, not aligned, in a circle, too deep; none of them is followed */
static void
broken_stacks(void)
{
	task_add(&one, "broken");
	for (unsigned i = 0; i < 5; i++) {
		thread_add(&one, &threads_of_one[i], i, (uint64_t[]){ USER_BASE + sizeof(the_map.memory) - 8, USER_BASE + 0x101, USER_BASE + 0x300, 0,
		    USER_BASE + 0x1000 }[i]);
	}
	frame(USER_BASE + 0x300, USER_BASE + 0x300, 0x100009000);               /* itself */
	for (unsigned i = 0; i < 200; i++) {
		frame(USER_BASE + 0x1000 + 16 * i, USER_BASE + 0x1010 + 16 * i, 0x10000a000 + i);
	}
	threads_of_one[3].without_state = true;
	darwin_late_report(&one, "broken", 7);
	LOG_HAS("ended by a watchdog, 4 threads");
	LOG_HAS("late thread 0 pc 100004000 lr 100005000:\n");
	LOG_HAS("late thread 1 pc 100004001 lr 100005001:\n");
	LOG_HAS("late thread 2 pc 100004002 lr 100005002: 100009000\n");
	LOG_HAS(" 10000a00b\ndarwin:     10000a00c 10000a00d\n");               /* (fourteen frames, twelve a line) */
	LOG_HAS_NOT("10000a00e");

	said += strlen(said);
	now = &threads_of_one[4];
	darwin_crash_report("broken", 7, 6);
	LOG_HAS("darwin:   frame 23: 10000a017\n");
	LOG_HAS_NOT("frame 24");
	LOG_HAS_NOT("frame image");                                             /* (dyld was not there yet) */
}

/* the main thread of a late application goes deeper than the others, and no more threads are told of than there is room for */
static void
late(void)
{
	char last[64];

	task_add(&one, "Maps");
	for (unsigned i = 0; i < 100; i++) {
		thread_add(&one, &threads_of_one[i], 0x100 + i, USER_BASE);
	}
	for (unsigned i = 0; i < 80; i++) {
		frame(USER_BASE + 16 * i, USER_BASE + 16 * (i + 1), 0x10000a000 + i);
	}
	darwin_late_report(&one, "Maps", 9);
	LOG_HAS("darwin: late Maps[9]: ended by a watchdog, 40 threads, slide 1234000\n");
	LOG_HAS(" 10000a03f\n");                                                /* the 64th */
	LOG_HAS_NOT("10000a040");
	snprintf(last, sizeof(last), "late thread %x ", 0x100 + 39);
	LOG_HAS(last);
	darwin_late_report(TASK_NULL, "nobody", 1);
	LOG_HAS_NOT("nobody");
}

/* stacks=: the programs named and no others, whole words of it; each is let go of again */
static void
named(void)
{
	program();
	task_add(&other, "Spring");
	boot_args = "stacks=SpringBoard";
	darwin_user_stacks();
	LOG_HAS("darwin: stacks of SpringBoard (slide 1234000)\n");
	LOG_HAS_NOT("stacks of Spring ");
	LOG_HAS("darwin:   image 104000000 /darwin/lib/libMetal.dylib\ndarwin:   image 105000000 /private/var/app/Game.app/Game\n");
	LOG_HAS("darwin:   thread 1 pc 100004001 lr 100005001: 100006000 100007000\n");
	CHECK(one.references == 0 && other.references == 0, "%d, %d", one.references, other.references);
}

/* a name at the very end of what is mapped is read as far as it goes; one that is nowhere is none */
static void
names_at_the_edge(void)
{
	const uint64_t infos = USER_BASE + 0x400, list = USER_BASE + 0x500, end = USER_BASE + sizeof(the_map.memory);

	program();
	put(infos, (uint32_t[]){ 15, 2 }, 8);
	image(list, 0, 0x104000000, end - 12, "/darwin/lib");
	image(list, 1, 0x105000000, end + 4096, NULL);
	one.name = "backboardd";
	darwin_user_stacks();
	LOG_HAS("darwin:   image 104000000 /darwin/lib\ndarwin:   image 105000000 \n");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "crash", crash }, { "broken_stacks", broken_stacks }, { "late", late }, { "named", named },
		{ "names_at_the_edge", names_at_the_edge },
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
