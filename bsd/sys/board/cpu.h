/*
 * The processors, for who wants to say something of them or ask: what the interface does, which the governor hurries for; how high the
 * thermal limiter lets them go; which of them are slow; and what keeps an eye on them while they sleep.
 */
#ifndef _SYS_BOARD_CPU_H_
#define _SYS_BOARD_CPU_H_

#include <stdbool.h>
#include <stdint.h>
#include <sys/cdefs.h>

__BEGIN_DECLS
/* ---- the governor (bsd/dev/board/cpufreq/cpufreq.c): these two from any context but an interrupt's, and cheap ---- */

void darwin_cpufreq_hint(void);        /* a finger is on the screen */
void darwin_cpufreq_frame(void);       /* a frame was shown */
/* When the finger was (mach_absolute_time(); 0: not yet), for the display's driver, which refreshes faster under one. */
uint64_t darwin_touched_at(void);

/* ---- for the thermal limiter (bsd/dev/board/power/thermal.c) ---- */

/* Whether the governor sets GROUP's row of the frequency table, and then its top row; and the highest it may take from here on. */
bool darwin_cpufreq_governed(unsigned group, uint32_t *top);
void darwin_cpufreq_cap(unsigned group, uint32_t row);
/* Where the firmware sets the frequencies (bsd/dev/board/cpufreq/scmi_perf.c): a domain's level as found and its top, 0 when there is none to
 * set; and a level asked for: the firmware's status, 0 for done. */
int darwin_scmi_perf_domain(unsigned domain, uint32_t *found, uint32_t *top);
int darwin_scmi_perf_set(unsigned domain, uint32_t level);
/*
 * How far the limiter holds the processors back now, 0 to *OF (OF may be NULL): for a driver whose own part makes heat as well.
 */
uint32_t darwin_thermal_step(uint32_t *of);
/* The processors given back the rows they were found at. */
void darwin_cpufreq_quiesce(void);

/* ---- measuring (boot arguments) ---- */

void darwin_ddr_init(bool with_cpufreq);       /* ddr=: the memory's bandwidth, asked of RPMh (bsd/dev/board/cpufreq/ddr.c) */
void darwin_cpuload_start(void);               /* cpuload=MS: how busy each core is (bsd/dev/board/core/bench.c) */
void darwin_membench(void);                    /* membench=: how fast the cores get at memory */
void darwin_cputop_start(void);                /* cputop=S: which processes the processors' time goes to (bsd/dev/board/core/cputop.c) */

/* ---- the slower cores (osfmk/arm64/psci_smp.c) ---- */

/*
 * How many the topology has, for work that streams through memory and should leave the faster ones to the interface; and the calling
 * thread bound to the n-th of them that is up, which it then runs on: -1, and the thread as it was, when there is no such core.
 */
unsigned darwin_slow_cores(void);
int darwin_bind_slow_core(unsigned n);

/* ---- while the system sleeps: for the one processor left, with its interrupts off ---- */

/* The hypervisor's watchdog fed and the loader's heartbeat raised; true: the host has asked for the run's end (osfmk/arm64/heartbeat.c). */
bool darwin_sleep_alive(bool feed);
/* The power button is held: the system wakes (bsd/dev/board/input/buttons.c); and that it did, for that driver to report the press. */
bool darwin_buttons_power_down(void);
extern volatile bool darwin_buttons_woke;

/* ---- the whole phone ---- */

/* Restarted by its firmware (PSCI SYSTEM_RESET), not back to the loader; does not come back unless the firmware refuses. */
void psci_system_reset(void);
__END_DECLS

#endif /* _SYS_BOARD_CPU_H_ */
