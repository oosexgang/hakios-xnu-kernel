/*
 * What feeds the GPU block: its clocks in the global clock controller and in its own, the switch of its CX half, the fuses that say which
 * GPU it is, and the frequency counter that says whether a clock runs. Steps 1 to 5.
 */
#include "adreno.h"

/* ---- step 1: the clocks from outside, and RPMh's names ------------------------------------------------ */

/*
 * dt: clock-controller@100000 (qcom,yupik-gcc). The GPU's clocks there, by the names the GPU's
 * nodes give them: gcc_gpu_memnoc_gfx and gcc_gpu_snoc_dvm_gfx (its two bus connections),
 * "axi_clk" = gcc_ddrss_gpu_axi (memory), gcc_gpu_cfg_ahb (the registers of its clock controller);
 * and the two taps of the 600 MHz PLL that its clock controller takes as inputs. None of them is
 * among that node's protected-clocks, the ones the hypervisor keeps to itself. Offsets:
 * gcc-sc7280.c. The touch screen driver uses this controller too.
 */
struct block adreno_gcc = { "gcc", 0, 0x80000 };                        /* soc: clocks { } gcc */

#include "cmd_db.h"
#include "soc.h"                     /* the list of what RPMh can switch */

/*
 * Where RPMh has a resource (0: nowhere) and, for a supply rail, the levels it knows: the GMU's
 * firmware is told the levels by their position in this list.
 */
uint32_t
adreno_rpmh_resource(const char *name, uint16_t *levels, unsigned *level_count)
{
	return darwin_cmd_db_levels(darwin_soc_cmd_db(), darwin_board()->rpmh.cmd_db_size, name, levels, 16, level_count);
}

static void
show_rpmh_resource(const char *name)
{
	uint16_t level[16];
	unsigned count = 0;
	uint32_t address = adreno_rpmh_resource(name, level, &count);
	char levels[160];
	int at = 0;

	if (address == 0) {
		step_say("RPMh has no \"%s\"\n", name);
		return;
	}
	levels[0] = 0;
	for (unsigned l = 0; l < count && at < (int)sizeof(levels) - 8; l++) {
		at += snprintf(levels + at, sizeof(levels) - (size_t)at, " %u", level[l]);
	}
	step_say("RPMh has \"%s\" at %#x; levels:%s\n", name, address, levels);
}

bool
adreno_step_outside(void)
{
	announce("read the GPU's clocks in the global clock controller (registers the touch screen driver uses too)");
	get(&adreno_gcc, "pll votes", GCC_PLL_VOTE);
	get(&adreno_gcc, "gpu_cfg_ahb", GCC_GPU_CFG_AHB_CBCR);
	get(&adreno_gcc, "gpu_memnoc_gfx", GCC_GPU_MEMNOC_GFX_CBCR);
	get(&adreno_gcc, "gpu_snoc_dvm_gfx", GCC_GPU_SNOC_DVM_GFX_CBCR);
	get(&adreno_gcc, "ddrss_gpu_axi", GCC_DDRSS_GPU_AXI_CBCR);

	announce("look up the GPU's supply rails in the boot loader's list of RPMh resources (the command database)");
	show_rpmh_resource("gfx.lvl");          /* the 3D core's own rail (dt: VDD_GFX_LEVEL, PM8350C S7) */
	show_rpmh_resource("cx.lvl");           /* the rail of the CX half, shared with most of the SoC */
	show_rpmh_resource("mx.lvl");           /* memories */
	return true;
}

/* ---- step 2: the fuses ------------------------------------------------------------------------------- */

/*
 * dt: qfprom@780000 with gpu_speed_bin@1e9 (two bytes, 8 bits from bit 5) and gpu_gaming_bin@1f5
 * (bit 5). Linux has the same cell 0x4000 further on, in the error-corrected copy of the fuses
 * (sc7280.dtsi: efuse@784000), and that is the copy it reads under this hypervisor on sibling
 * boards; so that one first.
 */
uint32_t adreno_speed_bin;
struct block adreno_qfprom = { "qfprom", 0, 0x7000 };                   /* soc: adreno { } qfprom */
#define QFPROM_CORRECTED        0x4000
#define QFPROM_GPU_SPEED_BIN    (adreno_profile ? adreno_profile->speed_fuse : 0x1e9)
#define QFPROM_GPU_GAMING_BIN   (adreno_profile ? adreno_profile->gaming_fuse : 0x1f5)

