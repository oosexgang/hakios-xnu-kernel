/*
 * The IPA (the SoC's packet engine, the modem's path for data) made ready before the modem starts: its clock, what it sees of the memory,
 * its firmware, its local memory and its registers.
 *
 * The IPA has a small firmware of its own, which Android's IPA driver has TrustZone load before the modem starts (dt: qcom,ipa_fws, image
 * 15, yupik_ipa_fws.mdt + .b*, into reserved-memory ipa_fw@8b700000 and ipa_gsi@8b710000). A modem that goes online without it dies in its
 * LTE downlink task (23 October: "EX:kernel:0x0:enl2_dl", a null pointer, twice of two).
 *
 *   modem_ipa_bus_off=1        no vote for the buses between the IPA and the memory
 *   modem_ipa_smmu_off=1       no translation of ours set up for the IPA
 *   modem_ipa_gsi_enable=1     the IPA's DMA engine switched on from here, as Android does, not by TrustZone alone
 *   modem_ipa_raw=1            the IPA's memory and registers left as its firmware has them: no data path
 *   modem_ipa_quiet=1          the IPA's state not read for the log
 *
 * Under the modem driver's lock: one caller at a time.
 */
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <sys/board/ipa.h>
#include "kernel.h"
#include "board.h"
#include "cache.h"
#include "ipa_memory.h"
#include "mdt_loader.h"
#include "mpss.h"
#include "option.h"
#include "smmu_space.h"
#include "soc.h"
#include "time.h"
#define DARWIN_MMIO_EXACT
#include "mmio.h"

/* ---- its clock ------------------------------------------------------------------------------------------------------- */

/* A vote for a "bus clock manager" as RPMh takes it (Linux: clk-rpmh.c): commit, bit 30; valid, bit 29; so much of 14 bits. */
#define BCM_VOTE(on)            (1u << 30 | (uint32_t)(on) << 29 | ((on) ? 0x3fffu : 0))

static bool
ipa_vote(const char *name, bool on, bool leaving)
{
	const uint32_t address = darwin_soc_rpmh_address(name), value = BCM_VOTE(on);
	const char *const problem = address == 0 ? "there is no such resource" : darwin_soc_rpmh_ask(&address, &value, 1, leaving);

	if (problem != NULL) {
		darwin_mpss_say("mpss: ipa: RPMh's %s (%#x) %s: %s\n", name, address, on ? "on" : "off", problem);
	}
	return problem == NULL;
}

/*
 * The IPA's clock is the manager IP0 (dt of Linux: clocks = <&rpmhcc RPMH_IPA_CLK>). The buses on its way to memory are voted for with it, as
 * Android's driver does (its ipa3_enable_clks(): "ICC Voting for BW", the paths ipa_to_llcc, llcc_to_ebi1 and appss_to_ipa of the device
 * tree): the managers of the sc7280 interconnect driver on that way are SN8 (aggre2 noc, the IPA's master), SH0 (gem noc to the last-level
 * cache), MC0 and ACV (the memory controller). True: the clock itself is as asked.
 */
static bool
ipa_clock(bool on, bool leaving)
{
	static const char *const buses[] = { "SN8", "SH0", "MC0", "ACV" };
	const bool ok = ipa_vote("IP0", on, leaving);

	for (unsigned b = 0; b < sizeof(buses) / sizeof(buses[0]) && !darwin_boot_option("modem_ipa_bus_off"); b++) {
		(void)ipa_vote(buses[b], on, leaving);
	}
	return ok;
}

/* ---- its registers ------------------------------------------------------------------------------------------------------ */

#define IPA_REGISTERS_SIZE      0x1000
#define IPA_SHARED_SIZE         0x4000          /* the local memory has 0x3000 bytes (SHARED_MEM_SIZE) */
#define GSI_EE0                 0x12000         /* our execution environment's registers in the GSI, the IPA's DMA engine */
#define GSI_EE0_SIZE            0x1000
#define GSI_EE0_STATUS          0x000           /* bit 0: its firmware is enabled */
#define GSI_EE0_ERROR_LOG       0x200

