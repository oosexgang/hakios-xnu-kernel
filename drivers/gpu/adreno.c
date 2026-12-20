/*
 * The GPU: an Adreno of the A660 family (642, 642L, 643), woken step by step up to a picture that
 * it fills and the panel shows. Where its blocks are is the SoC file's adreno { }, what differs
 * from one GPU to the next the board's gpu { }; nothing here is touched unless a boot-arg asks for it.
 *
 * Boot-arg gpu=1, on the phone and with the GPU's firmware in the small image: the GPU is
 * started while the system starts and kept for the window server to draw with (the service
 * DarwinGPU; "the GPU kept on" below). Should a step fail, one line says which, and the system
 * draws in software as it does without the boot-arg.
 *
 * The steps are how this was found out, and they stay for looking: how much of the GPU a kernel
 * under Qualcomm's hypervisor may reach was not known, and an access the hypervisor does not
 * like ends the run, at once or a quarter of a minute later, and often without a word. adreno=N
 * performs steps 1 to N and stops; a step says what it is about to touch before it touches it
 * and what it found after, reads come before writes, and a step that does not find what it
 * needs ends the sequence instead of going on blind.
 *
 *   1  reads   what feeds the GPU from outside: its clocks in the global clock controller, and
 *              the names RPMh knows its supplies by
 *   2  reads   the fuses that say which GPU this is
 *   3  reads   the GPU's own clock controller, as the boot loader left it
 *   4  writes  the "CX" power switch on: the half of the GPU block that is not the 3D core --
 *              the power management processor ("GMU"), the bus interface, the GPU's SMMU
 *   5  writes  the clocks of that half on, and measures with the SoC's frequency counter whether
 *              they run: the control register of one of them does not say
 *   6  reads   the first words from the GPU block itself: registers of the GMU (among them a
 *              counter that should be seen counting) and of the bus interface
 *   7  reads   the GMU's own channel to RPMh
 *   8  reads   the SMMU in front of the GPU: its ID registers, and which stream goes where
 *   9  reads   that SMMU's first translation context
 *  10  writes  two words into the GMU's memory and reads them back: the way its firmware goes
 *  11  asks    TrustZone questions that pass no memory: whether it takes calls from this kernel,
 *              and which firmware images it says it authenticates
 *  12  asks    TrustZone to check the signature of the GPU's "zap shader", the signed image
 *              without which the 3D core stays locked in secure mode: its header goes from the
 *              small image (fw/a660_zap.mdt) into memory of ours that TrustZone is pointed at
 *  13  writes  page tables for the memory the GMU's firmware asks for, and the SMMU: a
 *              translation context with those tables, and the GMU's requests sent through it
 *  14  writes  the GMU's firmware (fw/a660_gmu.bin) into its own memory and into that memory
 *  15  writes  the GMU's configuration, and lets its processor out of reset: the firmware runs
 *  16  writes  the GMU's connection to RPMh; starts its message queues ("HFI")
 *  17  talks   to the GMU: the tables it needs, and the request to power the 3D core, whose
 *              registers are then read
 *  18  writes  the 3D core's translation context, with its ring and its microcode
 *              (fw/a660_sqe.fw) in it
 *  19  asks    TrustZone to load the zap shader (and first to give up the one a kernel before
 *              this one may have left; the stop at the end of a run asks for that too)
 *  20  writes  the 3D core's registers; starts its command processor and gives it its first
 *              command
 *  21  commands the 3D core out of secure mode, and to write a word into a page of ours
 *  22  commands a picture filled with three colours, and shows it on the panel
 * When the steps are over, what they started is stopped again, in reverse, and the CX half
 * switched off: nothing of the GPU block outlives the run (its SMMU contexts point into this
 * kernel's memory), and the next one starts from what the phone's own start leaves.
 *
 * The firmware is the phone's own, from /vendor/firmware of its Android. There is no register that holds the chip ID (0x06030500,
 * "qcom,chipid" in the device tree): the fuses of step 2 are all the hardware says about
 * itself, and the GMU's version is a property of its firmware.
 *
 * More boot-args:
 *   adreno_only=K      step K alone (what steps 6 to 10 need, they check for themselves: within
 *                      one session of the loader, power and clocks stay as an earlier run left them)
 *   adreno_skip=MASK   leave out the steps whose bits are set (bit 2 = step 2)
 *   adreno_pause=MS    how long the newest step waits after announcing a group of accesses
 *                      (default 2200). The loader, watching from another core (bootcpu=N), writes
 *                      the end of our log to storage every two seconds, and after a silent reset
 *                      that note is all there is.
 *   adreno_fine=1      the newest step waits like that before every single access
 *   adreno_keep=1      with adreno=21: the GPU is not stopped again but kept for the system to draw
 *                      with, through the service DarwinGPU (see "the GPU kept on" below); it is
 *                      given back when the run ends (adreno_dirty=1: left as a panic leaves it)
 *   adreno_speed=N     step 17 asks the GMU for the 3D core's Nth speed: 1 315 MHz, 2 450 MHz,
 *                      3 550 MHz (the default: the most this phone's GPU is rated for)
 *   adreno_blind=1     step 20 starts the command processor with its microcode nowhere, and
 *   adreno_stream1=N   step 18 leaves the core's second stream out (0) or gives it an empty
 *                      context of its own (2): what the SMMU then records shows what the core
 *                      asks for. With 0 and the microcode in place the phone resets.
 *   adreno_watch=S     after the last step, say once a second for S seconds (default 20) that
 *                      the machine is still alive, and what was written last
 *   adreno_return=1    when all is over, go back to the loader instead of starting the system
 * The system does not go on starting until all of this is over, so that the end of the log is
 * ours; the touch screen driver's start would talk across it (leave touchscreen=1 out).
 *
 * Addresses are from the phone's own device tree ("dt:" below; the nodes qcom,kgsl-3d0@3d00000,
 * qcom,gmu@3d69000, clock-controller@3d90000, qcom,gdsc@3d9106c, kgsl-smmu@3da0000,
 * qfprom@780000), register layouts from Linux, where SC7280 is this SoC: drivers/clk/qcom/
 * {gcc,gpucc}-sc7280.c, gdsc.c, clk-rcg2.c, drivers/gpu/drm/msm/adreno/a6xx_gmu.c with
 * registers/adreno/a6xx{,_gmu}.xml, drivers/iommu/arm/arm-smmu/arm-smmu.h, drivers/soc/qcom/
 * cmd-db.c, drivers/firmware/qcom/qcom_scm{,-smc}.c, drivers/soc/qcom/mdt_loader.c. The phone's
 * vendor kernel agrees on every offset used here, and is the only source for the frequency counter.
 */
#include "adreno.h"

struct adreno_is adreno_is;

const struct adreno_board_profile *adreno_profile;

static uint32_t last_step, skip_steps, watch_seconds = 20;
bool adreno_quiet;

struct bringup_state adreno_bringup = BRINGUP_INITIAL;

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
#define PTE_CORE                (PTE_GMU | PTE_UNPRIVILEGED)
#define PTE_READ_ONLY           (1ull << 7)     /* Linux gives the core its microcode so (MSM_BO_GPU_READONLY) */
#define CORE_RING_ADDRESS       0x01000000u
#define CORE_RING_SIZE          0x8000u         /* Linux's; 8192 words */
#define CORE_SQE_ADDRESS        0x01100000u
#define CORE_SCRATCH_ADDRESS    0x01200000u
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
static struct gpu_space core_space = { .name = "the 3D core", .context = 0, .control = SMMU_SCTLR_SERVE_AFTER_FAULT };
/* adreno_stream1=2: the second stream gets a context of its own with nothing in it, to see what it asks for */
static struct gpu_space second_space = {
	.name = "the 3D core's second stream", .context = 2, .control = SMMU_SCTLR_SERVE_AFTER_FAULT,
};
#define SECOND_MATCH            2
static struct gpu_block core_ring, core_sqe, core_scratch, core_target;
#define RING_WORDS              (CORE_RING_SIZE / 4)
static uint32_t ring_at;                /* where the next word goes: the ring goes round */
static uint32_t ring_sent;              /* up to where the core has been told to read */

static uint32_t
odd_parity(uint32_t v)
{
	return 0x9669 >> (0xf & (v ^ v >> 4 ^ v >> 8 ^ v >> 12 ^ v >> 16 ^ v >> 20 ^ v >> 24 ^ v >> 28)) & 1;
}

static void
ring(uint32_t word)
{
	((uint32_t *)core_ring.memory)[ring_at] = word;
	ring_at = (ring_at + 1) % RING_WORDS;
}

/* The header of a command with so many words after it. */
static void
ring_command(uint32_t command, uint32_t words)
{
	ring(7u << 28 | words | odd_parity(words) << 15 | command << 16 | odd_parity(command) << 23);
}

/* A register of the 3D core (by its word number) written by command, in the order of the other commands. */
static void
ring_register(uint32_t number, uint32_t value)
{
	ring(4u << 28 | 1 | odd_parity(1) << 7 | number << 8 | odd_parity(number) << 27);
	ring(value);
}

/* What has been written to the ring since the last time: out to memory, and the core told how far to read. */
static void
ring_send(void)
{
	if (ring_at >= ring_sent) {
		adreno_to_memory(core_ring.memory + 4 * ring_sent, 4 * (ring_at - ring_sent));
	} else {
		adreno_to_memory(core_ring.memory + 4 * ring_sent, 4 * (RING_WORDS - ring_sent));
		adreno_to_memory(core_ring.memory, 4 * ring_at);
	}
	ring_sent = ring_at;
	wr(adreno_core.base + CP_RB_WPTR, ring_at);
}

