/*
 * The 3D core: its translation context with the ring and the microcode in it, its command processor started, taken out of secure mode, and
 * a frame filled by it; and its streams taken away again. Steps 18 and 20 to 22.
 */
#include "adreno.h"

/* ---- step 18: the 3D core's memory and its microcode -------------------------------------------------------- */

/*
 * The 3D core takes its orders as words in a ring of memory, which a small processor inside it
 * ("SQE", with microcode of its own: a660_sqe.fw) reads up to where a register says we have
 * written. Like the GMU it reaches memory through the SMMU: stream 0, to which this gives
 * context 0, with tables of ours that hold the ring, the microcode and later what is drawn into.
 * What is written to the core's registers before its processor is started, and in what order,
 * is Linux's a6xx_gpu.c hw_init for this GPU, less what only matters once it draws (clock gating,
 * the protection of registers against user programs' commands, counters).
 */
#define CORE_STREAM             0
#define CORE_MATCH              0
#define CORE_RING_ADDRESS       0x01000000u
#define CORE_SQE_ADDRESS        0x01100000u
#define CORE_TARGET_ADDRESS     0x10000000u
#define CORE_NOWHERE            0x7f000000u     /* never given anything */

/*
 * Linux (qcom_adreno_smmu_write_sctlr): after a fault the core's other requests are served, or it
 * hangs. And the core has a second stream, 1 (dt: gfx3d_lpac; Linux's sc7280.dtsi gives the GPU
 * both): once started, the microcode starts a second command processor ("LPAC"), which fetches
 * its own part of the microcode as that stream at once -- seen on the phone as a request for
 * 0x7e60 into the microcode, refused by an empty context given to stream 1 (adreno_stream1=2).
 * With nothing at all set up for stream 1 the phone resets without a word the moment the
 * command processor is started (adreno_stream1=0); a start with the microcode nowhere
 * (adreno_blind=1) does not get that far.
 */
#define SMMU_SCTLR_SERVE_AFTER_FAULT (1u << 8)
struct gpu_space adreno_core_space = { .name = "the 3D core", .context = 0, .control = SMMU_SCTLR_SERVE_AFTER_FAULT };
/* adreno_stream1=2: the second stream gets a context of its own with nothing in it, to see what it asks for */
static struct gpu_space adreno_second_space = {
	.name = "the 3D core's second stream", .context = 2, .control = SMMU_SCTLR_SERVE_AFTER_FAULT,
};
#define SECOND_MATCH            2
struct gpu_block adreno_core_scratch;
static struct gpu_block core_ring, core_sqe, core_target;
uint32_t adreno_ring_at;                /* where the next word goes: the ring goes round */
uint32_t adreno_ring_sent;              /* up to where the core has been told to read */

static uint32_t
odd_parity(uint32_t v)
{
	return 0x9669 >> (0xf & (v ^ v >> 4 ^ v >> 8 ^ v >> 12 ^ v >> 16 ^ v >> 20 ^ v >> 24 ^ v >> 28)) & 1;
}

void
adreno_ring(uint32_t word)
{
	((uint32_t *)core_ring.memory)[adreno_ring_at] = word;
	adreno_ring_at = (adreno_ring_at + 1) % RING_WORDS;
}

/* The header of a command with so many words after it. */
void
adreno_ring_command(uint32_t command, uint32_t words)
{
	adreno_ring(7u << 28 | words | odd_parity(words) << 15 | command << 16 | odd_parity(command) << 23);
}

/* A register of the 3D core (by its word number) written by command, in the order of the other commands. */
void
adreno_ring_register(uint32_t number, uint32_t value)
{
	adreno_ring(4u << 28 | 1 | odd_parity(1) << 7 | number << 8 | odd_parity(number) << 27);
	adreno_ring(value);
}

/* What has been written to the ring since the last time: out to memory, and the core told how far to read. */
void
adreno_ring_send(void)
{
	if (adreno_ring_at >= adreno_ring_sent) {
		adreno_to_memory(core_ring.memory + 4 * adreno_ring_sent, 4 * (adreno_ring_at - adreno_ring_sent));
	} else {
		adreno_to_memory(core_ring.memory + 4 * adreno_ring_sent, 4 * (RING_WORDS - adreno_ring_sent));
		adreno_to_memory(core_ring.memory, 4 * adreno_ring_at);
	}
	adreno_ring_sent = adreno_ring_at;
	wr(adreno_core.base + CP_RB_WPTR, adreno_ring_at);
}