#define IPA_LOCAL_PKT_PROC_CNTXT 0x1e8          /* where the modem's processing contexts begin */
#define IPA_SHARED_MEM_SIZE     0x54            /* [31:16] where the local memory begins, [15:0] its size, in eights of bytes */

/* the microcontroller's words at the beginning of the shared memory (Linux: ipa_uc.c) */
#define IPA_UC_COMMAND          0x00
#define IPA_UC_RESPONSE         0x0c            /* 1 once it has booted */
#define IPA_UC_EVENT            0x14
#define IPA_UC_ERROR_ADDRESS    0x1c
#define IPA_UC_HARDWARE         0x20            /* [7:0] its state, [15:8] warnings */
#define IPA_UC_INTERFACE        0x24

static vm_offset_t ipa_registers, ipa_shared, gsi_registers;
static uint32_t memory_at;              /* where the IPA's local memory begins, as its register says */

static bool
ipa_map(void)
{
	const struct darwin_board *const board = darwin_board();

	if (board->ipa.registers == 0 || board->ipa.shared == 0 || board->ipa.gsi == 0) {
		return false;
	}
	if (ipa_registers == 0) {
		ipa_registers = ml_io_map(board->ipa.registers, IPA_REGISTERS_SIZE);
		ipa_shared = ml_io_map(board->ipa.shared, IPA_SHARED_SIZE);
		gsi_registers = ml_io_map(board->ipa.gsi + GSI_EE0, GSI_EE0_SIZE);
	}
	return true;
}

/* What the IPA says of itself, with its clock on. */
static void
ipa_tell(const char *when)
{
	const uint32_t shared = rd(ipa_registers + IPA_SHARED_MEM_SIZE), hardware = rd(ipa_shared + IPA_UC_HARDWARE),
	    gsi = rd(gsi_registers + GSI_EE0_STATUS);

	darwin_mpss_tell("mpss: ipa: %s: shared memory %#x (offset %u, %u bytes); uC command %#x response %#x (1: booted) event %#x error "
	    "address %#x hw_state %u warnings %u, interface %#x; GSI status %#x (%s), error log %#x\n", when, shared, memory_at,
	    8 * (shared & 0xffff), rd(ipa_shared + IPA_UC_COMMAND) & 0xff, rd(ipa_shared + IPA_UC_RESPONSE) & 0xff,
	    rd(ipa_shared + IPA_UC_EVENT) & 0xff, rd(ipa_shared + IPA_UC_ERROR_ADDRESS), hardware & 0xff, (hardware >> 8) & 0xff,
	    rd(ipa_shared + IPA_UC_INTERFACE) & 0xffff, gsi, gsi & 1 ? "ENABLED" : "NOT ENABLED", rd(gsi_registers + GSI_EE0_ERROR_LOG));
}

uint32_t
darwin_ipa_memory_at(void)
{
	return memory_at;
}

/*
 * The IPA's local memory as Linux's ipa_mem_config() and ipa_mem_setup() leave it before the modem
 * is told of it: zeroed, with "canaries" (0xdeadbeef) in the words before the regions that have
 * them (IPA v4.11: ipa_data-v4.11.c), and the register that says where the modem's processing
 * contexts begin. The modem reads this memory for the microcontroller's state and its own tables;
 * what it finds there after power-on is whatever was left.
 */
