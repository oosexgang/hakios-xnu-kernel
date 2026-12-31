/*
 * The block through which the SoC's processors ring each other (Linux: drivers/mailbox/qcom-ipcc.c), by its interrupt: whoever talks to one
 * of them is told when it rings, instead of asking a thousand times a second whether it has (bsd/dev/board/soc/remoteproc_link.h). One line
 * for all of them, so the line and the register that says who rang are here, and not a driver's. The registers: bsd/dev/board/soc/ipc.h.
 *
 * Only if the SoC file says which interrupt it is (ipc { ipcc-interrupt }) and the kernel is asked to take it (ipcc_irq=1). Otherwise each
 * driver looks for its own processor's rings itself, as all did before: darwin_ipcc_listen() says ENXIO.
 */
#ifndef DARWIN_IPCC_H
#define DARWIN_IPCC_H

#include <stdbool.h>
#include <stdint.h>

/*
 * RANG is called for each ring of that client's, with the signal it rang for, from the interrupt: it wakes a thread, and no more. The ring has
 * been told that it was heard by then; several of one signal before the interrupt was taken are one. May sleep. 0; ENXIO: no interrupt;
 * EBUSY: the client has a listener; ENOSPC; EIO: the line could not be taken.
 */
extern int darwin_ipcc_listen(uint32_t client, void (*rang)(uint32_t signal));
/* ... and no more: no call of it is under way when this returns. The last one to go gives the line back. May sleep. */
extern void darwin_ipcc_unlisten(uint32_t client);

#endif /* DARWIN_IPCC_H */