/* Let the 3D core have what is in the ring, and wait until it has taken all of it and rests. */
static bool
ring_run(const char *what)
{
	uint32_t taken = ~0u, status = ~0u;

	step_say("about to have the 3D core %s: the ring up to word %u\n", what, adreno_ring_at);
	step_did("had the 3D core %s", what);
	hold(true);
	adreno_ring_send();
	for (int i = 0; i < 20000 && (taken != adreno_ring_at || (status & ~1u)); i++) {
		sleep_us(100);
		taken = rd(adreno_core.base + CP_RB_RPTR);
		status = rd(adreno_core.base + RBBM_STATUS);
	}
	if (taken == adreno_ring_at && !(status & ~1u) && rd(adreno_core.base + CP_HW_FAULT) == 0 && !adreno_space_faulted(&adreno_core_space)) {
		step_say("the 3D core has done it (ring read up to %u, status %#x)\n", taken, status);
		return true;
	}
	step_say("the 3D core does not get through: ring read up to %u of %u, status %#x, interrupts %#x, "
	    "command processor: fault %#x, interrupts %#x, protection %#x\n", taken, adreno_ring_at, status,
	    rd(adreno_core.base + RBBM_INT_0_STATUS), rd(adreno_core.base + CP_HW_FAULT), rd(adreno_core.base + CP_INTERRUPT_STATUS),
	    rd(adreno_core.base + CP_PROTECT_STATUS));
	adreno_space_faulted(&adreno_core_space);
	return false;
}

static void
put64(struct block *b, const char *name, uint32_t offset, uint64_t value)
{
	put(b, name, offset, (uint32_t)value);
	put(b, name, offset + 4, (uint32_t)(value >> 32));
}

bool
adreno_step_core_space(void)
{
	const uint8_t *microcode;
	uint64_t size = 0;
	uint32_t stream1 = 1, private = 0;
	uint64_t kernels;

	if (!adreno_cx_ready() || !adreno_is.core_on) {
		return false;
	}
	PE_parse_boot_argn("adreno_stream1", &stream1, sizeof(stream1));
	/*
	 * gpu_private=1: the ring and the page of fences for the core's privileged accesses alone, as Linux maps them
	 * (MSM_BO_MAP_PRIV): CP_APRIV_CNTL makes the ring's own fetches and writes privileged, and a program's command buffer,
	 * run unprivileged, then cannot write into the ring or forge a fence. Off by default until a phone has run with it.
	 */
	PE_parse_boot_argn("gpu_private", &private, sizeof(private));
	kernels = private ? PTE_GMU : PTE_CORE;
	if (private) {
		printf("adreno: gpu_private=1: the ring and the fences are the core's privileged accesses' alone\n");
	}
	announce("make the 3D core's memory: its ring, its microcode (fw/a660_sqe.fw), a page to try writing to");
	microcode = adreno_image_file(adreno_profile ? adreno_profile->firmware_directory : "fw", "a660_sqe.fw", &size);
	if (microcode == NULL || size < 8 || size > 0x40000 ||
	    !adreno_block_new(&adreno_core_space, &core_ring, CORE_RING_ADDRESS, CORE_RING_SIZE, kernels) ||
	    !adreno_block_new(&adreno_core_space, &core_sqe, CORE_SQE_ADDRESS, (uint32_t)size - 4, PTE_CORE | PTE_READ_ONLY) ||
	    !adreno_block_new(&adreno_core_space, &adreno_core_scratch, CORE_SCRATCH_ADDRESS, 4096, kernels)) {
		return false;
	}
	memcpy((void *)core_sqe.memory, microcode + 4, size - 4);       /* the file's first word is not microcode */
	adreno_to_memory(core_sqe.memory, core_sqe.size);

	announce("give the SMMU's context 0 these tables and send the 3D core's requests (stream 0) through it");
	adreno_is.core_space_on = true;
	if (!adreno_space_on(&adreno_core_space, CORE_MATCH, CORE_STREAM)) {
		return false;
	}
	if (stream1 == 2) {
		if ((adreno_second_space.root = adreno_space_new_table(&adreno_second_space)) == NULL) {
			return false;
		}
		adreno_is.second_space_on = true;
		if (!adreno_space_on(&adreno_second_space, SECOND_MATCH, 1)) {
			return false;
		}
	} else if (stream1 == 1) {
		adreno_is.second_stream_on = true;
		if (!adreno_space_stream(&adreno_core_space, SECOND_MATCH, 1)) {
			return false;
		}
	}
	get(&adreno_core, "rbbm_status", RBBM_STATUS);
	return !adreno_space_faulted(&adreno_core_space);
}