static void
ipa_memory_init(void)
{
	static const struct {
		uint16_t offset, canaries;
	} regions[] = {
		/* Android's _ipa_init_sram_v3() for IPA 4.11 (its ipa_4_11_mem_part): two before each table and the modem's
		 * headers and processing contexts, one 16 bytes before the NAT table (0x17a0) and the modem's quota statistics
		 * (0x1d00), two before the modem's region (0x27d8), one at the end */
		{ IPA_MEM_V4_FILTER_HASHED, 2 }, { IPA_MEM_V4_FILTER, 2 }, { IPA_MEM_V6_FILTER_HASHED, 2 }, { IPA_MEM_V6_FILTER, 2 },
		{ IPA_MEM_V4_ROUTE_HASHED, 2 }, { IPA_MEM_V4_ROUTE, 2 }, { IPA_MEM_V6_ROUTE_HASHED, 2 }, { IPA_MEM_V6_ROUTE, 2 },
		{ IPA_MEM_MODEM_HEADER, 2 }, { IPA_MEM_MODEM_PROC_CONTEXT, 2 }, { IPA_MEM_NAT - 12, 1 },
		{ IPA_MEM_MODEM_QUOTA_STATS - 12, 1 }, { IPA_MEM_MODEM, 2 }, { IPA_MEM_END, 1 },
	};
	const uint32_t size = IPA_MEM_END;

	/*
	 * (the offset is the IPA's register's, up to half a megabyte, and the local memory is mapped as 0x4000 bytes: its
	 * 0x3000, the canaries before the regions among them, are written only where they lie inside that)
	 */
	if ((uint64_t)memory_at + size > IPA_SHARED_SIZE) {
		darwin_mpss_say("mpss: ipa: its local memory said to begin at offset %#x: %#x bytes from there are not inside the %#x mapped; "
		    "left as it is\n", memory_at, size, IPA_SHARED_SIZE);
		return;
	}
	/* from 0x288: the microcontroller's own area (its shared words at 0, its info at 0x80) is left alone, as Linux leaves it */
	for (uint32_t at = IPA_MEM_FIRST; at < size; at += 4) {
		wr(ipa_shared + memory_at + at, 0);
	}
	for (unsigned r = 0; r < sizeof(regions) / sizeof(regions[0]); r++) {
		for (unsigned c = 1; c <= regions[r].canaries; c++) {
			wr(ipa_shared + memory_at + regions[r].offset - 4 * c, IPA_MEM_CANARY);
		}
	}
	wr(ipa_registers + IPA_LOCAL_PKT_PROC_CNTXT, memory_at + IPA_MEM_MODEM_PROC_CONTEXT);
	darwin_barrier();
	darwin_mpss_say("mpss: ipa: its local memory zeroed (0x288..%#x at offset %#x), the canaries written, the processing contexts' base set\n",
	    size, memory_at);
}

/*
 * What Android's IPA driver programs into the IPA after its firmware starts and before the modem
 * boots (techpack/dataipa, ipa3_post_init(): ipa3_init_hw(), ipa3_set_resorce_groups_min_max_limits(),
 * ipa3_cfg_route()), as read from its source for IPA 4.11 and from the live registers of the phone's
 * Android (debugfs gen_reg): the QSB masters' outstanding reads and writes, the Qtime timers, the
 * GSI's in-order bits of COMP_CFG, the idle indication for clock division, the resource groups'
 * limits (without them nothing can be processed: the modem's own commands to the IPA would never
 * complete, and its answer to INIT_DRIVER never come), and the default route. Nothing of the
 * application processor's own pipes: there is no data path on this side yet.
 */
#define IPA_COMP_CFG            0x3c
#define IPA_ROUTE               0x48
#define IPA_QSB_MAX_WRITES      0x74
#define IPA_QSB_MAX_READS       0x78
#define IPA_IDLE_INDICATION_CFG 0x240
#define IPA_QTIME_TIMESTAMP_CFG 0x24c
#define IPA_TIMERS_XO_CLK_DIV_CFG 0x250
#define IPA_TIMERS_PULSE_GRAN_CFG 0x254
#define IPA_SRC_RSRC_GRP_01(n)  (0x400 + 0x20 * (n))    /* groups 0 and 1: x_min [5:0] x_max [13:8] y_min [21:16] y_max [29:24] */
#define IPA_SRC_RSRC_GRP_23(n)  (0x404 + 0x20 * (n))
#define IPA_DST_RSRC_GRP_01(n)  (0x500 + 0x20 * (n))
#define IPA_DST_RSRC_GRP_23(n)  (0x504 + 0x20 * (n))
#define RSRC(xmin, xmax, ymin, ymax) ((uint32_t)(xmin) | (uint32_t)(xmax) << 8 | (uint32_t)(ymin) << 16 | (uint32_t)(ymax) << 24)