/* Let the 3D core have what is in the ring, and wait until it has taken all of it and rests. */
static bool
ring_run(const char *what)
{
	uint32_t taken = ~0u, status = ~0u;

	step_say("about to have the 3D core %s: the ring up to word %u\n", what, ring_at);
	step_did("had the 3D core %s", what);
	hold(true);
	ring_send();
	for (int i = 0; i < 20000 && (taken != ring_at || (status & ~1u)); i++) {
		sleep_us(100);
		taken = rd(adreno_core.base + CP_RB_RPTR);
		status = rd(adreno_core.base + RBBM_STATUS);
	}
	if (taken == ring_at && !(status & ~1u) && rd(adreno_core.base + CP_HW_FAULT) == 0 && !adreno_space_faulted(&core_space)) {
		step_say("the 3D core has done it (ring read up to %u, status %#x)\n", taken, status);
		return true;
	}
	step_say("the 3D core does not get through: ring read up to %u of %u, status %#x, interrupts %#x, "
	    "command processor: fault %#x, interrupts %#x, protection %#x\n", taken, ring_at, status,
	    rd(adreno_core.base + RBBM_INT_0_STATUS), rd(adreno_core.base + CP_HW_FAULT), rd(adreno_core.base + CP_INTERRUPT_STATUS),
	    rd(adreno_core.base + CP_PROTECT_STATUS));
	adreno_space_faulted(&core_space);
	return false;
}

static void
put64(struct block *b, const char *name, uint32_t offset, uint64_t value)
{
	put(b, name, offset, (uint32_t)value);
	put(b, name, offset + 4, (uint32_t)(value >> 32));
}

static bool
step_core_space(void)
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
	    !adreno_block_new(&core_space, &core_ring, CORE_RING_ADDRESS, CORE_RING_SIZE, kernels) ||
	    !adreno_block_new(&core_space, &core_sqe, CORE_SQE_ADDRESS, (uint32_t)size - 4, PTE_CORE | PTE_READ_ONLY) ||
	    !adreno_block_new(&core_space, &core_scratch, CORE_SCRATCH_ADDRESS, 4096, kernels)) {
		return false;
	}
	memcpy((void *)core_sqe.memory, microcode + 4, size - 4);       /* the file's first word is not microcode */
	adreno_to_memory(core_sqe.memory, core_sqe.size);

	announce("give the SMMU's context 0 these tables and send the 3D core's requests (stream 0) through it");
	adreno_is.core_space_on = true;
	if (!adreno_space_on(&core_space, CORE_MATCH, CORE_STREAM)) {
		return false;
	}
	if (stream1 == 2) {
		if ((second_space.root = adreno_space_new_table(&second_space)) == NULL) {
			return false;
		}
		adreno_is.second_space_on = true;
		if (!adreno_space_on(&second_space, SECOND_MATCH, 1)) {
			return false;
		}
	} else if (stream1 == 1) {
		adreno_is.second_stream_on = true;
		if (!adreno_space_stream(&core_space, SECOND_MATCH, 1)) {
			return false;
		}
	}
	get(&adreno_core, "rbbm_status", RBBM_STATUS);
	return !adreno_space_faulted(&core_space);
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

static bool
step_core_start(void)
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
		return adreno_space_faulted(&core_space);
	}
	if (adreno_is.second_space_on) {
		sleep_ms(200);
		return adreno_space_faulted(&second_space) | !adreno_space_faulted(&core_space);
	}
	if (adreno_space_faulted(&core_space)) {
		return false;
	}

	announce("give the 3D core its first command, \"initialize\"");
	ring_command(CP_ME_INIT, 8);            /* a6xx_cp_init */
	ring(0x0000002f);
	ring(0x00000003);                       /* several hardware contexts */
	ring(0x20000000);                       /* error detection */
	ring(0);
	ring(0);
	ring(0);
	ring(0);
	ring(0);
	if (!ring_run("initialize its command processor")) {
		return false;
	}
	step_say("THE 3D CORE TAKES COMMANDS\n");
	return true;
}

/* ---- step 21: out of secure mode; a word written on command ------------------------------------------------ */

