/*
 * jit_test: a process's JIT, as JavaScriptCore makes it where the processor has no fast JIT permissions (APRR, SPRR):
 * its separated heap (WebKit's ExecutableAllocator.cpp, initializeSeparatedWXHeaps()) step by step -- a MAP_JIT
 * region, its writable alias by mach_vm_remap(), the thunk that writes code made execute-only, the rest R-X there and
 * RW- in the alias -- then JavaScriptCore's own, signed (jit_test.entitlements) for the JIT.
 *
 * The thunk ends in PACIBSP .. RETAB as JavaScriptCore's: on a processor without pointer authentication the kernel
 * does RETAB (arch/arm64/kernel/a64emu.c), reading it from a page the process may run and not read. Before that was
 * so, and before arch/um's fill let a process run an execute-only page, the first JIT compilation ended on SIGILL or
 * faulted forever: a run that does not end is a failure too.
 *
 * The scripts' answers are worked out apart (a 32-bit sum of truncations, in Python), not by JavaScriptCore.
 */
#include <JavaScriptCore/JavaScriptCore.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

/* (the SDK's mach_vm.h refuses iOS: the call as libsystem_kernel has it) */
extern kern_return_t mach_vm_remap(vm_map_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t, int, vm_map_t,
    mach_vm_address_t, boolean_t, vm_prot_t *, vm_prot_t *, vm_inherit_t);

#define SZ      0x40000
#define STUB    0x4000
#define PG      0x4000

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("jit_test: FAIL " __VA_ARGS__); printf("\n"); } } while (0)

static uint32_t mov_w0(unsigned v) { return 0x52800000u | (v << 5); }
#define PACIBSP 0xd503237fu
#define RETAB   0xd65f0fffu
#define RET     0xd65f03c0u

static void
separated_heap(void)
{
	uint8_t *p = mmap(NULL, SZ, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
	CHECK(p != MAP_FAILED, "mmap(MAP_JIT)");
	if (p == MAP_FAILED) {
		return;
	}
	/* the thunk, written in place before it is made execute-only, as JavaScriptCore's */
	uint32_t *t = (uint32_t *)p;
	t[0] = PACIBSP; t[1] = mov_w0(7); t[2] = RETAB;
	sys_icache_invalidate(t, 12);
	(void)*(volatile uint32_t *)(p + 4 * PG);       /* (a page read through the region before the alias exists) */

	mach_vm_address_t w = 0;
	vm_prot_t cur, max;
	kern_return_t kr = mach_vm_remap(mach_task_self(), &w, SZ, 0, VM_FLAGS_ANYWHERE | VM_FLAGS_RANDOM_ADDR,
	    mach_task_self(), (mach_vm_address_t)p, FALSE, &cur, &max, VM_INHERIT_DEFAULT);
	CHECK(kr == KERN_SUCCESS, "mach_vm_remap: %d", kr);
	if (kr != KERN_SUCCESS) {
		return;
	}
	CHECK((cur & (VM_PROT_READ | VM_PROT_WRITE)) == (VM_PROT_READ | VM_PROT_WRITE), "the alias's protection %d", cur);
	kr = vm_protect(mach_task_self(), (vm_address_t)p, STUB, TRUE, VM_PROT_EXECUTE);
	CHECK(kr == KERN_SUCCESS, "the thunk execute-only: %d", kr);
	kr = vm_protect(mach_task_self(), (vm_address_t)p + STUB, SZ - STUB, TRUE, VM_PROT_READ | VM_PROT_EXECUTE);
	CHECK(kr == KERN_SUCCESS, "the region R-X: %d", kr);
	kr = vm_protect(mach_task_self(), (vm_address_t)w, SZ, TRUE, VM_PROT_READ | VM_PROT_WRITE);
	CHECK(kr == KERN_SUCCESS, "the alias RW-: %d", kr);

	int (*thunk)(void) = (int (*)(void))(void *)p;
	const int got = thunk();
	CHECK(got == 7, "the execute-only thunk gave %d", got);
	(void)*(volatile uint32_t *)(p + 2 * PG);       /* (another, read through the region after) */
	for (unsigned pg = 1; pg < SZ / PG; pg++) {
		uint32_t *wa = (uint32_t *)(w + pg * PG + 0x40), *xa = (uint32_t *)(p + pg * PG + 0x40);
		wa[0] = mov_w0(100 + pg); wa[1] = RET;
		sys_icache_invalidate(xa, 8);
		CHECK(xa[0] == mov_w0(100 + pg), "page %u: the region reads %#x, the alias wrote %#x", pg, xa[0],
		    mov_w0(100 + pg));
		const int r = ((int (*)(void))(void *)xa)();
		CHECK(r == (int)(100 + pg), "page %u: ran %d", pg, r);
	}
	uint32_t *wa = (uint32_t *)(w + PG + 0x40), *xa = (uint32_t *)(p + PG + 0x40);
	wa[0] = mov_w0(55);
	sys_icache_invalidate(xa, 8);
	const int r = ((int (*)(void))(void *)xa)();
	CHECK(r == 55, "rewritten through the alias: ran %d", r);
	printf("jit_test: %s  the separated heap (alias at %#llx)\n", failures ? "FAIL" : "ok  ", (unsigned long long)w);
}

static long
run(JSGlobalContextRef ctx, const char *src, char *got, size_t n)
{
	struct timespec t0, t1;
	JSStringRef s = JSStringCreateWithUTF8CString(src);
	JSValueRef exc = NULL;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	JSValueRef v = JSEvaluateScript(ctx, s, NULL, NULL, 1, &exc);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	JSStringRelease(s);
	snprintf(got, n, "(exception)");
	if (v != NULL) {
		JSStringRef r = JSValueToStringCopy(ctx, v, NULL);
		JSStringGetUTF8CString(r, got, n);
		JSStringRelease(r);
	}
	return (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000);
}

/* the same loop of 10 million: ToInt32 of a double (i * 1.5 + 0.25) each, and of whole numbers only */
static void
javascriptcore(void)
{
	static const struct {
		const char *what, *src, *want;
	} scripts[] = {
		{ "doubles |0", "function f(n) { var t = 0; for (var i = 0; i < n; i++) t = (t + ((i * 1.5 + 0.25) | 0)) | 0;"
		  " return t; } var r = 0; for (var k = 0; k < 20; k++) r = f(500000); r", "-1479061024" },
		{ "whole numbers", "function g(n) { var t = 0; for (var i = 0; i < n; i++) t = (t + ((i * 3 + 1) >> 1)) | 0;"
		  " return t; } var r = 0; for (var k = 0; k < 20; k++) r = g(500000); r", "-1478811024" },
	};
	JSGlobalContextRef ctx = JSGlobalContextCreate(NULL);
	for (int round = 0; round < 3; round++) {
		for (unsigned i = 0; i < sizeof(scripts) / sizeof(scripts[0]); i++) {
			char got[64];
			const long ms = run(ctx, scripts[i].src, got, sizeof(got));
			const int ok = strcmp(got, scripts[i].want) == 0;
			failures += !ok;
			printf("jit_test: %s  round %d, %s: %ld ms (%s%s%s)\n", ok ? "ok  " : "FAIL", round, scripts[i].what, ms,
			    got, ok ? "" : ", not ", ok ? "" : scripts[i].want);
		}
	}
	JSGlobalContextRelease(ctx);
}

int
main(void)
{
	separated_heap();
	javascriptcore();
	printf("jit_test: %s\n", failures ? "FAIL" : "ok");
	return failures != 0;
}