static void
ipa_hardware_init(void)
{
	static const uint8_t source[5] = { 6, 8, 18, 2, 15 };  /* packet contexts, descriptor lists, descriptor buffers, HPS DMARs, ACK entries: group 0 (UL/DL) */
	uint32_t value;

	/* QSB: 12 outstanding writes, 13 reads of 120 beats on the DDR master (ipa3_qmb_outstanding[IPA_4_11]) */
	value = rd(ipa_registers + IPA_QSB_MAX_WRITES);
	wr(ipa_registers + IPA_QSB_MAX_WRITES, (value & ~0xfu) | 12);
	value = rd(ipa_registers + IPA_QSB_MAX_READS);
	wr(ipa_registers + IPA_QSB_MAX_READS, (value & ~0x00ff000fu) | 13 | 120u << 16);
	/* Qtime: the divider off, the timestamps and pulse generators as Android leaves them, the divider 192 on */
	wr(ipa_registers + IPA_TIMERS_XO_CLK_DIV_CFG, 0);
	wr(ipa_registers + IPA_QTIME_TIMESTAMP_CFG, 0x180e8e);
	wr(ipa_registers + IPA_TIMERS_PULSE_GRAN_CFG, 0x123);
	wr(ipa_registers + IPA_TIMERS_XO_CLK_DIV_CFG, 0xbf);
	wr(ipa_registers + IPA_TIMERS_XO_CLK_DIV_CFG, 0x800000bf);
	/* COMP_CFG: GSI_MULTI_INORDER_RD_DIS and _WR_DIS */
	value = rd(ipa_registers + IPA_COMP_CFG);
	wr(ipa_registers + IPA_COMP_CFG, value | 1u << 7 | 1u << 8);
	/* dynamic clock division: enter idle after 256, no constant non-idle */
	wr(ipa_registers + IPA_IDLE_INDICATION_CFG, 256);
	/* the resource groups: the sources' five types for group 0 alone; the destinations' data sectors 3 for group 0
	 * and 25 for group 2 (DRB_IP), DPS DMARs 2 for group 0 */
	for (unsigned n = 0; n < 5; n++) {
		wr(ipa_registers + IPA_SRC_RSRC_GRP_01(n), RSRC(source[n], source[n], 0, 0));
	}
	wr(ipa_registers + IPA_DST_RSRC_GRP_01(0), RSRC(3, 3, 0, 0));
	wr(ipa_registers + IPA_DST_RSRC_GRP_23(0), RSRC(25, 25, 0, 0));
	wr(ipa_registers + IPA_DST_RSRC_GRP_01(1), RSRC(2, 2, 0, 0));
	wr(ipa_registers + IPA_DST_RSRC_GRP_23(1), 0);
	/* the default route as Android's: not disabled, default pipe 9, header table 1, fragments to pipe 9, header retained */
	wr(ipa_registers + IPA_ROUTE, 0x1120052);
	darwin_barrier();
	darwin_mpss_say("mpss: ipa: the hardware set up as Android's driver does before the modem: QSB %#x %#x, COMP_CFG %#x, idle %#x, route %#x, "
	    "source group 0 %u/%u/%u/%u/%u, destination sectors %#x %#x\n", rd(ipa_registers + IPA_QSB_MAX_WRITES),
	    rd(ipa_registers + IPA_QSB_MAX_READS), rd(ipa_registers + IPA_COMP_CFG), rd(ipa_registers + IPA_IDLE_INDICATION_CFG),
	    rd(ipa_registers + IPA_ROUTE), rd(ipa_registers + IPA_SRC_RSRC_GRP_01(0)) & 0x3f, rd(ipa_registers + IPA_SRC_RSRC_GRP_01(1)) & 0x3f,
	    rd(ipa_registers + IPA_SRC_RSRC_GRP_01(2)) & 0x3f, rd(ipa_registers + IPA_SRC_RSRC_GRP_01(3)) & 0x3f,
	    rd(ipa_registers + IPA_SRC_RSRC_GRP_01(4)) & 0x3f, rd(ipa_registers + IPA_DST_RSRC_GRP_01(0)), rd(ipa_registers + IPA_DST_RSRC_GRP_23(0)));
}

