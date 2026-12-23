/*
 * Darwin arch/um: the processors other than the boot processor (Documentation/um.md).
 *
 * What osfmk/arm64/psci_smp.c is on a phone, for the platform expert (iokit/Kernel/GenericARMPE.cpp): there the
 * firmware starts a core at the kernel's reset vector (PSCI CPU_ON) and signals between the processors are the
 * GIC's; here a processor is started as a thread of the launcher's process, which goes the way a core out of
 * reset goes (um_start_cpu(): arm_init_cpu()'s order), and a signal is an interrupt raised on the processor
 * (um_cpu_raise(), UM_IRQ_IPI: cpu_signal_handler() takes it).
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

#include "um_boot.h"
#include "um_linux.h"
#include "um_cpu.h"

extern void um_start_cpu(cpu_data_t *cdp) __dead2;

#define UM_SMP_START_SECONDS    5       /* how long a started processor is waited for */
#define UM_SMP_START_STACK      (32 * 1024)

/* where a processor is until its first thread runs (its own: the interrupt stack is the processor's to use) */
static uint8_t um_smp_start_stack[MAX_CPUS][UM_SMP_START_STACK] __attribute__((aligned(16)));
static uint32_t um_smp_cpu_stage[MAX_CPUS];             /* PSCI_SMP_CPU_*, by cpu number */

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
	os_atomic_store(&um_smp_cpu_stage[cpu_number()], stage, release);
}

/* ... all the way: from GenericARMCPU::initCPU(), where the scheduler takes it. */
void
psci_smp_cpu_running(void)
{
	psci_smp_cpu_reached(PSCI_SMP_CPU_RUNNING);
}

static void
um_smp_main(void *arg)
{
	um_start_cpu((cpu_data_t *)arg);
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
	os_atomic_store(&um_smp_cpu_stage[cpu], PSCI_SMP_CPU_ASKED, release);
	tid = um_clone_thread(&um_smp_start_stack[cpu][UM_SMP_START_STACK], um_smp_main, cdp);
	if (tid < 0) {
		os_atomic_store(&um_smp_cpu_stage[cpu], 0, release);
		printf("um: cpu %d was not started: clone() %ld\n", cpu, tid);
		return KERN_FAILURE;
	}

	clock_interval_to_deadline(UM_SMP_START_SECONDS, NSEC_PER_SEC, &deadline);
	do {
		stage = os_atomic_load(&um_smp_cpu_stage[cpu], acquire);
		if (stage >= PSCI_SMP_CPU_RUNNING) {
			return KERN_SUCCESS;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	} while (mach_absolute_time() < deadline);

	printf("um: cpu %d was started %d seconds ago and has not joined: %s\n", cpu, UM_SMP_START_SECONDS,
	    stage >= PSCI_SMP_CPU_IN_KERNEL ? "it got as far as um_start_cpu()" : "its thread never ran");
	return KERN_FAILURE;
}

/* (the GIC's software interrupt on a phone: cpu_signal()'s, through GenericARMCPU::signalCPU()) */
void
gic_v3_irq_signal(uint32_t phys_id)
{
	for (int cpu = 0; cpu <= ml_get_max_cpu_number(); cpu++) {
		cpu_data_t *cdp = cpu_datap(cpu);

		if (cdp != NULL && cdp->cpu_phys_id == phys_id) {
			um_cpu_raise(cdp, UM_IRQ_IPI);
			return;
		}
	}
}

/* The whole machine restarted: the launcher ends with UM_EXIT_RESET, and whoever started it starts it again. */
void um_console_flush(void);

void
psci_system_reset(void)
{
	um_console_flush();
	um_sys1(LNX_exit_group, UM_EXIT_RESET);
}