static bool
step_core_commands(void)
{
	volatile uint32_t *scratch = (volatile uint32_t *)core_scratch.memory;

	if (!adreno_cx_ready() || !adreno_is.core_running) {
		return false;
	}
	announce("command the 3D core out of secure mode (it asks the zap shader), then to write a word into a page of ours");
	ring_command(CP_SET_SECURE_MODE, 1);
	ring(0);
	if (!ring_run("leave secure mode")) {
		return false;
	}
	ring_command(CP_MEM_WRITE, 3);
	ring(CORE_SCRATCH_ADDRESS);
	ring(0);
	ring(0x600dc0de);
	if (!ring_run("write a word to memory")) {
		return false;
	}
	adreno_to_memory(core_scratch.memory, 64);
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

static void
ring_fill(uint32_t top, uint32_t bottom, uint32_t red, uint32_t green, uint32_t blue)
{
	ring_register(GRAS_2D_DST_TL, top << 16);
	ring_register(GRAS_2D_DST_BR, (TARGET_WIDTH - 1) | (bottom - 1) << 16);
	ring_register(RB_2D_SRC_SOLID_C0, red);         /* a register for each part of the colour, 0 to 255 */
	ring_register(RB_2D_SRC_SOLID_C0 + 1, green);
	ring_register(RB_2D_SRC_SOLID_C0 + 2, blue);
	ring_register(RB_2D_SRC_SOLID_C0 + 3, 255);
	ring_register(RB_2D_BLIT_CNTL, BLIT_SOLID_8888);
	ring_register(GRAS_2D_BLIT_CNTL, BLIT_SOLID_8888);
	ring_register(SP_2D_DST_FORMAT, 1 | FORMAT_8888 << 3 | 0xfu << 12);
	ring_register(RB_2D_PIXEL_CNTL, 0);
	ring_register(RB_2D_DST_INFO, DST_BGRA_LINEAR);
	ring_register(RB_2D_DST, CORE_TARGET_ADDRESS);
	ring_register(RB_2D_DST + 1, 0);
	ring_register(RB_2D_DST_PITCH, TARGET_ROW >> 6);
	ring_command(CP_WAIT_FOR_IDLE, 0);
	ring_command(CP_BLIT, 1);
	ring(3);                                /* "scale": the 2D engine's one operation */
}

static bool
step_frame(void)
{
	const volatile uint8_t *pixel;

	if (!adreno_cx_ready() || !adreno_is.core_running) {
		return false;
	}
	announce("make a picture's worth of memory for the 3D core (10 MB) and have it fill three bands of colour");
	if (!adreno_block_new(&core_space, &core_target, CORE_TARGET_ADDRESS, TARGET_ROW * TARGET_HEIGHT, PTE_CORE)) {
		return false;
	}
	/* tables that the SMMU has in use have grown: it has not seen these addresses, so nothing stale to forget */
	for (uint32_t i = 0; i < core_space.table_count; i++) {
		adreno_to_memory((vm_offset_t)core_space.tables[i].table, 4096);
	}
	ring_command(CP_SET_MARKER, 1);
	ring(12);                               /* "2D blits follow" */
	ring_register(RB_CCU_CNTL, 0x10000004); /* Mesa's for this GPU when it draws straight into memory */
	ring_fill(0, 800, 255, 128, 0);         /* orange */
	ring_fill(800, 1600, 255, 255, 255);
	ring_fill(1600, TARGET_HEIGHT, 0, 128, 255);
	/*
	 * What it has drawn out of its caches into memory. Each of the two events is followed by an
	 * address and a word that the core writes there when it is done (Linux's a6xx_submit; Mesa's
	 * tu6_emit_event_write: the events named ..._TS): the core takes those three words whether
	 * they are there or not.
	 */
	ring_command(CP_EVENT_WRITE, 4);
	ring(EVENT_FLUSH_COLOR);
	ring(CORE_SCRATCH_ADDRESS + 32);
	ring(0);
	ring(0x0c0c0c0c);
	ring_command(CP_EVENT_WRITE, 4);
	ring(EVENT_CACHE_FLUSH);
	ring(CORE_SCRATCH_ADDRESS + 16);
	ring(0);
	ring(0x0d0e0d0e);
	ring_command(CP_WAIT_FOR_IDLE, 0);
	if (!ring_run("fill a picture")) {
		return false;
	}
	adreno_to_memory(core_scratch.memory, 64);
	step_say("the words it writes when its caches are in memory: %#x, %#x (told: 0xc0c0c0c, 0xd0e0d0e)\n",
	    ((volatile uint32_t *)core_scratch.memory)[8], ((volatile uint32_t *)core_scratch.memory)[4]);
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

/* ---- the way back ------------------------------------------------------------------------------------- */

/*
 * Nothing of the GPU block may outlive the kernel that started it: the memory its SMMU context
 * points into is the next kernel's to use. In the order of Linux's a6xx_gmu_shutdown: the 3D
 * core given back, the GMU told to drop its votes ("slumber") and stopped, its RPMh channel put
 * to sleep; then the processor into reset and its stream sent nowhere.
 */
/* What step 4 does when it finds the GPU block running: see there. Nothing here has been set up by this kernel. */
void
adreno_stale_stop(void)
{
	/*
	 * (the GMU, the RSCC and the SMMU are written only while their clocks run: a kernel that stopped before its step 5,
	 * or failed in it, leaves CX on with them off -- and a register of a block whose clock is off hangs the bus. Then CX
	 * alone is switched off: a GMU without its clock does not run anyway.)
	 */
	if (!adreno_gmu_clocks_run()) {
		step_say("the GMU's clocks are off: the GMU, the RSCC and the SMMU are not touched, CX alone switched off\n");
		adreno_cx_power_off();
		return;
	}
	adreno_gmu_stale_stop();
	if (adreno_smmu_layout()) {
		adreno_smmu_off(3);
	}
	adreno_cx_power_off();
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
static bool
core_bus_halt(bool for_good)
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

static bool gpu_gx_lost;                /* the 3D core's half found without power or clock: gx_on() */

static void
gpu_block_stop(void)
{
	bool power_off = adreno_cx_ours;               /* (also where a step failed before the GMU had its memory: steps 5 to 12) */

	bringup.step = 0;
	bringup.new_from = ~0u;
	if (adreno_is.core_running && adreno_is.core_on && !gpu_gx_lost) {
		/* (what the core looks like when it is given back: a GMU that then does not answer may have its reasons here) */
		step_say("the 3D core before it is stopped: status %#x, interrupts %#x, ring read up to %u of %u; the GMU "
		    "sees it busy: %#x\n", rd(adreno_core.base + RBBM_STATUS), rd(adreno_core.base + RBBM_INT_0_STATUS),
		    rd(adreno_core.base + CP_RB_RPTR), ring_at, rd(adreno_gmu.base + GMU_AO_GPU_CX_BUSY_STATUS));
		core_bus_halt(adreno_is.core_stuck);
		step_say("the GPU block's bus has been halted%s (rbbm_gbif_halt_ack %#x, gbif halt_ack %#x)\n",
		    adreno_is.core_stuck ? ", the 3D core's side too, and stays so" : " and let go again",
		    rd(adreno_core.base + RBBM_GBIF_HALT_ACK), rd(adreno_gbif.base + GBIF_HALT_ACK));
	}
	adreno_gmu_slumber();
	if (adreno_is.zap_loaded) {
		/* the next kernel loads its own: see step_zap_load() */
		step_say("the zap shader: %s\n", adreno_zap_unload() ? "TrustZone has given it up" :
		    "TRUSTZONE DOES NOT GIVE IT UP; the next kernel will find it there");
		adreno_is.zap_loaded = false;
	}
	if (adreno_is.rsc_awake) {
		adreno_gmu_rpmh_sleep();
	}
	adreno_is.rsc_awake = false;
	if (adreno_is.gmu_space_on) {
		adreno_space_off(&adreno_gmu_space, GMU_MATCH);
		adreno_is.gmu_space_on = false;
		power_off = true;
	}
	if (adreno_is.second_space_on) {
		adreno_space_off(&second_space, SECOND_MATCH);
		adreno_is.second_space_on = false;
	}
	if (adreno_is.second_stream_on) {
		adreno_stream_off(SECOND_MATCH);
		adreno_is.second_stream_on = false;
	}
	if (adreno_is.core_space_on) {
		adreno_space_off(&core_space, CORE_MATCH);
		adreno_is.core_space_on = adreno_is.core_running = false;
	}
	/*
	 * And the CX half off again, as it was when the phone started: the GMU with all it remembers
	 * and the SMMU lose their power, and the next time starts from nothing (vendor's
	 * a6xx_gmu_suspend). The switch takes votes; ours is all this withdraws.
	 */
	if (power_off && adreno_gpucc_answers()) {
		adreno_is.cx_off = adreno_cx_power_off();
	}
	if (adreno_is.cx_off) {
		adreno_gcc_clocks_back();
	}
}

/*
 * The same when there is no time for asking: the kernel is on its way back to the loader (the
 * end of a run, a panic). Only the two writes that keep the GMU out of memory that is no longer
 * its to use.
 */
void
darwin_adreno_quiesce(void)
{
	if (adreno_is.cx_off) {
		return;
	}
	if (adreno_is.gmu_running) {
		wr(adreno_gmu.base + GMU_CM3_SYSRESET, 1);
		adreno_is.gmu_running = false;
	}
	if (adreno_is.core_running) {
		/*
		 * (only while the 3D core has its power: a stop that a panic cut short after gx_off() leaves core_running set, and a
		 * register of a block whose power is off hangs the bus)
		 */
		if (rd(adreno_gpucc.base + GPUCC_GX_GDSCR) & GDSC_POWER_ON) {
			core_bus_halt(true);
		}
		adreno_is.core_running = false;
	}
	if (adreno_is.gmu_space_on) {
		adreno_space_cut(&adreno_gmu_space, GMU_MATCH);
		adreno_is.gmu_space_on = false;
	}
	/* (the core's second stream goes through context 0 too: sent to fault before that context stops translating) */
	if (adreno_is.second_stream_on) {
		adreno_stream_cut(SECOND_MATCH);
		adreno_is.second_stream_on = false;
	}
	if (adreno_is.core_space_on) {
		adreno_space_cut(&core_space, CORE_MATCH);
		adreno_is.core_space_on = false;
	}
	if (adreno_is.second_space_on) {
		adreno_space_cut(&second_space, SECOND_MATCH);
		adreno_is.second_space_on = false;
	}
}

/* ---- the GPU kept on, for the system to draw with --------------------------------------------------- */

/*
 * With boot-arg adreno_keep=1 the steps are not undone: the GPU block stays as step 21 leaves it,
 * the 3D core powered and taking commands, and the service DarwinGPU (drivers/iokit/BoardGPU.cpp)
 * hands it to programs through the interface of Linux's msm driver, which is what Mesa's
 * freedreno speaks. That file keeps the buffers and the clients; what is the GPU's is here:
 * addresses in the 3D core's SMMU context, the ring, and the word by which the core says how
 * far it has got (a "fence": a submission's number, written by the core when it is through
 * with it). The caller holds one lock around all of these.
 *
 * Boot-arg gpu_recover=1: a submission the core never finishes does not cost the rest of the
 * run. The core's own half is reset and started again, and what was outstanding is given up
 * (darwin_gpu_recover() below, which says what is done and which source says so). Without it
 * such a submission is only reported, and the GPU stays stopped.
 */
#define GPU_CHIP_ID             (adreno_profile ? (uint64_t)adreno_profile->chip_id : 0x06030500ull)
#define GPU_ADDRESSES_START     0x20000000ull   /* above everything the steps use; below 4 GB, as Linux keeps them */
#define GPU_ADDRESSES_SIZE      0xe0000000ull
#define GPU_FENCE_AT            0x40            /* in the scratch page */
#define GPU_TIMES_AT            0x400           /* ... and when the core began and ended each of its last submissions */
#define GPU_TIMES               64
#define CP_ALWAYS_ON_COUNTER    0x0980          /* ticks of the 19.2 MHz crystal, 64 bits: for the core to read itself */
#define CP_REG_TO_MEM           0x3e
#define CP_SCRATCH_REG2         0x0885
#define CP_IB1_BASE             GPU_WORD(0x0928)
#define CP_IB1_REM_SIZE         GPU_WORD(0x092a)
#define CP_IB2_BASE             GPU_WORD(0x092b)
#define CP_IB2_REM_SIZE         GPU_WORD(0x092d)
#define CP_INDIRECT_BUFFER      0x3f
#define EVENT_INVALIDATE_DEPTH  0x18
#define EVENT_INVALIDATE_COLOR  0x19
/* and, for a core that has stopped answering (gpu_recover=1: darwin_gpu_recover() below) */

static bool gpu_kept;
static uint32_t gpu_fence;              /* the number of the last submission */
static uint32_t gpu_timed;              /* ... of the last whose times have been added up */
static uint64_t gpu_ticks;              /* how long the core has worked on the submissions added up */
static uint32_t gpu_timed_count;
static uint32_t gpu_timed_by[7];        /* ... how many of them under 0.1, 0.25, 0.5, 1, 2, 4 ms, and longer */
static uint32_t gpu_exact = 1;          /* boot-arg gpu_exact=0: the core does not wait to be idle before it notes the time */
static uint32_t gpu_recover;            /* boot-arg gpu_recover=1: a core that has stopped answering is reset and given work again */
static uint32_t gpu_recoveries;         /* ... and how many times that has been done in this run */
uint32_t gpu_log;                       /* boot-arg gpu_log=1: a line for every submission and the time the core spent on it */
static struct {
	uint64_t start, size;
} gpu_free[1024];                       /* the addresses not in use, in order */
static unsigned gpu_free_count;

/*
 * ---- the 3D core's addresses, and who owns them -------------------------------------------
 *
 * There is one address space for everything the 3D core reads and writes: context 0 of the
 * GPU's SMMU, 39 bits of it, three levels of 4K pages, made by step 18 (core_space above).
 * Below GPU_ADDRESSES_START the steps put their own blocks at constants of their own -- the
 * ring at 0x01000000, the microcode at 0x01100000, the scratch page at 0x01200000, the test's
 * target at 0x10000000 -- and those are constants and not allocations: there is one of each
 * for the whole run. From GPU_ADDRESSES_START up the addresses are handed out a buffer at a
 * time by darwin_gpu_address() out of gpu_free, which is this driver's whole allocator: a
 * list of what is not in use, lowest first, first fit, coalesced when given back.
 *
 * That division of labour is Linux's msm, not an invention here. There the kernel picks an
 * address out of a drm_mm when a buffer is first asked about and keeps it in the object until
 * the object goes (msm_gem_get_iova -> get_vma_locked), and userspace only asks:
 * MSM_INFO_GET_IOVA. Mesa's freedreno does exactly that and nothing else -- fd_bo_init_common
 * sets bo->iova from msm_bo_iova(), one GEM_INFO call per buffer -- so the kernel is the
 * allocator for both of this port's consumers and neither of them fights it.
 *
 * One thing to know before anything is built on these addresses: there is one space, so an
 * address is the same memory in every program. That is what makes an argument buffer possible
 * at all -- a buffer of addresses means something wherever it is read -- and it is also why
 * one program's shader can reach another's buffers by naming an address it was never given.
 * Nothing here can check an address a shader computes; only page tables of the client's own
 * could, and there is one context for everybody (space_on() above, context 0).
 *
 * boot-arg gpu_va:
 *   0 (the default)  as it has always been. Addresses packed one allocation after another,
 *                    and VA_START/VA_SIZE not answered.
 *   1                VA_START and VA_SIZE answered, and the space's state printed with the
 *                    other GPU numbers. Not one address changes.
 *   2               ... and a granule of addresses left unmapped after every buffer, so that a
 *                    read or a write that runs off the end of one buffer falls into nothing and
 *                    the SMMU says so with the address (space_faulted()) instead of landing
 *                    silently in whatever buffer was made next. This is for argument buffers
 *                    above all: there the GPU dereferences an address that a program wrote into
 *                    memory, and a wrong address is otherwise indistinguishable from wrong data.
 *                    Every address moves, so it is not the default.
 *
 * Why VA_START and VA_SIZE are behind the arg rather than always answered: in msm they mean
 * "this space is yours to place buffers in", and msm refuses them outright to a client that
 * does not have page tables of its own (adreno_gpu.c, adreno_get_param: -EINVAL when
 * ctx->aspace == gpu->aspace). Here every client is in the one context 0, so the honest
 * default is msm's refusal; with the arg they are answered as what they are here, which is
 * the range the kernel allocates out of -- a number to size a heap or maxBufferLength against,
 * not a licence to place anything. Nothing in Mesa is affected either way: freedreno asks
 * VA_SIZE only at drm version 9 and up (FD_VERSION_VA_SIZE), and graphics/arcturus/tools/mesa/darwin-drm says 1.7.
 */
uint32_t gpu_va;                        /* boot-arg gpu_va: 0 as before, 1 describe, 2 also guard */
#define GPU_ADDRESS_GRANULE     0x10000ull      /* what one allocation is rounded up to */
static uint64_t gpu_va_used;            /* addresses handed out and not given back */
static uint32_t gpu_va_live;            /* ... to how many buffers */
static unsigned gpu_va_holes;           /* the most entries of gpu_free ever in use at once */
static uint64_t gpu_va_lost;            /* given back, and gpu_free had no room to remember it */
static uint32_t gpu_va_refused;         /* allocations that found no run long enough */

/*
 * How many addresses a buffer of so many bytes takes. Both ends of the allocator use this, so
 * the guard is part of the allocation and not a hole left between two: a buffer given back
 * returns its guard with it and the free list coalesces exactly as it did without the arg.
 * A hole per live buffer would instead fill the 1024 entries and start losing addresses.
 */
static uint64_t
gpu_address_span(uint64_t size)
{
	uint64_t span = (size + (GPU_ADDRESS_GRANULE - 1)) & ~(GPU_ADDRESS_GRANULE - 1);

	return gpu_va >= 2 ? span + GPU_ADDRESS_GRANULE : span;
}

static void gpu_block_stop(void);

/*
 * A run that ends in order -- its time is up, the host asks for the end, five fingers on the
 * screen, a halt: whoever is about to call loader_return() for one of these calls
 * darwin_adreno_stop() first, from a thread that may wait -- gives the GPU back as the steps'
 * own ending does, and the next kernel finds the GPU block as the phone's start leaves it. A
 * panic cannot: it leaves the GPU block running but quiet (darwin_adreno_quiesce()), and the
 * next kernel's step 4 takes it down (stale_stop()). Boot-arg adreno_dirty=1 makes every ending
 * a panic's in this respect, to see that work.
 */
void
darwin_gpu_stop(void)
{
	if (gpu_kept) {
		uint32_t waited = 0;

		gpu_kept = false;                       /* (nothing more is taken) */
		adreno_quiet = false;
		/*
		 * What the core has been given, it finishes first: told to slumber in the middle of a
		 * frame, the GMU may not answer. Half a second at the most; then its bus is halted
		 * for good, and its power switched off from here.
		 */
		while (!darwin_gpu_done(gpu_fence) && waited < 5000) {
			sleep_us(100);
			waited++;
		}
		adreno_is.core_stuck = !darwin_gpu_done(gpu_fence);
		printf("adreno: the run is about to end: the GPU is given back (%s after %u us)\n",
		    adreno_is.core_stuck ? "STILL AT WORK" : "it had finished what it was given", 100 * waited);
		gpu_block_stop();
	}
}

void
darwin_adreno_stop(void)
{
	uint32_t dirty = 0;

	if (gpu_kept && !(PE_parse_boot_argn("adreno_dirty", &dirty, sizeof(dirty)) && dirty)) {
		DarwinGPUStop();
	}
}

bool
darwin_gpu_ready(void)
{
	return gpu_kept;
}

/*
 * The 3D core's clock now, as the SoC's frequency counter measures it, in MHz (28 ms, asleep); 0 when the GPU is
 * not up or its core has no power. For board/thermal.c's lines: the core's speed is the GMU's to set, and a GPU
 * slowed by heat is told apart from a slow frame only so.
 */
uint32_t
darwin_adreno_core_mhz(void)
{
	uint32_t hz;

	if (!gpu_kept || !adreno_is.core_on) {
		return 0;
	}
	hz = adreno_measure(GPUCC_DEBUG_GX_GFX3D);
	return hz == MEASURE_FAILED ? 0 : (hz + 500000) / 1000000;
}

/* The answers to msm's GET_PARAM (Linux's adreno_get_param for this GPU; the numbers are msm_drm.h's). */
bool
darwin_gpu_parameter(uint32_t which, uint64_t *value)
{
	if (adreno_profile == NULL) { return false; }
	switch (which) {
	case 0x01:                              /* GPU_ID: none, the chip ID says it */
	case 0x06:                              /* GMEM_BASE */
	case 0x08:                              /* PP_PGTABLE */
	case 0x09:                              /* FAULTS */
	case 0x0a:                              /* SUSPENDS */
	case 0x11:                              /* RAYTRACING */
		*value = 0;
		return true;
	case 0x02:                              /* GMEM_SIZE */
		*value = adreno_profile->gmem_bytes;
		return true;
	case 0x03:                              /* CHIP_ID, with the speed bin above it */
		*value = GPU_CHIP_ID | (uint64_t)adreno_speed_bin << 32;
		return true;
	case 0x04:                              /* MAX_FREQ */
		*value = adreno_core_khz * 1000ull;
		return true;
	case 0x05:                              /* TIMESTAMP */
		*value = mach_absolute_time();
		return true;
	case 0x07:                              /* PRIORITIES */
		*value = 1;
		return true;
	case 0x10:                              /* HIGHEST_BANK_BIT */
		*value = adreno_profile->highest_bank_bit;
		return true;
	case 0x12:                              /* UBWC_SWIZZLE */
		*value = 6;
		return true;
	case 0x13:                              /* MACROTILE_MODE */
		*value = 1;
		return true;
	case 0x0e:                              /* VA_START */
	case 0x0f:                              /* VA_SIZE */
		/*
		 * Addresses are ours to give, so without gpu_va these are refused, which is what
		 * Linux's msm does for a client that shares the GPU's own page tables. With the
		 * arg they say what the range the kernel allocates out of is -- see gpu_va above.
		 */
		if (gpu_va == 0) {
			return false;
		}
		*value = which == 0x0e ? GPU_ADDRESSES_START : GPU_ADDRESSES_SIZE;
		return true;
	default:
		return false;
	}
}

/*
 * Addresses for a buffer of so many bytes; 0: none left. The address is the buffer's from here
 * until darwin_gpu_address_free(): nothing moves a live buffer, which is what userspace is
 * promised when it asks MSM_INFO_GET_IOVA once and keeps the answer (as freedreno does).
 */
uint64_t
darwin_gpu_address(uint64_t size)
{
	/*
	 * (a size of 0, or one within a granule of 2^64, made a span of 0: an address given and not taken from the free
	 * list, given again to the next buffer, and its free later a hole of nothing that made the real one's look freed twice)
	 */
	if (size == 0 || size > UINT64_MAX - 2 * GPU_ADDRESS_GRANULE) {
		gpu_va_refused++;
		return 0;
	}
	size = gpu_address_span(size);
	for (unsigned i = 0; i < gpu_free_count; i++) {
		if (gpu_free[i].size >= size) {
			uint64_t address = gpu_free[i].start;

			gpu_free[i].start += size;
			gpu_free[i].size -= size;
			if (gpu_free[i].size == 0) {
				memmove(&gpu_free[i], &gpu_free[i + 1], (--gpu_free_count - i) * sizeof(gpu_free[0]));
			}
			gpu_va_used += size;
			gpu_va_live++;
			return address;
		}
	}
	gpu_va_refused++;
	return 0;
}

void
darwin_gpu_address_free(uint64_t address, uint64_t size)
{
	unsigned at;

	size = gpu_address_span(size);
	for (at = 0; at < gpu_free_count && gpu_free[at].start < address; at++) {
	}
	/* a range that overlaps one that is free already was given back twice: leave the list as it is, instead of merging it into nonsense */
	if ((at > 0 && gpu_free[at - 1].start + gpu_free[at - 1].size > address) ||
	    (at < gpu_free_count && address + size > gpu_free[at].start)) {
		printf("adreno: the addresses %#llx (%#llx bytes) are free already: not given back again\n", address, size);
		return;
	}
	gpu_va_used -= size;
	gpu_va_live--;
	if (at > 0 && gpu_free[at - 1].start + gpu_free[at - 1].size == address) {
		gpu_free[at - 1].size += size;
		if (at < gpu_free_count && address + size == gpu_free[at].start) {
			gpu_free[at - 1].size += gpu_free[at].size;
			memmove(&gpu_free[at], &gpu_free[at + 1], (--gpu_free_count - at) * sizeof(gpu_free[0]));
		}
	} else if (at < gpu_free_count && address + size == gpu_free[at].start) {
		gpu_free[at].start = address;
		gpu_free[at].size += size;
	} else if (gpu_free_count < sizeof(gpu_free) / sizeof(gpu_free[0])) {
		memmove(&gpu_free[at + 1], &gpu_free[at], (gpu_free_count++ - at) * sizeof(gpu_free[0]));
		gpu_free[at].start = address;
		gpu_free[at].size = size;
	} else {
		/*
		 * These addresses are lost: there is no room to remember the hole, and handing
		 * them out again without remembering would hand out somebody's live buffer. It
		 * is counted rather than passed over in silence, because a program that makes
		 * and frees buffers in an order that leaves 1024 holes loses address space
		 * steadily and nothing else would say so.
		 */
		gpu_va_lost += size;
	}
	if (gpu_free_count > gpu_va_holes) {
		gpu_va_holes = gpu_free_count;
	}
}

/*
 * What the 3D core's address space holds, for whoever prints the GPU's numbers (gpu_va=1).
 * `largest` is the longest run of addresses still free -- what the biggest buffer that can
 * still be made is bounded by -- and `most` is the most holes there have ever been at once,
 * which is the distance to the one way this allocator fails: at 1024 it starts losing them.
 */
void
darwin_gpu_space(uint64_t *used, uint32_t *live, uint64_t *largest, unsigned *holes, unsigned *most, uint64_t *lost,
    uint32_t *refused)
{
	*largest = 0;
	for (unsigned i = 0; i < gpu_free_count; i++) {
		if (gpu_free[i].size > *largest) {
			*largest = gpu_free[i].size;
		}
	}
	*used = gpu_va_used;
	*live = gpu_va_live;
	*holes = gpu_free_count;
	*most = gpu_va_holes;
	*lost = gpu_va_lost;
	*refused = gpu_va_refused;
}

/*
 * One 4K page of ours at an address of the 3D core's; after the last of a buffer's, darwin_gpu_mapped(). A page the
 * kernel does not manage (not memory it hands out: a carve-out, or a device's registers) is said, the first few of a
 * run: a 3D core writing where no memory answers would stop the bus behind it, every core of the SoC with it.
 */
static unsigned gpu_unmanaged_said;

bool
darwin_gpu_map(uint64_t address, uint64_t phys, bool read_only)
{
	if (gpu_unmanaged_said < 8 && !pmap_valid_page((ppnum_t)(phys >> PAGE_SHIFT))) {
		gpu_unmanaged_said++;
		printf("adreno: gpu: %#llx mapped to %#llx%s, a page the kernel does not manage\n", address, phys,
		    read_only ? " (read only)" : "");
	}
	return adreno_space_map(&core_space, address, phys, PTE_CORE | (read_only ? PTE_READ_ONLY : 0));
}

void
darwin_gpu_mapped(void)
{
	adreno_space_commit(&core_space);
}

bool
darwin_gpu_unmap(uint64_t address, uint64_t size)
{
	uint32_t context = adreno_smmu_context(&core_space);

	for (uint64_t offset = 0; offset < size; offset += 4096) {
		adreno_space_map(&core_space, address + offset, 0, 0);
	}
	adreno_space_commit(&core_space);
	if (!gpu_kept) {
		return true;            /* (the GPU given back: its SMMU context is off, and its registers not to be touched) */
	}
	wr(adreno_smmu.base + context + SMMU_CB_TLBIASID, core_space.context);
	wr(adreno_smmu.base + context + SMMU_CB_TLBSYNC, 1);
	/* (the pages go back to the system once this returns: what the TLB held of them is gone first, 10 ms at most) */
	for (int i = 0; i < 1000 && (rd(adreno_smmu.base + context + SMMU_CB_TLBSTATUS) & 1); i++) {
		spin_us(10);
	}
	if (rd(adreno_smmu.base + context + SMMU_CB_TLBSTATUS) & 1) {
		printf("adreno: gpu: the SMMU's TLB did not say it had forgotten %#llx..%#llx: the 3D core may yet reach them, and they "
		    "stay its own\n", address, address + size);
		return false;
	}
	return true;
}

/* Memory that the 3D core and a program see without this processor's cache in between: out of that cache. */
void
darwin_gpu_to_memory(void *start, uint64_t size)
{
	adreno_to_memory((vm_offset_t)start, size);
}

/*
 * gpu_fair_ms (drivers/iokit/BoardGPU.cpp): every program but the window server submits once its last submission is done
 * or that many milliseconds have gone by. 30 by default: Maps panned, A/B in one boot (26.11, fair2/fair3), 60.5 -> 65.2
 * frames a second at 2x samples and 42 -> 50.5 at 4x, the frames over 34 ms 52-61 -> 1-9 a stretch -- Maps handed the
 * GPU frame after frame, 71 a second where the window server showed 54, each of the window server's waiting ~30 ms behind
 * them. Boot-arg gpu_fair_ms=N sets it (0: off); sysctl kern.darwin.gpu_fair_ms changes it in a run.
 */
uint32_t darwin_gpu_fair_ms = 30;
SYSCTL_DECL(_kern_darwin);
SYSCTL_UINT(_kern_darwin, OID_AUTO, gpu_fair_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &darwin_gpu_fair_ms, 0,
    "every program but the window server waits for its last GPU submission, at most this many ms (0: off)");

/*
 * The GPU's programs' buffers given back and kept for the next of the same size (drivers/iokit/BoardGPU.cpp, struct
 * gpu_kept) are let go once given back longer than this many seconds ago (0: only when their program asks again, as
 * before); sysctl kern.darwin.gpu_kept_seconds. And what every program holds, a line each: sysctl kern.darwin.gpu_memory.
 */
uint32_t darwin_gpu_kept_seconds = 10;
SYSCTL_UINT(_kern_darwin, OID_AUTO, gpu_kept_seconds, CTLFLAG_RW | CTLFLAG_LOCKED, &darwin_gpu_kept_seconds, 0,
    "a GPU buffer kept for its program is let go this many seconds after it was given back (0: never so)");

static int
sysctl_gpu_memory SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const size_t room = 16384;
	char *text = kalloc_data(room, Z_WAITOK | Z_ZERO);
	int n, error;

	if (text == NULL) {
		return ENOMEM;
	}
	n = darwin_gpu_memory_report(text, room);
	error = SYSCTL_OUT(req, text, (size_t)n + 1);
	kfree_data(text, room);
	return error;
}
SYSCTL_PROC(_kern_darwin, OID_AUTO, gpu_memory, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_gpu_memory, "A",
    "what each program of the GPU holds: its own buffers, the surfaces it draws into, what it keeps; and the surfaces");

/* How far the 3D core has got. */
bool
darwin_gpu_done(uint32_t fence)
{
	volatile uint32_t *word = (volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT);

	adreno_to_memory((vm_offset_t)word, 4);
	return (int32_t)(*word - fence) >= 0;
}

uint32_t
darwin_gpu_last(void)
{
	return gpu_fence;
}

/* The core is to write down what time it is: at one end of submission `fence`. */
static void
ring_time(uint32_t fence, uint32_t end)
{
	ring_command(CP_REG_TO_MEM, 3);
	ring(CP_ALWAYS_ON_COUNTER | 2u << 18 | 1u << 30);       /* two words, a 64-bit register */
	ring(CORE_SCRATCH_ADDRESS + GPU_TIMES_AT + 16 * (fence % GPU_TIMES) + 8 * end);
	ring(0);
}

/* Add up the times of the submissions the core has finished since this was last done. */
static void
gpu_times(void)
{
	volatile uint64_t *times = (volatile uint64_t *)(core_scratch.memory + GPU_TIMES_AT);
	uint32_t done;

	adreno_to_memory(core_scratch.memory, 4096);
	done = *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT);
	if (done - gpu_timed > GPU_TIMES) {
		gpu_timed = done - GPU_TIMES;           /* (the older ones have been written over) */
	}
	while (gpu_timed != done) {
		uint32_t slot = ++gpu_timed % GPU_TIMES;

		if (gpu_timed != 0 && times[2 * slot + 1] > times[2 * slot]) {
			static const uint32_t under[6] = { 1920, 4800, 9600, 19200, 38400, 76800 };     /* (19.2 ticks a microsecond) */
			uint64_t ticks = times[2 * slot + 1] - times[2 * slot];
			unsigned by = 0;

			if (gpu_log) {
				/* "tl: q FENCE took US from US": what the core spent on that submission, and when it began by the
				 * GPU's always-on counter (19.2 MHz, as the processor's; from another origin, some 21525 s from mach
				 * time on redwood, so against drivers/iokit/BoardGPU.cpp's tl: Q, when it was given, the gaps
				 * between submissions are what compare) */
				darwin_tl("tl: q %u took %llu from %llu\n", gpu_timed, ticks * 10 / 192, times[2 * slot] * 10 / 192);
			}

			while (by < 6 && ticks >= under[by]) {
				by++;
			}
			gpu_timed_by[by]++;
			gpu_ticks += ticks;
			gpu_timed_count++;
		}
	}
}

/*
 * How long the 3D core has worked since this was last asked, on how many submissions, and how
 * many of those took it under 0.1, 0.25, 0.5, 1, 2, 4 milliseconds and longer.
 */
void
darwin_gpu_worked(uint64_t *microseconds, uint32_t *submissions, uint32_t by[7])
{
	gpu_times();
	*microseconds = gpu_ticks * 10 / 192;
	*submissions = gpu_timed_count;
	memcpy(by, gpu_timed_by, sizeof(gpu_timed_by));
	bzero(gpu_timed_by, sizeof(gpu_timed_by));
	gpu_ticks = 0;
	gpu_timed_count = 0;
}

/*
 * Whether the 3D core's half (GX) has power and its clock, by the GMU's word for it (the CX half, ours for the whole run):
 * Linux's a6xx_gmu_gx_is_on(). A register of the 3D core read or written while GX has neither is a bus access nobody
 * answers, and that does not stop at the core that made it -- the register bus behind it stops, and with it every core
 * of the SoC, the loader's too, without a word. So every register of the 3D core touched after the steps is touched
 * only once this has said yes; the first no is said, with what the GMU and the core's power switch say, and the GPU is
 * then given nothing more (gpu_gx_lost; nor is it looked at or halted when it is given back). It is a guard, not the
 * cause of the runs that stop dead on a submission never seen done (darwin/tools/gpuhang.py): one did, at 550 MHz,
 * with it in place and never having said no.
 */

static bool
gx_on(const char *when)
{
	uint32_t status;

	if (gpu_gx_lost) {
		return false;
	}
	status = rd(adreno_gmu.base + GMU_SPTPRAC_PWR_CLK_STATUS);
	if ((status & 0xc0) == 0) {
		return true;
	}
	/* (a moment's gap -- the GMU's own clock gating, if it does that -- is waited out, 50 ms at most, and said) */
	for (int i = 0; i < 5000; i++) {
		uint32_t again;

		spin_us(10);
		again = rd(adreno_gmu.base + GMU_SPTPRAC_PWR_CLK_STATUS);
		if ((again & 0xc0) == 0) {
			printf("adreno: gpu: the 3D core was without power or clock for a moment (%s, submission %u): sptprac %#x, "
			    "back after %d us\n", when, gpu_fence, status, 10 * (i + 1));
			return true;
		}
	}
	gpu_gx_lost = true;
	printf("adreno: gpu: THE 3D CORE HAS LOST ITS POWER OR CLOCK (%s, submission %u, the core has done %u): sptprac %#x "
	    "(bit 6 power, 7 clock), gx_gdscr %#x, rpmh_power_state %#x, cx_busy %#x, gmu2host %#x, fence status %#x, fw_init "
	    "%#x: nothing of it is touched again, nothing more is given it\n", when, gpu_fence,
	    *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT), status, rd(adreno_gpucc.base + GPUCC_GX_GDSCR),
	    rd(adreno_gmu.base + GMU_RPMH_POWER_STATE), rd(adreno_gmu.base + GMU_AO_GPU_CX_BUSY_STATUS), rd(adreno_gmu.base + GMU_GMU2HOST_INTR_INFO),
	    rd(adreno_gmu.base + GMU_AHB_FENCE_STATUS), rd(adreno_gmu.base + GMU_CM3_FW_INIT_RESULT));
	return false;
}