/* ---- what it sees of the memory ------------------------------------------------------------------------------------------ */

/*
 * The IPA reaches memory through the application processors' SMMU (the SoC file's smmu { }: ipa-stream,
 * and ipa-uc-stream of its microcontroller; 0x480 and 0x482 on an SM7325), where a stream nobody
 * matches faults, and the hypervisor grants no bypass
 * (tried on 24 October: the S2CR stayed "fault"). So, as the Wi-Fi's radio has, a space of its own
 * (bsd/dev/board/soc/smmu_space.h). The IPA, though, is shown memory as it is: the DDR from 0x80000000 (the
 * shared memory, the modem's memory, our buffers) onto itself, uncached, and 2 MB with the SoC's
 * internal memory at 0x146a8000 (Linux's ipa_mem_data: imem), as a device. Put back when the IPA
 * is stopped (modem_ipa_smmu_off=1: not done at all).
 *
 * The hypervisor checks what is written to a match register against the masters it knows (the
 * device tree's "iommus" entries, stream and mask): on 24 October one register with stream 0x480
 * and the mask 0x2 (both streams at once) was refused -- the S2CR took, the SMR read back 0 --
 * while the Wi-Fi's register, whose mask 1 is the device tree's, was granted. The device tree
 * gives the IPA's streams the mask 0, so each takes a match register of its own, with the mask 0,
 * both sending to the one context.
 */
#define IPA_DDR                 0x80000000ull   /* where DDR starts in the SoC's map (dt: memory): a gigabyte from here, as it is */
#define IPA_IMEM                (darwin_board()->ipa.imem & ~0x1fffffu)  /* the 2 MB that hold the SoC's internal memory (the SoC file's ipa { }) */
#define IPA_DDR_GIGABYTES       8               /* (the phone has 6 or 8 from 0x80000000: the data path's buffers, bsd/dev/board/modem/ipa.c, are anywhere) */

static struct darwin_smmu_space ipa_space = { .who = "mpss: ipa", .say = darwin_mpss_say, .loud = darwin_mpss_tell, .streams = 2 };

static void
ipa_space_on(void)
{
	const struct darwin_board *board = darwin_board();

	if (board->smmu.ipa_stream[0] == 0 || board->smmu.ipa_uc_stream[0] == 0) {
		darwin_mpss_tell("mpss: ipa: the SoC file does not say which streams of the SMMU the IPA comes in on (smmu { } ipa-stream, "
		    "ipa-uc-stream): it is shown no memory\n");
		return;
	}
	lck_mtx_lock(&darwin_smmu_lock);
	ipa_space.stream[0].id = board->smmu.ipa_stream[0];
	ipa_space.stream[0].mask = board->smmu.ipa_stream[1];
	ipa_space.stream[1].id = board->smmu.ipa_uc_stream[0];
	ipa_space.stream[1].mask = board->smmu.ipa_uc_stream[1];
	if (!ipa_space.on && darwin_smmu_find(&ipa_space) &&
	    darwin_smmu_map(&ipa_space, IPA_DDR, IPA_DDR, (uint64_t)IPA_DDR_GIGABYTES << 30, SMMU_MEMORY) &&
	    darwin_smmu_map(&ipa_space, IPA_IMEM, IPA_IMEM, 0x200000, SMMU_REGISTERS)) {
		(void)darwin_smmu_on(&ipa_space);
	}
	lck_mtx_unlock(&darwin_smmu_lock);
}

/* (on the way back to the loader no lock is taken: the streams and the context are put back all the same, else the IPA's go on
 * through tables in memory that the loader or the next kernel reuses) */
static void
ipa_space_off(bool leaving)
{
	if (!leaving) {
		lck_mtx_lock(&darwin_smmu_lock);
	}
	darwin_smmu_off(&ipa_space);
	if (!leaving) {
		lck_mtx_unlock(&darwin_smmu_lock);
	}
}