/*
 * The GPU block's bus interface is told to let what is under way finish and to start nothing
 * more (Linux's a6xx_bus_clear_pending_transactions). (Without it, a core whose SMMU context is
 * taken away under a draw leaves the SMMU waiting for good, and the CX half cannot be switched
 * off any more: only a restart of the phone gets the GPU back.)
 * `for_good`: the 3D core may be in the middle of a frame and nobody will tell it to stop (a
 * panic; a core that does not come to rest): its own side is halted too, and all of it stays
 * halted, so that nothing of it reaches memory after this, whatever becomes of its tables.
 * Otherwise the halt is lifted again at once, as Linux does: the GMU reaches its memory through
 * the same interface, and one that cannot read its messages does not answer "slumber".
 */
bool
adreno_core_bus_halt(bool for_good)
{
	bool acknowledged = true;

	/* (each acknowledgement waited for 100 ms at most, by the clock -- also with interrupts off, on a run's way back) */
	if (for_good) {
		wr(adreno_core.base + RBBM_GBIF_HALT, 1);
		for (int i = 0; i < 10000 && !(rd(adreno_core.base + RBBM_GBIF_HALT_ACK) & 1); i++) {
			spin_us(10);
		}
		acknowledged &= (rd(adreno_core.base + RBBM_GBIF_HALT_ACK) & 1) != 0;
	}
	wr(adreno_gbif.base + GBIF_HALT, 1);
	for (int i = 0; i < 10000 && !(rd(adreno_gbif.base + GBIF_HALT_ACK) & 1); i++) {
		spin_us(10);
	}
	wr(adreno_gbif.base + GBIF_HALT, 2);
	for (int i = 0; i < 10000 && !(rd(adreno_gbif.base + GBIF_HALT_ACK) & 2); i++) {
		spin_us(10);
	}
	acknowledged &= (rd(adreno_gbif.base + GBIF_HALT_ACK) & 3) == 3;
	if (!for_good) {
		wr(adreno_gbif.base + GBIF_HALT, 0);
	}
	return acknowledged;
}

/* Both of the core's streams off the SMMU again, and their contexts. */
void
adreno_core_space_off(void)
{
	if (adreno_is.second_space_on) {
		adreno_space_off(&adreno_second_space, SECOND_MATCH);
		adreno_is.second_space_on = false;
	}
	if (adreno_is.second_stream_on) {
		adreno_stream_off(SECOND_MATCH);
		adreno_is.second_stream_on = false;
	}
	if (adreno_is.core_space_on) {
		adreno_space_off(&adreno_core_space, CORE_MATCH);
		adreno_is.core_space_on = adreno_is.core_running = false;
	}
}

/* The same when there is no time for asking. */
void
adreno_core_space_cut(void)
{
	/* (the core's second stream goes through context 0 too: sent to fault before that context stops translating) */
	if (adreno_is.second_stream_on) {
		adreno_stream_cut(SECOND_MATCH);
		adreno_is.second_stream_on = false;
	}
	if (adreno_is.core_space_on) {
		adreno_space_cut(&adreno_core_space, CORE_MATCH);
		adreno_is.core_space_on = false;
	}
	if (adreno_is.second_space_on) {
		adreno_space_cut(&adreno_second_space, SECOND_MATCH);
		adreno_is.second_space_on = false;
	}
}

/* ---- step 20: the 3D core's registers, its command processor started, its first command ------------------- */

