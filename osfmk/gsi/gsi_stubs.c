/*
 * Darwin GSI: what the kernel calls of the machine's code and the GSI does not have yet. Each says its
 * name and stops the kernel (gsi_unimplemented). Generated from the image's undefined symbols; an entry goes
 * when its real one is written (osfmk/gsi/).
 */
#include <stdint.h>

__attribute__((noreturn)) void gsi_unimplemented(const char *name);

#define GSI_UNIMPLEMENTED(f) void f(void); void f(void) { gsi_unimplemented(#f); }

GSI_UNIMPLEMENTED(arm64_force_wfi_clock_gate)
GSI_UNIMPLEMENTED(arm64_prepare_for_sleep)
GSI_UNIMPLEMENTED(dtrace_nofault_copy16)
GSI_UNIMPLEMENTED(dtrace_nofault_copy32)
GSI_UNIMPLEMENTED(dtrace_nofault_copy64)
GSI_UNIMPLEMENTED(dtrace_nofault_copy8)
GSI_UNIMPLEMENTED(gic_v3_spi_attach)
GSI_UNIMPLEMENTED(gic_v3_spi_count)
GSI_UNIMPLEMENTED(gic_v3_spi_detach)
GSI_UNIMPLEMENTED(gic_v3_spi_mask)
GSI_UNIMPLEMENTED(gic_v3_spi_unmask)
GSI_UNIMPLEMENTED(Idle_context)
GSI_UNIMPLEMENTED(Idle_load_context)
GSI_UNIMPLEMENTED(psci_smp_cpu_sleep)
GSI_UNIMPLEMENTED(psci_smp_sleep_boot_cpu)
GSI_UNIMPLEMENTED(resume_idle_cpu)
GSI_UNIMPLEMENTED(Shutdown_context)
GSI_UNIMPLEMENTED(start_cpu)


/* data of the machine's that nothing here sets yet */
char ResetHandlerData[256] __attribute__((aligned(64)));
char SleepToken[64];