/* ---- its firmware --------------------------------------------------------------------------------------------------------- */

#define PAS_IPA                 15              /* TrustZone's number for an IPA's image (dt: qcom,pas-id of qcom,ipa_fws) */

static int32_t
ipa_trustzone(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer)
{
	return darwin_mpss_trustzone(what, function, arguments, first, second, third, 0, answer);
}

/*
 * Where the image goes: Android's pil (its dmesg: "yupik_ipa_fws: loading from 0x8b710000 to 0x8b717000") puts it at the ipa_gsi
 * reservation (0x8b710000, 0xa000; gpu_micro_code follows at 0x8b71a000), not at ipa_fw@8b700000 as the reservations' names suggest; loaded
 * at 0x8b700000 (runs up to 23 of 24 October) TrustZone started it and GSI came up, but the microcontroller never wrote "booted" and the
 * modem, which starts it, never answered INIT_DRIVER. So the board file's modem { } ipa-memory is the place Android's log names.
 */
static struct darwin_mdt_image image = { .who = "mpss: ipa", .what = "the IPA", .say = darwin_mpss_say, .loud = darwin_mpss_tell,
	.trustzone = ipa_trustzone, .pas = PAS_IPA };

#define IPA_IRAM                0x01e00000u     /* the segments that run inside the IPA name a place in its registers' megabyte */
#define IPA_IRAM_END            0x01f00000u
#define IRAM_LOOKED_AT          256             /* bytes of each */

/*
 * Whether TrustZone has copied the segments where the image says they run (their virtual addresses: GSI's instruction memory at 0x1e1f000 and
 * the microcontroller's at 0x1e81000) is checked by reading them back: the GSI's status bit alone does not prove its firmware runs (24
 * October: the modem's IPA_CTL task never answered, as if GSI answered nothing).
 */
static void
segments_look(void)
{
	for (unsigned s = 0; s < image.segments; s++) {
		const struct elf_segment *const entry = &image.segment[s].entry;
		const uint8_t *const file = image.segment[s].file.data;
		const uint32_t n = entry->file_size < IRAM_LOOKED_AT ? entry->file_size & ~3u : IRAM_LOOKED_AT;
		uint32_t same = 0;
		vm_offset_t iram;

		if (file == NULL || n < 16 || entry->vaddr < IPA_IRAM || entry->vaddr > IPA_IRAM_END - IRAM_LOOKED_AT || (entry->vaddr & 3) != 0) {
			continue;
		}
		iram = ml_io_map_unmappable(entry->vaddr, n, VM_WIMG_IO);
		if (iram == 0) {
			continue;
		}
		for (uint32_t at = 0; at < n; at += 4) {
			const uint32_t theirs = rd(iram + at);

			same += memcmp(&theirs, file + at, 4) == 0 ? 4 : 0;
		}
		darwin_io_unmap(iram, n);
		darwin_mpss_tell("mpss: ipa: the segment at %#x: %u of the first %u bytes read back as the file has them (%s)\n", entry->vaddr,
		    same, n, same == n ? "TRUSTZONE HAS PUT IT THERE" : "NOT WHAT TRUSTZONE WAS GIVEN");
	}
}

#define GSI_CFG                 0x0000          /* bit 0 GSI on, 1 its sequencer, 2 the sequencer's clock doubled, [11:8] the sleep clock's divider */
#define GSI_MCS_CFG             0xb000          /* bit 0: the sequencer runs */
#define GSI_SIZE                0xc000

/*
 * Whether the GSI runs; with modem_ipa_gsi_enable=1 made to, as Android's gsi_enable_fw() does where the firmware was put into the
 * instruction memory by hand (GSI 2.5 and later): the sequencer on, then GSI on with the doubled sequencer clock and the sleep clock divided
 * by 2. TrustZone's start is supposed to do the same.
 */
