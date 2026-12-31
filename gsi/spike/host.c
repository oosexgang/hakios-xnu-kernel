/*
 * The host side of the first look at the GSI: starts a stub process, puts a piece of guest code into the guest's
 * "physical" memory and maps it, and answers the guest's traps: two Darwin system calls (getpid, write, exit), the
 * fault of a fresh stack page. Prints what one trap's round trip costs.
 *
 *   gsi-host STUB GUEST.BIN [ITERATIONS]
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "gsi_spike.h"

#define PHYS_SIZE (64u << 20)
#define PG 16384u                           /* Darwin's page; the host's may be 4 KB or 16 KB */
#define GUEST_TEXT 0x100000000ULL
#define GUEST_STACK_TOP 0x170000000ULL
#define GUEST_STACK_LOW 0x16f000000ULL

static uint8_t *phys;
static uint64_t phys_next = 0;
static struct gsi_thread *T;

/* the guest's pages: va -> offset in phys (a toy table; the kernel's pmap later) */
#define MAXMAP 256
static struct { uint64_t va, off; } maps[MAXMAP];
static int nmaps;

static int64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void futex_wait(volatile uint32_t *w, uint32_t v)
{
	syscall(SYS_futex, w, FUTEX_WAIT, v, NULL, NULL, 0);
}

static void futex_wake(volatile uint32_t *w)
{
	syscall(SYS_futex, w, FUTEX_WAKE, 1, NULL, NULL, 0);
}

static uint64_t phys_alloc(void)
{
	uint64_t off = phys_next;
	if (off + PG > PHYS_SIZE) {
		fprintf(stderr, "gsi-host: out of guest memory\n");
		exit(1);
	}
	phys_next += PG;
	return off;
}

static void map_page(uint64_t va, uint64_t off, uint32_t prot)
{
	if (T->nops >= GSI_MAX_OPS || nmaps >= MAXMAP) {
		fprintf(stderr, "gsi-host: too many map ops\n");
		exit(1);
	}
	T->ops[T->nops++] = (struct gsi_op){ GSI_OP_MAP, prot, va, PG, off };
	maps[nmaps].va = va;
	maps[nmaps].off = off;
	nmaps++;
}

static void *guest_ptr(uint64_t va, uint64_t len)
{
	for (int i = 0; i < nmaps; i++)
		if (va >= maps[i].va && va + len <= maps[i].va + PG)
			return phys + maps[i].off + (va - maps[i].va);
	return NULL;
}

static void resume(void)
{
	__atomic_store_n(&T->state, GSI_RESUME, __ATOMIC_RELEASE);
	futex_wake(&T->state);
}

static void wait_trap(void)
{
	uint32_t s;
	while ((s = __atomic_load_n(&T->state, __ATOMIC_ACQUIRE)) != GSI_TRAPPED)
		futex_wait(&T->state, s);
}

