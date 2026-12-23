/*
 * Darwin arch/um: what the kernel calls of the machine's code and arch/um does not have yet. Each says its
 * name and stops the kernel (um_unimplemented). Generated from the image's undefined symbols; an entry goes
 * when its real one is written (osfmk/um/).
 */
#include <stdint.h>

__attribute__((noreturn)) void um_unimplemented(const char *name);

#define UM_UNIMPLEMENTED(f) void f(void); void f(void) { um_unimplemented(#f); }

UM_UNIMPLEMENTED(arm64_force_wfi_clock_gate)
UM_UNIMPLEMENTED(arm64_prepare_for_sleep)
UM_UNIMPLEMENTED(dtrace_nofault_copy16)
UM_UNIMPLEMENTED(dtrace_nofault_copy32)
UM_UNIMPLEMENTED(dtrace_nofault_copy64)
UM_UNIMPLEMENTED(dtrace_nofault_copy8)
UM_UNIMPLEMENTED(gic_v3_spi_attach)
UM_UNIMPLEMENTED(gic_v3_spi_count)
UM_UNIMPLEMENTED(gic_v3_spi_detach)
UM_UNIMPLEMENTED(gic_v3_spi_mask)
UM_UNIMPLEMENTED(gic_v3_spi_unmask)
UM_UNIMPLEMENTED(Idle_context)
UM_UNIMPLEMENTED(Idle_load_context)
UM_UNIMPLEMENTED(psci_smp_cpu_sleep)
UM_UNIMPLEMENTED(psci_smp_sleep_boot_cpu)
UM_UNIMPLEMENTED(resume_idle_cpu)
UM_UNIMPLEMENTED(Shutdown_context)
UM_UNIMPLEMENTED(start_cpu)


/* data of the machine's that nothing here sets yet */
char ResetHandlerData[256] __attribute__((aligned(64)));
char SleepToken[64];