/*
 * Command buffers for the 3D core to run, in order: each an address and a count of words. As
 * Linux's a6xx_submit puts them in the ring. Returns the submission's number; 0: the ring is
 * full and the core is not reading it.
 */
uint32_t
darwin_gpu_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count)
{
	uint32_t wanted, room = 0;

	if (count > RING_WORDS / 4) {
		return 0;               /* (more than the ring holds: and 26 + 4 x count wraps from 2^30 on) */
	}
	wanted = 26 + 4 * count;

	/*
	 * (the run is ending, or has given the GPU back: its core has no power, and a register of it would hang the bus. The
	 * caller holds the lock darwin_gpu_stop() is called under, so what it sees here stays so until it lets go; a
	 * submission that looked before taking the lock -- BoardGPU.cpp's externalMethod -- is turned away here.)
	 */
	if (!gpu_kept || !gx_on("a submission")) {
		return 0;
	}

	for (int i = 0; i < 20000; i++) {
		room = (rd(adreno_core.base + CP_RB_RPTR) + RING_WORDS - ring_at - 1) % RING_WORDS;
		if (room >= wanted) {
			break;
		}
		sleep_us(100);
	}
	if (room < wanted) {
		return 0;
	}
	gpu_times();
	if (++gpu_fence == 0) {
		gpu_fence = 1;
	}
	ring_time(gpu_fence, 0);
	ring_command(CP_EVENT_WRITE, 1);
	ring(EVENT_INVALIDATE_DEPTH);
	ring_command(CP_EVENT_WRITE, 1);
	ring(EVENT_INVALIDATE_COLOR);
	for (uint32_t i = 0; i < count; i++) {
		ring_command(CP_INDIRECT_BUFFER, 3);
		ring((uint32_t)addresses[i]);
		ring((uint32_t)(addresses[i] >> 32));
		ring(words[i]);
	}
	if (gpu_exact) {
		ring_command(CP_WAIT_FOR_IDLE, 0);      /* the time is the pipeline's, not the command processor's, which is ahead of it */
	}
	ring_time(gpu_fence, 1);
	ring_register(CP_SCRATCH_REG2, gpu_fence);
	ring_command(CP_EVENT_WRITE, 4);
	ring(EVENT_CACHE_FLUSH);
	ring(CORE_SCRATCH_ADDRESS + GPU_FENCE_AT);
	ring(0);
	ring(gpu_fence);
	ring_send();
	return gpu_fence;
}