/*
 * Which of the GPU's registers the command buffers of programs may write (and read): Linux's a660_protect_regs
 * (a6xx_catalog.c; the 7c+ Gen 3, this GPU's chip ID, has the A660's), written as a6xx_set_cp_protect() writes them:
 * 48 slots, the last range open to the end. The command processor reaches every register of the GPU block with its
 * register writes, the GMU's, the GPU's clock controller and its SMMU among them; unprotected, one stray write --
 * a command buffer read before it was all in memory, a program's mistake -- can switch off a clock or a power switch
 * under the core's bus, which stops the bus and every core of the SoC behind it. Protected, it is a fault of the
 * command processor (cp_protect_status, in the report of a submission that does not come back). Boot-arg
 * adreno_protect=0 leaves the protection off, as before.
 */
static const uint32_t cp_protect[] = {
	PROTECT_RDONLY(0x00000, 0x04ff), PROTECT_RDONLY(0x00501, 0x0005), PROTECT_RDONLY(0x0050b, 0x02f4),
	PROTECT_NORDWR(0x0050e, 0x0000), PROTECT_NORDWR(0x00510, 0x0000), PROTECT_NORDWR(0x00534, 0x0000),
	PROTECT_NORDWR(0x00800, 0x0082), PROTECT_NORDWR(0x008a0, 0x0008), PROTECT_NORDWR(0x008ab, 0x0024),
	PROTECT_RDONLY(0x008de, 0x00ae), PROTECT_NORDWR(0x00900, 0x004d), PROTECT_NORDWR(0x0098d, 0x0272),
	PROTECT_NORDWR(0x00e00, 0x0001), PROTECT_NORDWR(0x00e03, 0x000c), PROTECT_NORDWR(0x03c00, 0x00c3),
	PROTECT_RDONLY(0x03cc4, 0x1fff), PROTECT_NORDWR(0x08630, 0x01cf), PROTECT_NORDWR(0x08e00, 0x0000),
	PROTECT_NORDWR(0x08e08, 0x0000), PROTECT_NORDWR(0x08e50, 0x001f), PROTECT_NORDWR(0x08e80, 0x027f),
	PROTECT_NORDWR(0x09624, 0x01db), PROTECT_NORDWR(0x09e60, 0x0011), PROTECT_NORDWR(0x09e78, 0x0187),
	PROTECT_NORDWR(0x0a630, 0x01cf), PROTECT_NORDWR(0x0ae02, 0x0000), PROTECT_NORDWR(0x0ae50, 0x012f),
	PROTECT_NORDWR(0x0b604, 0x0000), PROTECT_NORDWR(0x0b608, 0x0006), PROTECT_NORDWR(0x0be02, 0x0001),
	PROTECT_NORDWR(0x0be20, 0x015f), PROTECT_NORDWR(0x0d000, 0x05ff), PROTECT_NORDWR(0x0f000, 0x0bff),
	PROTECT_RDONLY(0x0fc00, 0x1fff), PROTECT_NORDWR(0x18400, 0x1fff), PROTECT_NORDWR(0x1a400, 0x1fff),
	PROTECT_NORDWR(0x1f400, 0x0443), PROTECT_RDONLY(0x1f844, 0x007b), PROTECT_NORDWR(0x1f860, 0x0000),
	PROTECT_NORDWR(0x1f887, 0x001b),
	PROTECT_NORDWR(0x1f8c0, 0x0000),        /* (the last: to the end, LAST_SPAN_INF_RANGE) */
};

static void
core_protect(void)
{
	const unsigned count = sizeof(cp_protect) / sizeof(cp_protect[0]);
	uint32_t protect = 1;

	PE_parse_boot_argn("adreno_protect", &protect, sizeof(protect));
	if (!protect) {
		return;
	}
	put(&adreno_core, "cp_protect_cntl", CP_PROTECT_CNTL, 1u << 3 | 1u << 1 | 1u << 0);     /* infinite last span, fault, on */
	for (unsigned i = 0; i + 1 < count; i++) {
		put(&adreno_core, "cp_protect", CP_PROTECT(i), cp_protect[i]);
	}
	put(&adreno_core, "cp_protect", CP_PROTECT(CP_PROTECT_SLOTS - 1), cp_protect[count - 1]);
}

