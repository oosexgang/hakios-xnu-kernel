/*
 * Darwin GSI: the processors other than the boot processor (Documentation/gsi-internals.md).
 *
 * What osfmk/arm64/psci_smp.c is on a phone, for the platform expert (iokit/Kernel/GenericARMPE.cpp): there the
 * firmware starts a core at the kernel's reset vector (PSCI CPU_ON) and signals between the processors are the
 * GIC's; here a processor is started as a thread of the launcher's process, which goes the way a core out of
 * reset goes (gsi_start_cpu(): arm_init_cpu()'s order), and a signal is an interrupt raised on the processor
 * (gsi_cpu_raise(), GSI_IRQ_IPI: cpu_signal_handler() takes it).
 */
#include <mach/mach_types.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <kern/debug.h>
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <machine/atomic.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/machine_routines.h>
#include <arm64/psci_smp.h>

#include "gsi_boot.h"
#include "gsi_linux.h"
#include "gsi_cpu.h"

extern void gsi_start_cpu(cpu_data_t *cdp) __dead2;

#define GSI_SMP_START_SECONDS   5       /* how long a started processor is waited for */
#define GSI_SMP_START_STACK     (32 * 1024)

/* where a processor is until its first thread runs (its own: the interrupt stack is the processor's to use) */
static uint8_t gsi_smp_start_stack[MAX_CPUS][GSI_SMP_START_STACK] __attribute__((aligned(16)));
static uint32_t gsi_smp_cpu_stage[MAX_CPUS];            /* PSCI_SMP_CPU_*, by cpu number */

/* (GenericARMPE's: the time a sleeping system is to wake at -- the system does not sleep here yet) */
uint64_t psci_sleep_wake_at;

void
psci_smp_init(void)
{
}

/* A processor other than the boot processor says how far it has come. */
void
psci_smp_cpu_reached(uint32_t stage)
{
	os_atomic_store(&gsi_smp_cpu_stage[cpu_number()], stage, release);
}

/* ... all the way: from GenericARMCPU::initCPU(), where the scheduler takes it. */
void
psci_smp_cpu_running(void)
{
	psci_smp_cpu_reached(PSCI_SMP_CPU_RUNNING);
}

static void
gsi_smp_main(void *arg)
{
	gsi_start_cpu((cpu_data_t *)arg);
}

/*
 * Start a registered processor: the platform's half of cpu_start(). Waits until the processor has joined the
 * scheduler, as on a phone, and says what became of it if it has not.
 */
kern_return_t
psci_smp_start_cpu(int cpu)
{
	cpu_data_t *cdp = cpu_datap(cpu);
	uint64_t deadline;
	uint32_t stage = 0;
	long tid;

	if (cdp == NULL || cpu < 0 || cpu >= MAX_CPUS) {
		return KERN_INVALID_ARGUMENT;
	}
	os_atomic_store(&gsi_smp_cpu_stage[cpu], PSCI_SMP_CPU_ASKED, release);
	tid = gsi_clone_thread(&gsi_smp_start_stack[cpu][GSI_SMP_START_STACK], gsi_smp_main, cdp);
	if (tid < 0) {
		os_atomic_store(&gsi_smp_cpu_stage[cpu], 0, release);
		printf("gsi: cpu %d was not started: clone() %ld\n", cpu, tid);
		return KERN_FAILURE;
	}

	clock_interval_to_deadline(GSI_SMP_START_SECONDS, NSEC_PER_SEC, &deadline);
	do {
		stage = os_atomic_load(&gsi_smp_cpu_stage[cpu], acquire);
		if (stage >= PSCI_SMP_CPU_RUNNING) {
			return KERN_SUCCESS;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	} while (mach_absolute_time() < deadline);

	printf("gsi: cpu %d was started %d seconds ago and has not joined: %s\n", cpu, GSI_SMP_START_SECONDS,
	    stage >= PSCI_SMP_CPU_IN_KERNEL ? "it got as far as gsi_start_cpu()" : "its thread never ran");
	return KERN_FAILURE;
}

/* (the GIC's software interrupt on a phone: cpu_signal()'s, through GenericARMCPU::signalCPU()) */
void
gic_v3_irq_signal(uint32_t phys_id)
{
	for (int cpu = 0; cpu <= ml_get_max_cpu_number(); cpu++) {
		cpu_data_t *cdp = cpu_datap(cpu);

		if (cdp != NULL && cdp->cpu_phys_id == phys_id) {
			gsi_cpu_raise(cdp, GSI_IRQ_IPI);
			return;
		}
	}
}

/* The whole machine restarted: the launcher ends with GSI_EXIT_RESET, and whoever started it starts it again. */
void gsi_console_flush(void);

void
psci_system_reset(void)
{
	gsi_console_flush();
	gsi_sys1(LNX_exit_group, GSI_EXIT_RESET);
}