/* where the command processor is in its two levels of command buffers (the GPU's addresses; 0: in none) */
void
darwin_gpu_ib(uint64_t ib[2])
{
	if (!gpu_kept || !gx_on("where the command processor is")) {
		ib[0] = ib[1] = 0;
		return;
	}
	ib[0] = rd(adreno_core.base + CP_IB1_REM_SIZE) != 0 ? (uint64_t)rd(adreno_core.base + CP_IB1_BASE + 4) << 32 | rd(adreno_core.base + CP_IB1_BASE) : 0;
	ib[1] = rd(adreno_core.base + CP_IB2_REM_SIZE) != 0 ? (uint64_t)rd(adreno_core.base + CP_IB2_BASE + 4) << 32 | rd(adreno_core.base + CP_IB2_BASE) : 0;
}

/* A submission does not come back: what the 3D core and its SMMU context say. */
void
darwin_gpu_report(const char *why)
{
	uint32_t context = adreno_smmu_context(&core_space);

	if (!gpu_kept) {
		printf("adreno: gpu: %s: the GPU has been given back: nothing of it is read\n", why);
		return;
	}
	if (!gx_on(why)) {
		return;
	}

	printf("adreno: gpu: %s: submission %u is the last, the core has done %u; ring: read up to %u, written up to %u; status "
	    "%#x, interrupts %#x; command processor: fault %#x, interrupts %#x, protection %#x\n", why, gpu_fence,
	    *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT), rd(adreno_core.base + CP_RB_RPTR), ring_at,
	    rd(adreno_core.base + RBBM_STATUS), rd(adreno_core.base + RBBM_INT_0_STATUS), rd(adreno_core.base + CP_HW_FAULT),
	    rd(adreno_core.base + CP_INTERRUPT_STATUS), rd(adreno_core.base + CP_PROTECT_STATUS));
	printf("adreno: gpu:   in the first command buffer at %#llx, %u words to go; in the second at %#llx, %u to go\n",
	    (uint64_t)rd(adreno_core.base + CP_IB1_BASE + 4) << 32 | rd(adreno_core.base + CP_IB1_BASE), rd(adreno_core.base + CP_IB1_REM_SIZE),
	    (uint64_t)rd(adreno_core.base + CP_IB2_BASE + 4) << 32 | rd(adreno_core.base + CP_IB2_BASE), rd(adreno_core.base + CP_IB2_REM_SIZE));
	bringup.step = 0;
	if (adreno_space_faulted(&core_space)) {
		wr(adreno_smmu.base + context + SMMU_CB_FSR, SMMU_FSR_ALL);    /* so that the next one shows */
	}
}