bool
adreno_step_core_start(void)
{
	static const uint32_t address_modes[] = { 0x0842, 0x0c01, 0x8601, 0x8e05, 0x9e01, 0xbe05, 0xa601, 0x9601, 0x0e00, 0xae01,
		                                  0xb601, 0xf810 };
	uint32_t blind = 0;

	if (!adreno_cx_ready() || !adreno_is.core_on || !adreno_is.core_space_on) {
		return false;
	}
	announce("write the 3D core's registers as Linux does before it starts the command processor: the first writes "
	    "to the core itself");
	put(&adreno_gbif, "halt", GBIF_HALT, 0);
	put(&adreno_core, "rbbm_gbif_halt", RBBM_GBIF_HALT, 0);
	put(&adreno_core, "rbbm_secvid_tsb_cntl", RBBM_SECVID_TSB_CNTL, 0);
	put64(&adreno_core, "rbbm_secvid_tsb_trusted_base", RBBM_SECVID_TSB_TRUSTED_BASE, 0);
	put(&adreno_core, "rbbm_secvid_tsb_trusted_size", RBBM_SECVID_TSB_TRUSTED_SIZE, 0);
	for (unsigned i = 0; i < sizeof(address_modes) / sizeof(address_modes[0]); i++) {
		put(&adreno_core, "address mode: 64 bits", GPU_WORD(address_modes[i]), 1);
	}
	for (unsigned i = 0; i < 4; i++) {
		put(&adreno_gbif, "qsb_side", GBIF_QSB_SIDE0 + 4 * i, 0x00071620);
	}
	put(&adreno_core, "rbbm_gbif_client_qos_cntl", RBBM_GBIF_CLIENT_QOS_CNTL, 3);
	put(&adreno_core, "rbbm_perfctr_gpu_busy_masked", RBBM_PERFCTR_GPU_BUSY_MASKED, 0xffffffff);
	put64(&adreno_core, "uche_write_range_max", UCHE_WRITE_RANGE_MAX, 0x0001ffffffffffc0ull);
	put64(&adreno_core, "uche_trap_base", UCHE_TRAP_BASE, 0x0001fffffffff000ull);
	put64(&adreno_core, "uche_write_thru_base", UCHE_WRITE_THRU_BASE, 0x0001fffffffff000ull);
	put(&adreno_core, "uche_filter_cntl", UCHE_FILTER_CNTL, 0x804);
	put(&adreno_core, "uche_cache_ways", UCHE_CACHE_WAYS, 0x4);
	put(&adreno_core, "cp_roq_thresholds_2", CP_ROQ_THRESHOLDS_2, 0x02000140);
	put(&adreno_core, "cp_roq_thresholds_1", CP_ROQ_THRESHOLDS_1, 0x8040362c);
	put(&adreno_core, "cp_lpac_prog_fifo_size", CP_LPAC_PROG_FIFO_SIZE, 0x20);
	put(&adreno_core, "cp_mem_pool_size", CP_MEM_POOL_SIZE, 128);
	put(&adreno_core, "pc_dbg_eco_cntl", PC_DBG_ECO_CNTL, (adreno_profile ? adreno_profile->primitive_fifo : 0x00200000) | 0x200);
	put(&adreno_core, "cp_ahb_cntl", CP_AHB_CNTL, 1);
	/*
	 * How textures in the GPU's own tiled and compressed layouts are laid out in memory (Linux's
	 * a6xx_calc_ubwc_config, a6xx_set_ubwc_config for this GPU: highest bank bit 14, and the
	 * rest as below); Mesa is told the same (darwin_gpu_parameter()).
	 */
	put(&adreno_core, "rb_nc_mode_cntl", GPU_WORD(0x8e08), 1u << 11 | 1u << 4 | 1u << 1);
	put(&adreno_core, "tpl1_nc_mode_cntl", GPU_WORD(0xb604), 1u << 1);
	put(&adreno_core, "sp_nc_mode_cntl", GPU_WORD(0xae02), 2u << 4 | 1u << 1);
	put(&adreno_core, "uche_mode_cntl", GPU_WORD(0x0e01), 1u << 21);
	put(&adreno_core, "rbbm_nc_mode_cntl", GPU_WORD(0x0534), 1);
	put(&adreno_core, "rbbm_perfctr_cntl", RBBM_PERFCTR_CNTL, 1);
	put(&adreno_core, "rbbm_interface_hang_int_cntl", RBBM_INTERFACE_HANG_INT_CNTL, 1u << 30 | (adreno_profile ? adreno_profile->hang_cycles : 0x1fffff));
	put(&adreno_core, "uche_client_pf", UCHE_CLIENT_PF, 1u << 7 | 1);
	/* a6xx_start: A642 uses the A660 dual queue / almost-full configuration. */
	if (adreno_profile != NULL && adreno_profile->uche_cmdq_config != 0) {
		put(&adreno_core, "uche_cmdq_config", GPU_WORD(0x0e3c), adreno_profile->uche_cmdq_config);
	}
	core_protect();
	put(&adreno_core, "cp_chicken_dbg", CP_CHICKEN_DBG, 1);
	put(&adreno_core, "rbbm_gbif_client_qos_cntl", RBBM_GBIF_CLIENT_QOS_CNTL, 0);
	put(&adreno_core, "cp_apriv_cntl", CP_APRIV_CNTL, 1u << 6 | 1u << 5 | 1u << 3 | 1u << 2 | 1u << 1);
	put(&adreno_core, "rb_dbg_eco_cntl", RB_DBG_ECO_CNTL, 0x04100000);     /* Mesa's value for this GPU */
	/*
	 * adreno_blind=1: the command processor is started with its microcode at an address where
	 * nothing is. All it can do then is ask the SMMU for it, and the SMMU's record of the refusal
	 * shows that its requests come through context 0 as meant, and what they look like.
	 */
	PE_parse_boot_argn("adreno_blind", &blind, sizeof(blind));
	put64(&adreno_core, "cp_sqe_instr_base", CP_SQE_INSTR_BASE, blind ? CORE_NOWHERE : CORE_SQE_ADDRESS);
	put64(&adreno_core, "cp_rb_base", CP_RB_BASE, CORE_RING_ADDRESS);
	put(&adreno_core, "cp_rb_cntl", CP_RB_CNTL, CP_RB_CNTL_VALUE);
	get(&adreno_core, "cp_sqe_instr_base", CP_SQE_INSTR_BASE);
	get(&adreno_core, "cp_rb_base", CP_RB_BASE);
	get(&adreno_core, "cp_rb_cntl", CP_RB_CNTL);
	get(&adreno_core, "cp_apriv_cntl", CP_APRIV_CNTL);
	get(&adreno_core, "rbbm_status", RBBM_STATUS);

	announce(blind ? "start the 3D core's command processor with its microcode nowhere" :
	    "start the 3D core's command processor");
	adreno_is.core_running = true;
	put(&adreno_core, "cp_sqe_cntl", CP_SQE_CNTL, 1);
	sleep_ms(20);
	step_say("alive after it; status %#x, interrupts %#x, command processor: fault %#x, interrupts %#x, "
	    "protection %#x, ring read up to %u\n", rd(adreno_core.base + RBBM_STATUS), rd(adreno_core.base + RBBM_INT_0_STATUS),
	    rd(adreno_core.base + CP_HW_FAULT), rd(adreno_core.base + CP_INTERRUPT_STATUS), rd(adreno_core.base + CP_PROTECT_STATUS),
	    rd(adreno_core.base + CP_RB_RPTR));
	get(&adreno_smmu, "sgfsr", SMMU_SGFSR);
	get(&adreno_smmu, "sgfsynr0", SMMU_SGFSR + 8);
	get(&adreno_smmu, "sgfsynr1", SMMU_SGFSR + 12);
	if (blind) {
		return adreno_space_faulted(&adreno_core_space);
	}
	if (adreno_is.second_space_on) {
		sleep_ms(200);
		return adreno_space_faulted(&adreno_second_space) || !adreno_space_faulted(&adreno_core_space);
	}
	if (adreno_space_faulted(&adreno_core_space)) {
		return false;
	}

	announce("give the 3D core its first command, \"initialize\"");
	adreno_ring_command(CP_ME_INIT, 8);            /* a6xx_cp_init */
	adreno_ring(0x0000002f);
	adreno_ring(0x00000003);                       /* several hardware contexts */
	adreno_ring(0x20000000);                       /* error detection */
	adreno_ring(0);
	adreno_ring(0);
	adreno_ring(0);
	adreno_ring(0);
	adreno_ring(0);
	if (!ring_run("initialize its command processor")) {
		return false;
	}
	step_say("THE 3D CORE TAKES COMMANDS\n");
	return true;
}