static uint32_t
get8(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	need(b);
	if (bringup.step >= bringup.new_from) {
		step_say("about to read %s %s at %#x (a byte)\n", b->name, name, b->phys + offset);
		hold(true);
	}
	value = rd8(b->base + offset);
	step_say("%s %s (%#x) = %#x\n", b->name, name, b->phys + offset, value);
	return value;
}

bool
adreno_step_fuses(void)
{
	uint32_t bin, gaming = 0;

	if (adreno_profile != NULL && adreno_profile->speed_fuse == 0) {
		adreno_speed_bin = 0;
		step_say("no GPU speed-bin fuse in board profile; assuming speed bin 0 (%s)\n",
		    adreno_profile->model != NULL ? adreno_profile->model : "adreno");
		return true;
	}
	announce("read the GPU's fuses in the error-corrected copy (0x784000), which Linux reads");
	bin = get8(&adreno_qfprom, "speed bin, low", QFPROM_CORRECTED + QFPROM_GPU_SPEED_BIN);
	bin |= get8(&adreno_qfprom, "speed bin, high", QFPROM_CORRECTED + QFPROM_GPU_SPEED_BIN + 1) << 8;
	bin = bin >> 5 & 0xff;
	adreno_speed_bin = bin;
	if (adreno_profile == NULL || adreno_profile->gaming_fuse != 0) {
		gaming = get8(&adreno_qfprom, "gaming bin", QFPROM_CORRECTED + QFPROM_GPU_GAMING_BIN) >> 5 & 1;
	}
	/* dt: qcom,gpu-models: some speed bins are sold under another name (gpu { } alt-model, alt-bins: on the first phone 0xac and 0xbe as the 643) */
	step_say("speed bin %u: %s; gaming bin %u\n", bin,
	    adreno_profile == NULL ? "unknown" :
	    adreno_profile->alt_model != NULL && (bin == adreno_profile->alt_bins[0] || bin == adreno_profile->alt_bins[1]) ?
	    adreno_profile->alt_model : adreno_profile->model,
	    gaming);

	announce("read the same fuses where the phone's device tree has them (0x780000)");
	bin = get8(&adreno_qfprom, "raw speed bin, low", QFPROM_GPU_SPEED_BIN);
	bin |= get8(&adreno_qfprom, "raw speed bin, high", QFPROM_GPU_SPEED_BIN + 1) << 8;
	step_say("raw speed bin %u\n", bin >> 5 & 0xff);
	return true;
}

/* ---- step 3: the GPU's clock controller ----------------------------------------------------------------- */

/*
 * dt: clock-controller@3d90000 (qcom,yupik-gpucc), 0x9000 long; offsets: gpucc-sc7280.c. Its
 * registers answer only while gcc_gpu_cfg_ahb runs, which Linux turns on for good when it
 * starts (gcc-sc7280.c, the end of the probe function).
 */
struct block adreno_gpucc = { "gpucc", 0, 0x9000 };                     /* soc: adreno { } gpucc */