/*
 * boot-arg gpu_recover=1: the 3D core is put back where step 20 and step 21 left it, and
 * everything it had been given is given up, so that the next submission is its own again.
 * Returns whether that worked; without the boot-arg, false at once and nothing is touched.
 *
 * Why it is worth doing: one submission the core never finishes otherwise costs the rest of the
 * run. gpuWait() (drivers/iokit/BoardGPU.cpp) stops waiting for good after the first such
 * submission, and from then on every wait says at once that the GPU is not done -- so every
 * later submission "succeeds" and writes nothing, which reads like a measurement and is not
 * one. With this, a core that hangs costs one submission.
 *
 * What is done, and who says so (Linux, drivers/gpu/drm/msm/adreno/a6xx_gpu.c unless said
 * otherwise):
 *
 *   - the command processor is halted first, so that nothing more of the ring is fetched while
 *     the rest of this happens (a6xx_recover: "Halt SQE first", cp_sqe_cntl = 3; step 20 starts
 *     it with 1, and bit 0 is what runs it);
 *   - the GMU is told to keep the core powered whatever it makes of what follows (Linux sets
 *     the same word when its hang interrupt is about to look at a core that has stopped:
 *     a6xx_fault_detect_irq. Nothing has set it here, there being no interrupt of ours);
 *   - what the core has under way on the bus is let finish and nothing new is taken
 *     (a6xx_bus_clear_pending_transactions with gx_off, which a6xx_recover calls before it
 *     pulls the reset line: core_bus_halt(true) here, which also halts the core's own side);
 *   - the reset line of the core's own half (GX) is pulled and let go (a6xx_gpu_sw_reset, whose
 *     timings and read in between these are: the line is held for 100 us). Everything that was
 *     wedged is in that half -- the shader cores, the depth and colour pipeline, the caches,
 *     the command processor. The CX half is not reset, so the SMMU keeps its tables and the
 *     core's memory stays where it was mapped; nothing of ours has to be made again;
 *   - the ring is put back to where the core says it reads from, with nothing to read;
 *   - and the core is started again exactly as the steps start it: step 20's registers, its
 *     command processor, "initialize"; then step 21, out of secure mode and a word written to
 *     memory on command, which is that step's own proof that the core does as it is told. The
 *     zap shader stays where TrustZone put it -- Linux does not load it again either
 *     (a6xx_zap_shader_init keeps a flag) and asks the core to leave secure mode after every
 *     reset just the same.
 *
 * Not Linux's, and the reason this is behind a boot-arg: Linux never lets go of that reset line
 * on a part whose GMU runs firmware of its own. a6xx_recover() does the reset only for the a6xx
 * parts whose "GMU" is a wrapper with no firmware; on a part like this one it takes the whole
 * CX half's power away instead and starts from nothing, because its GMU is set up afresh every
 * time the GPU is woken. The one place Linux resets GX on a part with a real GMU is
 * a6xx_gmu_force_off() (a6xx_gmu.c), and there it pulls the line and leaves it pulled -- the CX
 * half is about to lose power anyway. Here the GMU is set up once, by steps 15 to 17, and never
 * spoken to again, so there is nothing of its state that a submission depends on; but whether a
 * GMU that was told none of this goes on believing it owns a core that has just been reset is a
 * question the phone answers, not the sources. So: with the boot-arg left out, none of this
 * runs and a wedge costs the run, exactly as before.
 *
 * Steps 20 and 21 are called as they are rather than copied, so that there is one list of the
 * core's registers and not two. That costs their two cx_ready() calls, which measure the
 * register bus's clock (some 28 ms each) and leave `quiet` false, so the recovery says every
 * register it writes. Once per hang, that is evidence rather than noise.
 */