/* ---- step 21: out of secure mode; a word written on command ------------------------------------------------ */

bool
adreno_step_core_commands(void)
{
	volatile uint32_t *scratch = (volatile uint32_t *)adreno_core_scratch.memory;

	if (!adreno_cx_ready() || !adreno_is.core_running) {
		return false;
	}
	announce("command the 3D core out of secure mode (it asks the zap shader), then to write a word into a page of ours");
	adreno_ring_command(CP_SET_SECURE_MODE, 1);
	adreno_ring(0);
	if (!ring_run("leave secure mode")) {
		return false;
	}
	adreno_ring_command(CP_MEM_WRITE, 3);
	adreno_ring(CORE_SCRATCH_ADDRESS);
	adreno_ring(0);
	adreno_ring(0x600dc0de);
	if (!ring_run("write a word to memory")) {
		return false;
	}
	adreno_to_memory(adreno_core_scratch.memory, 64);
	step_say("the page reads %#x: %s\n", scratch[0], scratch[0] == 0x600dc0de ?
	    "THE 3D CORE WRITES OUR MEMORY ON COMMAND" : "not what it was told to write");
	return scratch[0] == 0x600dc0de;
}

/* ---- step 22: a frame filled by the GPU, on the panel ------------------------------------------------------ */

/*
 * The simplest thing the 3D core draws: its 2D engine filling a rectangle with one colour (Mesa's
 * fd6_blitter.cc: fd6_clear_surface; the registers under their older names, as in Linux's
 * a6xx.xml), three times for three bands. The picture is 32-bit pixels in rows of a multiple of
 * 64 bytes, in memory of ours; the framebuffer driver copies it to the panel.
 */
