/*
 * objc_race [SECONDS]: Objective-C's method cache filled and read at once, over and over (60 s). A class of 32 methods
 * made here; one thread lets its cache go (_objc_flush_caches) as fast as it can, six call the 32 in a loop, each answer
 * checked (the method gives back its own selector). A bucket is {IMP, SEL}, written with one STP and read by
 * objc_msgSend with one LDP; on a processor without LSE2 the pair may be read torn -- its SEL with its IMP still 0 --
 * and objc_msgSend branches to 0: the process ends by signal 11 at pc 0. The kernel of the GSI makes the cache's hits
 * test their IMP (gsi/kernel/gsi_lse.h: gsi_lse_objc_site(); boot-arg gsi_objc).
 *
 * On redwood, under the GSI, 90 s runs from the job list: with gsi_objc=0, six of eight ended at pc 0, each within
 * seconds -- all but each boot's first, which the boot slowed (0.6 billion calls against 20); as the kernel is, six of
 * six whole, 96 billion calls, none wrong. Built as cpu_test is (xnu-clang -arch arm64 -lobjc, pacstrip, ldid -S).
 */
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define NSEL 32
#define NTHREADS 6
static SEL sels[NSEL];
static id obj;
static Class cls;
static atomic_int stop;
static atomic_ullong calls, wrong;

static uintptr_t method(id self, SEL cmd) { (void)self; return (uintptr_t)cmd; }

static void *caller(void *a) {
	unsigned k = (unsigned)(uintptr_t)a;
	unsigned long long n = 0, bad = 0;
	uintptr_t (*send)(id, SEL) = (uintptr_t (*)(id, SEL))objc_msgSend;
	while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
		for (unsigned j = 0; j < NSEL; j++) {
			SEL s = sels[(j + k) % NSEL];
			if (send(obj, s) != (uintptr_t)s) bad++;
		}
		n += NSEL;
	}
	atomic_fetch_add(&calls, n);
	atomic_fetch_add(&wrong, bad);
	return NULL;
}

int main(int argc, char **argv) {
	int seconds = argc > 1 ? atoi(argv[1]) : 60;
	void (*flush)(Class) = (void (*)(Class))dlsym(RTLD_DEFAULT, "_objc_flush_caches");
	if (flush == NULL) { printf("objc_race: no _objc_flush_caches\n"); return 1; }
	cls = objc_allocateClassPair(objc_getClass("NSObject"), "DarwinObjcRace", 0);
	for (unsigned j = 0; j < NSEL; j++) {
		char name[16];
		snprintf(name, sizeof(name), "race%u", j);
		sels[j] = sel_registerName(name);
		class_addMethod(cls, sels[j], (IMP)method, "Q@:");
	}
	objc_registerClassPair(cls);
	obj = class_createInstance(cls, 0);
	pthread_t t[NTHREADS];
	for (unsigned k = 0; k < NTHREADS; k++) pthread_create(&t[k], NULL, caller, (void *)(uintptr_t)(k * 5));
	unsigned long long rounds = 0;
	time_t end = time(NULL) + seconds;
	while (time(NULL) < end) {
		for (int r = 0; r < 64; r++) flush(cls);
		rounds += 64;
	}
	atomic_store(&stop, 1);
	for (unsigned k = 0; k < NTHREADS; k++) pthread_join(t[k], NULL);
	printf("objc_race: %s: %llu flushes, %llu calls, %llu wrong answers in %d s\n", atomic_load(&wrong) ? "FAIL" : "ok",
	    rounds, (unsigned long long)atomic_load(&calls), (unsigned long long)atomic_load(&wrong), seconds);
	return 0;
}
