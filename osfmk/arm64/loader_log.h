/*
 * The loader's log (loader_log.c) as the way back to the loader needs it (loader_return.c). What everybody else writes
 * into it with is sys/board/loader.h's: loader_log_putc(), loader_log_line().
 */
#ifndef _ARM64_LOADER_LOG_H_
#define _ARM64_LOADER_LOG_H_

#include <stdbool.h>
#include <stdint.h>

#define LOADER_LOG_SIZE (1536 * 1024)           /* all of it: the two parts below, and what is appended on the way out */
#define LOADER_LOG_HEAD (256 * 1024)            /* the start of the boot */
#define LOADER_LOG_RING (1024 * 1024)           /* the most recent */

/* Where it is: for a loader that reads it while the kernel runs (struct loader_live). LOADER_LOG_LEN is start.s's too. */
extern char     loader_log[LOADER_LOG_SIZE];
extern uint32_t loader_log_len, loader_log_ring_at;
extern bool     loader_log_wrapped;

void loader_log_puts(const char *s);

/* On the way out, in this order; after the first of them characters are only appended, and there is no ring any more. */
void loader_log_linearize(void);                /* the parts in order, the oldest first */
void loader_log_append_kept(void);              /* the lines kept, if there are any */
void loader_log_append_msgbuf(void);            /* what printf() wrote, whether a console showed it or not */

/* The kept lines into the log while the kernel still runs: the host reads it live, and never sees what is appended. */
void loader_log_replay_kept(void);

#endif /* _ARM64_LOADER_LOG_H_ */
