/*
 * hakios: symbols that Darwin 26 (xnu-12377) moved out of the open source into the per-SoC closed
 * KernelSupport library (lib<MACHINE>.os.<CONFIG>.a).  A non-Apple board (BCM2837) has no such
 * library, so provide minimal definitions here, each the safe default for a development board.
 * (master_cpu, once here too, is gone: nothing in this kernel set it, and with it at -1 the boot
 * processor took itself for another one -- boot_cpu_id is the boot processor's number.)
 */
#include <mach/mach_types.h>
#include <kern/kern_types.h>

/* Not production-fused: this is a bring-up/development board. */
boolean_t
ml_device_is_prod_fused(void)
{
	return FALSE;
}

/* Jetsam critical-pressure thresholds; memorystatus_init() recomputes both at boot. */
unsigned int memorystatus_available_pages_critical = 0;
unsigned int memorystatus_available_pages_critical_base = 0;