#define TARGET_WIDTH            1080
#define TARGET_HEIGHT           2400
#define TARGET_ROW              4352            /* 1088 pixels: the next multiple of 64 bytes */

static void
ring_fill(uint32_t top, uint32_t bottom, uint32_t red, uint32_t green, uint32_t blue)
{
	adreno_ring_register(GRAS_2D_DST_TL, top << 16);
	adreno_ring_register(GRAS_2D_DST_BR, (TARGET_WIDTH - 1) | (bottom - 1) << 16);
	adreno_ring_register(RB_2D_SRC_SOLID_C0, red);         /* a register for each part of the colour, 0 to 255 */
	adreno_ring_register(RB_2D_SRC_SOLID_C0 + 1, green);
	adreno_ring_register(RB_2D_SRC_SOLID_C0 + 2, blue);
	adreno_ring_register(RB_2D_SRC_SOLID_C0 + 3, 255);
	adreno_ring_register(RB_2D_BLIT_CNTL, BLIT_SOLID_8888);
	adreno_ring_register(GRAS_2D_BLIT_CNTL, BLIT_SOLID_8888);
	adreno_ring_register(SP_2D_DST_FORMAT, 1 | FORMAT_8888 << 3 | 0xfu << 12);
	adreno_ring_register(RB_2D_PIXEL_CNTL, 0);
	adreno_ring_register(RB_2D_DST_INFO, DST_BGRA_LINEAR);
	adreno_ring_register(RB_2D_DST, CORE_TARGET_ADDRESS);
	adreno_ring_register(RB_2D_DST + 1, 0);
	adreno_ring_register(RB_2D_DST_PITCH, TARGET_ROW >> 6);
	adreno_ring_command(CP_WAIT_FOR_IDLE, 0);
	adreno_ring_command(CP_BLIT, 1);
	adreno_ring(3);                                /* "scale": the 2D engine's one operation */
}

