/*
 * bench: how long the kernel takes over the things every program asks of it most, each timed over many
 * repetitions and said in nanoseconds a time, in the manner of lmbench's lat_syscall, lat_ctx, lat_proc
 * and lat_pagefault. The numbers are for comparing two kernels on one machine (a change against the
 * one before it), not one machine against another: under QEMU without hardware help each is many times
 * what a phone takes.
 *
 *   bench [WHAT] [COUNT]       WHAT: syscall, time, pipe, switch, fork, fault, zero, mach; all of them without it
 *
 * Its last line puts every number on one line, "bench: syscall=N time=N ...", for a script to compare
 * (tools/qemu-bench.sh).
 */
#include "init.h"

#define SYS_fork                2
#define SYS_wait4               7
#define SYS_munmap              73
#define SYS_mmap                197
#define PROT_RW                 3
#define MAP_PRIVATE             0x0002
#define MAP_ANON                0x1000
#define PAGE                    16384           /* the kernel's page on arm64 */

static int64_t
per_time(int64_t start, unsigned count)
{
	return (now_us() - start) * 1000 / (int64_t)count;
}

/* the cheapest system call there is: getpid */
static int64_t
bench_syscall(unsigned count)
{
	int64_t start = now_us();

	for (unsigned i = 0; i < count; i++) {
		syscall6(SYS_getpid, 0, 0, 0, 0, 0, 0);
	}
	return per_time(start, count);
}

/* the clock as a program reads it through the kernel: gettimeofday */
static int64_t
bench_time(unsigned count)
{
	struct { int64_t sec; int32_t usec; } tv;
	int64_t start = now_us();

	for (unsigned i = 0; i < count; i++) {
		syscall6(SYS_gettimeofday, (long)&tv, 0, 0, 0, 0, 0);
	}
	return per_time(start, count);
}

/* a byte written into a pipe and read back by the same process: the pipe's own cost, nobody waits */
static int64_t
bench_pipe(unsigned count)
{
	int ends[2];
	char byte = 'b';
	int64_t start;

	if (syscall_pipe(ends) != 0) {
		return -1;
	}
	start = now_us();
	for (unsigned i = 0; i < count; i++) {
		syscall6(SYS_write, ends[1], (long)&byte, 1, 0, 0, 0);
		syscall6(SYS_read, ends[0], (long)&byte, 1, 0, 0, 0);
	}
	start = per_time(start, count);
	syscall6(SYS_close, ends[0], 0, 0, 0, 0, 0);
	syscall6(SYS_close, ends[1], 0, 0, 0, 0, 0);
	return start;
}

/*
 * A byte passed back and forth between two processes through two pipes: each pass is a wake-up of the
 * other and a switch to it (lmbench's lat_ctx of two processes with no working set). The number is one
 * pass, half a round trip.
 */
static int64_t
bench_switch(unsigned count)
{
	int there[2], back[2], in_child, status;
	char byte = 's';
	long pid;
	int64_t start;

	if (syscall_pipe(there) != 0 || syscall_pipe(back) != 0) {
		return -1;
	}
	pid = syscall_fork(&in_child);
	if (in_child) {
		for (unsigned i = 0; i < count; i++) {
			if (syscall6(SYS_read, there[0], (long)&byte, 1, 0, 0, 0) != 1) {
				break;
			}
			syscall6(SYS_write, back[1], (long)&byte, 1, 0, 0, 0);
		}
		syscall6(SYS_exit, 0, 0, 0, 0, 0, 0);
	}
	if (pid < 0) {
		return -1;
	}
	start = now_us();
	for (unsigned i = 0; i < count; i++) {
		syscall6(SYS_write, there[1], (long)&byte, 1, 0, 0, 0);
		syscall6(SYS_read, back[0], (long)&byte, 1, 0, 0, 0);
	}
	start = per_time(start, count * 2);
	syscall6(SYS_wait4, pid, (long)&status, 0, 0, 0, 0);
	for (int i = 0; i < 2; i++) {
		syscall6(SYS_close, there[i], 0, 0, 0, 0, 0);
		syscall6(SYS_close, back[i], 0, 0, 0, 0, 0);
	}
	return start;
}

