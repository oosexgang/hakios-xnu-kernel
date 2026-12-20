/*
 * Where the threads of a program are, into the loader's log: a program that crashes, an application a watchdog ends, and
 * the programs watched as a run ends. Darwin's own crash reports need daemons that are not there at first, and a log is
 * what comes off the phone in any case.
 *
 *   darwin_crash_report()      the dying thread: its registers, the return addresses up its stack, our libraries in it
 *   darwin_late_report()       every thread of an application that did not answer in time
 *   darwin_user_stacks()       every thread of the programs named by boot-arg stacks="name name ..."
 *
 * Addresses are the program's, with the shared cache's slide beside them, to be named offline (ipsw dyld a2s); what is
 * outside the cache is named by where it was loaded. user_exception_trace.c is the one to ask for more, live.
 */
#include <kern/debug.h>
#include <kern/locks.h>
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <machine/atomic.h>
#include <arm/thread.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/board/loader.h>
#include <sys/board/trace.h>
#include <vm/vm_map_xnu.h>

extern char *proc_name_address(void *p);
extern void *get_bsdtask_info(task_t);

#define USER_ADDRESS(a) ((a) & 0x0000007fffffffffULL)   /* without the pointer's signature */

/* ---- of a program ---- */

struct user_thread {
	uint64_t id, pc, lr, fp;
};

/*
 * The registers of TASK's threads, the first MOST of them (the main thread is the first); how many there are in THREADS.
 * Only these are taken under the task's lock: the program's memory, which may have to come from the phone's storage, is
 * read after it is let go of.
 */
static unsigned
user_threads(task_t task, struct user_thread *threads, unsigned most)
{
	unsigned n = 0;
	thread_t thread;

	task_lock(task);
	queue_iterate(&task->threads, thread, thread_t, task_threads) {
		const struct arm_saved_state *state = find_user_regs(thread);

		if (n == most) {
			break;
		}
		if (state == NULL || !is_saved_state64(state)) {
			continue;
		}
		threads[n++] = (struct user_thread){ .id = thread->thread_id, .pc = get_saved_state_pc(state),
		    .lr = get_saved_state_lr(state), .fp = get_saved_state_fp(state) };
	}
	task_unlock(task);
	return n;
}

static bool
user_read(task_t task, uint64_t address, void *to, size_t size)
{
	return vm_map_read_user(task->map, (vm_map_address_t)address, to, size) == KERN_SUCCESS;
}

/* The next return address up a stack, *FP being its frame, which moves on; false: there is none (the chain only goes up). */
static bool
user_frame(task_t task, uint64_t *fp, uint64_t *from)
{
	uint64_t frame[2];

	if (*fp == 0 || (*fp & 7) != 0 || !user_read(task, *fp, frame, sizeof(frame))) {
		return false;
	}
	*from = USER_ADDRESS(frame[1]);
	*fp = frame[0] > *fp ? frame[0] : 0;
	return true;
}

/*
 * A string of the program's, as far as it can be read and shown: it ends at the first character that is no printable one, so
 * that a program cannot put a line into the log that looks like the kernel's.
 */
static void
user_string(task_t task, uint64_t address, char *to, size_t size)
{
	size_t n = size - 1, at = 0;

	if (!user_read(task, address, to, n)) {
		const size_t left = (size_t)(PAGE_SIZE - (address & (PAGE_SIZE - 1)));

		n = left < n ? left : n;        /* (it may end with the last page there is) */
		n = user_read(task, address, to, n) ? n : 0;
	}
	while (at < n && to[at] >= 0x20 && to[at] < 0x7f) {
		at++;
	}
	to[at] = '\0';
}

/*
 * What was loaded in the program outside the shared cache, and where: dyld's all_image_infos (a version, a count, a pointer
 * to the array of { load address, path, date }). OURS: only this project's own libraries, which are in the small image,
 * mounted at /darwin.
 */