bool
adreno_step_frame(void)
{
	const volatile uint8_t *pixel;

	if (!adreno_cx_ready() || !adreno_is.core_running) {
		return false;
	}
	announce("make a picture's worth of memory for the 3D core (10 MB) and have it fill three bands of colour");
	if (!adreno_block_new(&adreno_core_space, &core_target, CORE_TARGET_ADDRESS, TARGET_ROW * TARGET_HEIGHT, PTE_CORE)) {
		return false;
	}
	/* tables that the SMMU has in use have grown: it has not seen these addresses, so nothing stale to forget */
	for (uint32_t i = 0; i < adreno_core_space.table_count; i++) {
		adreno_to_memory((vm_offset_t)adreno_core_space.tables[i].table, 4096);
	}
	adreno_ring_command(CP_SET_MARKER, 1);
	adreno_ring(12);                               /* "2D blits follow" */
	adreno_ring_register(RB_CCU_CNTL, 0x10000004); /* Mesa's for this GPU when it draws straight into memory */
	ring_fill(0, 800, 255, 128, 0);         /* orange */
	ring_fill(800, 1600, 255, 255, 255);
	ring_fill(1600, TARGET_HEIGHT, 0, 128, 255);
	/*
	 * What it has drawn out of its caches into memory. Each of the two events is followed by an
	 * address and a word that the core writes there when it is done (Linux's a6xx_submit; Mesa's
	 * tu6_emit_event_write: the events named ..._TS): the core takes those three words whether
	 * they are there or not.
	 */
	adreno_ring_command(CP_EVENT_WRITE, 4);
	adreno_ring(EVENT_FLUSH_COLOR);
	adreno_ring(CORE_SCRATCH_ADDRESS + 32);
	adreno_ring(0);
	adreno_ring(0x0c0c0c0c);
	adreno_ring_command(CP_EVENT_WRITE, 4);
	adreno_ring(EVENT_CACHE_FLUSH);
	adreno_ring(CORE_SCRATCH_ADDRESS + 16);
	adreno_ring(0);
	adreno_ring(0x0d0e0d0e);
	adreno_ring_command(CP_WAIT_FOR_IDLE, 0);
	if (!ring_run("fill a picture")) {
		return false;
	}
	adreno_to_memory(adreno_core_scratch.memory, 64);
	step_say("the words it writes when its caches are in memory: %#x, %#x (told: 0xc0c0c0c, 0xd0e0d0e)\n",
	    ((volatile uint32_t *)adreno_core_scratch.memory)[8], ((volatile uint32_t *)adreno_core_scratch.memory)[4]);
	adreno_to_memory(core_target.memory, core_target.size);
	pixel = (const volatile uint8_t *)core_target.memory;
	step_say("the picture's first pixel is %02x %02x %02x %02x (blue green red alpha; told: 00 80 ff ff), one in "
	    "the middle %02x %02x %02x %02x, one in the last row %02x %02x %02x %02x\n", pixel[0], pixel[1], pixel[2], pixel[3],
	    pixel[1200 * TARGET_ROW + 2160], pixel[1200 * TARGET_ROW + 2161], pixel[1200 * TARGET_ROW + 2162],
	    pixel[1200 * TARGET_ROW + 2163], pixel[2399 * TARGET_ROW + 4316], pixel[2399 * TARGET_ROW + 4317],
	    pixel[2399 * TARGET_ROW + 4318], pixel[2399 * TARGET_ROW + 4319]);
	if ((pixel[0] | pixel[1] | pixel[2]) == 0 || pixel[1200 * TARGET_ROW + 2160] == 0 || (pixel[2399 * TARGET_ROW + 4316] |
	    pixel[2399 * TARGET_ROW + 4317] | pixel[2399 * TARGET_ROW + 4318]) == 0) {
		step_say("the picture is not what the 3D core was told to draw\n");
		return false;
	}
	MiniIOMobileFramebufferShow((const uint8_t *)core_target.memory, TARGET_WIDTH, TARGET_HEIGHT, TARGET_ROW);
	step_say("A PICTURE DRAWN BY THE GPU IS ON THE PANEL: orange, white, blue from the top\n");
	return true;
}
