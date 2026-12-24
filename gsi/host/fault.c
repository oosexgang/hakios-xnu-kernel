/*
 * Darwin GSI: a fault in the kernel before it has its own handlers, or one it cannot take, reported with the
 * registers and the image's symbols (fault.h).
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#include "fault.h"

struct sym { uint64_t addr; const char *name; };
static struct sym *syms;
static size_t nsyms;
static uint64_t text_lo, text_hi, static_lo, static_hi;        /* (the image's code, and the static region) */

static int
sym_cmp(const void *a, const void *b)
{
	const struct sym *x = a, *y = b;

	return x->addr < y->addr ? -1 : x->addr > y->addr;
}

void
fault_symbols(const struct kernel_image *image, uint64_t lo, uint64_t hi)
{
	text_lo = image->text_lo;
	text_hi = image->text_hi;
	static_lo = lo;
	static_hi = hi;
	syms = image->nsyms != 0 ? calloc(image->nsyms, sizeof(*syms)) : NULL;
	if (syms == NULL) {
		return;
	}
	for (uint32_t i = 0; i < image->nsyms; i++) {
		const char *name = image_symbol(image, i, &syms[nsyms].addr);

		if (name != NULL) {
			syms[nsyms++].name = name;
		}
	}
	qsort(syms, nsyms, sizeof(*syms), sym_cmp);
}

/* (no libc in what follows: the kernel has the thread pointer, and Bionic's errno lives behind it) */
static long
raw_write(int fd, const void *buf, size_t n)
{
	register long x8 __asm__("x8") = SYS_write;
	register long x0 __asm__("x0") = fd;
	register long x1 __asm__("x1") = (long)buf;
	register long x2 __asm__("x2") = (long)n;

	__asm__ volatile ("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
	return x0;
}

static __attribute__((noreturn)) void
raw_exit(int code)
{
	register long x8 __asm__("x8") = SYS_exit_group;
	register long x0 __asm__("x0") = code;

	__asm__ volatile ("svc #0" :: "r"(x8), "r"(x0) : "memory");
	__builtin_unreachable();
}

static void
out(const char *s)
{
	size_t n = 0;

	while (s[n]) {
		n++;
	}
	raw_write(2, s, n);
}

static void
out_hex(uint64_t v)
{
	char b[19] = "0x";

	for (int i = 0; i < 16; i++) {
		b[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15];
	}
	b[18] = 0;
	out(b);
}

static void
out_sym(uint64_t pc)
{
	size_t lo = 0, hi = nsyms;

	if (pc < static_lo || pc >= static_hi || nsyms == 0) {
		return;
	}
	while (hi - lo > 1) {
		size_t mid = (lo + hi) / 2;
		if (syms[mid].addr <= pc) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	if (syms[lo].addr > pc) {
		return;
	}
	out(" ");
	out(syms[lo].name);
	out("+");
	out_hex(pc - syms[lo].addr);
}

void
fault_report(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	struct sigcontext *mc = &uc->uc_mcontext;
	static const char *names[] = { [SIGILL] = "SIGILL", [SIGTRAP] = "SIGTRAP", [SIGBUS] = "SIGBUS",
		                       [SIGFPE] = "SIGFPE", [SIGSEGV] = "SIGSEGV", [SIGSYS] = "SIGSYS" };

	out("\ndarwin-launcher: ");
	out(sig < (int)(sizeof(names) / sizeof(names[0])) && names[sig] ? names[sig] : "signal");
	out(" at pc ");
	out_hex(mc->pc);
	out_sym(mc->pc);
	out("\n  address ");
	out_hex((uint64_t)si->si_addr);
	out("  lr ");
	out_hex(mc->regs[30]);
	out_sym(mc->regs[30]);
	out("\n  sp ");
	out_hex(mc->sp);
	out("  pstate ");
	out_hex(mc->pstate);
	out("  tpidr ");
	uint64_t tp;
	__asm__ volatile ("mrs %0, TPIDR_EL0" : "=r"(tp));
	out_hex(tp);
	out("\n");
	for (int i = 0; i < 30; i++) {
		char n[8] = "  x00 ";
		n[3] = (char)('0' + i / 10);
		n[4] = (char)('0' + i % 10);
		out(n);
		out_hex(mc->regs[i]);
		if (i % 3 == 2) {
			out("\n");
		}
	}
	/* the frame chain, as far as it stays in the stack it started in */
	uint64_t fp = mc->regs[29], sp = mc->sp;
	out("  frames:\n");
	for (int i = 0; i < 24 && fp >= sp && fp < sp + (8 << 20) && !(fp & 7); i++) {
		uint64_t *f = (uint64_t *)(uintptr_t)fp;
		out("    ");
		out_hex(f[1]);
		out_sym(f[1]);
		out("\n");
		sp = fp;
		fp = f[0];
	}
	/* and, for a frame chain that is no help (a jump to nowhere), what on the stack looks like the kernel's code */
	out("  on the stack:\n");
	sp = mc->sp;
	for (int i = 0, n = 0; i < 512 && n < 16; i++) {
		uint64_t v = ((uint64_t *)(uintptr_t)sp)[i];
		if (v >= text_lo && v < text_hi) {
			out("    sp+");
			out_hex((uint64_t)i * 8);
			out(" ");
			out_hex(v);
			out_sym(v);
			out("\n");
			n++;
		}
	}
	raw_exit(128 + sig);
}

void
fault_catch(void)
{
	static uint8_t altstack[256 << 10];
	stack_t ss = { .ss_sp = altstack, .ss_size = sizeof(altstack) };
	struct sigaction sa;

	sigaltstack(&ss, NULL);
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = fault_report;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
	int sigs[] = { SIGILL, SIGTRAP, SIGBUS, SIGFPE, SIGSEGV, SIGSYS };
	for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
		sigaction(sigs[i], &sa, NULL);
	}
}
