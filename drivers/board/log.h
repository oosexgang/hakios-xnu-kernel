/*
 * What a driver says, where it can be read while the phone runs.
 *
 * The kernel's own log reaches the loader when a run is over, and a run that ends in a reset without
 * a word leaves none. The loader also keeps a log the kernel writes to directly (osfmk/arm64/
 * loader_return.c), which it can show during a run: a driver's lines go there at once, and to the
 * kernel's log as well where that may be written.
 *
 * It may not be written with interrupts off: the console panics there ("Console I/O from
 * interrupt-disabled context"), which is where a driver is on the way back to the loader.
 */
#ifndef _DARWIN_LOG_H
#define _DARWIN_LOG_H

#include <stdarg.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <sys/board/loader.h>

enum { DARWIN_LOG_LOADER = 1, DARWIN_LOG_KERNEL = 2, DARWIN_LOG_BOTH = DARWIN_LOG_LOADER | DARWIN_LOG_KERNEL };

/* The line to the logs `where' names. Returns its length. */
static inline int __printflike(2, 0)
darwin_vlog(unsigned where, const char *format, va_list list)
{
	char line[400];
	int length = vsnprintf(line, sizeof(line), format, list);

	/* the whole line under the log's lock (loader_return.c): a driver's own thread and a caller of it
	 * that both say something were written a character each, interleaved -- the workbench's torch
	 * test read "THE LIGHT IS DARWIN'S (/dev/hakiotorch: 43813.389 s: a s-torch) fregister thrat" */
#if DARWIN_UM
	/* (arch/um: the loader's log and the kernel's console are one, the launcher's output: once is enough) */
	if (where == DARWIN_LOG_BOTH) {
		where = DARWIN_LOG_KERNEL;
	}
#endif
	if (where & DARWIN_LOG_LOADER) {
		loader_log_line(line);
	}
	if (where & DARWIN_LOG_KERNEL) {
		printf("%s", line);
	}
	return length;
}

/* To both logs; with interrupts off, to the loader's only. What a driver wants unless it knows better. */
static inline int __printflike(1, 2)
darwin_say(const char *format, ...)
{
	va_list list;
	int length;

	va_start(list, format);
	length = darwin_vlog(ml_get_interrupts_enabled() ? DARWIN_LOG_BOTH : DARWIN_LOG_LOADER, format, list);
	va_end(list);
	return length;
}

/*
 * A driver's own say(), or another name for a second kind of line (tell(): the few that say how it went): to the logs that
 * `where' names at the time of the call -- the driver's own rule, as "not to the kernel's on the way back to the loader"
 * (where interrupts are off), or "not to the loader's while all goes as it should".
 */
#define DARWIN_DEFINE_LOG(name, where)                                          \
	static int name(const char *format, ...) __printflike(1, 2);            \
	static DARWIN_DEFINE_SHARED_LOG(name, where)
/* ... for a driver of several files: the others find it declared in the header they share */
#define DARWIN_DEFINE_SHARED_LOG(name, where)                                   \
	int                                                                     \
	name(const char *format, ...)                                           \
	{                                                                       \
		va_list list;                                                   \
		int length;                                                     \
                                                                                \
		va_start(list, format);                                         \
		length = darwin_vlog((where), format, list);                    \
		va_end(list);                                                   \
		return length;                                                  \
	}
#define DARWIN_DEFINE_SAY(kernel_log_too)       DARWIN_DEFINE_LOG(say, (kernel_log_too) ? DARWIN_LOG_BOTH : DARWIN_LOG_LOADER)

#endif /* _DARWIN_LOG_H */
