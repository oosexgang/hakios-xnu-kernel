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

void
adreno_block_stop(void)
{
	bool power_off = adreno_cx_ours;               /* (also where a step failed before the GMU had its memory: steps 5 to 12) */

	bringup.step = 0;
	bringup.new_from = ~0u;
	if (adreno_is.core_running && adreno_is.core_on && !adreno_is.core_lost) {
		/* (what the core looks like when it is given back: a GMU that then does not answer may have its reasons here) */
		step_say("the 3D core before it is stopped: status %#x, interrupts %#x, ring read up to %u of %u; the GMU "
		    "sees it busy: %#x\n", rd(adreno_core.base + RBBM_STATUS), rd(adreno_core.base + RBBM_INT_0_STATUS),
		    rd(adreno_core.base + CP_RB_RPTR), adreno_ring_at, rd(adreno_gmu.base + GMU_AO_GPU_CX_BUSY_STATUS));
		adreno_core_bus_halt(adreno_is.core_stuck);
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
	adreno_core_space_off();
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
			adreno_core_bus_halt(true);
		}
		adreno_is.core_running = false;
	}
	if (adreno_is.gmu_space_on) {
		adreno_space_cut(&adreno_gmu_space, GMU_MATCH);
		adreno_is.gmu_space_on = false;
	}
	adreno_core_space_cut();
}

/* ---- all of it together ---------------------------------------------------------------------------- */

static bool(*const steps[])(void) = {
	adreno_step_outside, adreno_step_fuses, adreno_step_gpucc, adreno_step_cx_power, adreno_step_clocks, adreno_step_first_words, adreno_step_rscc, adreno_step_smmu,
	adreno_step_smmu_context, adreno_step_gmu_memory, adreno_step_trustzone, adreno_step_zap_signature, adreno_step_gmu_space, adreno_step_gmu_firmware,
	adreno_step_gmu_start, adreno_step_gmu_queues, adreno_step_core_power, adreno_step_core_space, adreno_step_zap_load, adreno_step_core_start, adreno_step_core_commands,
	adreno_step_frame,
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

	if (!adreno_is.kept || tsens.phys == 0) {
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
		printf("adreno: THE GPU IS NOT STARTED: there is no %s: not on the phone's partitions, as the loader read them, and "
		    "not in %s/ of the small image; the system draws with its software renderer\n", missing, directory);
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
	if (adreno_profile->zap_memory == 0) {
		printf("adreno: disabled: nothing says which memory this phone keeps for the zap shader (gpu { } zap-memory); the system "
		    "draws with its software renderer\n");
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
			adreno_queue_start();
			adreno_quiet = true;
			printf("adreno: THE GPU STAYS ON for the system to draw with: the service DarwinGPU\n");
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
	adreno_block_stop();
	if (PE_parse_boot_argn("adreno_return", &only, sizeof(only)) && only) {
		printf("adreno: over; back to the loader (adreno_return)\n");
		loader_return();
	}
	printf("adreno: over; the system goes on starting\n");
}