static void
gsi_look(void)
{
	const vm_offset_t gsi = ml_io_map_unmappable(darwin_board()->ipa.gsi, GSI_SIZE, VM_WIMG_IO);

	if (gsi == 0) {
		return;
	}
	darwin_mpss_tell("mpss: ipa: GSI_CFG %#x, MCS_CFG %#x\n", rd(gsi + GSI_CFG), rd(gsi + GSI_MCS_CFG));
	if (darwin_boot_option("modem_ipa_gsi_enable")) {
		wr(gsi + GSI_MCS_CFG, 1);
		wr(gsi + GSI_CFG, 1u | 1u << 2 | 2u << 8);
		darwin_barrier();
		darwin_mpss_tell("mpss: ipa: GSI enabled by hand: GSI_CFG %#x, MCS_CFG %#x, status %#x\n", rd(gsi + GSI_CFG),
		    rd(gsi + GSI_MCS_CFG), rd(gsi_registers + GSI_EE0_STATUS));
	}
	darwin_io_unmap(gsi, GSI_SIZE);
}

static bool
firmware_start(void)
{
	char name[96];

	snprintf(name, sizeof(name), "image/%s", darwin_board()->modem.ipa_firmware);
	image.memory = darwin_board()->modem.ipa_memory;
	image.memory_size = darwin_board()->modem.ipa_memory_size;
	return darwin_mdt_read(&image, "fw", name) && darwin_mdt_introduce(&image) && darwin_mdt_place(&image) && darwin_mdt_start(&image);
}

bool
darwin_ipa_firmware_load(void)
{
	if (darwin_board()->modem.ipa_firmware == NULL || !ipa_map()) {
		darwin_mpss_tell("mpss: ipa: the SoC file does not say where the IPA is (ipa { }), or the board file what its firmware is called "
		    "(modem { } ipa-firmware)\n");
		return false;
	}
	if (!ipa_clock(true, false)) {
		darwin_mpss_tell("mpss: ipa: its clock is not on: its firmware is not loaded (a start without the clock ends the kernel)\n");
		(void)ipa_clock(false, false);
		return false;
	}
	if (!darwin_boot_option("modem_ipa_smmu_off")) {
		ipa_space_on();
	}
	if (!firmware_start()) {
		/*
		 * Nothing of a load that failed is left on: TrustZone told to forget an image it has taken, the IPA's streams and our context
		 * of the SMMU put back, the clock's vote taken back
		 */
		if (image.introduced) {
			(void)darwin_mdt_stop(&image);
		}
		darwin_mdt_release(&image);
		ipa_space_off(false);
		(void)ipa_clock(false, false);
		return false;
	}
	darwin_mpss_tell("mpss: ipa: THE IPA'S FIRMWARE IS LOADED AND STARTED (%u segments)\n", image.segments);
	segments_look();
	darwin_mdt_release(&image);
	gsi_look();
	sleep_ms(50);
	memory_at = 8 * (rd(ipa_registers + IPA_SHARED_MEM_SIZE) >> 16);
	if (!darwin_boot_option("modem_ipa_quiet")) {
		ipa_tell("after its firmware's start");
	}
	if (!darwin_boot_option("modem_ipa_raw")) {
		ipa_memory_init();
		ipa_hardware_init();
		/*
		 * this processor's own channels and endpoints, and the IPA's tables, before the modem (bsd/dev/board/modem/ipa.c); then en1
		 * on them
		 */
		if (darwin_ipa_data_setup()) {
			darwin_cell_attach();
		}
	}
	return true;
}

void
darwin_ipa_firmware_stop(bool leaving)
{
	/* (this processor's data path first: en1's poll is not to read the GSI once its clock is off) */
	darwin_ipa_data_stop(leaving);
	(void)darwin_mdt_stop(&image);
	ipa_space_off(leaving);
	if (!leaving) {
		(void)ipa_clock(false, false);
	}
}

void
darwin_ipa_firmware_tell(const char *when)
{
	if (!darwin_boot_option("modem_ipa_quiet")) {
		ipa_tell(when);
		(void)darwin_smmu_faults(&ipa_space, when);
	}
}