bool
darwin_gpu_recover(void)
{
	uint32_t fence_status;

	if (!gpu_kept || !gpu_recover || gpu_gx_lost) {
		return false;
	}
	if (gpu_recoveries >= GPU_RECOVERIES) {
		printf("adreno: gpu: the 3D core has been recovered %u times in this run already: no more\n", gpu_recoveries);
		return false;
	}
	gpu_recoveries++;
	bringup.step = 0;                               /* (the steps are over: no line of theirs waits for the loader any more) */
	bringup.new_from = ~0u;

	wr(adreno_core.base + CP_SQE_CNTL, 3);
	wr(adreno_gmu.base + GMU_PWR_COL_KEEPALIVE, 1);
	if (!core_bus_halt(true)) {
		/* (a reset pulled while the bus still has the core's transactions under way leaves the SMMU waiting for good) */
		printf("adreno: gpu: the core's bus did not say it had halted: not reset, the GPU is not waited for again\n");
		wr(adreno_gmu.base + GMU_PWR_COL_KEEPALIVE, 0);        /* (so that the slumber at the end is not refused for it) */
		return false;
	}
	wr(adreno_core.base + RBBM_SW_RESET_CMD, 1);
	rd(adreno_core.base + RBBM_SW_RESET_CMD);       /* (Linux reads it back and waits, to be sure of the order) */
	sleep_us(101);
	wr(adreno_core.base + RBBM_SW_RESET_CMD, 0);
	rd(adreno_core.base + RBBM_SW_RESET_CMD);
	sleep_us(1);
	/*
	 * Whatever the GMU dropped of writes of ours while the core was wedged is forgotten, and its
	 * fence is put back where it lets them through -- Linux does both before it resets a core
	 * (a6xx_gmu_force_off, a6xx_gmu.c; nothing here has ever written the fence's control word, so
	 * zero is what it already holds). A fence gone to dropping writes would swallow every
	 * register step 20 writes below, silently, and the failure would then read as a core that
	 * does not start rather than as writes that never arrived. Hence also the status word in the
	 * line below: its bits are exactly those writes.
	 */
	fence_status = rd(adreno_gmu.base + GMU_AHB_FENCE_STATUS);
	wr(adreno_gmu.base + GMU_AHB_FENCE_STATUS_CLR, 7);
	wr(adreno_gmu.base + GMU_AO_AHB_FENCE_CTRL, 0);
	/*
	 * Where the ring stands is the core's word for it: a position left over from before would
	 * have it fetch words it has run already, or words of a submission that is being given up.
	 * The two positions are made equal, whatever it says, so there is nothing to fetch until
	 * something is submitted; step 20 then writes the ring's address and size again itself.
	 */
	ring_at = ring_sent = rd(adreno_core.base + CP_RB_RPTR) % RING_WORDS;
	wr(adreno_core.base + CP_RB_WPTR, ring_at);
	wr(adreno_core.base + RBBM_INT_CLEAR_CMD, rd(adreno_core.base + RBBM_INT_0_STATUS));    /* so that what is reported next is this core's */
	printf("adreno: gpu: the 3D core's half has been reset: status %#x, interrupts %#x, ring at %u; the GMU sees it busy: "
	    "%#x, and powered: %#x (bits 6 and 7 clear); it had dropped writes of ours: %#x\n", rd(adreno_core.base + RBBM_STATUS),
	    rd(adreno_core.base + RBBM_INT_0_STATUS), ring_at, rd(adreno_gmu.base + GMU_AO_GPU_CX_BUSY_STATUS),
	    rd(adreno_gmu.base + GMU_SPTPRAC_PWR_CLK_STATUS), fence_status);

	if (!step_core_start() || !step_core_commands()) {
		printf("adreno: gpu: THE 3D CORE DOES NOT TAKE COMMANDS AGAIN after the reset: it is given up for this run, as it "
		    "would have been without gpu_recover=1\n");
		wr(adreno_gmu.base + GMU_PWR_COL_KEEPALIVE, 0);
		adreno_quiet = true;
		return false;
	}
	wr(adreno_gmu.base + GMU_PWR_COL_KEEPALIVE, 0);
	adreno_quiet = true;                           /* (cx_ready() measures a clock, and measure_quietly() ends by clearing this) */

	/*
	 * And everything the core had been given is given up: the word by which it says how far it
	 * has got is set to the last submission's number, so that every wait outstanding ends. The
	 * submission that hung, and whatever was behind it in the ring, did not run and now never
	 * will; calling them done is what Linux does with the ring's fence when it recovers
	 * (msm_gpu.c, recover_worker: "advance the fence by one more to clear the faulting
	 * submit"), and it is the only answer that lets the waiters go. Their times go with them:
	 * a submission that did not run is not counted among those the core worked on.
	 */
	bzero((void *)core_scratch.memory, 4096);
	*(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT) = gpu_fence;
	adreno_to_memory(core_scratch.memory, 4096);
	gpu_timed = gpu_fence;
	printf("adreno: gpu: THE 3D CORE IS RECOVERED (%u time%s in this run); submissions up to %u are given up as done\n",
	    gpu_recoveries, gpu_recoveries == 1 ? "" : "s", gpu_fence);
	return true;
}

/* ---- all of it together ---------------------------------------------------------------------------- */

static bool(*const steps[])(void) = {
	adreno_step_outside, adreno_step_fuses, adreno_step_gpucc, adreno_step_cx_power, adreno_step_clocks, adreno_step_first_words, adreno_step_rscc, adreno_step_smmu,
	adreno_step_smmu_context, adreno_step_gmu_memory, adreno_step_trustzone, adreno_step_zap_signature, adreno_step_gmu_space, adreno_step_gmu_firmware,
	adreno_step_gmu_start, adreno_step_gmu_queues, adreno_step_core_power, step_core_space, adreno_step_zap_load, step_core_start, step_core_commands,
	step_frame,
};
#define STEPS                   ((uint32_t)(sizeof(steps) / sizeof(steps[0])))

/* ---- beside the steps: how warm the GPU is ------------------------------------------------------------------ */

/*
 * The SoC's temperature sensors report by themselves, in a block that is always on (dt: tsens1,
 * whose readings are at 0xc265000; Linux's tsens-v2.c): a status word a sensor, the last reading
 * in its low 12 bits, signed, in tenths of a degree, and bit 21 when there is one. Sensors 1 and
 * 2 sit at the GPU (dt: gpuss-0, gpuss-1). Read, never written: once a minute while the GPU is
 * kept, for the line beside the kernel's line about memory (osfmk/arm64/loader_return.c). A
 * sensor caught between two readings has none for a moment and is asked again; one that still
 * has none is put down as -273.0.
 */
static struct block tsens = { "tsens1", 0, 0x200 };                     /* soc: adreno { } tsens; 0: none to read */
#define TSENS_STATUS(sensor)    (0xa0 + 4 * (sensor))
#define TSENS_VALID             (1u << 21)

void
darwin_adreno_minute(void)
{
	int32_t tenths[2];

	if (!gpu_kept || tsens.phys == 0) {
		return;
	}
	need(&tsens);
	for (unsigned i = 0; i < 2; i++) {
		tenths[i] = -2730;
		for (unsigned again = 0; again < 16 && tenths[i] == -2730; again++) {
			uint32_t status = rd(tsens.base + TSENS_STATUS(1 + i));

			if (status & TSENS_VALID) {
				tenths[i] = (int32_t)(status << 20) >> 20;
			}
		}
	}
	printf("adreno: the GPU's sensors read %d.%d and %d.%d degrees; its clock is set to %u MHz\n", tenths[0] / 10,
	    tenths[0] % 10 < 0 ? -(tenths[0] % 10) : tenths[0] % 10, tenths[1] / 10,
	    tenths[1] % 10 < 0 ? -(tenths[1] % 10) : tenths[1] % 10, adreno_core_khz / 1000);
}