bool
adreno_step_gpucc(void)
{
	announce("make sure the clock of the GPU clock controller's registers runs (gcc_gpu_cfg_ahb)");
	if ((set(&adreno_gcc, "gpu_cfg_ahb", GCC_GPU_CFG_AHB_CBCR, CBCR_ENABLE) & CBCR_OFF) &&
	    !wait_for(&adreno_gcc, GCC_GPU_CFG_AHB_CBCR, CBCR_OFF, 0, 10)) {
		step_say("it stays off (%#x): the GPU's clock controller would not answer\n", rd(adreno_gcc.base + GCC_GPU_CFG_AHB_CBCR));
		return false;
	}

	announce("read the GPU's clock controller as it is: the first access to the GPU's part of the SoC");
	get(&adreno_gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&adreno_gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
	get(&adreno_gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
	get(&adreno_gpucc, "gx_sw_reset", GPUCC_GX_SW_RESET);
	get(&adreno_gpucc, "gx_domain_misc", GPUCC_GX_DOMAIN_MISC);
	get(&adreno_gpucc, "pll0 mode", GPUCC_PLL0_MODE);
	get(&adreno_gpucc, "pll0 multiplier", GPUCC_PLL0_MODE + 4);
	get(&adreno_gpucc, "pll1 mode", GPUCC_PLL1_MODE);
	get(&adreno_gpucc, "pll1 multiplier", GPUCC_PLL1_MODE + 4);
	get(&adreno_gpucc, "gmu_clk_src command", GPUCC_GMU_RCGR);
	get(&adreno_gpucc, "gmu_clk_src source", GPUCC_GMU_RCGR + 4);
	get(&adreno_gpucc, "hub_clk_src command", GPUCC_HUB_RCGR);
	get(&adreno_gpucc, "hub_clk_src source", GPUCC_HUB_RCGR + 4);
	get(&adreno_gpucc, "cxo_aon", GPUCC_CXO_AON_CBCR);
	get(&adreno_gpucc, "gx_gmu", GPUCC_GX_GMU_CBCR);
	get(&adreno_gpucc, "ahb", GPUCC_AHB_CBCR);
	get(&adreno_gpucc, "cx_gmu", GPUCC_CX_GMU_CBCR);
	get(&adreno_gpucc, "cxo", GPUCC_CXO_CBCR);
	get(&adreno_gpucc, "cb", GPUCC_CB_CBCR);
	get(&adreno_gpucc, "hub_aon", GPUCC_HUB_AON_CBCR);
	get(&adreno_gpucc, "hub_cx_int", GPUCC_HUB_CX_INT_CBCR);
	get(&adreno_gpucc, "smmu vote", GPUCC_SMMU_VOTE_CBCR);
	return true;
}

/* ---- step 4: CX power --------------------------------------------------------------------------------- */

/* Not to touch the GPU's clock controller without the clock of its registers: where step 3 has not been. */
bool
adreno_gpucc_answers(void)
{
	need(&adreno_gcc);
	need(&adreno_gpucc);
	if (rd(adreno_gcc.base + GCC_GPU_CFG_AHB_CBCR) & CBCR_OFF) {
		step_say("the GPU clock controller's registers have no clock (gcc gpu_cfg_ahb %#x): step 3\n",
		    rd(adreno_gcc.base + GCC_GPU_CFG_AHB_CBCR));
		return false;
	}
	return true;
}

static bool
cx_is_on(void)
{
	return (rd(adreno_gpucc.base + GPUCC_CX_GDSCR) | rd(adreno_gpucc.base + GPUCC_CX_HW_CTRL)) & GDSC_POWER_ON;
}

bool adreno_cx_ours;                    /* step 4 switched CX on: adreno_block_stop() switches it off if a step failed */

/*
 * The switch hangs on the rail "cx.lvl", which is up for as long as the SoC runs at all; the
 * vendor's driver (gdsc-regulator.c) clears the collapse bit and waits for bit 31 of the register
 * the device tree calls hw-ctrl-addr, Linux for bit 31 of the control register itself.
 */
bool
adreno_step_cx_power(void)
{
	uint32_t gdscr;

	if (!adreno_gpucc_answers()) {
		return false;
	}
	announce("switch the CX half of the GPU block on (gpu_cx_gdsc): clear the collapse bit of its power switch");
	gdscr = get(&adreno_gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&adreno_gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
	if (cx_is_on()) {
		/*
		 * A kernel that kept the GPU for the system to use (adreno_keep) leaves it running when
		 * its run ends. What it left -- the GMU's processor, the 3D core's power, the GMU's
		 * votes in RPMh, the SMMU's contexts pointing into memory that is somebody else's now --
		 * is taken down as adreno_block_stop() would have, and the start is from nothing.
		 */
		step_say("CX is on already: an earlier kernel left the GPU block running; stopping it first\n");
		adreno_stale_stop();
		if (cx_is_on()) {
			step_say("CX stays on: going on with it as it is\n");
			return true;
		}
		gdscr = rd(adreno_gpucc.base + GPUCC_CX_GDSCR);
	}
	if (gdscr & GDSC_HW_CONTROL) {
		step_say("the switch is under hardware control: not ours to operate\n");
		return false;
	}
	put(&adreno_gpucc, "cx_gdscr", GPUCC_CX_GDSCR, gdscr & ~GDSC_SW_COLLAPSE);
	adreno_cx_ours = true;
	for (int i = 0; i < 500 && !cx_is_on(); i++) {
		sleep_us(100);
	}
	get(&adreno_gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&adreno_gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
	if (!cx_is_on()) {
		step_say("CX does not come on\n");
		return false;
	}
	step_say("CX is on\n");
	if (rd(adreno_gpucc.base + GPUCC_GX_GDSCR) & GDSC_POWER_ON) {
		/*
		 * The 3D core kept its power while the rest of the block lost it: an ending that went
		 * wrong (a GMU that did not answer, before adreno_block_stop() switched the core off
		 * itself). Such a core is where it was, in the middle of things, and does not take the
		 * steps' commands (seen: step 21); switching it off from here has hung the whole phone
		 * (seen once). Left alone: no GPU until the phone has been restarted.
		 */
		step_say("THE 3D CORE HAS POWER ALREADY, left on by an earlier kernel: not usable until the phone is restarted\n");
		return false;
	}
	return true;
}

/* ---- step 5: clocks ------------------------------------------------------------------------------------ */

/* Turn a clock on and see it run. Not every clock's status can be believed (halt_check in Linux): `must` says which. */
static bool
clock_on(struct block *b, const char *name, uint32_t cbcr, bool must)
{
	if (!(set(b, name, cbcr, CBCR_ENABLE) & CBCR_OFF) || wait_for(b, cbcr, CBCR_OFF, 0, 10)) {
		return true;
	}
	step_say("%s %s stays off (%#x)%s\n", b->name, name, rd(b->base + cbcr),
	    must ? "" : "; its status bit is not one to rely on, going on");
	return !must;
}

static bool
clock_source(const char *name, uint32_t rcgr, uint32_t source)
{
	uint32_t was = get(&adreno_gpucc, name, rcgr + 4);

	if ((was & RCG_SOURCE_MASK) == source) {
		return true;
	}
	put(&adreno_gpucc, name, rcgr + 4, (was & ~RCG_SOURCE_MASK) | source);
	put(&adreno_gpucc, name, rcgr, rd(adreno_gpucc.base + rcgr) | RCG_UPDATE);
	if (!wait_for(&adreno_gpucc, rcgr, RCG_UPDATE, 0, 10)) {
		step_say("%s does not take its new source (command %#x)\n", name, rd(adreno_gpucc.base + rcgr));
		return false;
	}
	get(&adreno_gpucc, name, rcgr + 4);
	return true;
}

static bool measure_clocks(void);

/*
 * What of the global clock controller step 5 turned on itself (it was off when the phone started): given back by
 * adreno_block_stop() once CX is off, so the memory interconnect is not kept from its low power after the run.
 */
static struct {
	bool pll_vote, memnoc, snoc, ddrss;
} gcc_ours;

/*
 * The clocks the device tree gives the GMU and the SMMU, at the rates both the vendor's driver
 * and Linux bring the GMU up with: 200 MHz for the GMU, 150 MHz for the "hub" (a6xx_gmu_resume).
 * Both come from the 300 MHz tap of the global 600 MHz PLL, which runs anyway: no PLL of the
 * GPU's own has to be started.
 */
bool
adreno_step_clocks(void)
{
	if (!adreno_gpucc_answers()) {
		return false;
	}
	if (!cx_is_on()) {
		step_say("CX is off: step 4\n");
		return false;
	}
	announce("in the global clock controller: ask for the 300 MHz tap for the GPU; the GPU's bus and memory clocks on");
	gcc_ours.pll_vote = gcc_ours.pll_vote || !(rd(adreno_gcc.base + GCC_PLL_VOTE) & GCC_PLL_VOTE_GPU_DIV);
	gcc_ours.memnoc = gcc_ours.memnoc || !(rd(adreno_gcc.base + GCC_GPU_MEMNOC_GFX_CBCR) & CBCR_ENABLE);
	gcc_ours.snoc = gcc_ours.snoc || !(rd(adreno_gcc.base + GCC_GPU_SNOC_DVM_GFX_CBCR) & CBCR_ENABLE);
	gcc_ours.ddrss = gcc_ours.ddrss || !(rd(adreno_gcc.base + GCC_DDRSS_GPU_AXI_CBCR) & CBCR_ENABLE);
	set(&adreno_gcc, "pll votes", GCC_PLL_VOTE, GCC_PLL_VOTE_GPU_DIV);
	if (!clock_on(&adreno_gcc, "gpu_memnoc_gfx", GCC_GPU_MEMNOC_GFX_CBCR, false) ||
	    !clock_on(&adreno_gcc, "gpu_snoc_dvm_gfx", GCC_GPU_SNOC_DVM_GFX_CBCR, true) ||
	    !clock_on(&adreno_gcc, "ddrss_gpu_axi", GCC_DDRSS_GPU_AXI_CBCR, false)) {
		return false;
	}

	announce("in the GPU's clock controller: the GMU's clock to 200 MHz, the hub's to 150 MHz");
	if (!clock_source("gmu_clk_src", GPUCC_GMU_RCGR, RCG_GPLL0_DIV(3)) ||       /* 300 MHz / 1.5 */
	    !clock_source("hub_clk_src", GPUCC_HUB_RCGR, RCG_GPLL0_DIV(4))) {       /* 300 MHz / 2 */
		return false;
	}

	announce("in the GPU's clock controller: the clocks of the GMU and of the SMMU on");
	if (!clock_on(&adreno_gpucc, "cb", GPUCC_CB_CBCR, false) ||
	    !clock_on(&adreno_gpucc, "cxo", GPUCC_CXO_CBCR, true) ||
	    !clock_on(&adreno_gpucc, "ahb", GPUCC_AHB_CBCR, false) ||
	    !clock_on(&adreno_gpucc, "hub_aon", GPUCC_HUB_AON_CBCR, true) ||
	    !clock_on(&adreno_gpucc, "hub_cx_int", GPUCC_HUB_CX_INT_CBCR, true) ||
	    !clock_on(&adreno_gpucc, "cx_gmu", GPUCC_CX_GMU_CBCR, true) ||
	    !clock_on(&adreno_gpucc, "smmu vote", GPUCC_SMMU_VOTE_CBCR, false)) {
		return false;
	}
	return measure_clocks();
}

/*
 * Whether a clock runs is not always to be had from its control register: the one of the register
 * bus inside the GPU block, gpu_cc_ahb, reads 0 on this phone before and after its enable bit is
 * written (Linux, for which it has "no bit to check", writes the bit and waits 10 us). The SoC can
 * measure instead: a clock controller can put any of its clocks on a debug output, and the global
 * controller counts what it is given there against the crystal. The vendor's kernel shows the
 * result as "clk_measure"; registers, selections and procedure are its debugcc-yupik.c and
 * clk-debug.c (mainline Linux has no counterpart).
 */

/* Let the counter run for so many ticks of its time base; what it counted of the clock on its input. */
static uint32_t
count_clock(uint32_t ticks)
{
	uint32_t control = get(&adreno_gcc, "measure control", GCC_MEASURE_CTL) & ~(MEASURE_RUN | MEASURE_CLEAR | 0xfffffu);
	uint32_t status = 0;

	put(&adreno_gcc, "measure control", GCC_MEASURE_CTL, control | MEASURE_CLEAR);
	sleep_us(10);
	put(&adreno_gcc, "measure control", GCC_MEASURE_CTL, control | ticks);
	put(&adreno_gcc, "measure control", GCC_MEASURE_CTL, control | ticks | MEASURE_RUN);
	for (int i = 0; i < 2000 && !(status & MEASURE_DONE); i++) {
		sleep_us(100);
		status = rd(adreno_gcc.base + GCC_MEASURE_STATUS);
	}
	put(&adreno_gcc, "measure control", GCC_MEASURE_CTL, control | ticks);
	return status & MEASURE_DONE ? get(&adreno_gcc, "measure status", GCC_MEASURE_STATUS) & 0x1ffffff : MEASURE_FAILED;
}

/*
 * The rate in Hz of one of the GPU clock controller's clocks; 0 if it does not run, MEASURE_FAILED
 * if the counter does not finish. Everything that is changed for it is put back.
 */
static LCK_GRP_DECLARE(measure_lck_grp, "darwin-adreno-measure");
static LCK_MTX_DECLARE(measure_lock, &measure_lck_grp);   /* one user of the debug muxes at a time: bring-up, recovery, the thermal lines */

static uint32_t measure_locked(uint32_t select);

uint32_t
adreno_measure(uint32_t select)
{
	uint32_t hz;

	lck_mtx_lock(&measure_lock);
	hz = measure_locked(select);
	lck_mtx_unlock(&measure_lock);
	return hz;
}

static uint32_t
measure_locked(uint32_t select)
{
	uint32_t gpu_mux, gpu_div, gpu_cbcr, mux, div, cbcr, base, control;
	uint32_t brief, full;

	if (adreno_profile != NULL && adreno_profile->gcc_debug_gpucc == 0) {
		return MEASURE_FAILED;
	}
	gpu_mux = get(&adreno_gpucc, "debug mux", GPUCC_DEBUG_MUX);
	gpu_div = get(&adreno_gpucc, "debug divider", GPUCC_DEBUG_DIV);
	gpu_cbcr = get(&adreno_gpucc, "debug output", GPUCC_DEBUG_CBCR);
	mux = get(&adreno_gcc, "debug mux", GCC_DEBUG_MUX);
	div = get(&adreno_gcc, "debug divider", GCC_DEBUG_DIV);
	cbcr = get(&adreno_gcc, "debug input", GCC_DEBUG_CBCR);
	base = get(&adreno_gcc, "crystal/4", GCC_XO_DIV4_CBCR);
	control = get(&adreno_gcc, "measure control", GCC_MEASURE_CTL);

	put(&adreno_gpucc, "debug mux", GPUCC_DEBUG_MUX, (gpu_mux & ~0xffu) | select);
	put(&adreno_gpucc, "debug divider", GPUCC_DEBUG_DIV, (gpu_div & ~0xfu) | 1);
	put(&adreno_gpucc, "debug output", GPUCC_DEBUG_CBCR, gpu_cbcr | CBCR_ENABLE);
	put(&adreno_gcc, "debug mux", GCC_DEBUG_MUX, (mux & ~0x3ffu) | GCC_DEBUG_MUX_GPUCC);
	put(&adreno_gcc, "debug divider", GCC_DEBUG_DIV, (div & ~0xfu) | 1);
	put(&adreno_gcc, "debug input", GCC_DEBUG_CBCR, cbcr | CBCR_ENABLE);
	put(&adreno_gcc, "crystal/4", GCC_XO_DIV4_CBCR, base | CBCR_ENABLE);
	/* a counter whose input stands still keeps its last count: the two counts differ only if the clock runs */
	brief = count_clock(MEASURE_BRIEF);
	full = brief == MEASURE_FAILED ? MEASURE_FAILED : count_clock(MEASURE_FULL);
	put(&adreno_gcc, "measure control", GCC_MEASURE_CTL, control);
	put(&adreno_gcc, "crystal/4", GCC_XO_DIV4_CBCR, base);
	put(&adreno_gcc, "debug input", GCC_DEBUG_CBCR, cbcr);
	put(&adreno_gcc, "debug divider", GCC_DEBUG_DIV, div);
	put(&adreno_gcc, "debug mux", GCC_DEBUG_MUX, mux);
	put(&adreno_gpucc, "debug output", GPUCC_DEBUG_CBCR, gpu_cbcr);
	put(&adreno_gpucc, "debug divider", GPUCC_DEBUG_DIV, gpu_div);
	put(&adreno_gpucc, "debug mux", GPUCC_DEBUG_MUX, gpu_mux);

	if (full == MEASURE_FAILED) {
		return MEASURE_FAILED;
	}
	if (full == brief) {
		return 0;
	}
	/* the vendor's formula; times 4 for the two dividers on the way to the counter */
	return (uint32_t)(((uint64_t)full * 10 + 15) * 4800000 / ((uint64_t)MEASURE_FULL * 10 + 35) * 4);
}

uint32_t
adreno_measure_quietly(uint32_t select)
{
	uint32_t hz;

	adreno_quiet = true;
	hz = adreno_measure(select);
	adreno_quiet = false;
	return hz;
}

static bool gpucc_running(uint32_t cbcr);

/*
 * Measure the clocks step 5 has turned on. The crystal's comes first and aloud: its rate is known,
 * so it shows whether the counter can be believed; one that is off (the 3D core's) comes last.
 */
static bool
measure_clocks(void)
{
	static const struct {
		const char *name;
		uint32_t select;
	} clocks[] = {
		{ "cx_gmu (200 MHz was asked for)", GPUCC_DEBUG_CX_GMU }, { "hub_cx_int (from 150 MHz)", GPUCC_DEBUG_HUB_CX_INT },
		{ "hub_aon", GPUCC_DEBUG_HUB_AON }, { "cb", GPUCC_DEBUG_CB }, { "cxo_aon", GPUCC_DEBUG_CXO_AON },
		{ "gx_gmu (should be off)", GPUCC_DEBUG_GX_GMU }, { "ahb, THE ONE IN QUESTION,", GPUCC_DEBUG_AHB },
	};
	uint32_t hz, ahb_hz = MEASURE_FAILED;

	if (adreno_profile != NULL && adreno_profile->gcc_debug_gpucc == 0) {
		sleep_us(10);
		if (gpucc_running(GPUCC_CX_GMU_CBCR) && gpucc_running(GPUCC_HUB_AON_CBCR) &&
		    gpucc_running(GPUCC_HUB_CX_INT_CBCR) && (rd(adreno_gpucc.base + GPUCC_AHB_CBCR) & CBCR_ENABLE)) {
			step_say("no GCC GPUCC debug mux in board profile; CX GMU and hub clocks verified via CBCR\n");
			return true;
		}
		step_say("GPU clocks did not settle without debug mux\n");
		return false;
	}
	announce("measure the GPU block's clocks with the SoC's frequency counter (the debug registers of gcc and of "
	    "gpucc)");
	hz = adreno_measure(GPUCC_DEBUG_CXO);
	if (hz == MEASURE_FAILED) {
		step_say("the counter did not finish: it cannot be used as it is set up here\n");
		return false;
	}
	step_say("measured: cxo runs at %u Hz (the crystal: 19200000)\n", hz);
	if (hz < 18600000 || hz > 19800000) {
		step_say("the counter does not show the crystal's rate: nothing it says can be used\n");
		return false;
	}
	for (unsigned i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++) {
		hz = adreno_measure_quietly(clocks[i].select);
		if (hz == MEASURE_FAILED) {
			step_say("measured: %s: the counter did not finish\n", clocks[i].name);
		} else {
			step_say("measured: %s runs at %u Hz\n", clocks[i].name, hz);
		}
		if (clocks[i].select == GPUCC_DEBUG_AHB) {
			ahb_hz = hz;
		}
	}
	if (ahb_hz != MEASURE_FAILED && ahb_hz >= 1000000) {
		step_say("THE REGISTER BUS OF THE GPU BLOCK HAS ITS CLOCK, whatever its control register says\n");
		return true;
	}
	/* for study: what else is there in the clock controller that could be its switch */
	step_say("the register bus of the GPU block has no clock; what is not 0 in gpucc 0x1000..0x15fc:\n");
	for (uint32_t offset = 0x1000; offset < 0x1600; offset += 16) {
		uint32_t row[4] = { rd(adreno_gpucc.base + offset), rd(adreno_gpucc.base + offset + 4), rd(adreno_gpucc.base + offset + 8),
			            rd(adreno_gpucc.base + offset + 12) };

		if (row[0] | row[1] | row[2] | row[3]) {
			step_say("gpucc %#x: %#x %#x %#x %#x\n", adreno_gpucc.phys + offset, row[0], row[1], row[2], row[3]);
		}
	}
	return false;
}

/*
 * What every later step stands on: CX powered, the GMU's clock running by its control register,
 * and the register bus's clock running by measurement (see above).
 */
bool
adreno_cx_ready(void)
{
	uint32_t gmu_clock, ahb_hz;

	if (!adreno_gpucc_answers()) {
		return false;
	}
	gmu_clock = rd(adreno_gpucc.base + GPUCC_CX_GMU_CBCR);
	if (!cx_is_on() || (gmu_clock & (CBCR_ENABLE | CBCR_OFF)) != CBCR_ENABLE) {
		step_say("needs CX on (it is %s) and the GMU's clock running (cx_gmu %#x): steps 4 and 5\n",
		    cx_is_on() ? "on" : "off", gmu_clock);
		return false;
	}
	if (adreno_profile != NULL && adreno_profile->gcc_debug_gpucc == 0) {
		return (rd(adreno_gpucc.base + GPUCC_AHB_CBCR) & CBCR_ENABLE) != 0;
	}
	ahb_hz = adreno_measure_quietly(GPUCC_DEBUG_AHB);
	if (ahb_hz == MEASURE_FAILED) {
		step_say("the frequency counter did not finish (step 5 shows whether it works)\n");
	} else {
		step_say("the GPU block's register bus clock (ahb) measures %u Hz\n", ahb_hz);
	}
	if (ahb_hz == MEASURE_FAILED || ahb_hz < 1000000) {
		step_say("without that clock a register of the GPU block would not answer: not touching it\n");
		return false;
	}
	return true;
}

/* The CX half off again: the GMU with all it remembers and the SMMU lose their power. The switch takes votes; ours is all this withdraws. */
bool
adreno_cx_power_off(void)
{
	put(&adreno_gpucc, "cx_gdscr", GPUCC_CX_GDSCR, rd(adreno_gpucc.base + GPUCC_CX_GDSCR) | GDSC_SW_COLLAPSE);
	for (int i = 0; i < 1000 && cx_is_on(); i++) {
		sleep_us(100);
	}
	get(&adreno_gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&adreno_gpucc, "cx_hw_ctrl", GPUCC_CX_HW_CTRL);
	adreno_cx_ours = false;
	return !cx_is_on();
}

/* What step 5 turned on in the global controller, once nothing of the GPU's runs: as the phone's start leaves it. */
void
adreno_gcc_clocks_back(void)
{
	if (gcc_ours.ddrss) {
		put(&adreno_gcc, "ddrss_gpu_axi", GCC_DDRSS_GPU_AXI_CBCR, rd(adreno_gcc.base + GCC_DDRSS_GPU_AXI_CBCR) & ~CBCR_ENABLE);
	}
	if (gcc_ours.snoc) {
		put(&adreno_gcc, "gpu_snoc_dvm_gfx", GCC_GPU_SNOC_DVM_GFX_CBCR, rd(adreno_gcc.base + GCC_GPU_SNOC_DVM_GFX_CBCR) & ~CBCR_ENABLE);
	}
	if (gcc_ours.memnoc) {
		put(&adreno_gcc, "gpu_memnoc_gfx", GCC_GPU_MEMNOC_GFX_CBCR, rd(adreno_gcc.base + GCC_GPU_MEMNOC_GFX_CBCR) & ~CBCR_ENABLE);
	}
	if (gcc_ours.pll_vote) {
		put(&adreno_gcc, "pll votes", GCC_PLL_VOTE, rd(adreno_gcc.base + GCC_PLL_VOTE) & ~GCC_PLL_VOTE_GPU_DIV);
	}
	bzero(&gcc_ours, sizeof(gcc_ours));
}

/* A clock of the GPU block running: its control register says on, and the clock is not said to be off */
static bool
gpucc_running(uint32_t cbcr)
{
	return (rd(adreno_gpucc.base + cbcr) & (CBCR_ENABLE | CBCR_OFF)) == CBCR_ENABLE;
}

/* The register bus's clock, whose control register says nothing on this phone: measured, as cx_ready() does */
static bool
ahb_running(void)
{
	if (adreno_profile != NULL && adreno_profile->gcc_debug_gpucc == 0) {
		return (rd(adreno_gpucc.base + GPUCC_AHB_CBCR) & CBCR_ENABLE) != 0;
	}
	uint32_t hz = adreno_measure_quietly(GPUCC_DEBUG_AHB);

	return hz != MEASURE_FAILED && hz >= 1000000;
}

/* Whether the GMU, the RSCC and the SMMU have the clocks their registers need. */
bool
adreno_gmu_clocks_run(void)
{
	return gpucc_running(GPUCC_CX_GMU_CBCR) && gpucc_running(GPUCC_HUB_AON_CBCR) && ahb_running();
}
