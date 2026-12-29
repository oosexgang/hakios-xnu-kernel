/*
 * What the Wi-Fi radio sees of memory: its stream in the application processors' SMMU, a space of its own there, and the register by which
 * it raises its interrupts. For bsd/dev/board/net/wifi.c, which starts its processor, and bsd/dev/board/net/lx.c, whose driver gives it rings and
 * buffers.
 *
 *   wifi_smmu=1   the SMMU's registers read and the radio's stream looked for; nothing is written
 *   wifi_smmu=2   (what wifi=1 stands for) the radio is shown the memory its driver gives it
 */
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <sys/systm.h>
#include "board.h"
#include "smmu_space.h"
#include "soc.h"
#include "wifi.h"

/* ---- its stream, as the boot chain left it (wifi_smmu=1) --------------------------------------------------- */

/*
 * What the radio reads and writes in memory by itself (its copy engines, the rings of the data
 * path) goes through the application processors' SMMU as stream 0x1c00, with the mask 1 (dt:
 * "iommus" of qcom,wcn6750; the SMMU is apps-smmu@15000000, an Arm MMU-500 like the GPU's).
 * Whether the boot chain leaves that stream passing untranslated, translated or faulting decides
 * what has to be made before the radio is given an address. This reads the SMMU's global
 * registers -- the ones the hypervisor answers for, see bsd/dev/board/gpu/adreno_memory.c -- and says which of
 * its stream match registers cover that stream. Nothing is written.
 */
#define RADIO_STREAM            (darwin_board()->smmu.wifi_stream[0])      /* the SoC file's smmu { } */
#define RADIO_STREAM_MASK       (darwin_board()->smmu.wifi_stream[1])

void
darwin_wifi_memory_look(void)
{
	const struct darwin_smmu_stream radio = { RADIO_STREAM, RADIO_STREAM_MASK };

	darwin_wifi_say("wifi: read the global registers of the application processors' SMMU (the first access of ours to "
	    "that block; the hypervisor answers for them)\n");
	darwin_wifi_pause();
	(void)darwin_smmu_show("wifi", darwin_wifi_say, &radio, 1);
}

/* ---- its view of memory (wifi_smmu=2) ------------------------------------------------------------------- */

/*
 * The boot chain sets nothing up for the radio's stream, and a stream nobody matches faults
 * (darwin_wifi_memory_look()): before the radio can be given the address of a ring, it needs a space of its own
 * (bsd/dev/board/soc/smmu_space.h): a match register, a translation context and page tables, the free ones
 * looked for on top of what the boot chain left (dt "qcom,skip-init").
 *
 * The radio's addresses are where Android's tree puts them (dt: qcom,iommu-dma-addr-pool of
 * qcom,wcn6750: 256 MB from 0xa0000000), handed out upwards and never taken back; its faults
 * are recorded and do not stop it (dt: qcom,iommu-faults "stall-disable", "HUPCF"), and nobody
 * takes their interrupt: darwin_wifi_memory_faults() does.
 *
 * Everything written is put back when the DSP has been stopped, and on the way back to the
 * loader after a panic (darwin_wifi_memory_off()). A kernel that ends otherwise (or with wifi_dirty=1)
 * leaves its match register for the stream valid, and a second one for the same stream is a
 * conflict to the SMMU: the next kernel takes that one over, with its context, instead of adding
 * one -- the stream sent to fault at once, as the tables it leads to were the last kernel's
 * memory -- and gives them back invalid and off.
 *
 * What the phone said (13 October): the hypervisor grants it. The boot chain uses match
 * registers 0 to 7 and contexts 0 to 6; register 8 and context 7 (at 0x15087000) were taken,
 * everything read back as written (but two bits that the SMMU does not keep), and the radio
 * then read and wrote the memory it was shown without a fault.
 */
#define RADIO_ADDRESSES         (darwin_board()->wifi.radio_addresses ? darwin_board()->wifi.radio_addresses : 0xa0000000ull)
#define RADIO_ADDRESSES_SIZE    0x10000000u
/*
 * Where the radio raises an interrupt by writing (its "MSI"): resource "msi_addr" of the device
 * tree's node for it, a register of the GIC that raises the SPI whose number is written; the
 * node's interrupts are SPI 768..799, so vector v is the GIC's number 800 + v.
 */
#define RADIO_MSI_REGISTER      (darwin_board()->wifi.msi_register ? darwin_board()->wifi.msi_register : 0x17a10040ull)
#define RADIO_FIRST_SPI         768u

static struct darwin_smmu_space radio_space = { .who = "wifi", .say = darwin_wifi_say, .loud = darwin_wifi_tell, .streams = 1, .take_over = true };
static uint64_t next_address;            /* of the radio's addresses, the first not handed out (from RADIO_ADDRESSES) */

/* Where the radio's space is to be in the SMMU; with darwin_smmu_lock held, like what follows it. */
static bool
radio_space_find(void)
{
	radio_space.stream[0].id = RADIO_STREAM;
	radio_space.stream[0].mask = RADIO_STREAM_MASK;
	return darwin_smmu_find(&radio_space);
}

static bool
radio_space_on(void)
{
	darwin_wifi_pause();
	return darwin_smmu_on(&radio_space);
}

