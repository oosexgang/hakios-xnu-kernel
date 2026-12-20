/*
 * What the kernel says of a program in trouble (arch/arm64/kernel/user_stacks.c and user_exception_trace.c), for the places
 * of the kernel that see it happen: signals, exceptions, abort().
 */
#ifndef _SYS_BOARD_TRACE_H_
#define _SYS_BOARD_TRACE_H_

#include <mach/mach_types.h>
#include <mach/exception_types.h>
#include <sys/cdefs.h>

__BEGIN_DECLS
/* ---- into the loader's log, always ---- */

/* On the dying thread: where it was when the signal SIG came that ends its program. */
void darwin_crash_report(const char *name, int pid, int sig);
/* Where every thread of an application is that a watchdog is about to end. The caller holds the process, and no lock. */
void darwin_late_report(task_t task, const char *name, int pid);
/* Where the threads of the programs are that boot-arg stacks= names. */
void darwin_user_stacks(void);

/* ---- to the console, when a boot argument asks (systrace=, ustacks=) ---- */

void user_exception_trace(exception_type_t exception, mach_exception_data_t code, mach_msg_type_number_t count, thread_t thread);
/* The current thread calls abort(). */
void user_abort_trace(void);
/* ustacks= once, now, of the program NAME. */
void ustacks_now(const char *name);
__END_DECLS

#endif /* _SYS_BOARD_TRACE_H_ */