/* a process made and gone: fork, the child's exit, the parent's wait (lmbench's lat_proc fork) */
static int64_t
bench_fork(unsigned count)
{
	int64_t start = now_us();
	int in_child, status;

	for (unsigned i = 0; i < count; i++) {
		long pid = syscall_fork(&in_child);

		if (in_child) {
			syscall6(SYS_exit, 0, 0, 0, 0, 0, 0);
		}
		if (pid < 0) {
			return -1;
		}
		syscall6(SYS_wait4, pid, (long)&status, 0, 0, 0, 0);
	}
	return per_time(start, count);
}

/* a page of fresh memory touched for the first time: the fault, a zeroed page, the mapping (per page) */
static int64_t
bench_fault(unsigned count)
{
	const unsigned pages = 256;             /* 4 MB a round */
	unsigned rounds = count / pages == 0 ? 1 : count / pages;
	int64_t took = 0;

	for (unsigned r = 0; r < rounds; r++) {
		long at = syscall6(SYS_mmap, 0, (long)pages * PAGE, PROT_RW, MAP_PRIVATE | MAP_ANON, -1, 0);
		int64_t start;

		if (at < 0 && at > -4096) {
			return -1;
		}
		start = now_us();
		for (unsigned p = 0; p < pages; p++) {
			((volatile char *)at)[(long)p * PAGE] = 1;
		}
		took += now_us() - start;
		syscall6(SYS_munmap, at, (long)pages * PAGE, 0, 0, 0, 0);
	}
	return took * 1000 / (int64_t)(rounds * pages);
}

/* a page zeroed in user space, by the instruction the kernel zeroes a fresh page with (dc zva), over the same 4 MB a
 * round of fault touches: what of fault's time is the zeroing alone, and how fast this machine zeroes (per page) */
static int64_t
bench_zero(unsigned count)
{
	const unsigned pages = 256;
	unsigned rounds = count / pages == 0 ? 1 : count / pages;
	long at = syscall6(SYS_mmap, 0, (long)pages * PAGE, PROT_RW, MAP_PRIVATE | MAP_ANON, -1, 0);
	uint64_t dczid;
	int64_t start;

	if (at < 0 && at > -4096) {
		return -1;
	}
	__asm__ volatile ("mrs %0, dczid_el0" : "=r" (dczid));
	if (dczid & 16) {               /* DZP: dc zva is not allowed here */
		syscall6(SYS_munmap, at, (long)pages * PAGE, 0, 0, 0, 0);
		return -1;
	}
	for (unsigned p = 0; p < pages; p++) {
		((volatile char *)at)[(long)p * PAGE] = 1;   /* faulted in before the clock starts */
	}
	start = now_us();
	for (unsigned r = 0; r < rounds; r++) {
		for (long a = at; a < at + (long)pages * PAGE; a += 4L << (dczid & 15)) {
			__asm__ volatile ("dc zva, %0" : : "r" (a) : "memory");
		}
	}
	start = per_time(start, rounds * pages);
	syscall6(SYS_munmap, at, (long)pages * PAGE, 0, 0, 0, 0);
	return start;
}

#define TRAP_task_self          (-28)
#define TRAP_port_allocate      (-16)
#define TRAP_port_mod_refs      (-19)
#define TRAP_mach_msg2          (-47)
#define MACH_PORT_RIGHT_RECEIVE 1
#define MACH_MSG_TYPE_MAKE_SEND 20
#define MACH64_SEND_MSG         0x1ull
#define MACH64_RCV_MSG          0x2ull
#define MACH64_SEND_MQ_CALL     0x0000000400000000ull