/*
 * Boot-arg gpu=1: is this the phone, and is its GPU's firmware in the small image? Then the
 * GPU is started and kept for the system to draw with, which is what
 * "adreno=21 adreno_skip=0x1c00 adreno_pause=0 adreno_keep=1" asks for at length: the steps
 * that only look (10 to 12) left out, no pauses, no watch. On a board without a GPU profile -- QEMU,
 * a phone whose board file lists no "gpu-a660" -- this is not reached, and not one register of the
 * above is touched.
 */
static bool
start_by_itself(void)
{
	static const char *const files[] = { "a660_gmu.bin", "a660_sqe.fw", "a660_zap.mdt", "a660_zap.b02" };
	/* where the steps read it from: the profile's firmware directory (gpu { } firmware) */
	const char *directory = adreno_profile ? adreno_profile->firmware_directory : "fw";
	const char *missing = NULL;

	if (adreno_profile == NULL) {
		printf("adreno: THE GPU IS NOT STARTED: this board has no GPU profile\n");
		return false;
	}
	for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]) && missing == NULL; i++) {
		if (!adreno_image_is_there(directory, files[i])) {
			missing = files[i];
		}
	}
	if (missing != NULL) {
		printf("adreno: THE GPU IS NOT STARTED: the small image has no %s/%s (the phone's /vendor/firmware/%s goes into "
		    "fw-gpu/); the system draws with its software renderer\n", directory, missing, missing);
		return false;
	}
	return true;
}

/*
 * Called while the system starts, before there is a root file system, and the start waits: for
 * as long as the steps and the watch after them last, nothing else writes to the log, so that
 * its end -- all that the loader's notes keep -- is about what is being done here.
 */
/*
 * Where the blocks are: the SoC file's adreno { } (and clocks { } for the global clock controller, rpmh { }
 * for the command database), of the board this kernel runs on. False when one is not given: nothing of
 * the GPU is touched at an address somebody guessed.
 */
static bool
blocks_of_board(void)
{
	const struct darwin_board *board = darwin_board();

	if (board == NULL || board->adreno.gpu == 0 || board->adreno.gmu == 0 || board->adreno.gpucc == 0 ||
	    board->adreno.cx_misc == 0 || board->adreno.rscc == 0 || board->adreno.smmu == 0 || board->adreno.pdc == 0 ||
	    board->adreno.qfprom == 0 || board->clocks.gcc == 0 || board->rpmh.cmd_db == 0 || board->rpmh.cmd_db_size == 0) {
		return false;
	}
	adreno_gcc.phys = board->clocks.gcc;
	adreno_qfprom.phys = board->adreno.qfprom;
	adreno_gpucc.phys = board->adreno.gpucc;
	adreno_gmu.phys = board->adreno.gmu;
	adreno_core.phys = board->adreno.gpu;
	adreno_gbif.phys = board->adreno.gpu + 4 * 0x3c00;
	adreno_cx_misc.phys = board->adreno.cx_misc;
	adreno_rscc.phys = board->adreno.rscc;
	adreno_smmu.phys = board->adreno.smmu;
	adreno_pdc.phys = board->adreno.pdc;
	tsens.phys = board->adreno.tsens;
	return true;
}

void
darwin_adreno_init(void)
{
	static const char *const what[] = {
		"", "the clocks outside", "the fuses", "the clock controller", "the CX half's power", "the clocks", "the first words",
		"the GMU's RPMh sequencer", "the SMMU", "an SMMU context", "the GMU's memory", "TrustZone", "the zap shader's header",
		"the GMU's address space", "the GMU's firmware", "the GMU's start", "the GMU's message queues", "the 3D core's power",
		"the 3D core's address space", "the zap shader", "the 3D core's start", "the 3D core's first commands", "a frame"
	};
	uint32_t only = 0, done = 0, failed = 0, keep = 0;
	bool by_itself = false;

	if (!darwin_board_has(DARWIN_HAS_GPU_A660)) {
		return;                 /* no Adreno on this board: nothing to say */
	}
	adreno_profile = adreno_profile_for_board();
	if (adreno_profile == NULL) {
		printf("adreno: disabled: the board lists \"gpu-a660\" but its board.dts has no usable gpu { } section\n");
		return;
	}
	if (!blocks_of_board()) {
		printf("adreno: disabled: the SoC file does not say where the GPU's blocks are (adreno { }, clocks { }, rpmh { })\n");
		adreno_profile = NULL;
		return;
	}
	printf("adreno: %s: %s (chip %#x), %u speeds up to %u MHz, default %u MHz\n", adreno_profile->board, adreno_profile->model,
	    adreno_profile->chip_id, adreno_profile->speed_count - 1, adreno_profile->speeds[adreno_profile->speed_count - 1].khz / 1000,
	    adreno_profile->speeds[adreno_profile->default_speed].khz / 1000);

	if (!PE_parse_boot_argn("adreno", &last_step, sizeof(last_step))) {
		if (!(PE_parse_boot_argn("gpu", &only, sizeof(only)) && only) || !start_by_itself()) {
			return;
		}
		by_itself = true;
		last_step = 21;
		skip_steps = 1u << 10 | 1u << 11 | 1u << 12;
		bringup.pause_ms = 0;
		watch_seconds = 0;
		keep = 1;
	}
	PE_parse_boot_argn("adreno_skip", &skip_steps, sizeof(skip_steps));
	if (PE_parse_boot_argn("adreno_only", &only, sizeof(only)) && only > 0 && only <= STEPS) {
		last_step = only;
		skip_steps = ~(1u << only);
	}
	PE_parse_boot_argn("adreno_pause", &bringup.pause_ms, sizeof(bringup.pause_ms));
	PE_parse_boot_argn("adreno_fine", &bringup.fine, sizeof(bringup.fine));
	if (last_step == 0) {
		return;                                 /* (adreno=0: the GPU is left alone) */
	}
	if (last_step > STEPS) {
		last_step = STEPS;
	}
	PE_parse_boot_argn("adreno_watch", &watch_seconds, sizeof(watch_seconds));
	for (bringup.new_from = last_step; bringup.new_from > 0 && (skip_steps & 1u << bringup.new_from); bringup.new_from--) {
	}

	printf("adreno: steps up to %u, without those in mask %#x; step %u is the new one and waits %u ms %s\n", last_step,
	    skip_steps, bringup.new_from, bringup.pause_ms, bringup.fine ? "before every access" : "after each announcement");
	done = bringup_run(steps, last_step, skip_steps, &failed);
	PE_parse_boot_argn("adreno_keep", &keep, sizeof(keep));
	if (keep) {
		if (done >= 21 && failed == 0 && adreno_is.core_running) {        /* (step 22 asked for and failed: a core not to be kept) */
			gpu_free[0].start = GPU_ADDRESSES_START;
			gpu_free[0].size = GPU_ADDRESSES_SIZE;
			gpu_free_count = 1;
			bzero((void *)core_scratch.memory, 4096);
			adreno_to_memory(core_scratch.memory, 4096);
			PE_parse_boot_argn("gpu_exact", &gpu_exact, sizeof(gpu_exact));
			PE_parse_boot_argn("gpu_log", &gpu_log, sizeof(gpu_log));
			PE_parse_boot_argn("gpu_recover", &gpu_recover, sizeof(gpu_recover));
			/* before any client exists: gpu_address_span() must not change under a live buffer */
			PE_parse_boot_argn("gpu_va", &gpu_va, sizeof(gpu_va));
			gpu_kept = true;
			adreno_quiet = true;
			printf("adreno: THE GPU STAYS ON for the system to draw with: the service DarwinGPU\n");
			if (gpu_va != 0) {
				printf("adreno: the 3D core's addresses: %#llx..%#llx are the kernel's to give, "
				    "%llu KB a time%s (gpu_va=%u)\n", GPU_ADDRESSES_START,
				    GPU_ADDRESSES_START + GPU_ADDRESSES_SIZE - 1, GPU_ADDRESS_GRANULE >> 10,
				    gpu_va >= 2 ? ", with that much again left unmapped after every buffer" : "",
				    gpu_va);
			}
			DarwinGPUStart();
			return;
		}
		if (!by_itself) {
			printf("adreno: not kept: the steps did not get as far as a 3D core that takes commands\n");
		}
	}
	if (by_itself) {
		/* (one line for whoever wonders why the picture is drawn slowly; the steps' own lines are above it) */
		printf("adreno: THE GPU IS NOT STARTED: step %u (%s) failed; the system draws with its software renderer\n",
		    failed != 0 ? failed : 21, what[failed != 0 && failed <= STEPS ? failed : 21]);
	}
	/*
	 * Punishment for a write may come late (a reset some 17 seconds after it has been seen):
	 * keep the end of the log saying where things stand.
	 */
	for (uint32_t second = 1; second <= watch_seconds; second++) {
		sleep_ms(1000);
		printf("adreno: alive %u s after step %u; %s\n", second, done, bringup.last_write);
	}
	/*
	 * (a run that stopped where adreno=N asked, no step failed, leaves CX and its clocks as they are for the next kernel's
	 * adreno_only=N+1; the CX of one whose step failed is switched off again, as is everything after step 13's)
	 */
	if (failed == 0) {
		adreno_cx_ours = false;
	}
	gpu_block_stop();
	if (PE_parse_boot_argn("adreno_return", &only, sizeof(only)) && only) {
		printf("adreno: over; back to the loader (adreno_return)\n");
		loader_return();
	}
	printf("adreno: over; the system goes on starting\n");
}