/* What the SMMU has refused the radio. */
void
darwin_wifi_memory_faults(void)
{
	lck_mtx_lock(&darwin_smmu_lock);
	(void)darwin_smmu_faults(&radio_space, "so far");
	lck_mtx_unlock(&darwin_smmu_lock);
}

/* The radio's stream to fault, its match left: whatever the radio still reaches for is neither translated nor passed through */
void
darwin_wifi_memory_refuse(void)
{
	if (radio_space.on) {
		darwin_wifi_say("wifi: the radio's stream is sent to fault (context %u): what it still reaches for goes nowhere\n",
		    radio_space.context);
		darwin_smmu_refuse(&radio_space);
	}
}

/* The stream goes nowhere again. On the way back to the loader no lock is taken. */
void
darwin_wifi_memory_off(bool leaving)
{
	if (!leaving) {
		lck_mtx_lock(&darwin_smmu_lock);
	}
	darwin_smmu_off(&radio_space);
	if (!leaving) {
		lck_mtx_unlock(&darwin_smmu_lock);
	}
}

/*
 * For the driver (bsd/dev/board/net/lx.c): memory of ours that the radio is to see, at the address
 * returned. Without wifi_smmu=2 it has an address and the radio is shown nothing.
 */
static bool
radio_map(uint64_t physical, uint64_t size, uint64_t attributes, unsigned long long *address)
{
	bool shown = false;

	/* (the size is the radio's driver's: held to the space before it is rounded or added, which could wrap) */
	if (size > RADIO_ADDRESSES_SIZE) {
		return false;
	}
	size = (size + 4095) & ~4095ull;
	if (size > RADIO_ADDRESSES_SIZE - next_address) {
		return false;
	}
	*address = RADIO_ADDRESSES + next_address;
	next_address += size;
	if (darwin_wifi_option("wifi_smmu") != 2) {
		darwin_wifi_say("wifi: THE RADIO IS NOT SHOWN the %llu KB of ours at %#llx that the driver will know as %#llx: that takes "
		    "a context of the SMMU (wifi_smmu=2)\n", size >> 10, physical, *address);
		return true;
	}
	lck_mtx_lock(&darwin_smmu_lock);       /* (the sound may be looking for a free context at the same time) */
	if (!radio_space.on && !radio_space_find()) {
		next_address -= size;              /* (the addresses given back, for a try that comes after) */
	} else if (darwin_smmu_map(&radio_space, *address, physical, size, attributes)) {
		darwin_wifi_say("wifi: the radio is to see %llu KB of ours (%#llx) at %#llx\n", size >> 10, physical, *address);
		shown = radio_space.on || radio_space_on();
	}
	lck_mtx_unlock(&darwin_smmu_lock);
	return shown;
}

bool
darwin_wifi_radio_map(uint64_t physical, uint64_t size, unsigned long long *address)
{
	return radio_map(physical, size, SMMU_MEMORY, address);
}

/*
 * What the radio is to write, and where, to raise its interrupt vector 0 (vector v: data + v): the
 * GIC's register that raises an SPI, shown to the radio in its SMMU context as a device's page.
 * Once; the GIC's number of the SPI of vector 0 goes to *first_spi.
 */
bool
darwin_wifi_radio_msi(unsigned long long *address, uint32_t *data, uint32_t *first_spi)
{
	static unsigned long long page;

	if (page == 0) {
		darwin_wifi_tell("wifi: wifi_irq: THE RADIO'S SMMU CONTEXT GETS AN ENTRY for the GIC's register that raises an interrupt (%#llx), "
		    "as a device's page\n", RADIO_MSI_REGISTER);
		if (!radio_map(RADIO_MSI_REGISTER & ~4095ull, 4096, SMMU_REGISTERS, &page)) {
			page = 0;
			return false;
		}
	}
	*address = page + (RADIO_MSI_REGISTER & 4095);
	*data = RADIO_FIRST_SPI + 32;
	*first_spi = RADIO_FIRST_SPI + 32;
	darwin_wifi_tell("wifi: wifi_irq: the radio raises its interrupt vector v by writing %u + v at %#llx\n", *data, *address);
	return true;
}

/*
 * wifi_smmu=2 in a run that does not get as far as the driver: the context is set up with empty
 * tables, so that whatever the stream asked for would be refused as it is now, and taken back.
 * This is the first write to this SMMU, and to see whether the hypervisor grants it.
 */
void
darwin_wifi_memory_try(void)
{
	bool as_found;

	lck_mtx_lock(&darwin_smmu_lock);
	as_found = radio_space_find() && darwin_smmu_map(&radio_space, RADIO_ADDRESSES, 0, 0, SMMU_MEMORY) && radio_space_on();
	lck_mtx_unlock(&darwin_smmu_lock);
	darwin_wifi_pause();
	darwin_wifi_memory_off(false);
	darwin_wifi_say("wifi: %s\n", as_found ? "THE SMMU TOOK A CONTEXT FOR THE RADIO'S STREAM, and it has been taken back" :
	    "THE SMMU DID NOT TAKE A CONTEXT FOR THE RADIO'S STREAM");
}
