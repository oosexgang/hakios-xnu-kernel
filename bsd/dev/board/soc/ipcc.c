/*
 * The doorbells' interrupt (bsd/dev/board/soc/ipcc.h has what it is for).
 *
 * What IPCC is seen to do: it keeps one mark per doorbell (a client and a signal), not a count: 46 GLINK messages of the Wi-Fi DSP's were
 * five rings heard. A ring leaves a mark only if IPCC has been told that it is listened for (IPCC_ENABLE, which the driver writes). Its line
 * is level-triggered and high while there is a mark. IPCC_RECEIVED names one mark at a time, the same one until that word is written to
 * IPCC_CLEAR, then the next, then nobody. A mark is not a count: whoever is told looks until there is nothing left.
 *
 *   ipcc_irq=1   take the interrupt. NOT SEEN ON A PHONE YET, which is why it has to be asked for: whether the hypervisor passes this line on
 *                is not known. (It does for the radio's and the Bluetooth serial engine's.)
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/board/irq.h>
#include "board.h"
#include "ipc.h"
#include "ipcc.h"
#include "kernel.h"
#include "log.h"
#include "option.h"
#include "time.h"
#define DARWIN_MMIO_EXACT
#include "mmio.h"

#define CLIENTS                 8               /* processors listened for at a time, at most */
#define RINGS_AT_ONCE           32              /* read in one interrupt; with more the line stays up, and it comes again */
#define SPI_FIRST               32u             /* the interrupt controller's number of the device tree's SPI 0 */

static LCK_GRP_DECLARE(ipcc_lock_group, "darwin-ipcc");
static LCK_MTX_DECLARE(ipcc_lock, &ipcc_lock_group);    /* who listens, changed */
static struct {
	uint32_t client;
	void (*volatile rang)(uint32_t signal);         /* NULL: free; read from the interrupt */
} listeners[CLIENTS];
static volatile uint32_t handlers;                      /* interrupts being handled */
static vm_offset_t ipcc_at;
static bool taken;
static uint32_t strangers;                              /* rings of processors nobody listens for */

static uint32_t
ipcc_intid(void)
{
	return darwin_board()->ipc.ipcc_interrupt + SPI_FIRST;
}

static void
ipcc_interrupt(__unused void *context, __unused uint32_t intid)
{
	__atomic_add_fetch(&handlers, 1, __ATOMIC_SEQ_CST);
	for (unsigned i = 0; i < RINGS_AT_ONCE; i++) {
		const uint32_t who = rd(ipcc_at + IPCC_RECEIVED);
		void (*rang)(uint32_t signal) = NULL;

		if (who == IPCC_NOBODY) {
			break;
		}
		wr(ipcc_at + IPCC_CLEAR, who);  /* (before anybody looks: a ring from here on is a mark of its own) */
		for (unsigned c = 0; c < CLIENTS && rang == NULL; c++) {
			if (listeners[c].client == who >> 16) {
				rang = __atomic_load_n(&listeners[c].rang, __ATOMIC_SEQ_CST);
			}
		}
		if (rang != NULL) {
			rang(who & 0xffff);
		} else {
			strangers++;            /* (heard all the same: the line would stay up for it, and nothing else would run) */
		}
	}
	__atomic_sub_fetch(&handlers, 1, __ATOMIC_SEQ_CST);
}

int
darwin_ipcc_listen(uint32_t client, void (*rang)(uint32_t signal))
{
	int slot = -1, error = 0;

	if (darwin_board()->ipc.ipcc == 0 || darwin_board()->ipc.ipcc_interrupt == 0 || !darwin_boot_option("ipcc_irq")) {
		return ENXIO;
	}
	lck_mtx_lock(&ipcc_lock);
	for (int c = 0; c < CLIENTS && error == 0; c++) {
		if (listeners[c].rang == NULL) {
			slot = slot < 0 ? c : slot;
		} else if (listeners[c].client == client) {
			error = EBUSY;
		}
	}
	if (error == 0 && slot < 0) {
		error = ENOSPC;
	}
	if (error == 0 && ipcc_at == 0 && (ipcc_at = ml_io_map(darwin_board()->ipc.ipcc, 0x1000)) == 0) {
		error = EIO;
	}
	if (error == 0) {
		listeners[slot].client = client;
		__atomic_store_n(&listeners[slot].rang, rang, __ATOMIC_SEQ_CST);
		if (!taken) {
			taken = gic_v3_spi_attach(ipcc_intid(), false, ipcc_interrupt, NULL) == KERN_SUCCESS;
			if (taken) {
				darwin_say("ipcc: the processors' rings come by interrupt %u (ipcc_irq=1)\n", ipcc_intid());
			} else {
				listeners[slot].rang = NULL;
				darwin_say("ipcc: THE INTERRUPT %u CANNOT BE TAKEN: the rings are looked for\n", ipcc_intid());
				error = EIO;
			}
		}
	}
	lck_mtx_unlock(&ipcc_lock);
	return error;
}

void
darwin_ipcc_unlisten(uint32_t client)
{
	bool any = false;

	lck_mtx_lock(&ipcc_lock);
	for (unsigned c = 0; c < CLIENTS; c++) {
		if (listeners[c].rang != NULL && listeners[c].client == client) {
			__atomic_store_n(&listeners[c].rang, NULL, __ATOMIC_SEQ_CST);
		}
		any = any || listeners[c].rang != NULL;
	}
	if (taken && !any) {
		darwin_say("ipcc: interrupt %u given back: it came %llu times; %u rings of processors nobody listens for\n", ipcc_intid(),
		    gic_v3_spi_count(ipcc_intid()), strangers);
		gic_v3_spi_detach(ipcc_intid());        /* (no handler of it runs when that returns) */
		taken = false;
	}
	while (__atomic_load_n(&handlers, __ATOMIC_SEQ_CST) != 0) {
		sleep_us(10);                           /* (one that had read the pointer before it went) */
	}
	lck_mtx_unlock(&ipcc_lock);
}