/* a small Mach message to a port of its own and received back: what every call between Darwin's daemons costs */
static int64_t
bench_mach(unsigned count)
{
	static struct {
		uint32_t bits, size, remote_port, local_port, voucher_port;
		int32_t id;
		uint64_t number;
		uint8_t trailer[200];   /* what the kernel adds on receiving: without room for it the receive fails */
	} message;
	uint32_t self = (uint32_t)trap8(TRAP_task_self, 0, 0, 0, 0, 0, 0, 0, 0), port = 0;
	int64_t start;

	if (trap8(TRAP_port_allocate, self, MACH_PORT_RIGHT_RECEIVE, (long)&port, 0, 0, 0, 0, 0) != 0) {
		return -1;
	}
	start = now_us();
	for (unsigned i = 0; i < count; i++) {
		message.bits = MACH_MSG_TYPE_MAKE_SEND;
		message.size = 32;
		message.remote_port = port;
		message.local_port = message.voucher_port = 0;
		message.id = (int32_t)i;
		if (trap8(TRAP_mach_msg2, (long)&message, (long)(MACH64_SEND_MSG | MACH64_RCV_MSG | MACH64_SEND_MQ_CALL),
		    (long)(MACH_MSG_TYPE_MAKE_SEND | (uint64_t)32 << 32), port, (long)((uint64_t)i << 32), (long)((uint64_t)port << 32),
		    sizeof(message), 0) != 0) {
			start = -1;
			break;
		}
	}
	if (start >= 0) {
		start = per_time(start, count);
	}
	trap8(TRAP_port_mod_refs, self, port, MACH_PORT_RIGHT_RECEIVE, -1, 0, 0, 0, 0);
	return start;
}

static const struct {
	const char *name, *what;
	int64_t (*run)(unsigned count);
	unsigned count;                 /* how many times by default: enough to take a few tenths of a second in QEMU */
} benches[] = {
	{ "syscall", "getpid", bench_syscall, 200000 },
	{ "time", "gettimeofday", bench_time, 200000 },
	{ "pipe", "a byte through a pipe and back, one process", bench_pipe, 50000 },
	{ "switch", "a byte between two processes: one switch", bench_switch, 20000 },
	{ "mach", "a Mach message to its own port and back", bench_mach, 50000 },
	{ "fault", "a fresh page touched: fault, zeroed page, mapping", bench_fault, 16384 },
	{ "zero", "a page zeroed in user space (dc zva), no fault", bench_zero, 65536 },
	{ "fork", "fork, exit, wait", bench_fork, 300 },
};

void
command_bench(int argc, char **argv)
{
	char line[400];
	size_t at = append(line, 0, sizeof(line), "bench:");
	unsigned asked = argc > 2 ? parse_number(argv[2]) : 0, ran = 0;

	for (size_t i = 0; i < sizeof(benches) / sizeof(benches[0]); i++) {
		int64_t ns;

		if (argc > 1 && !same(argv[1], benches[i].name)) {
			continue;
		}
		ran++;
		ns = benches[i].run(asked > 0 ? asked : benches[i].count);
		say("  ");
		say(benches[i].name);
		for (size_t n = length(benches[i].name); n < 9; n++) {
			say(" ");
		}
		if (ns < 0) {
			say("  failed     ");
		} else {
			say_padded((uint64_t)ns, 8);
			say(" ns  ");
		}
		say(benches[i].what);
		say("\n");
		at = append(line, at, sizeof(line), " ");
		at = append(line, at, sizeof(line), benches[i].name);
		at = append(line, at, sizeof(line), "=");
		at = ns < 0 ? append(line, at, sizeof(line), "failed") : append_number(line, at, sizeof(line), (uint64_t)ns);
	}
	if (ran == 0) {
		say("bench [syscall|time|pipe|switch|mach|fault|zero|fork] [COUNT]\n");
		return;
	}
	append(line, at, sizeof(line), "\n");
	say(line);
}