static void
user_images(task_t task, bool ours, const char *beginning)
{
	enum { IMAGES_MOST = 1024 };
	const uint64_t infos = task->all_image_info_addr;
	uint32_t head[2];
	uint64_t array;
	char line[240];

	if (infos == 0 || !user_read(task, infos, head, sizeof(head)) || !user_read(task, infos + 8, &array, sizeof(array))) {
		return;
	}
	for (uint32_t i = 0; i < head[1] && i < IMAGES_MOST; i++) {
		uint64_t info[3];
		char path[96];

		if (!user_read(task, array + sizeof(info) * i, info, sizeof(info))) {
			return;
		}
		if (info[0] >= 0x180000000ull && info[0] < 0x300000000ull) {
			continue;                       /* in the shared cache */
		}
		user_string(task, info[1], path, sizeof(path));
		if (ours && strnstr(path, "/darwin/", sizeof(path)) == NULL) {
			continue;
		}
		snprintf(line, sizeof(line), "darwin:   %s %llx %s\n", beginning, info[0], path);
		loader_log_line(line);
	}
}

/* ---- a program that dies of a signal ---- */

/* Called on the dying thread (bsd/kern/kern_sig.c, osfmk/kern/exception.c), for a signal that would leave a core dump. */
void
darwin_crash_report(const char *name, int pid, int sig)
{
	enum { CRASH_FRAMES = 24 };
	task_t task = current_task();
	const struct arm_saved_state *state = find_user_regs(current_thread());
	uint64_t fp, from;
	char line[240];

	if (state == NULL || !is_saved_state64(state)) {
		return;
	}
	snprintf(line, sizeof(line), "darwin: crash %s[%d] signal %d pc %llx lr %llx sp %llx far %llx esr %llx slide %llx\n",
	    name, pid, sig, USER_ADDRESS(get_saved_state_pc(state)), USER_ADDRESS(get_saved_state_lr(state)),
	    (unsigned long long)get_saved_state_sp(state), (unsigned long long)get_saved_state_far(state),
	    (unsigned long long)get_saved_state_esr(state), (unsigned long long)task->task_shared_region_slide);
	loader_log_line(line);
	snprintf(line, sizeof(line), "darwin:   x0 %llx x1 %llx x2 %llx x3 %llx x8 %llx x16 %llx\n",
	    get_saved_state_reg(state, 0), get_saved_state_reg(state, 1), get_saved_state_reg(state, 2),
	    get_saved_state_reg(state, 3), get_saved_state_reg(state, 8), get_saved_state_reg(state, 16));
	loader_log_line(line);
	fp = get_saved_state_fp(state);
	for (int i = 0; i < CRASH_FRAMES && user_frame(task, &fp, &from); i++) {
		snprintf(line, sizeof(line), "darwin:   frame %d: %llx\n", i, from);
		loader_log_line(line);
	}
	user_images(task, true, "frame image");
}

/* ---- an application that did not answer ---- */

/*
 * An application as a watchdog ends it (runningboardd's kill with the code 0x8badf00d: it did not answer within its ten
 * seconds). On the screen that is an application that closes by itself, and nothing else says where it had stopped. The
 * main thread's whole stack, and the innermost frames of the others. Called by the killer before the signal, with a
 * reference on the process held and no lock.
 */
void
darwin_late_report(task_t task, const char *name, int pid)
{
	enum { LATE_THREADS = 40, LATE_FRAMES_MAIN = 64, LATE_FRAMES = 14, LATE_FRAMES_A_LINE = 12 };
	static struct user_thread threads[LATE_THREADS];        /* (too much for a stack that goes on into page faults) */
	static uint32_t busy;
	unsigned n;
	char line[240];

	if (task == TASK_NULL || !os_atomic_cmpxchg(&busy, 0, 1, acquire)) {
		return;
	}
	n = user_threads(task, threads, LATE_THREADS);
	snprintf(line, sizeof(line), "darwin: late %s[%d]: ended by a watchdog, %u threads, slide %x\n", name, pid, n,
	    task->task_shared_region_slide);
	loader_log_line(line);
	for (unsigned t = 0; t < n; t++) {
		const int most = t == 0 ? LATE_FRAMES_MAIN : LATE_FRAMES;
		uint64_t fp = threads[t].fp, from;
		size_t used = (size_t)snprintf(line, sizeof(line), "darwin:   late thread %llx pc %llx lr %llx:", threads[t].id,
		    USER_ADDRESS(threads[t].pc), USER_ADDRESS(threads[t].lr));

		for (int i = 0; i < most && user_frame(task, &fp, &from); i++) {
			if (i != 0 && i % LATE_FRAMES_A_LINE == 0) {
				snprintf(line + used, sizeof(line) - used, "\n");
				loader_log_line(line);
				used = (size_t)snprintf(line, sizeof(line), "darwin:    ");
			}
			used += (size_t)snprintf(line + used, sizeof(line) - used, " %llx", from);
		}
		snprintf(line + used, sizeof(line) - used, "\n");
		loader_log_line(line);
	}
	os_atomic_store(&busy, 0, release);
}

