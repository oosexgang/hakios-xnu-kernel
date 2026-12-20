/*
 * A device's interrupt, taken by its driver: the shared peripheral interrupts (SPIs) of the GICv3 (osfmk/arm64/gic_v3_irq.c). INTID is the
 * controller's own number: the device tree's "interrupts" of an SPI plus 32.
 */
#ifndef _SYS_BOARD_IRQ_H_
#define _SYS_BOARD_IRQ_H_

#include <mach/kern_return.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/cdefs.h>

__BEGIN_DECLS
/*
 * Taken, edge- or level-triggered, at the default priority, by the processor this runs on, and enabled. From a thread. HANDLER runs with
 * interrupts off, before the interrupt is ended: of a level-triggered one it has to quiet the source, or to mask the interrupt and leave
 * the rest to a thread, which unmasks it.
 */
kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
/* Given back: disabled, nothing of it pending, and no handler of it running any more when this returns. */
void gic_v3_spi_detach(uint32_t intid);
void gic_v3_spi_mask(uint32_t intid);
void gic_v3_spi_unmask(uint32_t intid);
/* How many have come since it was taken. */
uint64_t gic_v3_spi_count(uint32_t intid);

/* ---- for the processors' own code (osfmk/arm64/psci_smp.c, loader_return.c): this processor's part ---- */

void gic_v3_irq_cpu_init(void);        /* its interface and its redistributor set up: from PE_init_cpu(), on each */
void gic_v3_irq_quiesce(void);         /* what it had acknowledged is ended, the drivers' interrupts are off: the loader can take over */
void gic_v3_irq_cpu_shutdown(void);    /* nothing left that could interrupt it: it is about to be switched off */
void gic_v3_irq_sleep_enter(void);     /* only its own timer may wake it ... */
void gic_v3_irq_sleep_exit(void);      /* ... and all as it was */
__END_DECLS

#endif /* _SYS_BOARD_IRQ_H_ */
