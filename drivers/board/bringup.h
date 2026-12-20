/*
 * A part brought up one step at a time, and told to the log as it goes: for hardware nobody here has started before, where the wrong
 * register stops the phone without a word. A step says what it is about to do, gives the loader (which reads the log from another core)
 * the time to note it if the step has not been seen to work, and then does it; every register read is said with what it held, every
 * write before it is made. What a run that ended said last is then where it ended.
 *
 * The file that includes this one gives, before:
 *   BRINGUP_OF              the driver's name at the beginning of each line: "wifi"
 *   printf                  where the lines go (board/log.h), as a function or a macro
 *   rd(), wr()              from board/mmio.h, with DARWIN_MMIO_EXACT: one access is one plain load or store
 * and if it wants to:
 *   BRINGUP_LEAVING         true on the way back to the loader, where nothing waits
 *   BRINGUP_SILENT          true while accesses are repeated that have been said once: get() and put() say nothing
 *   BRINGUP_WATCH(what, physical) and BRINGUP_WATCHED()   called right before and right after every access
 */
#ifndef DARWIN_BRINGUP_H
#define DARWIN_BRINGUP_H

#include "kernel.h"
#include "time.h"

#ifndef BRINGUP_LEAVING
#define BRINGUP_LEAVING         false
#endif
#ifndef BRINGUP_SILENT
#define BRINGUP_SILENT          false
#endif
#ifndef BRINGUP_WATCH
#define BRINGUP_WATCH(what, physical)   ((void)0)
#define BRINGUP_WATCHED()               ((void)0)
#endif

static uint32_t step;                   /* the one being performed, from 1 */
static uint32_t new_from;               /* the first of the steps that have not been seen to work: they wait */
static uint32_t pause_ms = 2200;        /* ... so long, after each announcement */
static uint32_t fine;                   /* ... and before every single access as well */
static char last_write[96] = "nothing written";         /* what the run says at its end that it did last */

/* A line about the step being performed, with its number. */
#define step_say(format, ...)           printf(BRINGUP_OF ": %u: " format, step, ##__VA_ARGS__)

/* A stretch of registers; mapped when a step first needs it. */
struct block {
	const char *    name;
	uint32_t        phys, size;
	vm_offset_t     base;
};

static void __attribute__((unused))
need(struct block *b)
{
	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
}

/* Time for the loader to note what has just been said, where it is not yet known to be harmless. */
static void __attribute__((unused))
hold(bool single_access)
{
	if (step >= new_from && pause_ms != 0 && (!single_access || fine) && !BRINGUP_LEAVING) {
		sleep_ms(pause_ms);
	}
}

/* What a step is about to do, in a line. */
static void __attribute__((unused))
announce(const char *what)
{
	printf(BRINGUP_OF ": step %u: %s\n", step, what);
	hold(false);
}

/* A register read and said. */
static uint32_t __attribute__((unused))
get(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	need(b);
	if (step >= new_from && fine && !BRINGUP_SILENT) {
		step_say("about to read %s %s at %#x\n", b->name, name, b->phys + offset);
		hold(true);
	}
	BRINGUP_WATCH(b->name, b->phys + offset);
	value = rd(b->base + offset);
	BRINGUP_WATCHED();
	if (!BRINGUP_SILENT) {
		step_say("%s %s (%#x) = %#x\n", b->name, name, b->phys + offset, value);
	}
	return value;
}

/* A register said and written. */
static void __attribute__((unused))
put(struct block *b, const char *name, uint32_t offset, uint32_t value)
{
	need(b);
	if (!BRINGUP_SILENT) {
		step_say("about to write %s %s at %#x: %#x\n", b->name, name, b->phys + offset, value);
		snprintf(last_write, sizeof(last_write), "step %u wrote %#x to %s %s at %#x", step, value, b->name, name, b->phys + offset);
		hold(true);
	}
	BRINGUP_WATCH(b->name, b->phys + offset);
	wr(b->base + offset, value);
	BRINGUP_WATCHED();
}

/*
 * The steps from the first to `last', but those whose bit is set in `skipped', until one fails: the last that was done, 0 for none,
 * and in *failed the one that was not. From then on nothing waits any more: what follows has been announced.
 */
static uint32_t __attribute__((unused))
bringup_run(bool (*const steps[])(void), uint32_t last, uint32_t skipped, uint32_t *failed)
{
	uint32_t done = 0;

	*failed = 0;
	for (step = 1; step <= last; step++) {
		if (step < 32 && (skipped & 1u << step)) {
			continue;
		}
		if (!steps[step - 1]()) {
			printf(BRINGUP_OF ": step %u: FAILED; the steps after it are not attempted\n", step);
			*failed = step;
			break;
		}
		printf(BRINGUP_OF ": step %u: done\n", step);
		done = step;
	}
	step = done;
	new_from = ~0u;
	return done;
}

#endif /* DARWIN_BRINGUP_H */
