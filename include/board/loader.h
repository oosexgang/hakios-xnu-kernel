/*
 * The loader that started this kernel, from the kernel's side (arch/arm64/kernel/loader_return.c, loader_log.c): the log it keeps, what it shows and fetches
 * while the kernel runs, and the way back to it.
 *
 * Its log is memory the loader left: a line is there as soon as it is written, also when the kernel ends in the next instant, and can be
 * read while the phone runs. It needs no console, no lock that sleeps and no interrupts, so it may be written from anywhere.
 */
#ifndef _SYS_BOARD_LOADER_H_
#define _SYS_BOARD_LOADER_H_

#include <stdbool.h>
#include <stdint.h>
#include <sys/cdefs.h>

__BEGIN_DECLS
/* ---- its log ---- */

void loader_log_putc(char c);
void loader_log_line(const char *line);        /* a whole line at once: those of other processors come before it or after it */
/*
 * The same with a format, for a part of the kernel that speaks rarely (drivers/input/input.c): "tl:" is the line's beginning by custom.
 * A driver has darwin_say() instead (drivers/board/log.h), which is in the kernel's log too.
 */
void darwin_tl(const char *format, ...) __printflike(1, 2);

/* ---- the way back ---- */

/* Every driver put away, the other processors off, the log in order: and the loader goes on. Comes back on one processor only. */
void loader_return(void);
/* Bring-up: ends the run here, if the loader asked for this number. */
void loader_checkpoint(uint64_t number);

/* ---- what it reads while the kernel runs ---- */

/* A sign of life, for one that watches from another core: how many there have been. (arch/arm64/kernel/heartbeat.c, and psci_smp.c asleep) */
uint64_t loader_beat(void);
/* The host has asked it for the end of the run. */
bool loader_stop_asked(void);

/* The frame on the screen now: where in memory, and how it is laid out. */
void loader_screen_shown(uint64_t physical);
void loader_screen_shown_frame(uint64_t physical, uint32_t width, uint32_t height, uint32_t stride);
/* A recording of the screen, and one of the sound, to fetch when the run is over: { physical address, bytes, the kernel's address }. */
extern uint64_t loader_recording[3];
extern uint64_t loader_sound[3];
__END_DECLS

#endif /* _SYS_BOARD_LOADER_H_ */