#define CARRY (1ULL << 29)

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: gsi-host STUB GUEST.BIN [ITERATIONS]\n");
		return 2;
	}
	long iterations = argc > 3 ? atol(argv[3]) : 100000;
	int fast = argc > 4 && strcmp(argv[4], "fast") == 0;

	int fphys = (int)syscall(SYS_memfd_create, "gsi-phys", 0), fctl = (int)syscall(SYS_memfd_create, "gsi-ctl", 0);
	if (fphys < 0 || fctl < 0 || ftruncate(fphys, PHYS_SIZE) || ftruncate(fctl, GSI_CTL_SIZE)) {
		perror("gsi-host: memfd");
		return 1;
	}
	phys = mmap(NULL, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fphys, 0);
	T = mmap(NULL, GSI_CTL_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fctl, 0);
	if (phys == MAP_FAILED || T == MAP_FAILED) {
		perror("gsi-host: mmap");
		return 1;
	}

	/* the guest's code: one page at GUEST_TEXT */
	int fg = open(argv[2], O_RDONLY);
	uint64_t text = phys_alloc();
	ssize_t n = fg < 0 ? -1 : read(fg, phys + text, PG);
	if (n <= 0) {
		perror("gsi-host: guest");
		return 1;
	}
	close(fg);

	pid_t pid = fork();
	if (pid == 0) {
		/* (the two may already sit on 3 and 4 the other way round: move both out of the way first) */
		int c = dup(fctl), p = dup(fphys);
		dup2(c, GSI_FD_CTL);
		dup2(p, GSI_FD_PHYS);
		for (int fd = 5; fd < 64; fd++)
			close(fd);
		char *av[] = { argv[1], NULL }, *ev[] = { NULL };
		execve(argv[1], av, ev);
		_exit(127);
	}

	wait_trap();
	if (T->trap != GSI_TRAP_START) {
		fprintf(stderr, "gsi-host: the stub's first trap is %u (signal %u), not its start\n", T->trap, T->signo);
		return 1;
	}
	int64_t t0 = 0, t1 = 0;
	map_page(GUEST_TEXT, text, PROT_READ | PROT_EXEC);
	memset(&T->regs, 0, sizeof T->regs);
	T->regs.x[0] = (uint64_t)iterations;
	T->regs.sp = GUEST_STACK_TOP;
	T->regs.pc = GUEST_TEXT;
	T->regs.pstate = 0;
	T->fast = (uint32_t)fast;
	if (fast)
		t0 = now_ns();
	resume();

	long getpids = 0, faults = 0;
	int status = 1;
	for (;;) {
		wait_trap();
		struct gsi_regs *r = &T->regs;
		if (T->trap == GSI_TRAP_SYSCALL) {
			uint64_t nr = r->x[16];
			r->pstate &= ~CARRY;
			if (nr == 20) {                        /* getpid */
				if (getpids++ == 0)
					t0 = now_ns();
				r->x[0] = 1;
			} else if (nr == 4) {                  /* write */
				t1 = now_ns();
				void *p = guest_ptr(r->x[1], r->x[2]);
				if (p) {
					r->x[0] = (uint64_t)write((int)r->x[0], p, r->x[2]);
				} else {
					r->x[0] = EFAULT;
					r->pstate |= CARRY;
				}
			} else if (nr == 1) {                  /* exit */
				printf("gsi-host: guest exit: tpidrro_el0=%#llx tpidr_el0=%#llx d8=%#llx\n",
				    (unsigned long long)r->x[0], (unsigned long long)r->x[1], (unsigned long long)r->x[2]);
				status = (r->x[1] == 0x1234 && r->x[2] == 0x3ff8000000000000ULL) ? 0 : 3;
				break;
			} else {
				r->x[0] = ENOSYS;
				r->pstate |= CARRY;
			}
		} else if (T->trap == GSI_TRAP_FAULT && T->fault_addr >= GUEST_STACK_LOW && T->fault_addr < GUEST_STACK_TOP) {
			faults++;
			map_page(T->fault_addr & ~(uint64_t)(PG - 1), phys_alloc(), PROT_READ | PROT_WRITE);
		} else {
			fprintf(stderr, "gsi-host: trap %u signal %u code %u at pc %#llx addr %#llx esr %#llx\n", T->trap, T->signo,
			    T->code, (unsigned long long)r->pc, (unsigned long long)T->fault_addr, (unsigned long long)T->esr);
			uint32_t *w = guest_ptr(r->pc, 8);
			if (w)
				fprintf(stderr, "gsi-host: the guest's words there: %08x %08x; op results %u\n", w[0], w[1], T->ops[0].kind);
			break;
		}
		resume();
	}
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	if (fast)
		printf("gsi-host: %ld traps, %ld faults; getpid answered in the stub: %.2f us each\n", (long)T->traps, faults,
		    (double)(t1 - t0) / 1000.0 / (double)iterations);
	else if (getpids > 1)
		printf("gsi-host: %ld traps, %ld faults; one getpid round trip %.2f us\n", (long)T->traps, faults,
		    (double)(t1 - t0) / 1000.0 / (double)(getpids - 1));
	printf("gsi-host: %s\n", status == 0 ? "PASS" : "FAIL");
	return status;
}