/* ---- the programs watched as a run ends ---- */

/* Whether NAME is one of the words of WANTED, which are apart by spaces. */
static bool
is_wanted(const char *wanted, const char *name)
{
	const size_t n = strlen(name);

	for (const char *w = wanted; n != 0 && (w = strnstr(w, name, strlen(w))) != NULL; w += n) {
		if ((w == wanted || w[-1] == ' ') && (w[n] == ' ' || w[n] == '\0')) {
			return true;
		}
	}
	return false;
}

static const char *
task_name(task_t task)
{
	void *p = get_bsdtask_info(task);

	return p != NULL ? proc_name_address(p) : NULL;
}

/*
 * Boot-arg stacks="name name ...": the programs of these names (p_comm, at most 16 characters each), the window server and
 * the home screen without it.
 *
 * Under the lock of all tasks only references are taken: read under it, a page of a program that had to come from the
 * phone's storage stalled the snapshot, and most runs ended without one.
 */
void
darwin_user_stacks(void)
{
	enum { STACKS_TASKS = 4, STACKS_THREADS = 96, STACKS_FRAMES = 10 };
	static struct user_thread threads[STACKS_THREADS];      /* (3 KB: too much for the stack, as above) */
	static uint32_t busy;
	char wanted[128] = "backboardd SpringBoard", line[240];
	task_t task, found[STACKS_TASKS];
	unsigned tasks_found = 0;

	/* (the one of ten seconds before the end may be held up reading from storage when the one at the end begins) */
	if (!os_atomic_cmpxchg(&busy, 0, 1, acquire)) {
		loader_log_line("stacks: another snapshot is still being taken: this one is left out\n");
		return;
	}
	PE_parse_boot_arg_str("stacks", wanted, sizeof(wanted));
	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, task, task_t, tasks) {
		const char *name = task_name(task);

		if (tasks_found < STACKS_TASKS && name != NULL && is_wanted(wanted, name)) {
			task_reference(task);
			found[tasks_found++] = task;
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);

	for (unsigned f = 0; f < tasks_found; f++) {
		const char *name = task_name(found[f]);
		unsigned n;

		snprintf(line, sizeof(line), "darwin: stacks of %s (slide %x)\n", name != NULL ? name : "?",
		    found[f]->task_shared_region_slide);
		loader_log_line(line);
		n = user_threads(found[f], threads, STACKS_THREADS);
		user_images(found[f], false, "image");
		for (unsigned t = 0; t < n; t++) {
			uint64_t fp = threads[t].fp, from;
			size_t used = (size_t)snprintf(line, sizeof(line), "darwin:   thread %llx pc %llx lr %llx:", threads[t].id,
			    USER_ADDRESS(threads[t].pc), USER_ADDRESS(threads[t].lr));

			for (int i = 0; i < STACKS_FRAMES && user_frame(found[f], &fp, &from); i++) {
				used += (size_t)snprintf(line + used, sizeof(line) - used, " %llx", from);
			}
			snprintf(line + used, sizeof(line) - used, "\n");
			loader_log_line(line);
		}
		task_deallocate(found[f]);
	}
	os_atomic_store(&busy, 0, release);
}
