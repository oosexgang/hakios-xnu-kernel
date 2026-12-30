/*
 * The Adreno 750 GPU (SM8650, chip id 0x43051401, gen7_9_1), brought up step by step and kept
 * on for Darwin's renderer (gpu=1) and HakiosGPU.
 *
 * Boot-args:
 *   sgpu=N             perform bring-up steps 1 to N (up to 23) and undo at the end unless sgpu_keep=1
 *   sgpu_new=K         pause before each access of steps K to N (default: step N alone)
 *   sgpu_pause=MS      how many ms to pause before a new step's accesses (default 1500)
 *   sgpu_keep=1        leave what sgpu=N started powered when finished
 *   sgpu_speed=N       the 3D core's initial / ceiling speed index 1..12 (231..903 MHz; default 1)
 *   sgpu_dcvs=1        scale GPU frequency between 231 MHz and sgpu_speed with load every 50 ms
 *   sgpu_counters=1    log A750 hardware performance counters every 5 s beside DCVS
 *   gpu=1              start steps 1 to 21 cleanly without pauses and keep the GPU running for HakiosGPU
 *   gpu_recover=1      reset GX and recover if a submission hangs
 *   gpu_chicken=1      rewrite legacy Mesa 25.0.7 gallium states in indirect buffers (0 by default for Mesa 26.2.5)
 *   gpu_chicken_skip=M bitmask of entries skipped when gpu_chicken=1
 *   gpu_bisect=1       bisect the first submission command-by-command into the scratch page
 *   gpu_wfi=1          insert CP_WAIT_FOR_IDLE after each command buffer in a submission
 *   gpu_nop=M          turn matching IB/amble packets into CP_NOP (1 amble, 2 inner IBs, 4 state restore)
 *   gpu_exact=0        sample CP_ALWAYS_ON_COUNTER without CP_WAIT_FOR_IDLE first (default 1)
 *   gpu_ccu_flush=N    0 off (default), 1 full CCU+CACHE sequence (diagnostic; hung backboardd), 2 EVENT_CCU_FLUSH_COLOR only
 *   gpu_ccu_inv=0      skip EVENT_CCU_INVALIDATE_DEPTH/COLOR at submission start (default 1)
 *   gpu_log=1          emit tl: q submission timing lines
 *   gpu_va=N           expose VA_START/VA_SIZE (1) and leave a guard granule unmapped after each buffer (2)
 *   adreno_dirty=1     skip shutting down the GPU block on clean reboot/halt (tests panic recovery)
 *
 * Addresses come from the board's SoC file (soc: adreno { }, clocks { }, rpmh { }, thermal { });
 * zap reserved memory from shennong.dts (gpu_microcode_region@9b09a000); offsets from Linux
 * drivers/clk/qcom/{gcc,gpucc}-sm8650.c, a6xx_gmu.c, a7xx_catalog.c, arm-smmu.h.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#ifndef FAKEKERNEL_H
#include <vm/vm_kern_xnu.h>
#endif

#include "kernel.h"
#include "adreno_a750.h"
#include "board.h"
#include "cache.h"
#include "cmd_db.h"
#include "log.h"
#include "scm.h"
#include "smmu.h"
#include "time.h"

extern void HakiosGPUStart(void);
extern void HakiosGPUStop(void);
extern void hakios_gpu_addresses(uint64_t start, uint64_t size);
extern void hakios_tl(const char *format, ...) __printflike(1, 2);
extern void MiniIOMobileFramebufferShow(const uint8_t *pixels, uint32_t width, uint32_t height, uint32_t row_bytes);
extern uint32_t gpu_va, gpu_log;
extern bool hakios_gpu_plain;
extern uint64_t hakios_touch_last;

#ifndef FAKEKERNEL_H
#define phystokv(pa) ml_static_ptovirt((vm_offset_t)(pa))
#else
extern vm_offset_t phystokv(uint64_t pa);
#endif

static bool in_quiesce;
HAKIOS_DEFINE_SAY(!in_quiesce)
#define printf say

static uint32_t step, newest_step, pause_ms = 1500;
static uint32_t first_new_step;

static bool
fresh(void)
{
	return step >= first_new_step && step <= newest_step;
}

#define HAKIOS_MMIO_EXACT
#include "mmio.h"

#if defined(HAKIOS_MMIO_TEST)
static uint32_t
rd8(vm_offset_t address)
{
	return hakios_test_rd(address & ~(vm_offset_t)3) >> (8 * (address & 3)) & 0xffu;
}
#else
static uint32_t __attribute__((noinline))
rd8(vm_offset_t address)
{
	uint32_t value;

	__asm__ volatile ("ldrb %w0, [%1]" : "=r" (value) : "r" (address) : "memory");
	return value;
}
#endif

struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static bool
need(struct block *b)
{
	if (b->base == 0 && b->phys != 0 && b->size != 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	return b->base != 0;
}

static void
hold(void)
{
	if (fresh() && pause_ms) {
		sleep_ms(pause_ms);
	}
}

static void
announce(const char *what)
{
	printf("sgpu: step %u: %s\n", step, what);
	hold();
}

static uint32_t
get(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	if (!need(b)) {
		return 0;
	}
	if (fresh()) {
		printf("sgpu: %u: about to read %s %s at %#x\n", step, b->name, name, b->phys + offset);
		hold();
	}
	value = rd(b->base + offset);
	printf("sgpu: %u: %s %s (%#x) = %#x\n", step, b->name, name, b->phys + offset, value);
	return value;
}

static uint32_t
peek(struct block *b, uint32_t offset)
{
	if (!need(b)) {
		return 0;
	}
	return rd(b->base + offset);
}

static uint32_t
get8(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	if (!need(b)) {
		return 0;
	}
	if (fresh()) {
		printf("sgpu: %u: about to read %s %s at %#x (a byte)\n", step, b->name, name, b->phys + offset);
		hold();
	}
	value = rd8(b->base + offset);
	printf("sgpu: %u: %s %s (%#x) = %#x\n", step, b->name, name, b->phys + offset, value);
	return value;
}

static void
put(struct block *b, const char *name, uint32_t offset, uint32_t value)
{
	if (!need(b)) {
		return;
	}
	printf("sgpu: %u: about to write %s %s at %#x: %#x\n", step, b->name, name, b->phys + offset, value);
	hold();
	wr(b->base + offset, value);
}

/* ---- SoC blocks & step 1: outside clocks and RPMh cmd-db ----------------------------------------------- */

static struct block gcc     = { "gcc", 0, 0x200000 };
static struct block qfprom  = { "qfprom", 0, 0x2000 };
static struct block gpucc   = { "gpucc", 0, 0x9800 };
static struct block gmu     = { "gmu", 0, 0x37000 };
static struct block gbif    = { "gbif", 0, 0x1000 };
static struct block rscc    = { "rscc", 0, 0x10000 };
static struct block cx_misc = { "cx_misc", 0, 0x2000 };
static struct block smmu    = { "smmu", 0, 0x40000 };
static struct block pdc     = { "pdc", 0, 0x10000 };
static struct block gpu     = { "gpu", 0, 0x40000 };
static struct block tsens0  = { "tsens0", 0, 0x1000 };
static struct block tsens2  = { "tsens2", 0, 0x1000 };

static bool
blocks_of_board(void)
{
	const struct hakios_board *board = hakios_board();

	if (board == NULL || board->adreno.gpu == 0 || board->adreno.gmu == 0 || board->adreno.gpucc == 0 ||
	    board->adreno.cx_misc == 0 || board->adreno.rscc == 0 || board->adreno.smmu == 0 ||
	    board->adreno.pdc == 0 || board->adreno.qfprom == 0 || board->clocks.gcc == 0 ||
	    board->rpmh.cmd_db == 0 || board->rpmh.cmd_db_size == 0) {
		return false;
	}
	gcc.phys = board->clocks.gcc;
	qfprom.phys = board->adreno.qfprom;
	gpucc.phys = board->adreno.gpucc;
	gmu.phys = board->adreno.gmu;
	gpu.phys = board->adreno.gpu;
	gbif.phys = board->adreno.gpu + 4u * 0x3c00u;
	rscc.phys = board->adreno.rscc;
	cx_misc.phys = board->adreno.cx_misc;
	smmu.phys = board->adreno.smmu;
	pdc.phys = board->adreno.pdc;
	tsens0.phys = board->thermal.tsens[0] != 0 ? board->thermal.tsens[0] :
	    (board->adreno.tsens != 0 ? board->adreno.tsens - 0x2000u : 0);
	tsens2.phys = board->adreno.tsens != 0 ? board->adreno.tsens : board->thermal.tsens[2];
	return true;
}

#define GCC_PLL_VOTE            0x52000
#define GCC_GPU_CFG_AHB_CBCR    0x71004
#define GCC_GPU_MEMNOC_GFX_CBCR 0x71010
#define GCC_GPU_SNOC_DVM_GFX_CBCR 0x71018
#define GCC_DDRSS_GPU_AXI_CBCR  0x71154
#define CBCR_ENABLE             (1u << 0)
#define CBCR_HW_CTL             (1u << 1)
#define CBCR_OFF                (1u << 31)

static const struct cmd_db_header *cmd_db;

static uint32_t
rpmh_resource(const char *name, uint16_t *levels, unsigned *level_count)
{
	const struct hakios_board *board = hakios_board();
	const struct cmd_db_entry *entry;
	const uint8_t *data;
	unsigned slave = 0, len = 0, count;

	*level_count = 0;
	if (board == NULL || board->rpmh.cmd_db == 0 || board->rpmh.cmd_db_size == 0) {
		return 0;
	}
	if (cmd_db == NULL) {
		cmd_db = (const struct cmd_db_header *)ml_io_map_wcomb(board->rpmh.cmd_db, board->rpmh.cmd_db_size);
	}
	entry = hakios_cmd_db_find(cmd_db, board->rpmh.cmd_db_size, name, CMD_DB_ANY, &slave);
	if (entry == NULL) {
		return 0;
	}
	data = hakios_cmd_db_data(cmd_db, board->rpmh.cmd_db_size, slave, entry, &len);
	count = data != NULL ? len / 2u : 0;
	for (unsigned l = 0; l < count && l < 16; l++) {
		levels[l] = (uint16_t)(data[2 * l] | data[2 * l + 1] << 8);
		if (l > 0 && levels[l] == 0) {
			break;
		}
		*level_count = l + 1;
	}
	return entry->address;
}

static void
show_rpmh_resource(const char *name, const char *what)
{
	uint16_t level[16];
	unsigned count;
	uint32_t address = rpmh_resource(name, level, &count);
	char levels[160];
	int at = 0;

	if (address == 0) {
		printf("sgpu: %u: RPMh has no \"%s\" (%s)\n", step, name, what);
		return;
	}
	levels[0] = 0;
	for (unsigned l = 0; l < count && at < (int)sizeof(levels) - 8; l++) {
		at += snprintf(levels + at, sizeof(levels) - (size_t)at, " %u", level[l]);
	}
	printf("sgpu: %u: RPMh has \"%s\" (%s) at %#x; levels:%s\n", step, name, what, address, levels);
}

static bool
step_outside(void)
{
	announce("read the GPU's clocks in the global clock controller");
	get(&gcc, "pll votes", GCC_PLL_VOTE);
	get(&gcc, "gpu_cfg_ahb", GCC_GPU_CFG_AHB_CBCR);
	get(&gcc, "gpu_memnoc_gfx", GCC_GPU_MEMNOC_GFX_CBCR);
	get(&gcc, "gpu_snoc_dvm_gfx", GCC_GPU_SNOC_DVM_GFX_CBCR);
	get(&gcc, "ddrss_gpu_axi", GCC_DDRSS_GPU_AXI_CBCR);

	announce("look up the GPU's supply rails in the boot loader's list of RPMh resources");
	show_rpmh_resource("gfx.lvl", "the 3D core's own rail");
	show_rpmh_resource("cx.lvl", "the CX half, shared with most of the SoC");
	show_rpmh_resource("mx.lvl", "memories");
	show_rpmh_resource("mxc.lvl", "memories of the CX side");
	show_rpmh_resource("gmxc.lvl", "the GPU's memories (gen7_9)");
	show_rpmh_resource("ebi.lvl", "the memory bus");
	return true;
}

/* ---- step 2: the fuse --------------------------------------------------------------------------------- */

#define QFPROM_GPU_SPEED_BIN    0x9b
static uint32_t speed_bin;

static bool
step_fuses(void)
{
	announce("read the GPU's speed bin in the fuses");
	speed_bin = get8(&qfprom, "speed bin", QFPROM_GPU_SPEED_BIN) >> 4 & 7;
	printf("sgpu: %u: speed bin %u\n", step, speed_bin);
	return true;
}

/* ---- step 3: the GPU's clock controller ----------------------------------------------------------------- */

#define GPUCC_PLL0_MODE         0x0000
#define GPUCC_PLL1_MODE         0x1000
#define GPUCC_HLOS1_VOTE_GPU_SMMU_CBCR 0x7000
#define GPUCC_CXO_AON_CBCR      0x9004
#define GPUCC_DEMET_CBCR        0x900c
#define GPUCC_GX_GDSCR          0x905c
#define GPUCC_GX_GFX3D_CBCR     0x90a8
#define GPUCC_GX_GMU_CBCR       0x90bc
#define GPUCC_CX_GDSCR          0x9108
#define GPUCC_AHB_CBCR          0x911c
#define GPUCC_SLEEP_CBCR        0x9134
#define GPUCC_CX_GMU_CBCR       0x913c
#define GPUCC_CXO_CBCR          0x9144
#define GPUCC_HUB_CX_INT_CBCR   0x9148
#define GPUCC_MEMNOC_GFX_CBCR   0x9150
#define GPUCC_GMU_RCGR          0x9318
#define GPUCC_HUB_AON_CBCR      0x93e8
#define GPUCC_HUB_RCGR          0x93ec
#define GPUCC_FF_RCGR           0x9474

static bool
step_gpucc(void)
{
	uint32_t ahb;

	announce("make sure the clock of the GPU clock controller's registers runs (gcc_gpu_cfg_ahb)");
	ahb = get(&gcc, "gpu_cfg_ahb", GCC_GPU_CFG_AHB_CBCR);
	if (!(ahb & CBCR_ENABLE)) {
		put(&gcc, "gpu_cfg_ahb", GCC_GPU_CFG_AHB_CBCR, ahb | CBCR_ENABLE);
		for (int i = 0; i < 100 && (rd(gcc.base + GCC_GPU_CFG_AHB_CBCR) & CBCR_OFF); i++) {
			sleep_ms(1);
		}
		ahb = get(&gcc, "gpu_cfg_ahb", GCC_GPU_CFG_AHB_CBCR);
	}
	if ((ahb & CBCR_OFF) && !(ahb & CBCR_HW_CTL)) {
		printf("sgpu: %u: it stays off (%#x): the GPU's clock controller would not answer\n", step, ahb);
		return false;
	}
	if (ahb & CBCR_OFF) {
		printf("sgpu: %u: under hardware control (%#x): it runs when the controller's registers are reached\n", step, ahb);
	}

	announce("read the GPU's clock controller as it is: the first access to the GPU's part of the SoC");
	get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
	get(&gpucc, "pll0 mode", GPUCC_PLL0_MODE);
	get(&gpucc, "pll0 L", GPUCC_PLL0_MODE + 4);
	get(&gpucc, "pll1 mode", GPUCC_PLL1_MODE);
	get(&gpucc, "pll1 L", GPUCC_PLL1_MODE + 4);
	get(&gpucc, "gmu_clk_src command", GPUCC_GMU_RCGR);
	get(&gpucc, "gmu_clk_src source", GPUCC_GMU_RCGR + 4);
	get(&gpucc, "hub_clk_src command", GPUCC_HUB_RCGR);
	get(&gpucc, "hub_clk_src source", GPUCC_HUB_RCGR + 4);
	get(&gpucc, "ff_clk_src command", GPUCC_FF_RCGR);
	get(&gpucc, "cxo_aon", GPUCC_CXO_AON_CBCR);
	get(&gpucc, "demet", GPUCC_DEMET_CBCR);
	get(&gpucc, "gx_gfx3d", GPUCC_GX_GFX3D_CBCR);
	get(&gpucc, "gx_gmu", GPUCC_GX_GMU_CBCR);
	get(&gpucc, "ahb", GPUCC_AHB_CBCR);
	get(&gpucc, "sleep", GPUCC_SLEEP_CBCR);
	get(&gpucc, "cx_gmu", GPUCC_CX_GMU_CBCR);
	get(&gpucc, "cxo", GPUCC_CXO_CBCR);
	get(&gpucc, "hub_cx_int", GPUCC_HUB_CX_INT_CBCR);
	get(&gpucc, "memnoc_gfx", GPUCC_MEMNOC_GFX_CBCR);
	get(&gpucc, "hub_aon", GPUCC_HUB_AON_CBCR);
	get(&gpucc, "smmu vote", GPUCC_HLOS1_VOTE_GPU_SMMU_CBCR);
	return true;
}

/* ---- step 4: CX power --------------------------------------------------------------------------------- */

#define GPUCC_CX_GDS_HW_CTRL    0x9168
#define GDSC_SW_COLLAPSE        (1u << 0)
#define GDSC_HW_CONTROL         (1u << 1)
#define GDSC_RETAIN_FF          (1u << 11)
#define GDSC_POWER_ON           (1u << 31)

static bool cx_started;
static uint32_t pll_votes_set;
static struct { const char *name; uint32_t cbcr; } clocks_started[16];
static unsigned clocks_started_count;
static uint32_t rcgs_forced[4];
static unsigned rcgs_forced_count;

static bool
cx_is_on(void)
{
	if (!need(&gpucc)) {
		return false;
	}
	return (rd(gpucc.base + GPUCC_CX_GDSCR) | rd(gpucc.base + GPUCC_CX_GDS_HW_CTRL)) & GDSC_POWER_ON;
}

static bool stale_stop(void);

static bool
step_cx_power(void)
{
	uint32_t gdscr;

	announce("switch the CX half of the GPU block on (gpu_cx_gdsc): clear the collapse bit of its power switch");
	gdscr = get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&gpucc, "cx_gds_hw_ctrl", GPUCC_CX_GDS_HW_CTRL);
	if (cx_is_on()) {
		printf("sgpu: %u: CX is on already: an earlier kernel left the GPU block running; turning it off first\n", step);
		if (!stale_stop()) {
			return false;
		}
		gdscr = get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	}
	if (gdscr & GDSC_HW_CONTROL) {
		printf("sgpu: %u: the switch is under hardware control: not ours to operate\n", step);
		return false;
	}
	put(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR, gdscr & ~GDSC_SW_COLLAPSE);
	cx_started = true;
	for (int i = 0; i < 500 && !cx_is_on(); i++) {
		sleep_us(100);
	}
	gdscr = get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&gpucc, "cx_gds_hw_ctrl", GPUCC_CX_GDS_HW_CTRL);
	if (!cx_is_on()) {
		printf("sgpu: %u: CX does not come on\n", step);
		return false;
	}
	sleep_us(1);
	put(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR, gdscr | GDSC_RETAIN_FF);
	printf("sgpu: %u: CX is on\n", step);
	if (get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR) & GDSC_POWER_ON) {
		printf("sgpu: %u: the 3D core has power already (left on by an earlier kernel?)\n", step);
	}
	return true;
}

/* ---- step 5: clocks ------------------------------------------------------------------------------------ */

#define GCC_PLL_VOTE_GPU        (1u << 15)
#define GCC_PLL_VOTE_GPU_DIV    (1u << 16)
#define RCG_UPDATE              (1u << 0)
#define RCG_ROOT_EN             (1u << 1)
#define RCG_CFG_MASK            0x371fu
#define RCG_GPLL0_DIV3          (5u << 8 | 5u)

static bool
rcg_set(const char *name, uint32_t rcgr, uint32_t cfg)
{
	uint32_t command = get(&gpucc, name, rcgr), was = get(&gpucc, name, rcgr + 4);

	put(&gpucc, name, rcgr, command | RCG_ROOT_EN);
	rcgs_forced[rcgs_forced_count++] = rcgr;
	if ((was & RCG_CFG_MASK) != cfg) {
		put(&gpucc, name, rcgr + 4, (was & ~RCG_CFG_MASK) | cfg);
	}
	put(&gpucc, name, rcgr, command | RCG_ROOT_EN | RCG_UPDATE);
	for (int i = 0; i < 100 && (rd(gpucc.base + rcgr) & RCG_UPDATE); i++) {
		sleep_us(100);
	}
	if (get(&gpucc, name, rcgr) & RCG_UPDATE) {
		printf("sgpu: %u: %s does not take its new source\n", step, name);
		return false;
	}
	get(&gpucc, name, rcgr + 4);
	return true;
}

static bool
clock_on(const char *name, uint32_t cbcr, bool must)
{
	uint32_t was = get(&gpucc, name, cbcr);

	if (!(was & CBCR_ENABLE)) {
		put(&gpucc, name, cbcr, was | CBCR_ENABLE);
		clocks_started[clocks_started_count].name = name;
		clocks_started[clocks_started_count++].cbcr = cbcr;
	}
	for (int i = 0; i < 100 && (rd(gpucc.base + cbcr) & CBCR_OFF); i++) {
		sleep_us(100);
	}
	if (get(&gpucc, name, cbcr) & CBCR_OFF) {
		printf("sgpu: %u: %s stays off%s\n", step, name, must ? "" : " (its status bit is not one to rely on: going on)");
		return !must;
	}
	return true;
}

static bool
step_clocks(void)
{
	uint32_t votes;

	if (!cx_is_on()) {
		printf("sgpu: %u: CX is off: step 4\n", step);
		return false;
	}
	announce("in the global clock controller: the GPU's taps of the 600 MHz PLL");
	votes = get(&gcc, "pll votes", GCC_PLL_VOTE);
	if ((votes & (GCC_PLL_VOTE_GPU | GCC_PLL_VOTE_GPU_DIV)) != (GCC_PLL_VOTE_GPU | GCC_PLL_VOTE_GPU_DIV)) {
		pll_votes_set = ~votes & (GCC_PLL_VOTE_GPU | GCC_PLL_VOTE_GPU_DIV);
		put(&gcc, "pll votes", GCC_PLL_VOTE, votes | pll_votes_set);
		sleep_ms(1);
		get(&gcc, "pll votes", GCC_PLL_VOTE);
	}

	announce("in the GPU's clock controller: the GMU's and the hub's clocks to 200 MHz from that tap");
	if (!rcg_set("gmu_clk_src", GPUCC_GMU_RCGR, RCG_GPLL0_DIV3) || !rcg_set("hub_clk_src", GPUCC_HUB_RCGR, RCG_GPLL0_DIV3)) {
		return false;
	}

	announce("in the GPU's clock controller: the clocks of the GMU, the hub, the register bus and the SMMU on");
	if (!clock_on("cxo", GPUCC_CXO_CBCR, true) || !clock_on("ahb", GPUCC_AHB_CBCR, false) ||
	    !clock_on("hub_aon", GPUCC_HUB_AON_CBCR, true) || !clock_on("hub_cx_int", GPUCC_HUB_CX_INT_CBCR, true) ||
	    !clock_on("cx_gmu", GPUCC_CX_GMU_CBCR, true) || !clock_on("memnoc_gfx", GPUCC_MEMNOC_GFX_CBCR, false) ||
	    !clock_on("smmu vote", GPUCC_HLOS1_VOTE_GPU_SMMU_CBCR, true)) {
		return false;
	}
	for (unsigned i = 0; i < rcgs_forced_count; i++) {
		put(&gpucc, "rcg command", rcgs_forced[i], rd(gpucc.base + rcgs_forced[i]) & ~RCG_ROOT_EN);
	}
	rcgs_forced_count = 0;
	printf("sgpu: %u: the GMU's clocks run\n", step);
	return true;
}

/* ---- step 6: the first words from the GPU block ------------------------------------------------------- */

#define GMU_WORD(n)             (4u * (n) - 0x68000u)
#define GMU_CM3_SYSRESET        GMU_WORD(0x1f800)
#define GMU_CM3_BOOT_CONFIG     GMU_WORD(0x1f801)
#define GMU_CM3_FW_INIT_RESULT  GMU_WORD(0x1f81c)
#define GMU_CM3_CFG             GMU_WORD(0x1f82d)
#define GMU_ALWAYS_ON_COUNTER_L GMU_WORD(0x1f888)
#define GMU_ALWAYS_ON_COUNTER_H GMU_WORD(0x1f889)
#define GMU_SPTPRAC_PWR_CLK_STATUS GMU_WORD(0x1f8d0)
#define GMU_HFI_CTRL_STATUS     GMU_WORD(0x1f980)
#define GMU_HFI_VERSION_INFO    GMU_WORD(0x1f981)
#define GMU_GENERAL_0           GMU_WORD(0x1f9c5)
#define GMU_GENERAL_7           GMU_WORD(0x1f9cc)
#define GMU_AO_HOST_INTERRUPT_STATUS GMU_WORD(0x23b05)
#define GMU_RSCC_CONTROL_ACK    GMU_WORD(0x23b08)
#define GMU_AHB_FENCE_STATUS    GMU_WORD(0x23b13)

#define GBIF_SCACHE_CNTL0       (4 * 0x01)
#define GBIF_HALT               (4 * 0x45)
#define GBIF_HALT_ACK           (4 * 0x46)

#define RSCC_RSC_STATUS0_DRV0   (4 * 0x004)
#define RSCC_PDC_SLAVE_ID_DRV0  (4 * 0x00b)
#define RSCC_SEQ_BUSY_DRV0      (4 * 0x101)
#define RSCC_SEQ_MEM_0_DRV0_A7  (4 * 0x154)
#define RSCC_TCS0_DRV0_STATUS   (4 * 0x346)

static bool
gmu_ready(void)
{
	if (!cx_is_on() || (rd(gpucc.base + GPUCC_CX_GMU_CBCR) & CBCR_OFF)) {
		printf("sgpu: %u: CX or the GMU's clock is off: steps 4 and 5\n", step);
		return false;
	}
	return true;
}

static uint32_t
counter_hz(uint32_t offset)
{
	uint64_t start, nanos;
	uint32_t before, counted;

	start = mach_absolute_time();
	before = rd(gmu.base + offset);
	sleep_ms(10);
	counted = rd(gmu.base + offset) - before;
	absolutetime_to_nanoseconds(mach_absolute_time() - start, &nanos);
	return nanos ? (uint32_t)((uint64_t)counted * NSEC_PER_SEC / nanos) : 0;
}

static const char *
crystal(uint32_t hz)
{
	return hz > 18000000 && hz < 20500000 ? "the 19.2 MHz crystal: it counts" : hz ? "not the crystal's 19.2 MHz" : "it stands";
}

static bool
step_first_words(void)
{
	uint32_t hz;

	if (!gmu_ready()) {
		return false;
	}
	announce("read registers of the GMU: the first words from the GPU block itself");
	get(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET);
	get(&gmu, "cm3_boot_config", GMU_CM3_BOOT_CONFIG);
	get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT);
	get(&gmu, "cm3_cfg", GMU_CM3_CFG);
	get(&gmu, "hfi_ctrl_status", GMU_HFI_CTRL_STATUS);
	get(&gmu, "hfi_version_info", GMU_HFI_VERSION_INFO);
	get(&gmu, "general_0", GMU_GENERAL_0);
	get(&gmu, "general_7", GMU_GENERAL_7);
	get(&gmu, "sptprac_pwr_clk_status", GMU_SPTPRAC_PWR_CLK_STATUS);
	get(&gmu, "ao_host_interrupt_status", GMU_AO_HOST_INTERRUPT_STATUS);
	get(&gmu, "rscc_control_ack", GMU_RSCC_CONTROL_ACK);
	get(&gmu, "ahb_fence_status", GMU_AHB_FENCE_STATUS);
	get(&gmu, "always_on_counter_h", GMU_ALWAYS_ON_COUNTER_H);
	get(&gmu, "always_on_counter_l", GMU_ALWAYS_ON_COUNTER_L);
	hz = counter_hz(GMU_ALWAYS_ON_COUNTER_L);
	printf("sgpu: %u: the GMU's older always-on counter: %u Hz, %s (the A750's own is step 7's)\n", step, hz,
	    crystal(hz));

	announce("read the GPU's bus interface and the GMU's channel to RPMh");
	get(&gbif, "scache_cntl0", GBIF_SCACHE_CNTL0);
	get(&gbif, "halt", GBIF_HALT);
	get(&gbif, "halt_ack", GBIF_HALT_ACK);
	get(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0);
	get(&rscc, "pdc_slave_id_drv0", RSCC_PDC_SLAVE_ID_DRV0);
	get(&rscc, "seq_busy_drv0", RSCC_SEQ_BUSY_DRV0);
	get(&rscc, "seq_mem_0_drv0", RSCC_SEQ_MEM_0_DRV0_A7);
	get(&rscc, "tcs0_drv0_status", RSCC_TCS0_DRV0_STATUS);
	return true;
}

/* ---- step 7: what TrustZone does for the GPU before the GMU starts --------------------------------- */

#define GMU_CX_AO_COUNTER_L     GMU_WORD(0x1f880)
#define GMU_CX_AO_COUNTER_H     GMU_WORD(0x1f881)

#define CX_MISC_TCM_RET_CNTL    (4 * 0x039)
#define CX_MISC_SW_FUSE_VALUE   (4 * 0x400)

#define SCM_GPU_INIT_REGS       SCM_CALL(0x28, 1)
#define SCM_GPU_ALWAYS_EN_REQ   (1u << 0)
#define SCM_GPU_TSENSE_EN_REQ   (1u << 3)

static int32_t
scm_call(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third,
    uint64_t *answer)
{
	int status;

	printf("sgpu: %u: about to ask TrustZone %s: smc %#llx (%#llx, %#llx, %#llx)\n", step, what,
	    (unsigned long long)function, (unsigned long long)first, (unsigned long long)second, (unsigned long long)third);
	hold();
	status = hakios_scm_call(function, arguments, first, second, third, answer);
	printf("sgpu: %u: TrustZone returns %d, answer %#llx\n", step, status, (unsigned long long)*answer);
	return status;
}

static int32_t
scm(const char *what, uint64_t function, uint64_t first, uint64_t *answer)
{
	return scm_call(what, function, SCM_ONE_VALUE, first, 0, 0, answer);
}

static bool
step_trustzone(void)
{
	uint64_t answer = 0;
	uint32_t fuse, hz;
	int32_t result;

	if (!gmu_ready()) {
		return false;
	}
	announce("read the A750's always-on counter of the GMU, the GPU's fuse word, and whether its GMU's memories were kept");
	get(&gmu, "cx_ao_counter_h", GMU_CX_AO_COUNTER_H);
	get(&gmu, "cx_ao_counter_l", GMU_CX_AO_COUNTER_L);
	hz = counter_hz(GMU_CX_AO_COUNTER_L);
	printf("sgpu: %u: the A750's always-on counter: %u Hz, %s\n", step, hz, crystal(hz));
	get(&cx_misc, "tcm_ret_cntl", CX_MISC_TCM_RET_CNTL);
	get(&cx_misc, "sw_fuse_value", CX_MISC_SW_FUSE_VALUE);

	announce("ask TrustZone what Linux asks it first: is the call \"is this call available\" available");
	if (scm("whether it can be asked", SCM_FAST | SCM_64 | SCM_SIP | SCM_IS_CALL_AVAILABLE, SCM_SIP | SCM_IS_CALL_AVAILABLE,
	    &answer) != 0 || answer != 1) {
		printf("sgpu: %u: TrustZone does not answer the way it answers Linux: not asking it more\n", step);
		return false;
	}
	answer = 0;
	result = scm("whether it has the GPU's call (service 0x28, command 1)", SCM_64 | SCM_SIP | SCM_IS_CALL_AVAILABLE,
	    SCM_SIP | SCM_GPU_INIT_REGS, &answer);
	printf("sgpu: %u: %s\n", step, result == 0 && answer == 1 ? "it has" : "it says it has not: asking all the same, "
	    "as Linux does without asking first (a call it does not have only comes back with an error)");

	announce("ask TrustZone to program the GPU's access controlled registers and its temperature sensors', as Linux "
	    "does on an A750 before the GMU's firmware starts");
	answer = 0;
	result = scm("to program the GPU's registers", SCM_64 | SCM_SIP | SCM_GPU_INIT_REGS,
	    SCM_GPU_ALWAYS_EN_REQ | SCM_GPU_TSENSE_EN_REQ, &answer);

	announce("read again what that call is to have changed");
	fuse = get(&cx_misc, "sw_fuse_value", CX_MISC_SW_FUSE_VALUE);
	printf("sgpu: %u: this GPU may: fast blending %s, LPAC %s, ray tracing %s\n", step, fuse & 1 ? "yes" : "no",
	    fuse & 2 ? "yes" : "no", fuse & 4 ? "yes" : "no");
	get(&gmu, "cx_ao_counter_l", GMU_CX_AO_COUNTER_L);
	hz = counter_hz(GMU_CX_AO_COUNTER_L);
	printf("sgpu: %u: the A750's always-on counter now: %u Hz, %s\n", step, hz, crystal(hz));
	hz = counter_hz(GMU_ALWAYS_ON_COUNTER_L);
	printf("sgpu: %u: the older one: %u Hz, %s\n", step, hz, crystal(hz));
	if (result != 0) {
		printf("sgpu: %u: TrustZone did not do it (%d): without it Linux does not start the GMU\n", step, result);
		return false;
	}
	printf("sgpu: %u: TrustZone did what Linux asks of it here\n", step);
	return true;
}

/* ---- steps 8 and 9: the SMMU in front of the GPU ------------------------------------------------------- */

#define SMMU_IDR2               0x028
#define SMMU_IDR7               0x03c
#define SMMU_SMR_VALID          (1u << 31)

static uint32_t smmu_page, smmu_pages, smmu_contexts, smmu_matches;

static bool
smmu_ready(void)
{
	if (!gmu_ready()) {
		return false;
	}
	if (rd(gpucc.base + GPUCC_HLOS1_VOTE_GPU_SMMU_CBCR) & CBCR_OFF) {
		printf("sgpu: %u: the SMMU's clock is off: step 5\n", step);
		return false;
	}
	return true;
}

static bool
smmu_layout(void)
{
	uint32_t idr0 = get(&smmu, "idr0", SMMU_IDR0), idr1 = get(&smmu, "idr1", SMMU_IDR1);

	smmu_page = idr1 >> 31 ? 0x10000 : 0x1000;
	smmu_pages = 2u << (idr1 >> 28 & 7);
	smmu_contexts = idr1 & 0xff;
	smmu_matches = idr0 & 0xff;
	printf("sgpu: %u: SMMU: %u stream match registers, %u contexts, %u pages of %#x before the contexts' own\n", step,
	    smmu_matches, smmu_contexts, smmu_pages, smmu_page);
	if (2 * smmu_pages * smmu_page != smmu.size) {
		printf("sgpu: %u: that makes %#x of registers, the SoC file says %#x: not reading further\n", step,
		    2 * smmu_pages * smmu_page, smmu.size);
		return false;
	}
	return true;
}

static bool
step_smmu(void)
{
	uint32_t smr, unused = 0;

	if (!smmu_ready()) {
		return false;
	}
	announce("read the ID registers of the GPU's SMMU: global registers, which the hypervisor may answer for");
	if (!smmu_layout()) {
		return false;
	}
	get(&smmu, "idr2", SMMU_IDR2);
	get(&smmu, "idr7", SMMU_IDR7);
	get(&smmu, "scr0", SMMU_SCR0);
	get(&smmu, "sgfsr", SMMU_SGFSR);

	announce("read the SMMU's stream table and the kinds of its contexts, as the boot loader and hypervisor left them");
	get(&smmu, "smr 0", SMMU_SMR(0));
	get(&smmu, "s2cr 0", SMMU_S2CR(0));
	for (uint32_t i = 0; i < smmu_matches && i < 128; i++) {
		smr = peek(&smmu, SMMU_SMR(i));
		if (smr & SMMU_SMR_VALID) {
			printf("sgpu: %u: stream match %u: smr %#x (stream %#x, mask %#x), s2cr %#x\n", step, i, smr, smr & 0xffff,
			    smr >> 16 & 0x7fff, peek(&smmu, SMMU_S2CR(i)));
		} else {
			unused++;
		}
	}
	printf("sgpu: %u: %u stream match registers unused\n", step, unused);
	get(&smmu, "cbar 0", smmu_page + SMMU_CBAR(0));
	for (uint32_t i = 0; i < smmu_contexts && i < 32; i += 4) {
		printf("sgpu: %u: cbar %u-%u: %#x %#x %#x %#x\n", step, i, i + 3, peek(&smmu, smmu_page + SMMU_CBAR(i)),
		    i + 1 < smmu_contexts ? peek(&smmu, smmu_page + SMMU_CBAR(i + 1)) : 0,
		    i + 2 < smmu_contexts ? peek(&smmu, smmu_page + SMMU_CBAR(i + 2)) : 0,
		    i + 3 < smmu_contexts ? peek(&smmu, smmu_page + SMMU_CBAR(i + 3)) : 0);
	}
	return true;
}

static bool
step_smmu_context(void)
{
	uint32_t context;

	if (!smmu_ready()) {
		return false;
	}
	announce("read translation context 0 of the SMMU: registers of the hardware itself, not the hypervisor's");
	if (!smmu_layout()) {
		return false;
	}
	context = smmu_pages * smmu_page;
	get(&smmu, "cb0 sctlr", context + SMMU_CB_SCTLR);
	get(&smmu, "cb0 ttbr0, low", context + SMMU_CB_TTBR0);
	get(&smmu, "cb0 ttbr0, high", context + SMMU_CB_TTBR0 + 4);
	get(&smmu, "cb0 ttbr1, high", context + SMMU_CB_TTBR1 + 4);
	get(&smmu, "cb0 tcr", context + SMMU_CB_TCR);
	get(&smmu, "cb0 fsr", context + SMMU_CB_FSR);
	return true;
}

/* ---- step 10: the GMU's memory -------------------------------------------------------------------------- */

#define GMU_DTCM                GMU_WORD(0x1c400)
#define GMU_FW_RUNNING          0xbabeface

static bool
step_gmu_memory(void)
{
	static const uint32_t pattern[2] = { 0x600d0001, 0x0a110002 };
	uint32_t was[2], back[2];

	if (!gmu_ready()) {
		return false;
	}
	announce("hold the GMU's processor in reset, write two words into its data memory, read them back");
	if (get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT) == GMU_FW_RUNNING) {
		printf("sgpu: %u: firmware is running in the GMU: leaving its memory alone\n", step);
		return false;
	}
	if (get(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET) != 1) {
		put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
		get(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET);
	}
	for (int i = 0; i < 2; i++) {
		was[i] = get(&gmu, "dtcm", GMU_DTCM + 4 * (uint32_t)i);
	}
	for (int i = 0; i < 2; i++) {
		put(&gmu, "dtcm", GMU_DTCM + 4 * (uint32_t)i, pattern[i]);
	}
	for (int i = 0; i < 2; i++) {
		back[i] = get(&gmu, "dtcm", GMU_DTCM + 4 * (uint32_t)i);
	}
	for (int i = 0; i < 2; i++) {
		put(&gmu, "dtcm", GMU_DTCM + 4 * (uint32_t)i, was[i]);
	}
	printf("sgpu: %u: the GMU's memory %s\n", step, back[0] == pattern[0] && back[1] == pattern[1] ?
	    "TAKES WHAT IS WRITTEN: its firmware can be loaded" : "does not hold what was written");
	return back[0] == pattern[0] && back[1] == pattern[1];
}

/* ---- helpers for what follows --------------------------------------------------------------------------- */

static void
settle(void)
{
	hakios_barrier();
}

static void
to_memory(vm_offset_t start, vm_size_t size)
{
	hakios_cache_flush(start, start + size);
	hakios_barrier();
}

static bool
wait_for(struct block *b, uint32_t offset, uint32_t mask, uint32_t value, uint32_t ms)
{
	if (!need(b)) {
		return false;
	}
	for (uint32_t i = 0; i < ms * 10; i++) {
		if ((rd(b->base + offset) & mask) == value) {
			return true;
		}
		sleep_us(100);
	}
	return (rd(b->base + offset) & mask) == value;
}

extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

static const uint8_t *
image_file(const char *directory, const char *name, uint64_t *size)
{
	int disk = -1;
	const uint8_t *data = hakios_image_file(directory, name, size, &disk);

	if (data != NULL) {
		printf("sgpu: %u: %s/%s: %llu bytes in the image of /dev/md%d\n", step, directory, name,
		    (unsigned long long)*size, disk);
		return data;
	}
	printf("sgpu: %u: no %s/%s in the small image\n", step, directory, name);
	return NULL;
}

/* ---- memory the GPU block reaches ------------------------------------------------------------------- */

#define PTE_TABLE               3ull
#define PTE_PAGE                3ull
#define PTE_UNPRIVILEGED        (1ull << 6)
#define PTE_SHARED              (2ull << 8)
#define PTE_ACCESSED            (1ull << 10)
#define PTE_NOT_GLOBAL          (1ull << 11)
#define PTE_ADDRESS             0x0000fffffffff000ull
#define PTE_GMU                 (PTE_SHARED | PTE_ACCESSED | PTE_NOT_GLOBAL)

#define SMMU_S2CR_FAULT         (2u << 16)
#define SMMU_STREAM_MASK        0x0u
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 12)

#define SPACE_TABLES            2048

struct gpu_space {
	const char *name;
	uint32_t context;
	uint32_t control;
	uint32_t table_count;
	uint64_t *root;
	struct {
		uint64_t phys;
		uint64_t *table;
		bool changed;
	} tables[SPACE_TABLES];
	uint64_t *last_entry, *last_table;
	uint32_t last_changed;
};

static uint64_t *
space_new_table(struct gpu_space *space)
{
	static vm_offset_t spare;
	static unsigned spare_left;
	uint64_t *table;

	if (space->table_count == SPACE_TABLES) {
		return NULL;
	}
	if (spare_left == 0) {
		if (kmem_alloc(kernel_map, &spare, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
		    KERN_SUCCESS) {
			return NULL;
		}
		spare_left = PAGE_SIZE / 4096;
	}
	table = (uint64_t *)(spare + PAGE_SIZE - 4096 * spare_left--);
	space->tables[space->table_count].phys = kvtophys((vm_offset_t)table);
	space->tables[space->table_count].changed = true;
	space->tables[space->table_count++].table = table;
	return table;
}

static void
space_changed(struct gpu_space *space, const uint64_t *entry)
{
	if ((uintptr_t)entry - (uintptr_t)space->tables[space->last_changed].table < 4096) {
		space->tables[space->last_changed].changed = true;
		return;
	}
	for (uint32_t i = space->table_count; i-- > 0;) {
		if ((uintptr_t)entry - (uintptr_t)space->tables[i].table < 4096) {
			space->tables[i].changed = true;
			space->last_changed = i;
			return;
		}
	}
}

static void
space_commit(struct gpu_space *space)
{
	for (uint32_t i = 0; i < space->table_count; i++) {
		if (space->tables[i].changed) {
			to_memory((vm_offset_t)space->tables[i].table, 4096);
			space->tables[i].changed = false;
		}
	}
}

static uint64_t *
space_next(struct gpu_space *space, uint64_t *entry, bool make)
{
	uint64_t *table;

	if (*entry & 1) {
		for (uint32_t i = 0; i < space->table_count; i++) {
			if (space->tables[i].phys == (*entry & PTE_ADDRESS)) {
				return space->tables[i].table;
			}
		}
		return NULL;
	}
	if (!make) {
		return NULL;
	}
	table = space_new_table(space);
	if (table != NULL) {
		*entry = kvtophys((vm_offset_t)table) | PTE_TABLE;
		space_changed(space, entry);
	}
	return table;
}

static bool
space_map(struct gpu_space *space, uint64_t address, uint64_t phys, uint64_t attributes)
{
	uint64_t *level2, *level3;
	bool make = phys != 0 || attributes != 0;

	if (address >> 39 || phys >> 36) {
		return false;
	}
	if (space->root == NULL) {
		if (!make) {
			return true;
		}
		if ((space->root = space_new_table(space)) == NULL) {
			return false;
		}
	}
	level2 = space_next(space, &space->root[address >> 30 & 0x1ff], make);
	level3 = level2 == NULL ? NULL : space_next(space, &level2[address >> 21 & 0x1ff], make);
	if (level3 == NULL) {
		return !make;
	}
	level3[address >> 12 & 0x1ff] = make ? phys | attributes | PTE_PAGE : 0;
	if (level3 != space->last_table) {
		space->last_table = level3;
		space_changed(space, level3);
	}
	return true;
}

struct gpu_block {
	uint64_t address;
	uint32_t size;
	vm_offset_t memory;
};

static bool
block_new(struct gpu_space *space, struct gpu_block *block, uint64_t address, uint32_t size, uint64_t attributes)
{
	block->address = address;
	block->size = (size + 4095) & ~4095u;
	if (kmem_alloc(kernel_map, &block->memory, round_page(block->size), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("sgpu: %u: no %#x bytes of memory\n", step, block->size);
		return false;
	}
	for (uint32_t offset = 0; offset < block->size; offset += 4096) {
		if (!space_map(space, address + offset, kvtophys(block->memory + offset), attributes)) {
			printf("sgpu: %u: cannot map %#llx for %s\n", step, (unsigned long long)(address + offset), space->name);
			return false;
		}
	}
	to_memory(block->memory, block->size);
	printf("sgpu: %u: %s sees %#llx..%#llx in memory of ours (from %#llx)\n", step, space->name,
	    (unsigned long long)address, (unsigned long long)(address + block->size - 1),
	    (unsigned long long)kvtophys(block->memory));
	return true;
}

static vm_offset_t
block_uncached(const struct gpu_block *block)
{
	uint64_t phys = kvtophys(block->memory);

	for (uint32_t offset = 0; offset < block->size; offset += 4096) {
		if (kvtophys(block->memory + offset) != phys + offset) {
			return 0;
		}
	}
	return ml_io_map_wcomb(phys, block->size);
}

static uint32_t
smmu_context(const struct gpu_space *space)
{
	return (smmu_pages + space->context) * smmu_page;
}

static bool
space_faulted(const struct gpu_space *space)
{
	uint32_t context = smmu_context(space), status = rd(smmu.base + context + SMMU_CB_FSR);

	if ((status & SMMU_FSR_ALL) == 0) {
		return false;
	}
	printf("sgpu: %u: THE SMMU REFUSED %s: status %#x, address %#llx, syndrome %#x, syndrome1 %#x\n", step, space->name, status,
	    (unsigned long long)((uint64_t)rd(smmu.base + context + SMMU_CB_FAR + 4) << 32 | rd(smmu.base + context + SMMU_CB_FAR)),
	    rd(smmu.base + context + SMMU_CB_FSYNR0), rd(smmu.base + context + SMMU_CB_FSYNR1));
	return true;
}

static bool
space_on(struct gpu_space *space, uint32_t match, uint32_t stream)
{
	uint32_t context = smmu_context(space);
	uint64_t root = space->tables[0].phys | (uint64_t)space->context << 48;

	space_commit(space);
	put(&smmu, "cb sctlr", context + SMMU_CB_SCTLR, 0);
	put(&smmu, "cba2r", smmu_page + SMMU_CBA2R(space->context), SMMU_CBA2R_64_BIT);
	put(&smmu, "cbar", smmu_page + SMMU_CBAR(space->context), SMMU_CBAR_STAGE_1);
	put(&smmu, "cb tcr2", context + SMMU_CB_TCR2, SMMU_TCR2);
	put(&smmu, "cb tcr", context + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	put(&smmu, "cb ttbr0, low", context + SMMU_CB_TTBR0, (uint32_t)root);
	put(&smmu, "cb ttbr0, high", context + SMMU_CB_TTBR0 + 4, (uint32_t)(root >> 32));
	put(&smmu, "cb ttbr1, low", context + SMMU_CB_TTBR1, 0);
	put(&smmu, "cb ttbr1, high", context + SMMU_CB_TTBR1 + 4, 0);
	put(&smmu, "cb mair0", context + SMMU_CB_MAIR0, SMMU_MAIR0);
	put(&smmu, "cb mair1", context + SMMU_CB_MAIR1, 0);
	put(&smmu, "cb fsr", context + SMMU_CB_FSR, SMMU_FSR_ALL);
	put(&smmu, "cb tlbiasid", context + SMMU_CB_TLBIASID, space->context);
	put(&smmu, "cb tlbsync", context + SMMU_CB_TLBSYNC, 1);
	if (!wait_for(&smmu, context + SMMU_CB_TLBSTATUS, 1, 0, 100)) {
		printf("sgpu: %u: the SMMU does not finish forgetting old translations (%#x)\n", step,
		    rd(smmu.base + context + SMMU_CB_TLBSTATUS));
		return false;
	}
	put(&smmu, "cb sctlr", context + SMMU_CB_SCTLR, SMMU_SCTLR_ON | space->control);
	put(&smmu, "s2cr", SMMU_S2CR(match), space->context);
	put(&smmu, "smr", SMMU_SMR(match), SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream);
	if (get(&smmu, "smr", SMMU_SMR(match)) != (SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream) ||
	    (get(&smmu, "s2cr", SMMU_S2CR(match)) & 0x300ff) != space->context ||
	    (get(&smmu, "cbar", smmu_page + SMMU_CBAR(space->context)) & 0x30000) != (SMMU_CBAR_STAGE_1 & 0x30000) ||
	    !(get(&smmu, "cb sctlr", context + SMMU_CB_SCTLR) & 1) ||
	    get(&smmu, "cb ttbr0, low", context + SMMU_CB_TTBR0) != (uint32_t)root ||
	    get(&smmu, "cb ttbr0, high", context + SMMU_CB_TTBR0 + 4) != (uint32_t)(root >> 32)) {
		printf("sgpu: %u: the SMMU did not take what was written: stream %u is not going through context %u\n", step,
		    stream, space->context);
		return false;
	}
	get(&smmu, "cb tcr", context + SMMU_CB_TCR);
	get(&smmu, "cb fsr", context + SMMU_CB_FSR);
	get(&smmu, "sgfsr", SMMU_SGFSR);
	printf("sgpu: %u: stream %u goes through context %u: %s reaches our memory\n", step, stream, space->context, space->name);
	return true;
}

static void
space_off(struct gpu_space *space, uint32_t match)
{
	wr(smmu.base + SMMU_SMR(match), 0);
	wr(smmu.base + SMMU_S2CR(match), SMMU_S2CR_FAULT);
	wr(smmu.base + smmu_context(space) + SMMU_CB_SCTLR, 0);
}

/* ---- step 11: memory for the GMU ------------------------------------------------------------------------ */

#define GMU_ITCM_ADDRESS        0x00000000u
#define GMU_DTCM_ADDRESS        0x10004000u
#define GMU_TCM_SIZE            0x4000u
#define GMU_UNCACHED            0x60000000u
#define GMU_UNCACHED_END        0x80000000u
#define GMU_LOG_SIZE            0x4000u
#define GMU_HFI_SIZE            0x4000u
#define GMU_STREAM              5
#define GMU_MATCH               1
#define GMU_REGIONS             16
#define GMU_REGION_MOST         0x1000000u

struct gmu_firmware_block {
	uint32_t address, size, type, value;
};
#define GMU_BLOCK_NEEDS         1
#define GMU_BLOCK_NEEDS_KEPT    7

static struct gpu_space gmu_space = { .name = "the GMU", .context = 1 };
static struct gpu_block gmu_regions[GMU_REGIONS], gmu_log, gmu_hfi;
static unsigned gmu_region_count;
static const uint8_t *gmu_firmware;
static uint64_t gmu_firmware_size;
static bool gmu_space_is_on, gmu_runs, rscc_set_up, tcm_retained, hfi_up, gmu_started, core_asked;
static bool core_is_on, core_space_is_on, core_runs, zap_is_loaded;

static bool
in_tcm(uint32_t address, uint32_t size)
{
	return (address - GMU_ITCM_ADDRESS < GMU_TCM_SIZE && address - GMU_ITCM_ADDRESS + size <= GMU_TCM_SIZE) ||
	       (address - GMU_DTCM_ADDRESS < GMU_TCM_SIZE && address - GMU_DTCM_ADDRESS + size <= GMU_TCM_SIZE);
}

static int
gmu_region(uint64_t address, uint64_t size)
{
	for (unsigned i = 0; i < gmu_region_count; i++) {
		const struct gpu_block *r = &gmu_regions[i];

		if (address >= r->address && address + size <= r->address + r->size) {
			return (int)i;
		}
		if (address < r->address + r->size && address + size > r->address) {
			return -2;
		}
	}
	return -1;
}

static bool
gmu_region_new(uint32_t address, uint32_t size, const char *why)
{
	uint32_t start = address & ~4095u, end = (address + size + 4095) & ~4095u;

	if (gmu_region(start, end - start) == -2 || gmu_region_count == GMU_REGIONS || end - start > GMU_REGION_MOST) {
		printf("sgpu: %u: cannot make %#x..%#x (%s): it overlaps another, is too big, or there are too many\n", step,
		    start, end - 1, why);
		return false;
	}
	printf("sgpu: %u: %#x..%#x: %s\n", step, start, end - 1, why);
	return block_new(&gmu_space, &gmu_regions[gmu_region_count++], start, end - start, PTE_GMU);
}

static uint32_t
gmu_free(uint32_t size)
{
	for (uint32_t at = GMU_UNCACHED; at + size <= GMU_UNCACHED_END; at += 0x4000) {
		if (gmu_region(at, size) == -1 && (gmu_log.size == 0 || at + size <= gmu_log.address ||
		    at >= gmu_log.address + gmu_log.size)) {
			return at;
		}
	}
	return 0;
}

static bool
gmu_firmware_next(uint64_t *at, struct gmu_firmware_block *block, const uint8_t **data)
{
	if (*at + sizeof(*block) > gmu_firmware_size) {
		return false;
	}
	memcpy(block, gmu_firmware + *at, sizeof(*block));
	*data = gmu_firmware + *at + sizeof(*block);
	*at += sizeof(*block) + block->size;
	return *at <= gmu_firmware_size;
}

static bool
step_gmu_space(void)
{
	static const char *const kinds[8] = { "data", "needs", "core version", "core dev version", "power version",
		                              "power dev version", "HFI version", "needs, kept" };
	struct gmu_firmware_block block;
	const uint8_t *data;
	uint64_t at = 0;
	unsigned count = 0;
	uint32_t log, hfi_at;

	if (!smmu_ready()) {
		return false;
	}
	announce("find the GMU's firmware, fw/gmu_gen70900.bin, in the small image, and list its blocks");
	gmu_firmware = image_file("fw", "gmu_gen70900.bin", &gmu_firmware_size);
	if (gmu_firmware == NULL) {
		return false;
	}
	while (gmu_firmware_next(&at, &block, &data)) {
		printf("sgpu: %u: block %u: at %#x, %#x bytes, %s (%#x), value %#x%s\n", step, count++, block.address, block.size,
		    block.size != 0 ? "data" : block.type < 8 ? kinds[block.type] : "?", block.type, block.value, block.size == 0 ? "" :
		    in_tcm(block.address, block.size) ? ": into the GMU's own memory" : ": into memory of ours");
	}
	if (at != gmu_firmware_size) {
		printf("sgpu: %u: the file does not end with a whole block (%llu of %llu bytes): not that kind of file\n", step,
		    (unsigned long long)at, (unsigned long long)gmu_firmware_size);
		return false;
	}

	announce("make the memory the firmware asks for, what its blocks outside the GMU's own memories need, a log and the "
	    "message page");
	for (at = 0; gmu_firmware_next(&at, &block, &data);) {
		if (block.size == 0 && (block.type == GMU_BLOCK_NEEDS || block.type == GMU_BLOCK_NEEDS_KEPT) && block.value != 0 &&
		    !in_tcm(block.address, block.value) && block.address < GMU_UNCACHED_END &&
		    gmu_region(block.address, block.value) == -1 &&
		    !gmu_region_new(block.address, block.value, "the firmware asks for it")) {
			return false;
		}
	}
	for (at = 0; gmu_firmware_next(&at, &block, &data);) {
		if (block.size != 0 && !in_tcm(block.address, block.size) && gmu_region(block.address, block.size) == -1 &&
		    !gmu_region_new(block.address, block.size, "for a block of the firmware, which asks for nothing there")) {
			return false;
		}
	}
	log = gmu_free(GMU_LOG_SIZE);
	if (log == 0 || !block_new(&gmu_space, &gmu_log, log, GMU_LOG_SIZE, PTE_GMU | PTE_UNPRIVILEGED)) {
		return false;
	}
	hfi_at = gmu_free(GMU_HFI_SIZE);
	if (hfi_at == 0 || !block_new(&gmu_space, &gmu_hfi, hfi_at, GMU_HFI_SIZE, PTE_GMU | PTE_UNPRIVILEGED)) {
		return false;
	}
	printf("sgpu: %u: %u regions for the firmware, the log at %#llx, the messages at %#llx; %u page tables\n", step,
	    gmu_region_count, (unsigned long long)gmu_log.address, (unsigned long long)gmu_hfi.address, gmu_space.table_count);

	announce("give the SMMU's context 1 these tables and send the GMU's requests (stream 5) through it");
	if (!smmu_layout()) {
		return false;
	}
	gmu_space_is_on = true;
	return space_on(&gmu_space, GMU_MATCH, GMU_STREAM);
}

/* ---- step 12: the GMU's firmware ----------------------------------------------------------------------- */

#define GMU_ITCM                GMU_WORD(0x1b400)
#define GMU_CORE_FW_VERSION     GMU_WORD(0x1d3f8)

static bool
step_gmu_firmware(void)
{
	struct gmu_firmware_block block;
	const uint8_t *data;
	uint32_t wrong = 0, words = 0, version;
	uint64_t at;

	if (!gmu_ready() || !gmu_space_is_on) {
		return false;
	}
	announce("keep the GMU's own memories through a collapse, as Linux does before loading (cx_misc tcm_ret_cntl)");
	tcm_retained = true;
	put(&cx_misc, "tcm_ret_cntl", CX_MISC_TCM_RET_CNTL, 1);
	get(&cx_misc, "tcm_ret_cntl", CX_MISC_TCM_RET_CNTL);

	announce("load the GMU's firmware: into its own code and data memory, the rest into the memory of step 11");
	if (get(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET) != 1) {
		put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
	}
	for (int pass = 0; pass < 2; pass++) {
		for (at = 0; gmu_firmware_next(&at, &block, &data);) {
			if (block.size == 0) {
				continue;
			}
			if (in_tcm(block.address, block.size)) {
				uint32_t registers = block.address < GMU_DTCM_ADDRESS ? GMU_ITCM + block.address - GMU_ITCM_ADDRESS :
				    GMU_DTCM + block.address - GMU_DTCM_ADDRESS;

				for (uint32_t offset = 0; offset + 4 <= block.size; offset += 4) {
					uint32_t word;

					memcpy(&word, data + offset, sizeof(word));
					if (pass == 0) {
						wr(gmu.base + registers + offset, word);
						words++;
					} else if (rd(gmu.base + registers + offset) != word) {
						wrong++;
					}
				}
			} else if (pass == 0) {
				int r = gmu_region(block.address, block.size);

				if (r < 0) {
					printf("sgpu: %u: no memory for the block at %#x\n", step, block.address);
					return false;
				}
				memcpy((void *)(gmu_regions[r].memory + (block.address - gmu_regions[r].address)), data, block.size);
				to_memory(gmu_regions[r].memory, gmu_regions[r].size);
			}
		}
		settle();
	}
	if (wrong) {
		printf("sgpu: %u: %u of %u words of the GMU's own memory do not read back as written\n", step, wrong, words);
		return false;
	}
	version = get(&gmu, "core_fw_version", GMU_CORE_FW_VERSION);
	printf("sgpu: %u: THE GMU'S FIRMWARE IS LOADED (%u words through its registers, read back right): version %u.%u.%u\n",
	    step, words, version >> 28, version >> 16 & 0xfff, version & 0xffff);
	return true;
}

/* ---- step 13: the GMU's channel to RPMh ---------------------------------------------------------------- */

#define PDC_GPU_ENABLE_PDC      (4 * 0x1140)
#define PDC_GPU_SEQ_START_ADDR  (4 * 0x1148)
#define RSCC_PDC_SEQ_START_ADDR (4 * 0x008)
#define RSCC_PDC_MATCH_VALUE_LO (4 * 0x009)
#define RSCC_PDC_MATCH_VALUE_HI (4 * 0x00a)
#define RSCC_HIDDEN_TCS_CMD0_ADDR (4 * 0x00d)
#define RSCC_HIDDEN_TCS_CMD0_DATA (4 * 0x00e)
#define RSCC_OVERRIDE_START_ADDR (4 * 0x100)
#define RSCC_ASLEEP             (1u << 16)

static bool
step_rpmh(void)
{
	static const uint32_t sequence[5] = { 0xeaaae5a0, 0xe1a1ebab, 0xa2e0a581, 0xecac82e2, 0x0020edad };

	if (!gmu_ready()) {
		return false;
	}
	announce("read the GPU's PDC as AOP left it");
	get(&pdc, "gpu_enable_pdc", PDC_GPU_ENABLE_PDC);
	get(&pdc, "gpu_seq_start_addr", PDC_GPU_SEQ_START_ADDR);

	announce("program the GMU's RSC: its handshake with the PDC and its sequencer for sleep and wakeup");
	rscc_set_up = true;
	put(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0, 1u << 24);
	put(&rscc, "pdc_slave_id_drv0", RSCC_PDC_SLAVE_ID_DRV0, 1);
	put(&rscc, "hidden_tcs_cmd0_data", RSCC_HIDDEN_TCS_CMD0_DATA, 0);
	put(&rscc, "hidden_tcs_cmd0_addr", RSCC_HIDDEN_TCS_CMD0_ADDR, 0);
	put(&rscc, "hidden_tcs_cmd1_data", RSCC_HIDDEN_TCS_CMD0_DATA + 8, 0);
	put(&rscc, "hidden_tcs_cmd1_addr", RSCC_HIDDEN_TCS_CMD0_ADDR + 8, 0);
	put(&rscc, "hidden_tcs_cmd2_data", RSCC_HIDDEN_TCS_CMD0_DATA + 16, 0x80000021);
	put(&rscc, "hidden_tcs_cmd2_addr", RSCC_HIDDEN_TCS_CMD0_ADDR + 16, 0);
	put(&rscc, "override_start_addr", RSCC_OVERRIDE_START_ADDR, 0);
	put(&rscc, "pdc_seq_start_addr", RSCC_PDC_SEQ_START_ADDR, 0x4520);
	put(&rscc, "pdc_match_value_lo", RSCC_PDC_MATCH_VALUE_LO, 0x4510);
	put(&rscc, "pdc_match_value_hi", RSCC_PDC_MATCH_VALUE_HI, 0x4514);
	for (int i = 0; i < 5; i++) {
		put(&rscc, "seq_mem_drv0", RSCC_SEQ_MEM_0_DRV0_A7 + 4 * (uint32_t)i, sequence[i]);
	}
	for (int i = 0; i < 5; i++) {
		if (get(&rscc, "seq_mem_drv0", RSCC_SEQ_MEM_0_DRV0_A7 + 4 * (uint32_t)i) != sequence[i]) {
			printf("sgpu: %u: the RSC's sequencer does not keep its program\n", step);
			return false;
		}
	}

	announce("start the GPU's PDC (its program is AOP's on the A7xx)");
	put(&pdc, "gpu_seq_start_addr", PDC_GPU_SEQ_START_ADDR, 0);
	put(&pdc, "gpu_enable_pdc", PDC_GPU_ENABLE_PDC, 0x80000001);
	settle();
	get(&pdc, "gpu_enable_pdc", PDC_GPU_ENABLE_PDC);
	get(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0);
	get(&rscc, "seq_busy_drv0", RSCC_SEQ_BUSY_DRV0);
	printf("sgpu: %u: the GMU's channel to RPMh is set up\n", step);
	return true;
}

/* ---- step 14: start the GMU ---------------------------------------------------------------------------- */

#define GMU_ICACHE_CONFIG       GMU_WORD(0x1f400)
#define GMU_DCACHE_CONFIG       GMU_WORD(0x1f401)
#define GMU_SYS_BUS_CONFIG      GMU_WORD(0x1f40f)
#define GMU_CX_FAL_INTF         GMU_WORD(0x1f8f0)
#define GMU_CX_FALNEXT_INTF     GMU_WORD(0x1f8f1)
#define GMU_HFI_QTBL_INFO       GMU_WORD(0x1f984)
#define GMU_HFI_QTBL_ADDR       GMU_WORD(0x1f985)
#define GMU_HFI_CTRL_INIT       GMU_WORD(0x1f986)
#define GMU_GMU2HOST_INTR_CLR   GMU_WORD(0x1f991)
#define GMU_GMU2HOST_INTR_INFO  GMU_WORD(0x1f992)
#define GMU_GENERAL_8           GMU_WORD(0x1f9cd)
#define GMU_GENERAL_9           GMU_WORD(0x1f9ce)
#define GMU_GENERAL_10          GMU_WORD(0x1f9cf)
#define GMU_RSCC_CONTROL_REQ    GMU_WORD(0x23b07)
#define GMU_AHB_FENCE_RANGE_0   GMU_WORD(0x23b11)
#define GBIF_QSB_SIDE(n)        (4 * (0x03 + (n)))
#define GMU_CHIP                0x7090100
#define GMU_OLD_FIRMWARE        0x20010004
#define GMU_STARTED_MASK        0x1ff
#define GMU_STARTED             0x100

struct hfi_queue {
	uint32_t status, start, type, words, message_words, unused[5], read, write;
};
struct hfi_table {
	uint32_t version, words, first_queue, queue_words, queues, active_queues;
	struct hfi_queue queue[17];
};
#define HFI_QUEUES              3
#define HFI_QUEUE_WORDS         1024
#define HFI_QUEUE_AT(n)         (((uint32_t)sizeof(struct hfi_table) + 15) / 16 * 16 + 4096 * (n))

static volatile struct hfi_table *hfi;

static void
gmu_post_mortem(void)
{
	const volatile uint32_t *log = (const volatile uint32_t *)gmu_log.memory;

	to_memory(gmu_log.memory, gmu_log.size);
	printf("sgpu: %u: the GMU's log, written up to %#x; its first words:\n", step, rd(gmu.base + GMU_GENERAL_9));
	for (uint32_t i = 0; i < 64; i += 8) {
		printf("sgpu: %u:   %x %x %x %x %x %x %x %x\n", step, log[i], log[i + 1], log[i + 2], log[i + 3], log[i + 4],
		    log[i + 5], log[i + 6], log[i + 7]);
	}
	get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT);
	get(&gmu, "gmu2host_intr_info", GMU_GMU2HOST_INTR_INFO);
	get(&gmu, "ao_host_interrupt_status", GMU_AO_HOST_INTERRUPT_STATUS);
	get(&gmu, "ahb_fence_status", GMU_AHB_FENCE_STATUS);
	get(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0);
	get(&rscc, "seq_busy_drv0", RSCC_SEQ_BUSY_DRV0);
	get(&gbif, "halt", GBIF_HALT);
	get(&gbif, "halt_ack", GBIF_HALT_ACK);
	get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
	space_faulted(&gmu_space);
}

static bool
step_gmu_start(void)
{
	static const uint8_t priority[HFI_QUEUES] = { 10, 10, 40 };
	uint32_t result = 0, mask, started;

	if (!gmu_ready() || !gmu_space_is_on || !rscc_set_up) {
		return false;
	}
	hfi = (volatile struct hfi_table *)block_uncached(&gmu_hfi);
	if (hfi == NULL) {
		printf("sgpu: %u: the message page is not in one piece\n", step);
		return false;
	}
	hfi->version = 0;
	hfi->words = sizeof(struct hfi_table) / 4;
	hfi->first_queue = 6;
	hfi->queue_words = sizeof(struct hfi_queue) / 4;
	hfi->queues = hfi->active_queues = HFI_QUEUES;
	for (unsigned i = 0; i < HFI_QUEUES; i++) {
		hfi->queue[i].start = (uint32_t)gmu_hfi.address + HFI_QUEUE_AT(i);
		hfi->queue[i].type = i | (uint32_t)priority[i] << 8;
		hfi->queue[i].words = HFI_QUEUE_WORDS;
		hfi->queue[i].read = hfi->queue[i].write = 0;
		hfi->queue[i].status = 1;
	}
	settle();

	announce("tell the GMU where things are, by its registers: the message table, the log, which GPU this is");
	if (get(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET) != 1) {
		printf("sgpu: %u: the GMU's processor is not held in reset: not configuring it while it runs\n", step);
		return false;
	}
	put(&gmu, "cx_falnext_intf", GMU_CX_FALNEXT_INTF, 1);
	put(&gmu, "cx_fal_intf", GMU_CX_FAL_INTF, 1);
	if (get(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0) & RSCC_ASLEEP) {
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 2);
		if (!wait_for(&gmu, GMU_RSCC_CONTROL_ACK, 2, 2, 10) || !wait_for(&rscc, RSCC_SEQ_BUSY_DRV0, ~0u, 0, 10)) {
			printf("sgpu: %u: the GMU's RSC does not wake\n", step);
		}
		put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 0);
	}
	put(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT, 0);
	put(&gmu, "cm3_boot_config", GMU_CM3_BOOT_CONFIG, 2);
	put(&gmu, "hfi_qtbl_addr", GMU_HFI_QTBL_ADDR, (uint32_t)gmu_hfi.address);
	put(&gmu, "hfi_qtbl_info", GMU_HFI_QTBL_INFO, 1);
	put(&gmu, "ahb_fence_range_0", GMU_AHB_FENCE_RANGE_0, 1u << 31 | 0x32u << 18 | 0x8a0);
	put(&gmu, "cm3_cfg", GMU_CM3_CFG, 0x4052);
	put(&gmu, "general_10", GMU_GENERAL_10, GMU_CHIP);
	put(&gmu, "general_8", GMU_GENERAL_8, ((uint32_t)gmu_log.address & ~4095u) | (GMU_LOG_SIZE / 4096 - 1));
	for (uint32_t i = 0; i < 4; i++) {
		put(&gbif, "qsb_side", GBIF_QSB_SIDE(i), 0x00071620);
	}
	put(&gbif, "halt", GBIF_HALT, 0);
	get(&gbif, "halt_ack", GBIF_HALT_ACK);
	put(&gmu, "sys_bus_config", GMU_SYS_BUS_CONFIG, 1);
	put(&gmu, "icache_config", GMU_ICACHE_CONFIG, 1);
	put(&gmu, "dcache_config", GMU_DCACHE_CONFIG, 1);
	put(&gmu, "gmu2host_intr_clr", GMU_GMU2HOST_INTR_CLR, 0xffffffff);

	announce("let the GMU's processor out of reset, and wait for its firmware to say it is up");
	if (rd(gmu.base + GMU_CORE_FW_VERSION) <= GMU_OLD_FIRMWARE) {
		mask = 0xffffffff;
		started = GMU_FW_RUNNING;
	} else {
		mask = GMU_STARTED_MASK;
		started = GMU_STARTED;
	}
	put(&gmu, "general_9", GMU_GENERAL_9, 0);
	gmu_runs = true;
	put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 0);
	for (int i = 0; i < 1000 && (result & mask) != started; i++) {
		sleep_us(100);
		result = rd(gmu.base + GMU_CM3_FW_INIT_RESULT);
	}
	get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT);
	get(&gmu, "gmu2host_intr_info", GMU_GMU2HOST_INTR_INFO);
	get(&gmu, "ao_host_interrupt_status", GMU_AO_HOST_INTERRUPT_STATUS);
	get(&gmu, "hfi_ctrl_status", GMU_HFI_CTRL_STATUS);
	if (space_faulted(&gmu_space) || (result & mask) != started) {
		printf("sgpu: %u: the GMU's firmware does not come up (%#x, waiting for %#x in %#x)\n", step, result, started, mask);
		gmu_post_mortem();
		return false;
	}
	printf("sgpu: %u: THE GMU'S FIRMWARE RUNS\n", step);
	return true;
}

/* ---- step 15: the GMU's message queues ---------------------------------------------------------------- */

static bool
step_hfi_start(void)
{
	if (!gmu_ready() || !gmu_runs) {
		return false;
	}
	announce("ask the GMU to take up its message queues (a6xx_gmu_hfi_start)");
	put(&gmu, "hfi_ctrl_init", GMU_HFI_CTRL_INIT, 1);
	wait_for(&gmu, GMU_HFI_CTRL_STATUS, 1, 1, 10);
	if (!(get(&gmu, "hfi_ctrl_status", GMU_HFI_CTRL_STATUS) & 1)) {
		printf("sgpu: %u: the GMU does not take up its queues\n", step);
		gmu_post_mortem();
		return false;
	}
	for (unsigned i = 0; i < HFI_QUEUES; i++) {
		printf("sgpu: %u: queue %u: status %u, at %#x, read %u, write %u\n", step, i, hfi->queue[i].status,
		    hfi->queue[i].start, hfi->queue[i].read, hfi->queue[i].write);
	}
	get(&gmu, "hfi_version_info", GMU_HFI_VERSION_INFO);
	get(&gmu, "gmu2host_intr_info", GMU_GMU2HOST_INTR_INFO);
	space_faulted(&gmu_space);
	hfi_up = true;
	printf("sgpu: %u: THE GMU HAS TAKEN UP ITS MESSAGE QUEUES\n", step);
	return true;
}

/* ---- step 16: the first messages to the GMU ---------------------------------------------------------- */

#define HFI_BW_TABLE            3
#define HFI_PERF_TABLE          4
#define HFI_START               10
#define HFI_CORE_FW_START       14
#define HFI_GX_BW_PERF_VOTE     30
#define HFI_PREPARE_SLUMBER     33
#define HFI_ERROR               100
#define HFI_ACK                 126
#define HFI_ANSWER              1
#define GMU_HOST2GMU_INTR_SET   GMU_WORD(0x1f994)
#define GMU_AO_AHB_FENCE_CTRL   GMU_WORD(0x23b10)
#define GMU_POWER_COUNTER_ENABLE GMU_WORD(0x1f840)

struct hfi_perf_table {
	uint32_t header, gpu_levels, gmu_levels;
	struct {
		uint32_t vote, acd, khz;
	} gpu[16];
	struct {
		uint32_t vote, khz;
	} gmu[4];
};
struct hfi_bw_table {
	uint32_t header, levels, cnoc_commands, ddr_commands, cnoc_wait, ddr_wait;
	uint32_t cnoc_address[6], cnoc_data[2][6], ddr_address[8], ddr_data[16][8];
};

static uint32_t hfi_number;

static bool
hfi_receive(unsigned which, uint32_t number, uint32_t *verdict)
{
	volatile struct hfi_queue *queue = &hfi->queue[which];
	volatile uint32_t *data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(which));
	bool answered = false;

	for (int guard = 0; guard < 64 && queue->read != queue->write; guard++) {
		uint32_t message[8] = { 0 }, at = queue->read % HFI_QUEUE_WORDS, words = data[at] >> 8 & 0xff;

		for (uint32_t i = 0; i < words; i++) {
			if (i < 8) {
				message[i] = data[at];
			}
			at = (at + 1) % HFI_QUEUE_WORDS;
		}
		queue->read = (at + 3) / 4 * 4 % HFI_QUEUE_WORDS;
		if (((message[0] & 0xff) == HFI_ACK || (message[0] >> 16 & 0xf) == HFI_ANSWER) && message[1] >> 20 == number) {
			*verdict = message[2];
			answered = true;
		} else if ((message[0] & 0xff) == HFI_ERROR) {
			printf("sgpu: %u: THE GMU REPORTS AN ERROR: code %u (%#x %#x)\n", step, message[1], message[2], message[3]);
		} else {
			printf("sgpu: %u: the GMU says (queue %u, %u words): %#x %#x %#x %#x %#x %#x %#x %#x\n", step, which, words,
			    message[0], message[1], message[2], message[3], message[4], message[5], message[6], message[7]);
		}
		if (words == 0) {
			break;
		}
	}
	return answered;
}

static bool hfi_quiet;

static bool
hfi_send(const char *what, uint32_t id, uint32_t *message, uint32_t words)
{
	volatile struct hfi_queue *queue = &hfi->queue[0];
	volatile uint32_t *data = (volatile uint32_t *)((vm_offset_t)hfi + HFI_QUEUE_AT(0));
	uint32_t at = queue->write % HFI_QUEUE_WORDS, number = ++hfi_number % 0xfff, verdict = 0, waiting = 0;
	bool answered = false;

	message[0] = id | words << 8 | number << 20;
	if (!hfi_quiet) {
		printf("sgpu: %u: about to send the GMU %s: message %u, %u words, number %u\n", step, what, id, words, number);
		hold();
	}
	for (uint32_t i = 0; i < (words + 3) / 4 * 4; i++) {
		data[at] = i < words ? message[i] : 0xfafafafa;
		at = (at + 1) % HFI_QUEUE_WORDS;
	}
	settle();
	queue->write = at;
	settle();
	wr(gmu.base + GMU_HOST2GMU_INTR_SET, 1);
	for (int i = 0; i < 10000 && !answered; i++) {
		sleep_us(100);
		waiting = rd(gmu.base + GMU_GMU2HOST_INTR_INFO);
		if (waiting & 1) {
			wr(gmu.base + GMU_GMU2HOST_INTR_CLR, 1);
			answered = hfi_receive(1, number, &verdict);
		}
		if (waiting & (1u << 23)) {
			break;
		}
	}
	hfi_receive(2, ~0u, &waiting);
	if (!answered || verdict != 0) {
		printf("sgpu: %u: the GMU %s (%#x) to %s; fw_init_result %#x, gmu2host_intr_info %#x\n", step,
		    answered ? "says no" : "does not answer", verdict, what, rd(gmu.base + GMU_CM3_FW_INIT_RESULT),
		    rd(gmu.base + GMU_GMU2HOST_INTR_INFO));
		gmu_post_mortem();
		return false;
	}
	if (!hfi_quiet) {
		printf("sgpu: %u: the GMU accepts %s\n", step, what);
	}
	return true;
}

static bool
rail_vote(uint32_t level, const uint16_t *rail, unsigned rail_levels, const uint16_t *mx, unsigned mx_levels, uint32_t *vote)
{
	unsigned at, with = 0;

	for (at = 0; at < rail_levels && rail[at] < level; at++) {
	}
	if (at == rail_levels || mx_levels == 0) {
		return false;
	}
	while (with + 1 < mx_levels && mx[with] < rail[at]) {
		with++;
	}
	*vote = (uint32_t)rail[at] << 16 | with << 8 | at;
	return true;
}

static const struct speed {
	uint32_t khz, level;
} gpu_speeds[] = {
	{ 0, 0 }, { 231000, 52 }, { 310000, 56 }, { 366000, 60 }, { 422000, 64 }, { 500000, 80 }, { 578000, 128 },
	{ 629000, 144 }, { 680000, 192 }, { 720000, 224 },
	{ 770000, 256 }, { 834000, 320 }, { 903000, 384 },
}, gmu_speeds[] = { { 0, 0 }, { 260000, 64 }, { 625000, 128 } };
#define GPU_SPEEDS              ((uint32_t)(sizeof(gpu_speeds) / sizeof(gpu_speeds[0])))
#define GMU_SPEEDS              ((uint32_t)(sizeof(gmu_speeds) / sizeof(gmu_speeds[0])))
static uint32_t speed_index = 1;

static bool
step_gmu_talk(void)
{
	static struct hfi_perf_table perf;
	static struct hfi_bw_table bw;
	uint32_t core_start[2] = { 0, 0 }, start[1] = { 0 }, vote[4] = { 0, 1, 0, 0 };
	uint16_t gfx[16], cx[16], mx[16], unused[16];
	unsigned gfx_levels, cx_levels, mx_levels, n;

	if (!gmu_ready() || !hfi_up) {
		return false;
	}
	announce("make the GMU's tables: speeds with the supply levels they need, bus votes");
	if (!rpmh_resource("gfx.lvl", gfx, &gfx_levels) || !rpmh_resource("cx.lvl", cx, &cx_levels) ||
	    !rpmh_resource("mx.lvl", mx, &mx_levels)) {
		printf("sgpu: %u: RPMh's list lacks one of the rails\n", step);
		return false;
	}
	perf.gpu_levels = GPU_SPEEDS;
	for (unsigned i = 0; i < GPU_SPEEDS; i++) {
		perf.gpu[i].khz = gpu_speeds[i].khz;
		perf.gpu[i].acd = 0xffffffff;
		if (!rail_vote(gpu_speeds[i].level, gfx, gfx_levels, mx, mx_levels, &perf.gpu[i].vote)) {
			printf("sgpu: %u: RPMh has no level %u for the 3D core's rail\n", step, gpu_speeds[i].level);
			return false;
		}
		printf("sgpu: %u: speed %u: %u MHz, vote %#x\n", step, i, perf.gpu[i].khz / 1000, perf.gpu[i].vote);
	}
	perf.gmu_levels = GMU_SPEEDS;
	for (unsigned i = 0; i < GMU_SPEEDS; i++) {
		perf.gmu[i].khz = gmu_speeds[i].khz;
		if (!rail_vote(gmu_speeds[i].level, cx, cx_levels, mx, mx_levels, &perf.gmu[i].vote)) {
			printf("sgpu: %u: RPMh has no level %u for CX\n", step, gmu_speeds[i].level);
			return false;
		}
	}
	printf("sgpu: %u: the GMU's: %#x, %#x at 260 MHz, %#x at 625 MHz\n", step, perf.gmu[0].vote, perf.gmu[1].vote,
	    perf.gmu[2].vote);

	bw.levels = 1;
	bw.ddr_commands = 3;
	bw.ddr_wait = 7;
	bw.ddr_address[0] = rpmh_resource("SH0", unused, &n);
	bw.ddr_address[1] = rpmh_resource("MC0", unused, &n);
	bw.ddr_address[2] = rpmh_resource("ACV", unused, &n);
	bw.ddr_data[0][0] = bw.ddr_data[0][1] = bw.ddr_data[0][2] = 0x40000000;
	bw.cnoc_commands = 1;
	bw.cnoc_wait = 1;
	bw.cnoc_address[0] = rpmh_resource("CN0", unused, &n);
	bw.cnoc_data[0][0] = 0x40000000;
	bw.cnoc_data[1][0] = 0x60000001;
	printf("sgpu: %u: RPMh's bus resources: SH0 %#x, MC0 %#x, ACV %#x, CN0 %#x\n", step, bw.ddr_address[0], bw.ddr_address[1],
	    bw.ddr_address[2], bw.cnoc_address[0]);
	if (bw.ddr_address[0] == 0 || bw.ddr_address[1] == 0 || bw.ddr_address[2] == 0 || bw.cnoc_address[0] == 0) {
		return false;
	}

	announce("send the GMU its tables, \"start the core firmware\" and \"start\"");
	gmu_started = true;
	if (!hfi_send("the table of speeds", HFI_PERF_TABLE, &perf.header, sizeof(perf) / 4) ||
	    !hfi_send("the table of bus votes", HFI_BW_TABLE, &bw.header, sizeof(bw) / 4) ||
	    !hfi_send("\"start the core firmware\"", HFI_CORE_FW_START, core_start, 2) ||
	    !hfi_send("\"start\"", HFI_START, start, 1)) {
		return false;
	}

	announce("tell the GMU the 3D core's speed wanted (a blocking vote: speed, bus level 0)");
	vote[2] = speed_index;
	printf("sgpu: %u: speed %u: %u MHz\n", step, speed_index, gpu_speeds[speed_index].khz / 1000);
	if (!hfi_send("the speed wanted", HFI_GX_BW_PERF_VOTE, vote, 4)) {
		return false;
	}
	if (space_faulted(&gmu_space)) {
		return false;
	}
	printf("sgpu: %u: THE GMU HAS ITS TABLES AND IS STARTED\n", step);
	return true;
}

/* ---- step 17: the 3D core powered ------------------------------------------------------------------------ */

#define GPU_WORD(n)             (4u * (n))
#define RBBM_CLOCK_CNTL         GPU_WORD(0x00ae)
#define RBBM_INT_0_STATUS       GPU_WORD(0x0201)
#define RBBM_STATUS             GPU_WORD(0x0210)
#define CP_RB_BASE              GPU_WORD(0x0800)
#define CP_SQE_INSTR_BASE       GPU_WORD(0x0830)
#define CP_ALWAYS_ON_COUNTER    GPU_WORD(0x0980)
#define GMU_CORE_REQUEST        (1u << 30)
#define GMU_CORE_GRANTED        (1u << 31)
#define GMU_CORE_RELEASE        (1u << 31)
#define GX_OFF_BITS             3u

static bool
step_core_power(void)
{
	uint32_t granted = 0, before, counted;
	uint64_t start, nanos;

	if (!gmu_ready() || !gmu_started) {
		return false;
	}
	announce("ask the GMU to power the 3D core and keep it powered (\"GPU_SET\")");
	get(&gmu, "sptprac_pwr_clk_status", GMU_SPTPRAC_PWR_CLK_STATUS);
	get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
	core_asked = true;
	put(&gmu, "host2gmu_intr_set", GMU_HOST2GMU_INTR_SET, GMU_CORE_REQUEST);
	for (int i = 0; i < 1000 && !(granted & GMU_CORE_GRANTED); i++) {
		sleep_us(100);
		granted = rd(gmu.base + GMU_GMU2HOST_INTR_INFO);
	}
	put(&gmu, "gmu2host_intr_clr", GMU_GMU2HOST_INTR_CLR, GMU_CORE_GRANTED);
	get(&gmu, "sptprac_pwr_clk_status", GMU_SPTPRAC_PWR_CLK_STATUS);
	get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
	hfi_receive(2, ~0u, &before);
	if (!(granted & GMU_CORE_GRANTED) || (rd(gmu.base + GMU_SPTPRAC_PWR_CLK_STATUS) & GX_OFF_BITS) != 0) {
		printf("sgpu: %u: the GMU does not power the 3D core (gmu2host_intr_info %#x, fw_init_result %#x)\n", step,
		    granted, rd(gmu.base + GMU_CM3_FW_INIT_RESULT));
		gmu_post_mortem();
		return false;
	}
	printf("sgpu: %u: the GMU says the 3D core has power and its clock runs\n", step);

	announce("read registers of the 3D core itself: the first time it has power");
	get(&gpu, "rbbm_status", RBBM_STATUS);
	get(&gpu, "rbbm_int_0_status", RBBM_INT_0_STATUS);
	get(&gpu, "rbbm_clock_cntl", RBBM_CLOCK_CNTL);
	get(&gpu, "cp_rb_base", CP_RB_BASE);
	get(&gpu, "cp_sqe_instr_base", CP_SQE_INSTR_BASE);
	get(&gpu, "cp_always_on_counter", CP_ALWAYS_ON_COUNTER);
	start = mach_absolute_time();
	before = rd(gpu.base + CP_ALWAYS_ON_COUNTER);
	sleep_ms(10);
	counted = rd(gpu.base + CP_ALWAYS_ON_COUNTER) - before;
	absolutetime_to_nanoseconds(mach_absolute_time() - start, &nanos);
	counted = nanos ? (uint32_t)((uint64_t)counted * NSEC_PER_SEC / nanos) : 0;
	printf("sgpu: %u: the 3D core's always-on counter: %u Hz, %s\n", step, counted, crystal(counted));
	if (space_faulted(&gmu_space)) {
		return false;
	}
	printf("sgpu: %u: %s\n", step, counted > 18000000 && counted < 20500000 ? "THE 3D CORE HAS POWER AND ANSWERS" :
	    "the 3D core's registers can be read, but its counter does not count the crystal");
	core_is_on = true;
	return true;
}

/* ---- step 18: the 3D core's memory and its microcode -------------------------------------------------------- */

#define CORE_STREAM             0
#define CORE_MATCH              0
#define LPAC_STREAM             1
#define LPAC_MATCH              2
#define PTE_CORE                (PTE_GMU | PTE_UNPRIVILEGED)
#define PTE_READ_ONLY           (1ull << 7)
#define CORE_RING_ADDRESS       0x40000000u
#define CORE_RING_SIZE          0x8000u
#define CORE_SQE_ADDRESS        0x40100000u
#define CORE_SQE_MOST           0x100000u
#define CORE_SCRATCH_ADDRESS    0x40200000u
#define SCRATCH_WORD            0x000
#define SCRATCH_RPTR            0x100
#define SCRATCH_BV_RPTR         0x108
#define SMMU_SCTLR_SERVE_AFTER_FAULT (1u << 8)

static struct gpu_space core_space = { .name = "the 3D core", .context = 0, .control = SMMU_SCTLR_SERVE_AFTER_FAULT };
static struct gpu_block core_ring, core_sqe, core_scratch;
static bool lpac_stream_is_on;
#define RING_WORDS              (CORE_RING_SIZE / 4)
static uint32_t ring_at;
static uint32_t ring_sent;

static bool
space_stream(struct gpu_space *space, uint32_t match, uint32_t stream)
{
	put(&smmu, "s2cr", SMMU_S2CR(match), space->context);
	put(&smmu, "smr", SMMU_SMR(match), SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream);
	if (get(&smmu, "smr", SMMU_SMR(match)) != (SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream) ||
	    (get(&smmu, "s2cr", SMMU_S2CR(match)) & 0x300ff) != space->context) {
		printf("sgpu: %u: the SMMU did not take what was written: stream %u is not going through context %u\n", step,
		    stream, space->context);
		return false;
	}
	printf("sgpu: %u: stream %u goes through context %u too\n", step, stream, space->context);
	return true;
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
	uint32_t first[2];

	if (!smmu_ready() || !core_is_on) {
		return false;
	}
	announce("make the 3D core's memory: its ring, its microcode (fw/gen70900_sqe.fw), a page for what it writes back");
	microcode = image_file("fw", "gen70900_sqe.fw", &size);
	if (microcode == NULL) {
		return false;
	}
	if (size < 8 || size - 4 > CORE_SQE_MOST) {
		printf("sgpu: %u: %llu bytes is not the size of such microcode\n", step, (unsigned long long)size);
		return false;
	}
	memcpy(first, microcode, sizeof(first));
	printf("sgpu: %u: the microcode's first words: %#x (not loaded), %#x\n", step, first[0], first[1]);
	if (!block_new(&core_space, &core_ring, CORE_RING_ADDRESS, CORE_RING_SIZE, PTE_CORE) ||
	    !block_new(&core_space, &core_sqe, CORE_SQE_ADDRESS, (uint32_t)size - 4, PTE_CORE | PTE_READ_ONLY) ||
	    !block_new(&core_space, &core_scratch, CORE_SCRATCH_ADDRESS, 4096, PTE_CORE)) {
		return false;
	}
	memcpy((void *)core_sqe.memory, microcode + 4, size - 4);
	to_memory(core_sqe.memory, core_sqe.size);
	printf("sgpu: %u: %u page tables for the 3D core\n", step, core_space.table_count);

	announce("give the SMMU's context 0 these tables and send the 3D core's requests (streams 0 and 1) through it");
	if (!smmu_layout()) {
		return false;
	}
	core_space_is_on = true;
	if (!space_on(&core_space, CORE_MATCH, CORE_STREAM)) {
		return false;
	}
	lpac_stream_is_on = true;
	if (!space_stream(&core_space, LPAC_MATCH, LPAC_STREAM)) {
		return false;
	}
	get(&gpu, "rbbm_status", RBBM_STATUS);
	return !space_faulted(&core_space);
}

/* ---- step 19: the zap shader -------------------------------------------------------------------------------- */

#define PAS_GPU                 13
#define ZAP_MEMORY              0x9b09a000ull
#define ZAP_MEMORY_SIZE         0x2000u
#define ELF_PT_LOAD             1
#define MDT_TYPE_MASK           (7u << 24)
#define MDT_TYPE_HASH           (2u << 24)
#define MDT_RELOCATABLE         (1u << 27)

struct elf32_segment {
	uint32_t type, offset, vaddr, paddr, file_size, memory_size, flags, align;
};

static struct {
	const uint8_t *file;
	uint64_t size;
	uint32_t table, segments;
	uint32_t header_size, hash_offset, hash_size;
	uint32_t lowest, highest;
	bool relocatable;
} zap;

static void
zap_segment(unsigned i, struct elf32_segment *segment)
{
	memcpy(segment, zap.file + zap.table + i * sizeof(*segment), sizeof(*segment));
}

static bool
zap_loadable(const struct elf32_segment *segment)
{
	return segment->type == ELF_PT_LOAD && (segment->flags & MDT_TYPE_MASK) != MDT_TYPE_HASH && segment->memory_size != 0;
}

static bool
zap_read(void)
{
	struct elf32_segment segment;
	uint16_t entry_size = 0, count = 0;
	uint32_t hash = 0;

	zap.file = image_file("fw", "gen70900_zap.mbn", &zap.size);
	if (zap.file == NULL) {
		return false;
	}
	if (zap.size >= 52) {
		memcpy(&zap.table, zap.file + 28, sizeof(zap.table));
		memcpy(&entry_size, zap.file + 42, sizeof(entry_size));
		memcpy(&count, zap.file + 44, sizeof(count));
	}
	zap.segments = count;
	if (zap.size < 52 || memcmp(zap.file, "\177ELF\1", 5) != 0 || entry_size != sizeof(segment) || count < 2 ||
	    (uint64_t)zap.table + count * sizeof(segment) > zap.size) {
		printf("sgpu: %u: not a 32-bit ELF with a table of segments (%02x %02x %02x %02x %02x, %u segments of %u bytes)\n",
		    step, zap.file[0], zap.file[1], zap.file[2], zap.file[3], zap.file[4], count, entry_size);
		return false;
	}
	zap.lowest = ~0u;
	zap.highest = 0;
	zap.relocatable = false;
	for (unsigned i = 0; i < count; i++) {
		zap_segment(i, &segment);
		printf("sgpu: %u: segment %u: type %u, flags %#x, at %#x, %#x bytes of %#x in the file from %#x\n", step, i,
		    segment.type, segment.flags, segment.paddr, segment.memory_size, segment.file_size, segment.offset);
		if (i > 0 && hash == 0 && (segment.flags & MDT_TYPE_MASK) == MDT_TYPE_HASH) {
			hash = i;
		}
		if (!zap_loadable(&segment)) {
			continue;
		}
		if ((uint64_t)segment.offset + segment.file_size > zap.size || segment.file_size > segment.memory_size) {
			printf("sgpu: %u: segment %u is not all in the file: an image in several files is not taken here\n", step, i);
			return false;
		}
		zap.relocatable |= (segment.flags & MDT_RELOCATABLE) != 0;
		if (segment.paddr < zap.lowest) {
			zap.lowest = segment.paddr;
		}
		if (segment.paddr + segment.memory_size > zap.highest) {
			zap.highest = (segment.paddr + segment.memory_size + 4095) & ~4095u;
		}
	}
	zap_segment(0, &segment);
	zap.header_size = segment.file_size;
	if (segment.type == ELF_PT_LOAD || hash == 0 || zap.lowest >= zap.highest) {
		printf("sgpu: %u: not the layout of a signed image (first segment type %u, hashes in segment %u, nothing to load: %u)\n",
		    step, segment.type, hash, zap.lowest >= zap.highest);
		return false;
	}
	zap_segment(hash, &segment);
	zap.hash_size = segment.file_size;
	zap.hash_offset = zap.header_size + (uint64_t)zap.hash_size == zap.size ? zap.header_size : segment.offset;
	if ((uint64_t)zap.hash_offset + zap.hash_size > zap.size || zap.header_size > zap.size) {
		printf("sgpu: %u: the hashes are not in the file\n", step);
		return false;
	}
	if (zap.highest - zap.lowest > ZAP_MEMORY_SIZE ||
	    (!zap.relocatable && (zap.lowest < ZAP_MEMORY || zap.highest > ZAP_MEMORY + ZAP_MEMORY_SIZE))) {
		printf("sgpu: %u: the image (%#x..%#x) does not fit %#llx..%#llx\n", step, zap.lowest, zap.highest,
		    (unsigned long long)ZAP_MEMORY, (unsigned long long)(ZAP_MEMORY + ZAP_MEMORY_SIZE));
		return false;
	}
	return true;
}

static bool
zap_metadata(uint64_t *phys)
{
	uint32_t size = zap.header_size + zap.hash_size;
	vm_offset_t memory = 0;

	if (kmem_alloc(kernel_map, &memory, round_page(size), KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		printf("sgpu: %u: no memory\n", step);
		return false;
	}
	for (uint32_t offset = 0; offset < size; offset += 4096) {
		if (kvtophys(memory + offset) != kvtophys(memory) + offset) {
			printf("sgpu: %u: the %u bytes for TrustZone are not in one piece of memory\n", step, size);
			return false;
		}
	}
	memcpy((void *)memory, zap.file, zap.header_size);
	memcpy((void *)(memory + zap.header_size), zap.file + zap.hash_offset, zap.hash_size);
	to_memory(memory, size);
	*phys = kvtophys(memory);
	return true;
}

static bool
zap_unload(void)
{
	uint64_t answer = ~0ull;

	return scm("to give up the zap shader", SCM_64 | SCM_SIP | SCM_PAS_SHUTDOWN, PAS_GPU, &answer) == 0 && answer == 0;
}

static bool
step_zap_load(void)
{
	struct elf32_segment segment;
	volatile uint8_t *memory;
	uint64_t metadata = 0, answer = ~0ull, base;
	bool given_up;

	if (!gmu_ready() || !core_is_on) {
		return false;
	}
	announce("find the zap shader, fw/gen70900_zap.mbn, and read its segments");
	if (!zap_read()) {
		return false;
	}

	announce("ask TrustZone to give up a zap shader that a kernel before this one may have left");
	given_up = zap_unload();
	printf("sgpu: %u: %s\n", step, given_up ? "TrustZone has given up what it had (it says so with none, too)" :
	    "TRUSTZONE DOES NOT GIVE IT UP: the next answer tells whether it keeps one");

	announce("hand TrustZone the zap shader's header and hashes, tell it where the image goes, put the image there, and "
	    "ask it to authenticate and run it");
	if (!zap_metadata(&metadata)) {
		return false;
	}
	if (scm_call("to take the zap shader's signature", SCM_64 | SCM_SIP | SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER,
	    PAS_GPU, metadata, 0, &answer) != 0 || answer != 0) {
		if (!given_up) {
			printf("sgpu: %u: TrustZone does not take the signature either (%#llx): TAKEN TO MEAN THAT IT KEEPS A ZAP "
			    "SHADER FROM BEFORE, which is used as it is\n", step, (unsigned long long)answer);
			zap_is_loaded = true;
			return true;
		}
		printf("sgpu: %u: TrustZone does not take the zap shader's signature (%#llx)\n", step, (unsigned long long)answer);
		return false;
	}
	if (zap.relocatable && (scm_call("where the image will be", SCM_64 | SCM_SIP | SCM_PAS_MEM_SETUP, SCM_THREE_VALUES,
	    PAS_GPU, ZAP_MEMORY, zap.highest - zap.lowest, &answer) != 0 || answer != 0)) {
		printf("sgpu: %u: TrustZone does not take the place (%#llx): nothing written there\n", step, (unsigned long long)answer);
		return false;
	}
	base = zap.relocatable ? zap.lowest : ZAP_MEMORY;
	memory = (volatile uint8_t *)ml_io_map_wcomb(ZAP_MEMORY, ZAP_MEMORY_SIZE);
	printf("sgpu: %u: the reserved memory begins %02x %02x %02x %02x\n", step, memory[0], memory[1], memory[2], memory[3]);
	printf("sgpu: %u: about to write the image's %#x bytes at %#llx\n", step, zap.highest - zap.lowest,
	    (unsigned long long)ZAP_MEMORY);
	hold();
	for (unsigned i = 0; i < zap.segments; i++) {
		zap_segment(i, &segment);
		if (!zap_loadable(&segment)) {
			continue;
		}
		for (uint32_t b = 0; b < segment.memory_size; b++) {
			memory[segment.paddr - base + b] = b < segment.file_size ? zap.file[segment.offset + b] : 0;
		}
	}
	settle();
	if (scm("to authenticate the zap shader and run it", SCM_64 | SCM_SIP | SCM_PAS_AUTH_AND_RESET, PAS_GPU, &answer) != 0 ||
	    answer != 0) {
		printf("sgpu: %u: TrustZone does not authenticate the zap shader (%#llx)\n", step, (unsigned long long)answer);
		return false;
	}
	printf("sgpu: %u: TRUSTZONE HAS AUTHENTICATED AND STARTED THE ZAP SHADER\n", step);
	zap_is_loaded = true;
	return true;
}

/* ---- step 20: the 3D core's registers, its command processor started, its first commands ------------------- */

#define RBBM_GBIF_CLIENT_QOS_CNTL GPU_WORD(0x0011)
#define RBBM_GBIF_HALT          GPU_WORD(0x0016)
#define RBBM_GBIF_HALT_ACK      GPU_WORD(0x0017)
#define RBBM_INTERFACE_HANG_INT_CNTL GPU_WORD(0x001f)
#define RBBM_PERFCTR_CNTL       GPU_WORD(0x0500)
#define RBBM_PERFCTR_GPU_BUSY_MASKED GPU_WORD(0x050b)
#define CP_RB_CNTL              GPU_WORD(0x0802)
#define CP_RB_RPTR_ADDR         GPU_WORD(0x0804)
#define CP_RB_RPTR              GPU_WORD(0x0806)
#define CP_RB_WPTR              GPU_WORD(0x0807)
#define CP_SQE_CNTL             GPU_WORD(0x0808)
#define CP_HW_FAULT             GPU_WORD(0x0821)
#define CP_INTERRUPT_STATUS     GPU_WORD(0x0823)
#define CP_PROTECT_STATUS       GPU_WORD(0x0824)
#define CP_APRIV_CNTL           GPU_WORD(0x0844)
#define CP_AHB_CNTL             GPU_WORD(0x098d)
#define CP_BV_RB_RPTR_ADDR      GPU_WORD(0x0a98)
#define CP_BV_APRIV_CNTL        GPU_WORD(0x0ad0)
#define CP_LPAC_APRIV_CNTL      GPU_WORD(0x0b31)
#define UCHE_WRITE_THRU_BASE    GPU_WORD(0x0e07)
#define UCHE_TRAP_BASE          GPU_WORD(0x0e09)
#define UCHE_GMEM_RANGE_MIN     GPU_WORD(0x0e0b)
#define UCHE_GMEM_RANGE_MAX     GPU_WORD(0x0e0d)
#define UCHE_CACHE_WAYS         GPU_WORD(0x0e17)
#define UCHE_CLIENT_PF          GPU_WORD(0x0e19)
#define UCHE_GBIF_GX_CONFIG     GPU_WORD(0x0e3a)
#define UCHE_CMDQ_CONFIG        GPU_WORD(0x0e3c)
#define RB_CMP_DBG_ECO_CNTL     GPU_WORD(0x8e28)
#define TPL1_DBG_ECO_CNTL1      GPU_WORD(0xb602)
#define RBBM_SECVID_TSB_TRUSTED_BASE GPU_WORD(0xf800)
#define RBBM_SECVID_TSB_TRUSTED_SIZE GPU_WORD(0xf802)
#define RBBM_SECVID_TSB_CNTL    GPU_WORD(0xf803)
#define UCHE_TRAP_ADDRESS       0x0001fffffffff000ull
#define GMEM_START              0x1000000u
#define GMEM_SIZE               0x300000u
#define APRIV_ICACHE            (1u << 0)
#define APRIV_RBFETCH           (1u << 1)
#define APRIV_RBPRIVLEVEL       (1u << 2)
#define APRIV_RBRPWB            (1u << 3)
#define APRIV_CDREAD            (1u << 5)
#define APRIV_CDWRITE           (1u << 6)
#define APRIV_A7XX              (APRIV_ICACHE | APRIV_RBFETCH | APRIV_RBPRIVLEVEL | APRIV_RBRPWB)
#define CP_RB_CNTL_VALUE        (12u | 2u << 8)
#define RBBM_STATUS_AHB_BUSY    (1u << 0)

#define CP_THREAD_CONTROL       0x17
#define CP_MEM_WRITE            0x3d
#define CP_ME_INIT              0x48
#define CP_SET_SECURE_MODE      0x66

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

static void
ring_command(uint32_t command, uint32_t words)
{
	ring(7u << 28 | words | odd_parity(words) << 15 | command << 16 | odd_parity(command) << 23);
}

static void
ring_send(void)
{
	if (ring_at >= ring_sent) {
		to_memory(core_ring.memory + 4 * ring_sent, 4 * (ring_at - ring_sent));
	} else {
		to_memory(core_ring.memory + 4 * ring_sent, 4 * (RING_WORDS - ring_sent));
		to_memory(core_ring.memory, 4 * ring_at);
	}
	ring_sent = ring_at;
	wr(gpu.base + CP_RB_WPTR, ring_at);
}

static uint32_t
ring_taken(void)
{
	to_memory(core_scratch.memory + SCRATCH_RPTR, 4);
	return *(volatile uint32_t *)(core_scratch.memory + SCRATCH_RPTR);
}

static bool
ring_run(const char *what)
{
	uint32_t taken = ~0u, status = ~0u;

	printf("sgpu: %u: about to have the 3D core %s: the ring up to word %u\n", step, what, ring_at);
	hold();
	ring_send();
	for (int i = 0; i < 20000 && ((taken != ring_at && rd(gpu.base + CP_RB_RPTR) != ring_at) ||
	    (status & ~RBBM_STATUS_AHB_BUSY)); i++) {
		sleep_us(100);
		taken = ring_taken();
		status = rd(gpu.base + RBBM_STATUS);
	}
	if ((taken == ring_at || rd(gpu.base + CP_RB_RPTR) == ring_at) && !(status & ~RBBM_STATUS_AHB_BUSY) &&
	    rd(gpu.base + CP_HW_FAULT) == 0 && !space_faulted(&core_space)) {
		printf("sgpu: %u: the 3D core has done it (ring read up to %u, by its register %u; status %#x)\n", step, taken,
		    rd(gpu.base + CP_RB_RPTR), status);
		return true;
	}
	printf("sgpu: %u: the 3D core does not get through: ring read up to %u (by its register %u) of %u, status %#x, "
	    "interrupts %#x, command processor: fault %#x, interrupts %#x, protection %#x\n", step, taken,
	    rd(gpu.base + CP_RB_RPTR), ring_at, status, rd(gpu.base + RBBM_INT_0_STATUS), rd(gpu.base + CP_HW_FAULT),
	    rd(gpu.base + CP_INTERRUPT_STATUS), rd(gpu.base + CP_PROTECT_STATUS));
	space_faulted(&core_space);
	return false;
}

static bool
step_core_start(void)
{
	uint32_t eco;

	if (!gmu_ready() || !core_is_on || !core_space_is_on) {
		return false;
	}
	announce("write the 3D core's registers as Linux does for an A750 before it starts the command processor");
	put(&gbif, "halt", GBIF_HALT, 0);
	put(&gpu, "rbbm_gbif_halt", RBBM_GBIF_HALT, 0);
	put(&gpu, "rbbm_secvid_tsb_cntl", RBBM_SECVID_TSB_CNTL, 0);
	put64(&gpu, "rbbm_secvid_tsb_trusted_base", RBBM_SECVID_TSB_TRUSTED_BASE, 0);
	put(&gpu, "rbbm_secvid_tsb_trusted_size", RBBM_SECVID_TSB_TRUSTED_SIZE, 0);
	put(&gpu, "rbbm_gbif_client_qos_cntl", RBBM_GBIF_CLIENT_QOS_CNTL, 0x2120212);
	put(&gpu, "uche_gbif_gx_config", UCHE_GBIF_GX_CONFIG, 0x10240e0);
	put(&gpu, "rbbm_perfctr_gpu_busy_masked", RBBM_PERFCTR_GPU_BUSY_MASKED, 0xffffffff);
	put64(&gpu, "uche_trap_base", UCHE_TRAP_BASE, UCHE_TRAP_ADDRESS);
	put64(&gpu, "uche_write_thru_base", UCHE_WRITE_THRU_BASE, UCHE_TRAP_ADDRESS);
	put64(&gpu, "uche_gmem_range_min", UCHE_GMEM_RANGE_MIN, GMEM_START);
	put64(&gpu, "uche_gmem_range_max", UCHE_GMEM_RANGE_MAX, GMEM_START + GMEM_SIZE - 1);
	put(&gpu, "uche_cache_ways", UCHE_CACHE_WAYS, 1u << 23);
	put(&gpu, "cp_ahb_cntl", CP_AHB_CNTL, 1);
	put(&gpu, "rbbm_perfctr_cntl", RBBM_PERFCTR_CNTL, 1);
	put(&gpu, "rbbm_interface_hang_int_cntl", RBBM_INTERFACE_HANG_INT_CNTL, 1u << 30 | 0xcfffff);
	put(&gpu, "uche_client_pf", UCHE_CLIENT_PF, 1u << 7 | 1);
	put(&gpu, "uche_cmdq_config", UCHE_CMDQ_CONFIG, 6u << 16 | 6u << 12 | 9u << 8 | 1u << 3 | 1u << 2 | 2u);
	put(&gpu, "cp_apriv_cntl", CP_APRIV_CNTL, APRIV_A7XX | APRIV_CDREAD | APRIV_CDWRITE);
	put(&gpu, "cp_bv_apriv_cntl", CP_BV_APRIV_CNTL, APRIV_A7XX);
	put(&gpu, "cp_lpac_apriv_cntl", CP_LPAC_APRIV_CNTL, APRIV_A7XX);
	eco = get(&gpu, "rb_cmp_dbg_eco_cntl", RB_CMP_DBG_ECO_CNTL);
	put(&gpu, "rb_cmp_dbg_eco_cntl", RB_CMP_DBG_ECO_CNTL, eco | 1u << 19);
	put(&gpu, "tpl1_dbg_eco_cntl1", TPL1_DBG_ECO_CNTL1, 0xc0700);
	put64(&gpu, "cp_sqe_instr_base", CP_SQE_INSTR_BASE, CORE_SQE_ADDRESS);
	put64(&gpu, "cp_rb_base", CP_RB_BASE, CORE_RING_ADDRESS);
	put(&gpu, "cp_rb_cntl", CP_RB_CNTL, CP_RB_CNTL_VALUE);
	put(&gpu, "cp_rb_wptr", CP_RB_WPTR, 0);
	put64(&gpu, "cp_rb_rptr_addr", CP_RB_RPTR_ADDR, CORE_SCRATCH_ADDRESS + SCRATCH_RPTR);
	put64(&gpu, "cp_bv_rb_rptr_addr", CP_BV_RB_RPTR_ADDR, CORE_SCRATCH_ADDRESS + SCRATCH_BV_RPTR);
	ring_at = ring_sent = 0;
	get(&gpu, "cp_sqe_instr_base", CP_SQE_INSTR_BASE);
	get(&gpu, "cp_rb_base", CP_RB_BASE);
	get(&gpu, "cp_rb_cntl", CP_RB_CNTL);
	get(&gpu, "cp_apriv_cntl", CP_APRIV_CNTL);
	get(&gpu, "rbbm_status", RBBM_STATUS);

	announce("start the 3D core's command processor");
	core_runs = true;
	put(&gpu, "cp_sqe_cntl", CP_SQE_CNTL, 1);
	sleep_ms(20);
	printf("sgpu: %u: alive after it; status %#x, interrupts %#x, command processor: fault %#x, interrupts %#x, "
	    "protection %#x, ring read up to %u\n", step, rd(gpu.base + RBBM_STATUS), rd(gpu.base + RBBM_INT_0_STATUS),
	    rd(gpu.base + CP_HW_FAULT), rd(gpu.base + CP_INTERRUPT_STATUS), rd(gpu.base + CP_PROTECT_STATUS),
	    rd(gpu.base + CP_RB_RPTR));
	get(&smmu, "sgfsr", SMMU_SGFSR);
	if (space_faulted(&core_space)) {
		return false;
	}

	announce("give the 3D core its first commands: \"no concurrent binning\", \"initialize\"");
	ring_command(CP_THREAD_CONTROL, 1);
	ring(1u << 27);
	ring_command(CP_ME_INIT, 7);
	ring(1u << 0 | 1u << 1 | 1u << 3 | 1u << 6 | 1u << 8);
	ring(0x00000003);
	ring(0x20000000);
	ring(0x00000002);
	ring(0);
	ring(0);
	ring(0);
	if (!ring_run("initialize its command processor")) {
		return false;
	}
	printf("sgpu: %u: THE 3D CORE TAKES COMMANDS\n", step);
	return true;
}

/* ---- step 21: out of secure mode; a word written on command ------------------------------------------------ */

static bool
step_core_commands(void)
{
	volatile uint32_t *word = (volatile uint32_t *)(core_scratch.memory + SCRATCH_WORD);

	if (!gmu_ready() || !core_runs || !zap_is_loaded) {
		return false;
	}
	announce("command the 3D core out of secure mode (it asks the zap shader), then to write a word into a page of ours");
	ring_command(CP_SET_SECURE_MODE, 1);
	ring(0);
	if (!ring_run("leave secure mode")) {
		return false;
	}
	ring_command(CP_MEM_WRITE, 3);
	ring(CORE_SCRATCH_ADDRESS + SCRATCH_WORD);
	ring(0);
	ring(0x600dc0de);
	if (!ring_run("write a word to memory")) {
		return false;
	}
	to_memory(core_scratch.memory + SCRATCH_WORD, 4);
	printf("sgpu: %u: the page reads %#x: %s\n", step, *word, *word == 0x600dc0de ?
	    "THE 3D CORE WRITES OUR MEMORY ON COMMAND" : "not what it was told to write");
	return *word == 0x600dc0de;
}

/* ---- step 22: a frame filled by the GPU, on the panel ------------------------------------------------------ */

#define RB_CCU_CACHE_CNTL       0x88e5
#define RB_CCU_CNTL             0x8e07
#define GRAS_A2D_BLT_CNTL       0x8400
#define GRAS_A2D_DEST_TL        0x8405
#define GRAS_A2D_DEST_BR        0x8406
#define RB_A2D_BLT_CNTL         0x8c00
#define RB_A2D_PIXEL_CNTL       0x8c01
#define RB_A2D_DEST_BUFFER_INFO 0x8c17
#define RB_A2D_DEST_BUFFER_BASE 0x8c18
#define RB_A2D_DEST_BUFFER_PITCH 0x8c1a
#define RB_A2D_CLEAR_COLOR_DW0  0x8c2c
#define SP_A2D_OUTPUT_INFO      0xa9bf
#define TPL1_A2D_BLT_CNTL       0xb2d2
#define TPL1_A2D_TEX_2D         (1u << 29)
#define FORMAT_8888             0x30
#define BLIT_SOLID_8888         (1u << 7 | FORMAT_8888 << 8 | 0xfu << 20 | 0x10u << 24)
#define DEST_BGRA_LINEAR        (FORMAT_8888 | 1u << 10)
#define CP_WAIT_FOR_IDLE        0x26
#define CP_BLIT                 0x2c
#define CP_EVENT_WRITE          0x46
#define CP_WAIT_MEM_WRITES      0x12
#define EVENT_CCU_RESOLVE_CLEAN 0x1a
#define EVENT_CCU_FLUSH_DEPTH   0x1c
#define EVENT_CCU_FLUSH_COLOR   0x1d
#define EVENT_CACHE_CLEAN       0x31
#define EVENT_WRITE_ENABLED     (1u << 27)
#define CORE_TARGET_ADDRESS     0x41000000u
#define SCRATCH_FRAME           0x010
#define TARGET_MOST             (64u << 20)

static struct gpu_block core_target;
static uint32_t target_width, target_height, target_row;

static void
ring_register(uint32_t number, uint32_t value)
{
	ring(4u << 28 | 1 | odd_parity(1) << 7 | number << 8 | odd_parity(number) << 27);
	ring(value);
}

static void
ring_fill(uint32_t top, uint32_t bottom, uint32_t red, uint32_t green, uint32_t blue)
{
	ring_register(GRAS_A2D_DEST_TL, top << 16);
	ring_register(GRAS_A2D_DEST_BR, (target_width - 1) | (bottom - 1) << 16);
	ring_register(RB_A2D_CLEAR_COLOR_DW0, red);
	ring_register(RB_A2D_CLEAR_COLOR_DW0 + 1, green);
	ring_register(RB_A2D_CLEAR_COLOR_DW0 + 2, blue);
	ring_register(RB_A2D_CLEAR_COLOR_DW0 + 3, 255);
	ring_register(RB_A2D_BLT_CNTL, BLIT_SOLID_8888);
	ring_register(GRAS_A2D_BLT_CNTL, BLIT_SOLID_8888);
	ring_register(SP_A2D_OUTPUT_INFO, 1 | FORMAT_8888 << 3 | 0xfu << 12);
	ring_register(TPL1_A2D_BLT_CNTL, TPL1_A2D_TEX_2D);
	ring_register(RB_A2D_PIXEL_CNTL, 0);
	ring_register(RB_A2D_DEST_BUFFER_INFO, DEST_BGRA_LINEAR);
	ring_register(RB_A2D_DEST_BUFFER_BASE, CORE_TARGET_ADDRESS);
	ring_register(RB_A2D_DEST_BUFFER_BASE + 1, 0);
	ring_register(RB_A2D_DEST_BUFFER_PITCH, target_row >> 6);
	ring_command(CP_WAIT_FOR_IDLE, 0);
	ring_command(CP_BLIT, 1);
	ring(3);
}

static const volatile uint8_t *
target_pixel(uint32_t x, uint32_t y)
{
	return (const volatile uint8_t *)(core_target.memory + (vm_offset_t)y * target_row + 4 * x);
}

static bool
target_pixel_is(const char *where, uint32_t x, uint32_t y, uint8_t red, uint8_t green, uint8_t blue)
{
	const volatile uint8_t *pixel = target_pixel(x, y);
	bool same = pixel[0] == blue && pixel[1] == green && pixel[2] == red;

	printf("sgpu: %u: the pixel %s (%u, %u) is %02x %02x %02x %02x (blue green red alpha; told: %02x %02x %02x ff)%s\n", step,
	    where, x, y, pixel[0], pixel[1], pixel[2], pixel[3], blue, green, red, same ? "" : ": NOT WHAT IT WAS TOLD");
	return same;
}

static bool
step_frame(void)
{
	volatile uint32_t *word = (volatile uint32_t *)(core_scratch.memory + SCRATCH_FRAME);
	uint32_t context = smmu_context(&core_space), third;
	PE_Video video = { 0 };
	bool right;

	if (!gmu_ready() || !core_runs || !zap_is_loaded) {
		return false;
	}
	if (PE_current_console(&video) == 0 && video.v_width >= 64 && video.v_height >= 64 && video.v_width <= 4096 &&
	    video.v_height <= 4096) {
		target_width = (uint32_t)video.v_width;
		target_height = (uint32_t)video.v_height;
	} else {
		target_width = 1440;
		target_height = 3200;
	}
	target_row = (4 * target_width + 63) & ~63u;
	printf("sgpu: %u: the panel, as the boot loader's framebuffer has it: %lux%lu, %lu bytes a row, %lu bits a pixel; "
	    "the picture: %ux%u, %u bytes a row\n", step, (unsigned long)video.v_width, (unsigned long)video.v_height,
	    (unsigned long)video.v_rowBytes, (unsigned long)video.v_depth, target_width, target_height, target_row);
	if (target_row * target_height > TARGET_MOST) {
		return false;
	}

	announce("make a picture's worth of memory for the 3D core and have its 2D engine fill three bands of colour");
	if (!block_new(&core_space, &core_target, CORE_TARGET_ADDRESS, target_row * target_height, PTE_CORE)) {
		return false;
	}
	space_commit(&core_space);
	put(&smmu, "cb tlbiasid", context + SMMU_CB_TLBIASID, core_space.context);
	put(&smmu, "cb tlbsync", context + SMMU_CB_TLBSYNC, 1);
	if (!wait_for(&smmu, context + SMMU_CB_TLBSTATUS, 1, 0, 100)) {
		printf("sgpu: %u: the SMMU does not finish forgetting old translations\n", step);
		return false;
	}
	*word = 0;
	to_memory(core_scratch.memory + SCRATCH_FRAME, 4);

	ring_register(RB_CCU_CNTL, 0);
	ring_register(RB_CCU_CACHE_CNTL, 0);
	third = target_height / 3;
	ring_fill(0, third, 255, 128, 0);
	ring_fill(third, 2 * third, 255, 255, 255);
	ring_fill(2 * third, target_height, 0, 128, 255);
	ring_command(CP_EVENT_WRITE, 1);
	ring(EVENT_CCU_FLUSH_COLOR);
	ring_command(CP_EVENT_WRITE, 4);
	ring(EVENT_CACHE_CLEAN | EVENT_WRITE_ENABLED);
	ring(CORE_SCRATCH_ADDRESS + SCRATCH_FRAME);
	ring(0);
	ring(0x0d0e0d0e);
	ring_command(CP_WAIT_FOR_IDLE, 0);
	if (!ring_run("fill a picture")) {
		return false;
	}
	to_memory(core_scratch.memory + SCRATCH_FRAME, 4);
	printf("sgpu: %u: the word it writes when its caches are in memory: %#x (told: 0xd0e0d0e)\n", step, *word);
	to_memory(core_target.memory, core_target.size);
	right = target_pixel_is("at the top left", 0, 0, 255, 128, 0);
	right &= target_pixel_is("in the middle", target_width / 2, target_height / 2, 255, 255, 255);
	right &= target_pixel_is("at the bottom right", target_width - 1, target_height - 1, 0, 128, 255);
	if (!right) {
		printf("sgpu: %u: the picture is not what the 3D core was told to draw\n", step);
		return false;
	}
	MiniIOMobileFramebufferShow((const uint8_t *)core_target.memory, target_width, target_height, target_row);
	printf("sgpu: %u: A PICTURE DRAWN BY THE GPU IS ON THE PANEL: orange, white, blue from the top\n", step);
	return true;
}

/* ---- step 23: a triangle drawn by the 3D pipeline, with shaders of ours ------------------------------------ */

static const uint32_t draw_init[][2] = {
	{ 0x8e07, 0x00000068 },
	{ 0xae03, 0x10000402 },
	{ 0xae08, 0x00400000 },
	{ 0xae09, 0x00431800 },
	{ 0xae0a, 0x00800000 },
	{ 0xae6c, 0x00000000 },
	{ 0xae00, 0x10000000 },
	{ 0x9804, 0x00003f1f },
	{ 0x9e00, 0x00100000 },
	{ 0x9e24, 0x01585600 },
	{ 0xa600, 0x00008000 },
	{ 0xae06, 0x00000000 },
	{ 0xae6a, 0x00000000 },
	{ 0xae6b, 0x00000080 },
	{ 0xae73, 0x00000000 },
	{ 0xab02, 0x00000000 },
	{ 0xab01, 0x00000000 },
	{ 0xab22, 0x00000000 },
	{ 0xb310, 0x00000000 },
	{ 0x80a7, 0x00000000 },
	{ 0x8600, 0x00004800 },
	{ 0x8e01, 0x00000000 },
	{ 0x8899, 0x00000000 },
	{ 0x8e06, 0x02082000 },
	{ 0x960a, 0x00000001 },
	{ 0xaa02, 0x00000000 },
	{ 0xaa03, 0x00000000 },
	{ 0xb600, 0x13100000 },
	{ 0x9600, 0x02000000 },
	{ 0x8e04, 0x00000001 },
	{ 0xae04, 0x00000000 },
	{ 0xae0f, 0x0000003f },
	{ 0xab20, 0x00000000 },
	{ 0xb182, 0x00000000 },
	{ 0xa9a8, 0x00000000 },
	{ 0xab00, 0x00000005 },
	{ 0xa009, 0x00000003 },
	{ 0x8811, 0x00000010 },
	{ 0x8110, 0x00000002 },
	{ 0x8818, 0x00000000 },
	{ 0x9236, 0x00000000 },
	{ 0x9300, 0x00000000 },
	{ 0x9306, 0x00000001 },
	{ 0xb183, 0x00000000 },
	{ 0x80af, 0x00000000 },
	{ 0x9602, 0x00000000 },
	{ 0x9e72, 0x00000000 },
	{ 0xb309, 0x000000a2 },
	{ 0xa9cb, 0x000000fc },
	{ 0xa007, 0x00000000 },
	{ 0x8864, 0x00000000 },
	{ 0x8e09, 0x00000007 },
	{ 0x930a, 0x00000000 },
	{ 0x8c34, 0x00000000 },
	{ 0x88e5, 0xc0000000 },
	{ 0x9308, 0x00020000 },
	{ 0x9309, 0x001e0000 },
	{ 0x9b09, 0x00020000 },
};
static const uint32_t draw_pass[][2] = {
	{ 0xb307, 0x00000000 },
	{ 0x8890, 0x00000000 },
	{ 0x88d4, 0x00000000 },
	{ 0xab21, 0x00000000 },
	{ 0xb2d1, 0x00000000 },
	{ 0x80a1, 0x03000000 },
	{ 0x8800, 0x03000000 },
	{ 0x88d3, 0x00000000 },
	{ 0x8812, 0x000003ff },
	{ 0x88e4, 0x00000000 },
};
static const uint32_t draw_program[][2] = {
	{ 0xab1f, 0x01fffe9f },
	{ 0xa827, 0x00000102 },
	{ 0xa83f, 0x00000000 },
	{ 0xa867, 0x00000000 },
	{ 0xa898, 0x00000000 },
	{ 0xab03, 0x00000102 },
	{ 0xa823, 0x00000100 },
	{ 0xa83b, 0x00000000 },
	{ 0xa863, 0x00000000 },
	{ 0xa894, 0x00000000 },
	{ 0xab04, 0x00000100 },
	{ 0xa800, 0x00100100 },
	{ 0xa824, 0x00000001 },
	{ 0xa81b, 0x00000000 },
	{ 0xa81e, 0x00000000 },
	{ 0xa81f, 0x00000000 },
	{ 0xa820, 0x00000000 },
	{ 0xa821, 0x00000000 },
	{ 0xa825, 0x00000000 },
	{ 0xa82d, 0x00000000 },
	{ 0xa980, 0x81400100 },
	{ 0xab05, 0x00000001 },
	{ 0xa982, 0x00000000 },
	{ 0xa985, 0x00000000 },
	{ 0xa986, 0x00000000 },
	{ 0xa987, 0x00000000 },
	{ 0xa988, 0x00000000 },
	{ 0xa9a9, 0x00000000 },
	{ 0xaa01, 0x00000000 },
	{ 0x9b00, 0x00000000 },
	{ 0x9109, 0x00000000 },
	{ 0x9200, 0x00000000 },
	{ 0x9208, 0x00000000 },
	{ 0xa803, 0x0f000f04 },
	{ 0xa813, 0x00000400 },
	{ 0x9301, 0x00ff0408 },
	{ 0x9101, 0x00ffff00 },
	{ 0x9311, 0x00ffff00 },
	{ 0x8001, 0x00000000 },
	{ 0x9b01, 0x00000008 },
	{ 0xa802, 0x00000002 },
	{ 0x9104, 0x00ffffff },
	{ 0x9314, 0x00ffffff },
	{ 0x809b, 0x00000000 },
	{ 0xa9aa, 0x00000000 },
	{ 0x9b07, 0x00000006 },
	{ 0xa008, 0x00000006 },
	{ 0x910c, 0x00000006 },
	{ 0x910b, 0x00000000 },
	{ 0xa000, 0x00000202 },
	{ 0xa0d0, 0x0000000f },
	{ 0xa0d1, 0x0000004f },
	{ 0xa001, 0xfcfcfcfc },
	{ 0xa002, 0x0000fcfc },
	{ 0xa003, 0xfcfcfcfc },
	{ 0xa004, 0x000000fc },
	{ 0xa005, 0x0000fcfc },
	{ 0xa006, 0x00000000 },
	{ 0xa090, 0xc8200000 },
	{ 0xa091, 0x00000000 },
	{ 0xa092, 0xc8200200 },
	{ 0xa093, 0x00000000 },
	{ 0xa013, 0x00000020 },
	{ 0xa00e, 0x00000000 },
	{ 0xa00f, 0x00000000 },
	{ 0x9806, 0x00000000 },
	{ 0x8110, 0x00000002 },
	{ 0xa99e, 0x01ff7fc0 },
	{ 0xa9c7, 0x00000007 },
	{ 0xa9c8, 0xfcfcfcfc },
	{ 0xa9c9, 0xfcfcfc00 },
	{ 0xa9ca, 0xfcfcfcfc },
	{ 0xa9cb, 0x0000fcfc },
	{ 0xa9ae, 0x00000302 },
	{ 0xa9c6, 0x00000002 },
	{ 0x8005, 0x00000001 },
	{ 0x8809, 0x00000401 },
	{ 0x880a, 0x00000000 },
	{ 0x8810, 0x00000000 },
	{ 0x8101, 0x00000000 },
	{ 0x8109, 0x00000000 },
	{ 0x9212, 0xfffffff0 },
	{ 0x9213, 0xffffffff },
	{ 0x9214, 0xffffffff },
	{ 0x9215, 0xffffffff },
	{ 0x9304, 0xff01ff04 },
	{ 0xa98c, 0xfcfcfc00 },
	{ 0xa98e, 0x00000004 },
	{ 0xa98b, 0x0000000f },
	{ 0xaa02, 0x00000000 },
	{ 0xaa03, 0x00000000 },
	{ 0x880b, 0x00000000 },
	{ 0x880d, 0x0000000f },
	{ 0x8000, 0x00000381 },
	{ 0x8090, 0x00000000 },
	{ 0x9108, 0x00000003 },
	{ 0x9809, 0x00000003 },
	{ 0x9307, 0x00000003 },
	{ 0x9107, 0x00000000 },
	{ 0x9317, 0x00000000 },
	{ 0x8801, 0x00000000 },
	{ 0x8116, 0x00000000 },
	{ 0x980a, 0x00000000 },
	{ 0x8099, 0x00000000 },
	{ 0x80d0, 0x00000000 },
	{ 0x80d1, 0x7fff7fff },
	{ 0x80b0, 0x00000000 },
	{ 0x80b1, 0x7fff7fff },
	{ 0x8004, 0x00000000 },
	{ 0xb300, 0x00000000 },
	{ 0x80a2, 0x00000000 },
	{ 0x8802, 0x00000000 },
	{ 0xb301, 0x00000004 },
	{ 0x80a3, 0x00000004 },
	{ 0x8803, 0x00000004 },
	{ 0xa98d, 0x00000001 },
	{ 0x880c, 0x00000001 },
	{ 0xa989, 0x00000000 },
	{ 0x8865, 0xffff0000 },
	{ 0x8870, 0x00000000 },
	{ 0x8871, 0x00000000 },
	{ 0x8114, 0x00000000 },
	{ 0x8094, 0x00000000 },
	{ 0x8880, 0x00000000 },
	{ 0x8115, 0x00000000 },
	{ 0x8888, 0x00000000 },
	{ 0x8889, 0x00000000 },
	{ 0x8887, 0x00000000 },
	{ 0xa996, 0x00000030 },
	{ 0x8820, 0x00000780 },
	{ 0x8821, 0x00000000 },
	{ 0x8822, 0x00002030 },
	{ 0x8824, 0x00000000 },
	{ 0x8827, 0x00000000 },
	{ 0x880f, 0x00000000 },
	{ 0xa98a, 0x00000000 },
	{ 0x8100, 0x00000000 },
	{ 0x8898, 0x00000000 },
	{ 0x810b, 0x00000000 },
	{ 0x8113, 0x00000000 },
	{ 0x88f4, 0x00000000 },
	{ 0xa9ad, 0x00000000 },
	{ 0x80f4, 0x00000000 },
	{ 0x8102, 0x00000030 },
	{ 0x80a0, 0x00000002 },
	{ 0x8891, 0x00000001 },
	{ 0x880e, 0x00000000 },
	{ 0xa9ac, 0x00000000 },
};
#define GRAS_SC_WINDOW_SCISSOR_TL 0x80f0
#define GRAS_SC_WINDOW_SCISSOR_BR 0x80f1
#define GRAS_A2D_SCISSOR_TL     0x840a
#define GRAS_A2D_SCISSOR_BR     0x840b
#define SP_VS_BASE              0xa81c
#define SP_PS_BASE              0xa983
#define RB_MRT0_PITCH           0x8823
#define RB_MRT0_BASE            0x8825
#define VFD_VERTEX_BUFFER0_BASE 0xa010
#define VFD_VERTEX_BUFFER0_SIZE 0xa012

#define CP_SET_MODE             0x63
#define CP_SET_VISIBILITY_OVERRIDE 0x64
#define CP_SET_MARKER           0x65
#define CP_DRAW_INDX_OFFSET     0x38
#define MARKER_DIRECT_RENDER    1
#define DRAW_TRIANGLES_AUTO     (4u | 2u << 6)
#define EVENT_CCU_INVALIDATE_DEPTH 0x18
#define EVENT_CCU_INVALIDATE_COLOR 0x19
#define EVENT_LRZ_CACHE_INVALIDATE 0x28
#define EVENT_CACHE_INVALIDATE  0x33
#define CORE_DRAW_ADDRESS       0x40300000u
#define DRAW_VS                 0x000
#define DRAW_FS                 0x080
#define DRAW_VERTICES           0x100
#define SCRATCH_DRAW            0x020
#define FLOAT_ONE               0x3f800000u

static const uint32_t shader_vs[] = {
	0x00000000, 0x00000000,
	0x00000000, 0x03000000,
};
static const uint32_t shader_fs[] = {
	0x00002000, 0x47308b04,
	0x00000000, 0x00000500,
	0x00000000, 0x03000000,
};

static struct gpu_block core_draw;

static void
ring_registers(const uint32_t (*list)[2], uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		ring_register(list[i][0], list[i][1]);
	}
}

static void
ring_event(uint32_t event)
{
	ring_command(CP_EVENT_WRITE, 1);
	ring(event);
}

static uint32_t
float_bits(uint32_t n)
{
	uint32_t top = 31;

	if (n == 0) {
		return 0;
	}
	while (!(n >> top)) {
		top--;
	}
	return (127 + top) << 23 | ((top > 23 ? n >> (top - 23) : n << (23 - top)) & 0x7fffff);
}

static void
draw_vertex(uint32_t *vertex, uint32_t x, uint32_t y, uint32_t rgb)
{
	vertex[0] = float_bits(x);
	vertex[1] = float_bits(y);
	vertex[2] = 0;
	vertex[3] = FLOAT_ONE;
	vertex[4] = rgb & 4 ? FLOAT_ONE : 0;
	vertex[5] = rgb & 2 ? FLOAT_ONE : 0;
	vertex[6] = rgb & 1 ? FLOAT_ONE : 0;
	vertex[7] = FLOAT_ONE;
}

static bool
target_pixel_near(const char *where, uint32_t x, uint32_t y, uint8_t red, uint8_t green, uint8_t blue)
{
	const volatile uint8_t *pixel = target_pixel(x, y);
	bool near = pixel[0] + 12 >= blue && pixel[0] <= blue + 12 && pixel[1] + 12 >= green && pixel[1] <= green + 12 &&
	    pixel[2] + 12 >= red && pixel[2] <= red + 12;

	printf("sgpu: %u: the pixel %s (%u, %u) is %02x %02x %02x %02x (blue green red alpha; about %02x %02x %02x ff "
	    "expected)%s\n", step, where, x, y, pixel[0], pixel[1], pixel[2], pixel[3], blue, green, red,
	    near ? "" : ": NOT WHAT IT SHOULD BE");
	return near;
}

static bool
step_triangle(void)
{
	volatile uint32_t *word = (volatile uint32_t *)(core_scratch.memory + SCRATCH_DRAW);
	uint32_t context = smmu_context(&core_space), *vertices;
	uint32_t top_x, top_y, left_x, right_x, bottom_y, middle_x, middle_y;
	bool right;

	if (!gmu_ready() || !core_runs || core_target.memory == 0) {
		return false;
	}
	announce("make memory for two shaders of ours and three vertices; have the 3D pipeline draw a triangle with them");
	if (!block_new(&core_space, &core_draw, CORE_DRAW_ADDRESS, 4096, PTE_CORE)) {
		return false;
	}
	space_commit(&core_space);
	put(&smmu, "cb tlbiasid", context + SMMU_CB_TLBIASID, core_space.context);
	put(&smmu, "cb tlbsync", context + SMMU_CB_TLBSYNC, 1);
	if (!wait_for(&smmu, context + SMMU_CB_TLBSTATUS, 1, 0, 100)) {
		printf("sgpu: %u: the SMMU does not finish forgetting old translations\n", step);
		return false;
	}
	memcpy((void *)(core_draw.memory + DRAW_VS), shader_vs, sizeof(shader_vs));
	memcpy((void *)(core_draw.memory + DRAW_FS), shader_fs, sizeof(shader_fs));
	top_x = target_width / 2;
	top_y = target_height / 5;
	left_x = target_width / 10;
	right_x = target_width - target_width / 10;
	bottom_y = target_height * 7 / 10;
	vertices = (uint32_t *)(core_draw.memory + DRAW_VERTICES);
	draw_vertex(vertices, top_x, top_y, 4);
	draw_vertex(vertices + 8, left_x, bottom_y, 2);
	draw_vertex(vertices + 16, right_x, bottom_y, 1);
	to_memory(core_draw.memory, core_draw.size);
	*word = 0;
	to_memory(core_scratch.memory + SCRATCH_DRAW, 4);

	ring_register(RB_CCU_CNTL, 0);
	ring_register(RB_CCU_CACHE_CNTL, 0);
	ring_fill(0, target_height, 32, 32, 32);
	ring_event(EVENT_CCU_FLUSH_COLOR);
	ring_command(CP_WAIT_FOR_IDLE, 0);

	ring_event(EVENT_CCU_INVALIDATE_COLOR);
	ring_event(EVENT_CCU_INVALIDATE_DEPTH);
	ring_event(EVENT_LRZ_CACHE_INVALIDATE);
	ring_event(EVENT_CACHE_INVALIDATE);
	ring_command(CP_WAIT_FOR_IDLE, 0);
	ring_registers(draw_init, sizeof(draw_init) / sizeof(draw_init[0]));
	ring_command(CP_WAIT_FOR_IDLE, 0);

	ring_registers(draw_pass, sizeof(draw_pass) / sizeof(draw_pass[0]));
	ring_register(GRAS_SC_WINDOW_SCISSOR_TL, 0);
	ring_register(GRAS_SC_WINDOW_SCISSOR_BR, (target_width - 1) | (target_height - 1) << 16);
	ring_register(GRAS_A2D_SCISSOR_TL, 0);
	ring_register(GRAS_A2D_SCISSOR_BR, (target_width - 1) | (target_height - 1) << 16);
	ring_command(CP_SET_MARKER, 1);
	ring(MARKER_DIRECT_RENDER);
	ring_event(EVENT_CCU_INVALIDATE_COLOR);
	ring_event(EVENT_CCU_INVALIDATE_DEPTH);
	ring_command(CP_SET_VISIBILITY_OVERRIDE, 1);
	ring(1);
	ring_command(CP_SET_MODE, 1);
	ring(0);

	ring_registers(draw_program, sizeof(draw_program) / sizeof(draw_program[0]));
	ring_register(SP_VS_BASE, CORE_DRAW_ADDRESS + DRAW_VS);
	ring_register(SP_VS_BASE + 1, 0);
	ring_register(SP_PS_BASE, CORE_DRAW_ADDRESS + DRAW_FS);
	ring_register(SP_PS_BASE + 1, 0);
	ring_register(VFD_VERTEX_BUFFER0_BASE, CORE_DRAW_ADDRESS + DRAW_VERTICES);
	ring_register(VFD_VERTEX_BUFFER0_BASE + 1, 0);
	ring_register(VFD_VERTEX_BUFFER0_SIZE, 3 * 32);
	ring_register(RB_MRT0_PITCH, target_row >> 6);
	ring_register(RB_MRT0_BASE, CORE_TARGET_ADDRESS);
	ring_register(RB_MRT0_BASE + 1, 0);

	ring_command(CP_DRAW_INDX_OFFSET, 3);
	ring(DRAW_TRIANGLES_AUTO);
	ring(1);
	ring(3);

	ring_event(EVENT_CCU_FLUSH_COLOR);
	ring_command(CP_EVENT_WRITE, 4);
	ring(EVENT_CACHE_CLEAN | EVENT_WRITE_ENABLED);
	ring(CORE_SCRATCH_ADDRESS + SCRATCH_DRAW);
	ring(0);
	ring(0x0d0e0d0e);
	ring_command(CP_WAIT_FOR_IDLE, 0);
	if (!ring_run("draw a triangle")) {
		return false;
	}
	to_memory(core_scratch.memory + SCRATCH_DRAW, 4);
	printf("sgpu: %u: the word it writes when its caches are in memory: %#x (told: 0xd0e0d0e)\n", step, *word);
	to_memory(core_target.memory, core_target.size);
	middle_x = (top_x + left_x + right_x) / 3;
	middle_y = (top_y + 2 * bottom_y) / 3;
	right = target_pixel_near("in a corner, outside the triangle", 2, 2, 32, 32, 32);
	right &= target_pixel_near("in the middle of the triangle (a third of each colour)", middle_x, middle_y, 85, 85, 85);
	right &= target_pixel_near("just under its top (red)", top_x, top_y + 4, 255, 0, 0);
	target_pixel_near("just inside its bottom left (green)", left_x + 8, bottom_y - 2, 0, 255, 0);
	target_pixel_near("just inside its bottom right (blue)", right_x - 8, bottom_y - 2, 0, 0, 255);
	MiniIOMobileFramebufferShow((const uint8_t *)core_target.memory, target_width, target_height, target_row);
	if (!right) {
		printf("sgpu: %u: the picture is not what the 3D pipeline was told to draw (it is on the panel as it is)\n", step);
		return false;
	}
	printf("sgpu: %u: A TRIANGLE DRAWN BY THE GPU'S 3D PIPELINE AND SHADERS OF OURS IS ON THE PANEL\n", step);
	return true;
}

/* ---- shutdown and stale cleanup ------------------------------------------------------------------------ */

static void
core_bus_halt(void)
{
	wr(gbif.base + GBIF_HALT, 1);
	for (int i = 0; i < 100000 && !(rd(gbif.base + GBIF_HALT_ACK) & 1); i++) {
	}
	wr(gbif.base + GBIF_HALT, 2);
	for (int i = 0; i < 100000 && !(rd(gbif.base + GBIF_HALT_ACK) & 2); i++) {
	}
	wr(gbif.base + GBIF_HALT, 0);
}

static void
gx_off(void)
{
	uint32_t gx = rd(gpucc.base + GPUCC_GX_GDSCR);

	if (gx & GDSC_POWER_ON) {
		wr(gpucc.base + GPUCC_GX_GDSCR, gx | GDSC_SW_COLLAPSE);
		wait_for(&gpucc, GPUCC_GX_GDSCR, GDSC_POWER_ON, 0, 100);
		printf("sgpu: the 3D core's switch was left on: turned off (%#x)\n", rd(gpucc.base + GPUCC_GX_GDSCR));
	}
}

static void
gmu_stop(void)
{
	if (core_runs) {
		printf("sgpu: the 3D core before it is stopped: status %#x, interrupts %#x, ring read up to %u of %u\n",
		    rd(gpu.base + RBBM_STATUS), rd(gpu.base + RBBM_INT_0_STATUS), rd(gpu.base + CP_RB_RPTR), ring_at);
		core_bus_halt();
		printf("sgpu: the GPU block's bus halted and let go again (gbif halt_ack %#x)\n", rd(gbif.base + GBIF_HALT_ACK));
		core_runs = false;
	}
	if (core_asked) {
		wr(gmu.base + GMU_HOST2GMU_INTR_SET, GMU_CORE_RELEASE);
		sleep_ms(1);
		core_asked = core_is_on = false;
	}
	if (gmu_started) {
		uint32_t slumber[3] = { 0, 0, 0 };

		wr(gmu.base + GMU_POWER_COUNTER_ENABLE, 0);
		printf("sgpu: telling the GMU to drop its votes (\"prepare slumber\")\n");
		hfi_send("\"prepare slumber\"", HFI_PREPARE_SLUMBER, slumber, 3);
		wr(gmu.base + GMU_AO_AHB_FENCE_CTRL, 0);
		gmu_started = false;
	}
	if (gmu_runs) {
		wr(gmu.base + GMU_CM3_SYSRESET, 1);
		gmu_runs = false;
	}
	if (hfi_up) {
		hfi_up = false;
		gx_off();
	}
	if (zap_is_loaded) {
		printf("sgpu: the zap shader: %s\n", zap_unload() ? "TrustZone has given it up" :
		    "TRUSTZONE DOES NOT GIVE IT UP; the next kernel will find it there");
		zap_is_loaded = false;
	}
	if (rscc_set_up && !(rd(rscc.base + RSCC_RSC_STATUS0_DRV0) & RSCC_ASLEEP)) {
		wr(gmu.base + GMU_RSCC_CONTROL_REQ, 1);
		wait_for(&rscc, RSCC_RSC_STATUS0_DRV0, RSCC_ASLEEP, RSCC_ASLEEP, 10);
		wr(gmu.base + GMU_RSCC_CONTROL_REQ, 0);
		printf("sgpu: the GMU's RSC: status %#x\n", rd(rscc.base + RSCC_RSC_STATUS0_DRV0));
	}
	if (lpac_stream_is_on) {
		wr(smmu.base + SMMU_SMR(LPAC_MATCH), 0);
		wr(smmu.base + SMMU_S2CR(LPAC_MATCH), SMMU_S2CR_FAULT);
		lpac_stream_is_on = false;
	}
	if (core_space_is_on) {
		space_faulted(&core_space);
		space_off(&core_space, CORE_MATCH);
		core_space_is_on = false;
	}
	if (gmu_space_is_on) {
		space_off(&gmu_space, GMU_MATCH);
		gmu_space_is_on = false;
	}
	if (tcm_retained) {
		wr(cx_misc.base + CX_MISC_TCM_RET_CNTL, 0);
		tcm_retained = false;
	}
}

static bool
stale_stop(void)
{
	uint64_t answer;

	need(&gmu);
	need(&rscc);
	need(&gbif);
	need(&gpu);
	if (!(rd(gpucc.base + GPUCC_CX_GMU_CBCR) & CBCR_OFF)) {
		get(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET);
		get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT);
		if (rd(gpucc.base + GPUCC_GX_GDSCR) & GDSC_POWER_ON) {
			core_bus_halt();
		}
		put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
		answer = ~0ull;
		printf("sgpu: %u: a zap shader of that kernel: %s\n", step, scm("to give up the zap shader", SCM_64 | SCM_SIP |
		    SCM_PAS_SHUTDOWN, PAS_GPU, &answer) == 0 && answer == 0 ? "given up" : "none, or not given up");
		gx_off();
		if (rd(rscc.base + RSCC_SEQ_MEM_0_DRV0_A7) == 0xeaaae5a0 && !(rd(rscc.base + RSCC_RSC_STATUS0_DRV0) & RSCC_ASLEEP)) {
			put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 1);
			wait_for(&rscc, RSCC_RSC_STATUS0_DRV0, RSCC_ASLEEP, RSCC_ASLEEP, 100);
			get(&rscc, "rsc_status0_drv0", RSCC_RSC_STATUS0_DRV0);
			put(&gmu, "rscc_control_req", GMU_RSCC_CONTROL_REQ, 0);
		}
	} else {
		printf("sgpu: %u: the GMU's clock is off: its registers are left alone\n", step);
		gx_off();
	}
	if (!(rd(gpucc.base + GPUCC_HLOS1_VOTE_GPU_SMMU_CBCR) & CBCR_OFF) && smmu_layout()) {
		for (uint32_t i = 0; i < 3; i++) {
			put(&smmu, "smr", SMMU_SMR(i), 0);
			put(&smmu, "s2cr", SMMU_S2CR(i), SMMU_S2CR_FAULT);
		}
		put(&smmu, "cb0 sctlr", smmu_pages * smmu_page + SMMU_CB_SCTLR, 0);
		put(&smmu, "cb1 sctlr", (smmu_pages + 1) * smmu_page + SMMU_CB_SCTLR, 0);
	}
	put(&cx_misc, "tcm_ret_cntl", CX_MISC_TCM_RET_CNTL, 0);
	put(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR, (rd(gpucc.base + GPUCC_CX_GDSCR) & ~GDSC_RETAIN_FF) | GDSC_SW_COLLAPSE);
	for (int i = 0; i < 1000 && cx_is_on(); i++) {
		sleep_us(100);
	}
	get(&gpucc, "cx_gdscr", GPUCC_CX_GDSCR);
	get(&gpucc, "cx_gds_hw_ctrl", GPUCC_CX_GDS_HW_CTRL);
	if (cx_is_on()) {
		printf("sgpu: %u: CX STAYS ON (someone else's vote?): a restart of the phone gets the GPU back\n", step);
		return false;
	}
	printf("sgpu: %u: what the earlier kernel left is off; going on from nothing\n", step);
	return true;
}

static void
undo(void)
{
	if (!cx_started && clocks_started_count == 0 && pll_votes_set == 0 && rcgs_forced_count == 0 && !gmu_space_is_on &&
	    !core_space_is_on) {
		return;
	}
	step = 0;
	printf("sgpu: turning off again what the steps turned on\n");
	gmu_stop();
	for (unsigned i = clocks_started_count; i-- > 0;) {
		wr(gpucc.base + clocks_started[i].cbcr, rd(gpucc.base + clocks_started[i].cbcr) & ~CBCR_ENABLE);
	}
	for (unsigned i = 0; i < rcgs_forced_count; i++) {
		wr(gpucc.base + rcgs_forced[i], rd(gpucc.base + rcgs_forced[i]) & ~RCG_ROOT_EN);
	}
	if (pll_votes_set) {
		wr(gcc.base + GCC_PLL_VOTE, rd(gcc.base + GCC_PLL_VOTE) & ~pll_votes_set);
	}
	if (cx_started) {
		wr(gpucc.base + GPUCC_CX_GDSCR, (rd(gpucc.base + GPUCC_CX_GDSCR) & ~GDSC_RETAIN_FF) | GDSC_SW_COLLAPSE);
		sleep_us(100);
	}
	printf("sgpu: done: cx_gdscr %#x, cx_gds_hw_ctrl %#x, cx_gmu %#x, pll votes %#x\n", rd(gpucc.base + GPUCC_CX_GDSCR),
	    rd(gpucc.base + GPUCC_CX_GDS_HW_CTRL), rd(gpucc.base + GPUCC_CX_GMU_CBCR), rd(gcc.base + GCC_PLL_VOTE));
}

/* ---- the GPU kept on, for the system to draw with (gpu=1) ----------------------------------------------- */

#define GPU_CHIP_ID             0x43051401ull
#define GPU_ADDRESSES_START     0x50000000ull
#define GPU_ADDRESSES_SIZE      0xb0000000ull
#define GPU_FENCE_AT            0x040
#define GPU_PROGRESS_AT         0x080
#define GPU_TIMES_AT            0x400
#define GPU_TIMES               64
#define GPU_HIGHEST_BANK_BIT    16
#define GPU_UBWC_SWIZZLE        6
#define CP_REG_TO_MEM           0x3e
#define CP_INDIRECT_BUFFER      0x3f
#define CP_SCRATCH_REG2         0x0885
#define CP_IB1_BASE             GPU_WORD(0x0928)
#define CP_IB1_REM_SIZE         GPU_WORD(0x092a)
#define CP_IB2_BASE             GPU_WORD(0x092b)
#define CP_IB2_REM_SIZE         GPU_WORD(0x092d)
#define THREAD_SYNC             (1u << 31)
#define THREAD_BR               1
#define THREAD_BOTH             3
#define RBBM_NC_MODE_CNTL       GPU_WORD(0x0534)
#define UCHE_MODE_CNTL          GPU_WORD(0x0e01)
#define GRAS_NC_MODE_CNTL       GPU_WORD(0x8602)
#define RB_NC_MODE_CNTL         GPU_WORD(0x8e08)
#define SP_NC_MODE_CNTL         GPU_WORD(0xae02)
#define TPL1_NC_MODE_CNTL       GPU_WORD(0xb604)

static bool gpu_kept;
static uint32_t gpu_fence;
static uint32_t gpu_timed;
static uint64_t gpu_ticks;
static uint32_t gpu_timed_count;
static uint64_t dcvs_ticks;
static uint32_t gpu_timed_by[7];
static uint32_t gpu_chicken, gpu_chickened;
static uint32_t gpu_chicken_skip;
static uint32_t gpu_nop, gpu_nopped;
static uint32_t gpu_wfi;
static uint32_t gpu_exact = 1;
static uint32_t gpu_ccu_flush;
static uint32_t gpu_ccu_inv = 1;
static uint32_t gpu_bisect;
#define GPU_KEPT_SUBMISSIONS    8
#define GPU_KEPT_COMMANDS       16
static struct {
	uint32_t fence, count;
	uint64_t address[GPU_KEPT_COMMANDS];
	uint32_t words[GPU_KEPT_COMMANDS];
} gpu_sent[GPU_KEPT_SUBMISSIONS];
#define GPU_DUMP_WORDS          4096
#define GPU_DUMP_ALL            24576
#define GPU_DUMP_BUFFERS        96
#define CP_SET_DRAW_STATE       0x43
#define CP_SDS_BASE             GPU_WORD(0x092e)
#define CP_SDS_REM_SIZE         GPU_WORD(0x0930)
#define CP_MRB_BASE             GPU_WORD(0x0931)
#define CP_MRB_REM_SIZE         GPU_WORD(0x0933)
#define CP_BV_RB_RPTR           GPU_WORD(0x0a66)
#define CP_BV_IB1_BASE          GPU_WORD(0x0a6d)
#define CP_BV_IB1_REM_SIZE      GPU_WORD(0x0a70)
#define CP_BV_IB2_BASE          GPU_WORD(0x0a71)
#define CP_BV_IB2_REM_SIZE      GPU_WORD(0x0a74)
static uint64_t gpu_dumped[GPU_DUMP_BUFFERS];
static uint32_t gpu_dumped_count, gpu_dumped_words;

static void
gpu_ubwc(void)
{
	uint32_t hbb = GPU_HIGHEST_BANK_BIT - 13, hbb_hi = hbb >> 2, hbb_lo = hbb & 3;
	uint32_t mode = GPU_UBWC_SWIZZLE & 1, level2_off = !(GPU_UBWC_SWIZZLE & 2);

	put(&gpu, "rb_nc_mode_cntl", RB_NC_MODE_CNTL, level2_off << 12 | 1u << 11 | hbb_hi << 10 | 1u << 4 | hbb_lo << 1 | mode);
	put(&gpu, "tpl1_nc_mode_cntl", TPL1_NC_MODE_CNTL, level2_off << 6 | hbb_hi << 4 | hbb_lo << 1 | mode);
	put(&gpu, "sp_nc_mode_cntl", SP_NC_MODE_CNTL, level2_off << 12 | hbb_hi << 10 | 2u << 4 | hbb_lo << 1 | mode);
	put(&gpu, "gras_nc_mode_cntl", GRAS_NC_MODE_CNTL, hbb_lo << 5);
	put(&gpu, "uche_mode_cntl", UCHE_MODE_CNTL, hbb_lo << 21);
	put(&gpu, "rbbm_nc_mode_cntl", RBBM_NC_MODE_CNTL, 1);
}

static bool
gpu_selftest(uint32_t test, const char *what)
{
	volatile uint32_t *mark = (volatile uint32_t *)(core_scratch.memory + GPU_PROGRESS_AT);
	uint32_t waited;

	ring_command(CP_THREAD_CONTROL, 1);
	ring(THREAD_SYNC | THREAD_BR);
	switch (test) {
	case 2:
		ring_event(EVENT_CCU_INVALIDATE_COLOR);
		ring_event(EVENT_CCU_INVALIDATE_DEPTH);
		ring_event(EVENT_LRZ_CACHE_INVALIDATE);
		ring_event(EVENT_CACHE_INVALIDATE);
		break;
	case 3:
		ring_command(CP_SET_MODE, 1);
		ring(0);
		ring_command(CP_THREAD_CONTROL, 1);
		ring(0x08000001);
		break;
	case 4:
		ring_register(0xab1f, 0x01fffeff);
		break;
	case 5:
		ring_registers(draw_init, sizeof(draw_init) / sizeof(draw_init[0]));
		break;
	}
	ring_command(CP_WAIT_FOR_IDLE, 0);
	ring_command(CP_MEM_WRITE, 3);
	ring(CORE_SCRATCH_ADDRESS + GPU_PROGRESS_AT);
	ring(0);
	ring(0x5e1f0000 | test);
	ring_command(CP_THREAD_CONTROL, 1);
	ring(THREAD_BOTH);
	ring_send();
	for (waited = 0; waited < 1000; waited++) {
		to_memory((vm_offset_t)mark, 4);
		if (*mark == (0x5e1f0000 | test)) {
			break;
		}
		sleep_us(100);
	}
	printf("sgpu: gpu: self-test %u (%s): %s after %u us; status %#x\n", test, what,
	    *mark == (0x5e1f0000 | test) ? "idle" : "NOT IDLE", 100 * waited, rd(gpu.base + RBBM_STATUS));
	return *mark == (0x5e1f0000 | test);
}

static uint32_t gpu_word(uint64_t address);
static void gpu_word_forget(void);
static uint64_t space_phys(const struct gpu_space *space, uint64_t address);

#define GPU_BISECT_AT           0xc00

static void
gpu_bisect_first(uint64_t address, uint32_t words)
{
	volatile uint32_t *copy = (volatile uint32_t *)(core_scratch.memory + GPU_BISECT_AT);
	volatile uint32_t *mark = (volatile uint32_t *)(core_scratch.memory + GPU_PROGRESS_AT);
	uint32_t at = 0, n = 0;

	printf("sgpu: gpu: bisect: first command buffer %#llx, %u words, cut short\n", (unsigned long long)address, words);
	while (at < words && at < (4096 - GPU_BISECT_AT) / 4) {
		uint32_t header = gpu_word(address + 4 * at), length, waited;

		if (header >> 28 == 4) {
			length = 1 + (header & 0x7f);
		} else if (header >> 28 == 7) {
			length = 1 + (header & 0x3fff);
		} else {
			printf("sgpu: gpu: bisect: not a command at word %u: %08x\n", at, header);
			return;
		}
		if (at + length > (4096 - GPU_BISECT_AT) / 4) {
			return;
		}
		for (uint32_t i = 0; i < length; i++) {
			copy[at + i] = gpu_word(address + 4 * (at + i));
		}
		at += length;
		n++;
		to_memory((vm_offset_t)copy, 4 * at);
		ring_command(CP_THREAD_CONTROL, 1);
		ring(THREAD_SYNC | THREAD_BOTH);
		ring_command(CP_INDIRECT_BUFFER, 3);
		ring(CORE_SCRATCH_ADDRESS + GPU_BISECT_AT);
		ring(0);
		ring(at);
		ring_command(CP_THREAD_CONTROL, 1);
		ring(THREAD_SYNC | THREAD_BR);
		ring_command(CP_WAIT_FOR_IDLE, 0);
		ring_command(CP_MEM_WRITE, 3);
		ring(CORE_SCRATCH_ADDRESS + GPU_PROGRESS_AT);
		ring(0);
		ring(0xb15e0000 | n);
		ring_command(CP_THREAD_CONTROL, 1);
		ring(THREAD_BOTH);
		ring_send();
		for (waited = 0; waited < 500; waited++) {
			to_memory((vm_offset_t)mark, 4);
			if (*mark == (0xb15e0000 | n)) {
				break;
			}
			sleep_us(100);
		}
		printf("sgpu: gpu: bisect: commands 1 to %u (to word %u; the last: %08x %08x %08x %08x): %s; status %#x\n", n, at,
		    copy[at - length], length > 1 ? copy[at - length + 1] : 0, length > 2 ? copy[at - length + 2] : 0,
		    length > 3 ? copy[at - length + 3] : 0, *mark == (0xb15e0000 | n) ? "idle" : "NOT IDLE",
		    rd(gpu.base + RBBM_STATUS));
		if (*mark != (0xb15e0000 | n)) {
			return;
		}
	}
	printf("sgpu: gpu: bisect: the whole of it comes back idle\n");
}

static void
gpu_keep(void)
{
	step = 0;
	if (gpu_selftest(1, "a wait, before the UBWC registers")) {
		gpu_ubwc();
		(void)(gpu_selftest(1, "a wait") && gpu_selftest(2, "cache invalidations") &&
		    gpu_selftest(3, "CP_SET_MODE and CP_THREAD_CONTROL") && gpu_selftest(4, "SP_UPDATE_CNTL") &&
		    gpu_selftest(5, "A750 initial draw state"));
	} else {
		gpu_ubwc();
	}
	bzero((void *)(core_scratch.memory + GPU_FENCE_AT), 4);
	bzero((void *)(core_scratch.memory + GPU_TIMES_AT), 16 * GPU_TIMES);
	to_memory(core_scratch.memory, 4096);
	PE_parse_boot_argn("gpu_exact", &gpu_exact, sizeof(gpu_exact));
	PE_parse_boot_argn("gpu_ccu_flush", &gpu_ccu_flush, sizeof(gpu_ccu_flush));
	PE_parse_boot_argn("gpu_ccu_inv", &gpu_ccu_inv, sizeof(gpu_ccu_inv));
	PE_parse_boot_argn("gpu_chicken", &gpu_chicken, sizeof(gpu_chicken));
	PE_parse_boot_argn("gpu_chicken_skip", &gpu_chicken_skip, sizeof(gpu_chicken_skip));
	PE_parse_boot_argn("gpu_wfi", &gpu_wfi, sizeof(gpu_wfi));
	PE_parse_boot_argn("gpu_nop", &gpu_nop, sizeof(gpu_nop));
	PE_parse_boot_argn("gpu_bisect", &gpu_bisect, sizeof(gpu_bisect));
	PE_parse_boot_argn("gpu_log", &gpu_log, sizeof(gpu_log));
	PE_parse_boot_argn("gpu_va", &gpu_va, sizeof(gpu_va));
	hakios_gpu_addresses(GPU_ADDRESSES_START, GPU_ADDRESSES_SIZE);
	gpu_kept = true;
	printf("sgpu: THE GPU STAYS ON for the system to draw with: the service HakiosGPU (Adreno 750 at %u MHz, ccu_flush=%u, ccu_inv=%u, va=%u)\n",
	    gpu_speeds[speed_index].khz / 1000, gpu_ccu_flush, gpu_ccu_inv, gpu_va);
	HakiosGPUStart();
}

bool
adreno_a750_gpu_ready(void)
{
	return gpu_kept;
}

void
adreno_a750_gpu_stop(void)
{
	uint32_t waited = 0;

	if (!gpu_kept) {
		return;
	}
	gpu_kept = false;
	while (!adreno_a750_gpu_done(gpu_fence) && waited < 5000) {
		sleep_us(100);
		waited++;
	}
	printf("sgpu: the run is about to end: the GPU is given back (%s after %u us)\n",
	    adreno_a750_gpu_done(gpu_fence) ? "it had finished what it was given" : "STILL AT WORK", 100 * waited);
	undo();
}

void
adreno_a750_stop(void)
{
	uint32_t dirty = 0;

	if (gpu_kept && !(PE_parse_boot_argn("adreno_dirty", &dirty, sizeof(dirty)) && dirty)) {
		HakiosGPUStop();
	}
}

uint32_t
adreno_a750_core_mhz(void)
{
	return gpu_kept && core_is_on ? gpu_speeds[speed_index].khz / 1000 : 0;
}

bool
adreno_a750_gpu_parameter(uint32_t which, uint64_t *value)
{
	switch (which) {
	case 0x01:
	case 0x08:
	case 0x09:
	case 0x0a:
	case 0x11:
		*value = 0;
		return true;
	case 0x02:
		*value = GMEM_SIZE;
		return true;
	case 0x06:
		*value = GMEM_START;
		return true;
	case 0x03:
		*value = GPU_CHIP_ID | (uint64_t)speed_bin << 32;
		return true;
	case 0x04:
		*value = gpu_speeds[speed_index].khz * 1000ull;
		return true;
	case 0x05:
		*value = mach_absolute_time();
		return true;
	case 0x07:
		*value = 1;
		return true;
	case 0x10:
		*value = GPU_HIGHEST_BANK_BIT;
		return true;
	case 0x12:
		*value = GPU_UBWC_SWIZZLE;
		return true;
	case 0x13:
		*value = 1;
		return true;
	case 0x14:
		*value = UCHE_TRAP_ADDRESS;
		return true;
	case 0x0e:
	case 0x0f:
		if (gpu_va == 0) {
			return false;
		}
		*value = which == 0x0e ? GPU_ADDRESSES_START : GPU_ADDRESSES_SIZE;
		return true;
	default:
		return false;
	}
}

bool
adreno_a750_gpu_map(uint64_t address, uint64_t phys, bool read_only)
{
	return space_map(&core_space, address, phys, PTE_CORE | (read_only ? PTE_READ_ONLY : 0));
}

static bool
gpu_forget(void)
{
	uint32_t context = smmu_context(&core_space);

	if (!gpu_kept) {
		return true;
	}
	wr(smmu.base + context + SMMU_CB_TLBIASID, core_space.context);
	wr(smmu.base + context + SMMU_CB_TLBSYNC, 1);
	for (int i = 0; i < 1000 && (rd(smmu.base + context + SMMU_CB_TLBSTATUS) & 1); i++) {
		spin_us(10);
	}
	return (rd(smmu.base + context + SMMU_CB_TLBSTATUS) & 1) == 0;
}

void
adreno_a750_gpu_mapped(void)
{
	space_commit(&core_space);
	(void)gpu_forget();
}

bool
adreno_a750_gpu_unmap(uint64_t address, uint64_t size)
{
	for (uint64_t offset = 0; offset < size; offset += 4096) {
		space_map(&core_space, address + offset, 0, 0);
	}
	space_commit(&core_space);
	if (!gpu_forget()) {
		printf("sgpu: gpu: the SMMU's TLB did not finish invalidating %#llx..%#llx\n",
		    (unsigned long long)address, (unsigned long long)(address + size));
		return false;
	}
	return true;
}

void
adreno_a750_gpu_to_memory(void *start, uint64_t size)
{
	to_memory((vm_offset_t)start, size);
}

bool
adreno_a750_gpu_done(uint32_t fence)
{
	volatile uint32_t *word = (volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT);

	to_memory((vm_offset_t)word, 4);
	return (int32_t)(*word - fence) >= 0;
}

uint32_t
adreno_a750_gpu_last(void)
{
	return gpu_fence;
}

static const struct {
	uint32_t reg, value;
	const char *name;
} gpu_turnip[] = {
	{ 0xae08, 0x00400000, "SP_CHICKEN_BITS_1" },
	{ 0x8e07, 0x00000068, "RB_CCU_CNTL" },
	{ 0xa009, 0x00000003, "VFD_MODE_CNTL" },
	{ 0x8e09, 0x00000007, "RB_UNKNOWN_8E09" },
};

static bool
gpu_put(uint64_t address, uint32_t value)
{
	uint64_t phys = space_phys(&core_space, address);
	volatile uint32_t *word = (volatile uint32_t *)(phys != 0 ? phystokv(phys) : 0);

	if (word == NULL) {
		return false;
	}
	*word = value;
	to_memory((vm_offset_t)word, 4);
	return true;
}

#define CP_NOP                  0x10
#define CP_SET_AMBLE            0x55

static void
gpu_chicken_fix(uint64_t address, uint32_t words, unsigned depth)
{
	uint32_t calls = 0;

	for (uint32_t at = 0; at < words && at < GPU_DUMP_WORDS;) {
		uint32_t header = gpu_word(address + 4 * at), count;

		if (header >> 28 == 4) {
			uint32_t reg = header >> 8 & 0x7ffff, n = header & 0x7f;

			for (unsigned j = 0; j < sizeof(gpu_turnip) / sizeof(gpu_turnip[0]); j++) {
				uint64_t where = address + 4 * (at + 1 + gpu_turnip[j].reg - reg);
				uint64_t phys;
				volatile uint32_t *word;

				if ((gpu_chicken_skip & 1u << j) || gpu_turnip[j].reg < reg || gpu_turnip[j].reg >= reg + n ||
				    gpu_word(where) == gpu_turnip[j].value) {
					continue;
				}
				phys = space_phys(&core_space, where);
				word = (volatile uint32_t *)(phys != 0 ? phystokv(phys) : 0);
				if (word == NULL) {
					continue;
				}
				if (gpu_chickened++ < 16) {
					printf("sgpu: gpu: %s: %#x -> %#x in %#llx\n", gpu_turnip[j].name, *word, gpu_turnip[j].value,
					    (unsigned long long)(address + 4 * at));
				}
				*word = gpu_turnip[j].value;
				to_memory((vm_offset_t)word, 4);
			}
			at += 1 + n;
			continue;
		}
		if (header >> 28 != 7) {
			break;
		}
		count = header & 0x3fff;
		if (depth > 0 && gpu_nop != 0) {
			uint32_t command = header >> 16 & 0x7f;
			bool call = command == CP_INDIRECT_BUFFER && count == 3;
			bool nop = (command == CP_SET_AMBLE && (gpu_nop & 1)) || (call && calls > 0 && (gpu_nop & 2)) ||
			    (call && calls == 0 && (gpu_nop & 4));

			calls += call;
			if (nop && gpu_put(address + 4 * at, 7u << 28 | count | odd_parity(count) << 15 | CP_NOP << 16 |
			    odd_parity(CP_NOP) << 23)) {
				if (gpu_nopped++ < 16) {
					printf("sgpu: gpu: command %#x of %u words at %#llx made a CP_NOP\n", command, count,
					    (unsigned long long)(address + 4 * at));
				}
				at += 1 + count;
				continue;
			}
		}
		if (!(gpu_chicken_skip & 16) && (header >> 16 & 0x7f) == CP_EVENT_WRITE && count >= 1 &&
		    (gpu_word(address + 4 * (at + 1)) & 0xff) == 0x04) {
			uint64_t phys = space_phys(&core_space, address + 4 * (at + 1));
			volatile uint32_t *word = (volatile uint32_t *)(phys != 0 ? phystokv(phys) : 0);

			if (word != NULL) {
				if (gpu_chickened++ < 16) {
					printf("sgpu: gpu: CACHE_FLUSH_TS -> CACHE_CLEAN in %#llx\n",
					    (unsigned long long)(address + 4 * at));
				}
				*word = (*word & ~0xffu) | EVENT_CACHE_CLEAN;
				to_memory((vm_offset_t)word, 4);
			}
		}
		if (depth > 0 && (header >> 16 & 0x7f) == CP_INDIRECT_BUFFER && count == 3) {
			gpu_chicken_fix((uint64_t)gpu_word(address + 4 * (at + 2)) << 32 | gpu_word(address + 4 * (at + 1)),
			    gpu_word(address + 4 * (at + 3)) & 0xfffff, depth - 1);
		}
		at += 1 + count;
	}
}

static void
gpu_progress(uint32_t where)
{
	ring_command(CP_MEM_WRITE, 3);
	ring(CORE_SCRATCH_ADDRESS + GPU_PROGRESS_AT);
	ring(0);
	ring(where);
}

static void
ring_time(uint32_t fence, uint32_t end)
{
	ring_command(CP_REG_TO_MEM, 3);
	ring(CP_ALWAYS_ON_COUNTER / 4 | 2u << 18 | 1u << 30);
	ring(CORE_SCRATCH_ADDRESS + GPU_TIMES_AT + 16 * (fence % GPU_TIMES) + 8 * end);
	ring(0);
}

static void
gpu_times(void)
{
	volatile uint64_t *times = (volatile uint64_t *)(core_scratch.memory + GPU_TIMES_AT);
	uint32_t done;

	to_memory(core_scratch.memory, 4096);
	done = *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT);
	if (done - gpu_timed > GPU_TIMES) {
		gpu_timed = done - GPU_TIMES;
	}
	while (gpu_timed != done) {
		uint32_t slot = ++gpu_timed % GPU_TIMES;

		if (gpu_timed != 0 && times[2 * slot + 1] > times[2 * slot]) {
			static const uint32_t under[6] = { 1920, 4800, 9600, 19200, 38400, 76800 };
			uint64_t ticks = times[2 * slot + 1] - times[2 * slot];
			unsigned by = 0;

			if (gpu_log) {
				hakios_tl("tl: q %u took %llu\n", gpu_timed, (unsigned long long)(ticks * 10 / 192));
			}
			while (by < 6 && ticks >= under[by]) {
				by++;
			}
			gpu_timed_by[by]++;
			gpu_ticks += ticks;
			dcvs_ticks += ticks;
			gpu_timed_count++;
		}
	}
}

void
adreno_a750_gpu_worked(uint64_t *microseconds, uint32_t *submissions, uint32_t by[7])
{
	gpu_times();
	*microseconds = gpu_ticks * 10 / 192;
	*submissions = gpu_timed_count;
	memcpy(by, gpu_timed_by, sizeof(gpu_timed_by));
	bzero(gpu_timed_by, sizeof(gpu_timed_by));
	gpu_ticks = 0;
	gpu_timed_count = 0;
}

/* ---- DCVS, temperatures and counters ------------------------------------------------------------------- */

static uint32_t dcvs_on, dcvs_max, dcvs_low;
static uint32_t dcvs_touch_max, dcvs_th_trip = 800;
static uint64_t dcvs_window_start;
static uint64_t dcvs_time_at[GPU_SPEEDS];
static uint64_t dcvs_last_report, dcvs_since;
static uint32_t dcvs_changes, dcvs_failures;
static volatile uint32_t dcvs_thermal_cap;

static bool
dcvs_vote(uint32_t index)
{
	uint32_t vote[4] = { 0, 1, index, 0 };
	bool ok;

	hfi_quiet = true;
	ok = hfi_send("a speed", HFI_GX_BW_PERF_VOTE, vote, 4);
	hfi_quiet = false;
	if (ok) {
		speed_index = index;
		dcvs_changes++;
	} else {
		dcvs_failures++;
	}
	return ok;
}

#define SN_TSENS_STATUS(sensor) (0xa0 + 4 * (sensor))
#define SN_TSENS_VALID          (1u << 21)

static int32_t
tsens_hottest(struct block *b, unsigned first, unsigned last)
{
	int32_t best = -2730;

	if (!need(b)) {
		return best;
	}
	for (unsigned s = first; s <= last; s++) {
		for (unsigned again = 0; again < 4; again++) {
			uint32_t status = rd(b->base + SN_TSENS_STATUS(s));

			if (status & SN_TSENS_VALID) {
				int32_t t = (int32_t)(status << 20) >> 20;
				if (t > best) {
					best = t;
				}
				break;
			}
		}
	}
	return best;
}

#define PC_APERTURE             GPU_WORD(0x0a00)
#define PC_CNTL                 GPU_WORD(0x0500)
static const struct sgpu_counter {
	const char *name;
	uint16_t sel, ctr;
	uint8_t countable, br;
} sgpu_counters[] = {
	{ "busy", 0x0507, 0x031c, 6, 0 },
	{ "cp", 0x08d1, 0x0302, 2, 0 },
	{ "sp", 0xae80, 0x03a6, 0, 1 },
	{ "alu", 0xae81, 0x03a8, 1, 1 },
	{ "sp-stall-tp", 0xae82, 0x03aa, 4, 1 },
	{ "sp-noexec", 0xae83, 0x03ac, 7, 1 },
	{ "sp-stall-rb", 0xae84, 0x03ae, 6, 1 },
	{ "waves", 0xae85, 0x03b0, 9, 1 },
	{ "icl1-miss", 0xae86, 0x03b2, 52, 1 },
	{ "fs-full", 0xae87, 0x03b4, 40, 1 },
	{ "fs-half", 0xae88, 0x03b6, 41, 1 },
	{ "pixels", 0xae89, 0x03b8, 101, 1 },
	{ "eu-fs", 0xae8a, 0x03ba, 74, 1 },
	{ "tp", 0xb610, 0x038e, 0, 1 },
	{ "tp-l1-req", 0xb611, 0x0390, 6, 1 },
	{ "tp-l1-miss", 0xb612, 0x0392, 7, 1 },
	{ "rb", 0x8e10, 0x03d6, 0, 0 },
	{ "rb-starve-sp", 0x8e11, 0x03d8, 5, 0 },
	{ "rb-stall-ccu", 0x8e12, 0x03da, 44, 0 },
	{ "rb-stall-hlsq", 0x8e13, 0x03dc, 1, 0 },
	{ "ccu", 0x8e18, 0x035c, 0, 0 },
	{ "ccu-blocks", 0x8e19, 0x035e, 4, 0 },
	{ "ccu-partial", 0x8e1a, 0x0360, 7, 0 },
	{ "ccu-gmem-rd", 0x8e1b, 0x0362, 8, 0 },
	{ "ccu-gmem-wr", 0x8e1c, 0x0364, 9, 0 },
	{ "rb-fifo0-full", 0x8e14, 0x03de, 2, 0 },
	{ "uche-stall", 0x0e1c, 0x0376, 1, 0 },
	{ "rd-ch0", 0x0e1d, 0x0378, 27, 0 },
	{ "rd-ch1", 0x0e1e, 0x037a, 28, 0 },
	{ "wr-ch0", 0x0e1f, 0x037c, 52, 0 },
	{ "wr-ch1", 0x0e20, 0x037e, 53, 0 },
};
#define SGPU_COUNTERS ((uint32_t)(sizeof(sgpu_counters) / sizeof(sgpu_counters[0])))
static uint32_t sgpu_counters_on;
static uint64_t sgpu_counter_last[SGPU_COUNTERS];

static uint64_t
sgpu_counter_read(const struct sgpu_counter *c)
{
	uint32_t hi, lo, again;

	do {
		hi = rd(gpu.base + GPU_WORD(c->ctr + 1));
		lo = rd(gpu.base + GPU_WORD(c->ctr));
		again = rd(gpu.base + GPU_WORD(c->ctr + 1));
	} while (again != hi);
	return (uint64_t)hi << 32 | lo;
}

static void
sgpu_counters_select(void)
{
	wr(gpu.base + PC_CNTL, 1);
	for (uint32_t i = 0; i < SGPU_COUNTERS; i++) {
		const struct sgpu_counter *c = &sgpu_counters[i];

		wr(gpu.base + PC_APERTURE, c->br ? 1u << 12 : 0u);
		wr(gpu.base + GPU_WORD(c->sel), c->countable);
		wr(gpu.base + PC_APERTURE, 0);
		sgpu_counter_last[i] = sgpu_counter_read(c);
	}
}

static void
sgpu_counters_report(void)
{
	char line[900];
	size_t used = 0;
	uint64_t d[SGPU_COUNTERS];

	if (!sgpu_counters_on) {
		return;
	}
	for (uint32_t i = 0; i < SGPU_COUNTERS; i++) {
		uint64_t now = sgpu_counter_read(&sgpu_counters[i]);

		d[i] = now >= sgpu_counter_last[i] ? now - sgpu_counter_last[i] : 0;
		sgpu_counter_last[i] = now;
	}
	used += (size_t)snprintf(line + used, sizeof(line) - used, "busy %llu Mcycles;", (unsigned long long)(d[0] / 1000000));
	for (uint32_t i = 1; i < SGPU_COUNTERS && used + 40 < sizeof(line); i++) {
		if (i == 13 || i == 22) {
			printf("sgpu: counters per busy cycle, the last 5 s: %s\n", line);
			used = (size_t)snprintf(line, sizeof(line), "(more)");
		}
		if (sgpu_counters[i].ctr >= 0x0378 && sgpu_counters[i].ctr <= 0x037e) {
			used += (size_t)snprintf(line + used, sizeof(line) - used, " %s %llu MB/s", sgpu_counters[i].name,
			    (unsigned long long)(d[i] * 32 / 5 / 1000000));
		} else {
			used += (size_t)snprintf(line + used, sizeof(line) - used, " %s %llu.%02llu", sgpu_counters[i].name,
			    (unsigned long long)(d[0] ? d[i] / d[0] : 0), (unsigned long long)(d[0] ? d[i] * 100 / d[0] % 100 : 0));
		}
	}
	printf("sgpu: counters per busy cycle, the last 5 s: %s\n", line);
}

static bool
gpu_touch_boosted(uint64_t now)
{
	static uint64_t boost_ticks;

	if (boost_ticks == 0) {
		nanoseconds_to_absolutetime(600ull * NSEC_PER_MSEC, &boost_ticks);
	}
	return hakios_touch_last != 0 && now >= hakios_touch_last && (now - hakios_touch_last) < boost_ticks;
}

void
adreno_a750_gpu_dcvs(void)
{
	uint64_t now = mach_absolute_time(), window_ns, busy_us, period;
	uint32_t busy, want, top;

	if (!dcvs_on || !adreno_a750_gpu_ready()) {
		return;
	}
	if (dcvs_window_start == 0) {
		dcvs_window_start = dcvs_last_report = dcvs_since = now;
		dcvs_max = speed_index;
		PE_parse_boot_argn("sgpu_touch_max", &dcvs_touch_max, sizeof(dcvs_touch_max));
		PE_parse_boot_argn("sgpu_th_trip", &dcvs_th_trip, sizeof(dcvs_th_trip));
		if (dcvs_th_trip < 500 || dcvs_th_trip > 950) {
			dcvs_th_trip = 800;
		}
		{
			uint32_t on = 0;

			PE_parse_boot_argn("sgpu_counters", &on, sizeof(on));
			if (on) {
				sgpu_counters_select();
				sgpu_counters_on = 1;
				printf("sgpu: %u performance counters chosen (sgpu_counters=1)\n", SGPU_COUNTERS);
			}
		}
		return;
	}
	gpu_times();
	absolutetime_to_nanoseconds(now - dcvs_window_start, &window_ns);
	if (window_ns < 40 * NSEC_PER_MSEC) {
		return;
	}
	busy_us = dcvs_ticks * 10 / 192;
	dcvs_ticks = 0;
	busy = (uint32_t)(window_ns ? busy_us * 1000 * 100 / window_ns : 0);
	dcvs_time_at[speed_index] += now - dcvs_window_start;
	dcvs_window_start = now;
	want = speed_index;
	top = dcvs_max;
	if (dcvs_thermal_cap != 0 && dcvs_thermal_cap < top) {
		top = dcvs_thermal_cap;
	}
	if (gpu_touch_boosted(now)) {
		uint32_t tw = dcvs_touch_max != 0 && dcvs_touch_max < top ? dcvs_touch_max : top;
		want = tw > speed_index ? tw : speed_index;
		dcvs_low = 0;
	} else if (busy > 80) {
		want = speed_index + 2 > top ? top : speed_index + 2;
		dcvs_low = 0;
	} else if (busy < 45) {
		if (++dcvs_low >= 2 && speed_index > 1) {
			want = speed_index - 1;
			dcvs_low = 0;
		}
	} else {
		dcvs_low = 0;
	}
	if (want > top) {
		want = top;
	}
	if (want != speed_index && dcvs_failures < 8) {
		(void)dcvs_vote(want);
	}
	nanoseconds_to_absolutetime(5 * NSEC_PER_SEC, &period);
	if (now - dcvs_last_report >= period) {
		char line[512];
		size_t used = 0;
		uint64_t all = now - dcvs_since;
		int32_t tg, tc;

		line[0] = 0;
		for (uint32_t i = 1; i < GPU_SPEEDS && used + 24 < sizeof(line); i++) {
			if (dcvs_time_at[i] != 0 && all != 0) {
				used += (size_t)snprintf(line + used, sizeof(line) - used, " %u:%llu%%", gpu_speeds[i].khz / 1000,
				    (unsigned long long)(dcvs_time_at[i] * 100 / all));
			}
			dcvs_time_at[i] = 0;
		}
		tg = tsens_hottest(&tsens2, 1, 8);
		tc = tsens_hottest(&tsens0, 5, 10);
		if (tg >= 950) {
			dcvs_thermal_cap = 1;
		} else if (tg >= (int32_t)dcvs_th_trip) {
			uint32_t drop = tg >= (int32_t)dcvs_th_trip + 80 ? 4u : 2u;
			uint32_t ceiling = dcvs_max > drop ? dcvs_max - drop : 1u;
			if (dcvs_thermal_cap == 0 || ceiling < dcvs_thermal_cap) {
				dcvs_thermal_cap = ceiling;
			}
		} else if (tg > -2730 && tg <= (int32_t)dcvs_th_trip - 80) {
			dcvs_thermal_cap = 0;
		}
		printf("sgpu: dcvs: the last 5 s by MHz:%s; now %u MHz, %u changes, %u refused; gpu %d.%d C, cpu %d.%d C\n", line,
		    gpu_speeds[speed_index].khz / 1000, dcvs_changes, dcvs_failures, tg / 10, (tg < 0 ? -tg : tg) % 10, tc / 10,
		    (tc < 0 ? -tc : tc) % 10);
		dcvs_changes = 0;
		dcvs_last_report = dcvs_since = now;
		sgpu_counters_report();
	}
}

void
adreno_a750_minute(void)
{
	int32_t tg;

	if (!gpu_kept || tsens2.phys == 0) {
		return;
	}
	tg = tsens_hottest(&tsens2, 1, 8);
	printf("sgpu: temperature: gpu %d.%d C\n", tg / 10, (tg < 0 ? -tg : tg) % 10);
}

uint32_t
adreno_a750_gpu_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count)
{
	uint32_t wanted = 48 + 20 * count, room = 0;

	for (int i = 0; i < 20000; i++) {
		room = (ring_taken() + RING_WORDS - ring_at - 1) % RING_WORDS;
		if (room >= wanted) {
			break;
		}
		sleep_us(100);
	}
	if (room < wanted) {
		return 0;
	}
	gpu_times();
	gpu_word_forget();
	for (uint32_t i = 0; gpu_chicken && !hakios_gpu_plain && i < count; i++) {
		gpu_chicken_fix(addresses[i], words[i], 1);
	}
	if (gpu_bisect && gpu_fence == 0 && count > 0) {
		gpu_bisect_first(addresses[0], words[0]);
	}
	if (++gpu_fence == 0) {
		gpu_fence = 1;
	}
	gpu_sent[gpu_fence % GPU_KEPT_SUBMISSIONS].fence = gpu_fence;
	gpu_sent[gpu_fence % GPU_KEPT_SUBMISSIONS].count = count;
	for (uint32_t i = 0; i < count && i < GPU_KEPT_COMMANDS; i++) {
		gpu_sent[gpu_fence % GPU_KEPT_SUBMISSIONS].address[i] = addresses[i];
		gpu_sent[gpu_fence % GPU_KEPT_SUBMISSIONS].words[i] = words[i];
	}
	ring_command(CP_THREAD_CONTROL, 1);
	ring(THREAD_SYNC | THREAD_BOTH);
	ring_time(gpu_fence, 0);
	if (gpu_ccu_inv) {
		ring_event(EVENT_CCU_INVALIDATE_DEPTH);
		ring_event(EVENT_CCU_INVALIDATE_COLOR);
	}
	for (uint32_t i = 0; i < count; i++) {
		ring_command(CP_THREAD_CONTROL, 1);
		ring(THREAD_BR);
		gpu_progress(gpu_fence << 16 | (i + 1) << 8 | 1);
		ring_command(CP_THREAD_CONTROL, 1);
		ring(THREAD_BOTH);
		ring_command(CP_INDIRECT_BUFFER, 3);
		ring((uint32_t)addresses[i]);
		ring((uint32_t)(addresses[i] >> 32));
		ring(words[i]);
		ring_command(CP_THREAD_CONTROL, 1);
		ring(THREAD_BR);
		if (gpu_wfi) {
			ring_command(CP_WAIT_FOR_IDLE, 0);
		}
		gpu_progress(gpu_fence << 16 | (i + 1) << 8 | 2);
	}
	if (gpu_ccu_flush == 2) {
		ring_command(CP_THREAD_CONTROL, 1);
		ring(THREAD_SYNC | THREAD_BOTH);
		ring_command(CP_WAIT_FOR_IDLE, 0);
		ring_event(EVENT_CCU_FLUSH_COLOR);
		ring_command(CP_WAIT_FOR_IDLE, 0);
	} else if (gpu_ccu_flush == 1) {
		ring_command(CP_WAIT_FOR_IDLE, 0);
		ring_event(EVENT_CCU_RESOLVE_CLEAN);
		ring_event(EVENT_CCU_FLUSH_DEPTH);
		ring_event(EVENT_CCU_FLUSH_COLOR);
		ring_event(EVENT_CACHE_CLEAN);
		ring_command(CP_WAIT_MEM_WRITES, 0);
		ring_event(EVENT_CACHE_INVALIDATE);
		ring_command(CP_WAIT_FOR_IDLE, 0);
	} else if (gpu_exact) {
		ring_command(CP_WAIT_FOR_IDLE, 0);
	}
	ring_time(gpu_fence, 1);
	ring_register(CP_SCRATCH_REG2, gpu_fence);
	ring_command(CP_EVENT_WRITE, 4);
	ring(EVENT_CACHE_CLEAN | EVENT_WRITE_ENABLED);
	ring(CORE_SCRATCH_ADDRESS + GPU_FENCE_AT);
	ring(0);
	ring(gpu_fence);
	ring_command(CP_THREAD_CONTROL, 1);
	ring(THREAD_BOTH);
	ring_send();
	return gpu_fence;
}

static uint64_t
space_phys(const struct gpu_space *space, uint64_t address)
{
	const uint64_t *table = space->root;

	for (int level = 0; level < 3 && table != NULL; level++) {
		uint64_t entry = table[address >> (30 - 9 * level) & 0x1ff];

		if (!(entry & 1)) {
			return 0;
		}
		if (level == 2) {
			return (entry & PTE_ADDRESS) | (address & 0xfff);
		}
		table = NULL;
		for (uint32_t i = 0; i < space->table_count; i++) {
			if (space->tables[i].phys == (entry & PTE_ADDRESS)) {
				table = space->tables[i].table;
			}
		}
	}
	return 0;
}

static uint64_t gpu_word_page = ~0ull, gpu_word_line = ~0ull;
static volatile uint8_t *gpu_word_at;

static uint32_t
gpu_word(uint64_t address)
{
	uint64_t page = address & ~0xfffull, line = address & ~63ull;
	volatile uint32_t *word;

	if (page != gpu_word_page) {
		uint64_t phys = space_phys(&core_space, page);

		gpu_word_page = page;
		gpu_word_at = phys != 0 ? (volatile uint8_t *)phystokv(phys) : NULL;
		gpu_word_line = ~0ull;
	}
	if (gpu_word_at == NULL) {
		return 0xdeadbeef;
	}
	word = (volatile uint32_t *)(gpu_word_at + (address & 0xfff));
	if (line != gpu_word_line) {
		to_memory((vm_offset_t)(gpu_word_at + (line & 0xfff)), 64);
		gpu_word_line = line;
	}
	return *word;
}

static void
gpu_word_forget(void)
{
	gpu_word_page = ~0ull;
	gpu_word_line = ~0ull;
	gpu_word_at = NULL;
}

static void
gpu_dump(uint64_t address, uint32_t words, unsigned depth)
{
	uint32_t line[8];

	gpu_word_forget();

	for (uint32_t i = 0; i < gpu_dumped_count; i++) {
		if (gpu_dumped[i] == address) {
			return;
		}
	}
	if (gpu_dumped_count == GPU_DUMP_BUFFERS || gpu_dumped_words >= GPU_DUMP_ALL) {
		printf("sgpu: gpu:   (no more: %#llx, %u words)\n", (unsigned long long)address, words);
		return;
	}
	gpu_dumped[gpu_dumped_count++] = address;
	printf("sgpu: gpu:   buffer %#llx, %u words\n", (unsigned long long)address, words);
	if (words > GPU_DUMP_WORDS) {
		printf("sgpu: gpu:   (the first %u words of %u)\n", GPU_DUMP_WORDS, words);
		words = GPU_DUMP_WORDS;
	}
	gpu_dumped_words += words;
	for (uint32_t at = 0; at < words; at += 8) {
		unsigned n = words - at < 8 ? words - at : 8;

		for (unsigned i = 0; i < 8; i++) {
			line[i] = i < n ? gpu_word(address + 4 * (at + i)) : 0xdeadbeef;
		}
		printf("sgpu: ib %#llx+0x%03x: %08x %08x %08x %08x %08x %08x %08x %08x\n",
		    (unsigned long long)address, 4 * at, line[0], line[1],
		    line[2], line[3], line[4], line[5], line[6], line[7]);
	}
	if (depth == 0) {
		return;
	}
	for (uint32_t at = 0; at < words;) {
		uint32_t header = gpu_word(address + 4 * at), count, command;

		if (header >> 28 == 4) {
			uint32_t reg = header >> 8 & 0x7ffff, n = header & 0x7f;
			static const uint32_t shaders[] = { SP_VS_BASE, SP_PS_BASE };

			for (unsigned j = 0; j < 2; j++) {
				if (reg <= shaders[j] && shaders[j] + 1 < reg + n) {
					uint64_t where = (uint64_t)gpu_word(address + 4 * (at + 2 + shaders[j] - reg)) << 32 |
					    gpu_word(address + 4 * (at + 1 + shaders[j] - reg));

					printf("sgpu: gpu:   shader at %#llx (%s): %08x %08x %08x %08x %08x %08x %08x %08x\n",
					    (unsigned long long)where,
					    j == 0 ? "vertex" : "fragment", gpu_word(where), gpu_word(where + 4), gpu_word(where + 8),
					    gpu_word(where + 12), gpu_word(where + 16), gpu_word(where + 20), gpu_word(where + 24),
					    gpu_word(where + 28));
				}
			}
			at += 1 + n;
			continue;
		}
		if (header >> 28 != 7) {
			break;
		}
		count = header & 0x3fff;
		command = header >> 16 & 0x7f;
		if (command == CP_EVENT_WRITE && count >= 3) {
			uint64_t where = (uint64_t)gpu_word(address + 4 * (at + 3)) << 32 | gpu_word(address + 4 * (at + 2));

			printf("sgpu: gpu:   memory an event writes, %#llx: %08x %08x %08x %08x\n", (unsigned long long)where,
			    gpu_word(where), gpu_word(where + 4), gpu_word(where + 8), gpu_word(where + 12));
		} else if (command == CP_INDIRECT_BUFFER && count == 3) {
			gpu_dump((uint64_t)gpu_word(address + 4 * (at + 2)) << 32 | gpu_word(address + 4 * (at + 1)),
			    gpu_word(address + 4 * (at + 3)) & 0xfffff, depth - 1);
		} else if (command == CP_SET_DRAW_STATE) {
			for (uint32_t g = 0; g + 3 <= count; g += 3) {
				uint32_t state = gpu_word(address + 4 * (at + 1 + g));
				uint64_t where = (uint64_t)gpu_word(address + 4 * (at + 3 + g)) << 32 |
				    gpu_word(address + 4 * (at + 2 + g));

				if ((state & 0xffff) != 0 && where != 0) {
					gpu_dump(where, state & 0xffff, depth - 1);
				}
			}
		}
		at += 1 + count;
	}
}

void
adreno_a750_gpu_ib(uint64_t ib[2])
{
	ib[0] = rd(gpu.base + CP_IB1_REM_SIZE) != 0 ?
	    (uint64_t)rd(gpu.base + CP_IB1_BASE + 4) << 32 | rd(gpu.base + CP_IB1_BASE) : 0;
	ib[1] = rd(gpu.base + CP_IB2_REM_SIZE) != 0 ?
	    (uint64_t)rd(gpu.base + CP_IB2_BASE + 4) << 32 | rd(gpu.base + CP_IB2_BASE) : 0;
}

void
adreno_a750_gpu_report(const char *why)
{
	uint32_t done;
	uint64_t ib;

	if (!gpu_kept) {
		printf("sgpu: gpu: %s: the GPU has been given back: nothing of it is read\n", why);
		return;
	}
	to_memory(core_scratch.memory, 4096);
	printf("sgpu: gpu: %s: submission %u is the last, the core has done %u; ring: read up to %u (by its register %u), "
	    "written up to %u; status %#x, interrupts %#x; command processor: fault %#x, interrupts %#x, protection %#x\n", why,
	    gpu_fence, *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT), ring_taken(), rd(gpu.base + CP_RB_RPTR),
	    ring_at, rd(gpu.base + RBBM_STATUS), rd(gpu.base + RBBM_INT_0_STATUS), rd(gpu.base + CP_HW_FAULT),
	    rd(gpu.base + CP_INTERRUPT_STATUS), rd(gpu.base + CP_PROTECT_STATUS));
	printf("sgpu: gpu:   in the first command buffer at %#llx, %u words to go; in the second at %#llx, %u to go\n",
	    (unsigned long long)((uint64_t)rd(gpu.base + CP_IB1_BASE + 4) << 32 | rd(gpu.base + CP_IB1_BASE)),
	    rd(gpu.base + CP_IB1_REM_SIZE),
	    (unsigned long long)((uint64_t)rd(gpu.base + CP_IB2_BASE + 4) << 32 | rd(gpu.base + CP_IB2_BASE)),
	    rd(gpu.base + CP_IB2_REM_SIZE));
	printf("sgpu: gpu:   status 3 %#x; the ring of the submission: words %u to %u\n", rd(gpu.base + GPU_WORD(0x0213)),
	    ring_taken(), ring_at);
	printf("sgpu: gpu:   status 1 %#x, 2 %#x; draw state at %#llx, %u words to go; memory read at %#llx, %u to go\n",
	    rd(gpu.base + GPU_WORD(0x0211)), rd(gpu.base + GPU_WORD(0x0212)),
	    (unsigned long long)((uint64_t)rd(gpu.base + CP_SDS_BASE + 4) << 32 | rd(gpu.base + CP_SDS_BASE)),
	    rd(gpu.base + CP_SDS_REM_SIZE),
	    (unsigned long long)((uint64_t)rd(gpu.base + CP_MRB_BASE + 4) << 32 | rd(gpu.base + CP_MRB_BASE)),
	    rd(gpu.base + CP_MRB_REM_SIZE));
	{
		volatile uint64_t *times = (volatile uint64_t *)(core_scratch.memory + GPU_TIMES_AT);
		uint32_t slot = (*(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT) + 1) % GPU_TIMES;
		uint32_t progress = *(volatile uint32_t *)(core_scratch.memory + GPU_PROGRESS_AT);

		printf("sgpu: gpu:   the next submission's times (written by the core, 0: not): start %#llx, end %#llx\n",
		    (unsigned long long)times[2 * slot], (unsigned long long)times[2 * slot + 1]);
		printf("sgpu: gpu:   BR's command processor got to submission %u, %s command buffer %u (%#x)\n", progress >> 16,
		    (progress & 0xff) == 1 ? "into" : "past", progress >> 8 & 0xff, progress);
	}
	printf("sgpu: gpu:   the BV pipe: ring read up to %u (its scratch: %u); first command buffer at %#llx, %u to go; "
	    "second at %#llx, %u to go\n", rd(gpu.base + CP_BV_RB_RPTR),
	    *(volatile uint32_t *)(core_scratch.memory + SCRATCH_BV_RPTR),
	    (unsigned long long)((uint64_t)rd(gpu.base + CP_BV_IB1_BASE + 4) << 32 | rd(gpu.base + CP_BV_IB1_BASE)),
	    rd(gpu.base + CP_BV_IB1_REM_SIZE),
	    (unsigned long long)((uint64_t)rd(gpu.base + CP_BV_IB2_BASE + 4) << 32 | rd(gpu.base + CP_BV_IB2_BASE)),
	    rd(gpu.base + CP_BV_IB2_REM_SIZE));
	step = 0;
	if (space_faulted(&core_space)) {
		wr(smmu.base + smmu_context(&core_space) + SMMU_CB_FSR, SMMU_FSR_ALL);
	}
	gpu_dumped_count = gpu_dumped_words = 0;
	done = *(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT) + 1;
	ib = (uint64_t)rd(gpu.base + CP_IB1_BASE + 4) << 32 | rd(gpu.base + CP_IB1_BASE);
	for (uint32_t k = 0; k < GPU_KEPT_SUBMISSIONS; k++) {
		for (uint32_t i = 0; i < gpu_sent[k].count && i < GPU_KEPT_COMMANDS; i++) {
			if (ib >= gpu_sent[k].address[i] && ib < gpu_sent[k].address[i] + 4ull * gpu_sent[k].words[i]) {
				done = gpu_sent[k].fence;
			}
		}
	}
	uint64_t ib2 = (uint64_t)rd(gpu.base + CP_IB2_BASE + 4) << 32 | rd(gpu.base + CP_IB2_BASE);
	uint32_t ib1_rem = rd(gpu.base + CP_IB1_REM_SIZE);
	for (uint32_t k = 0; k < GPU_KEPT_SUBMISSIONS; k++) {
		if (gpu_sent[k].fence != done) {
			continue;
		}
		/* Dump the command buffer holding CP_IB1_BASE first so cb 4+ are never truncated by GPU_DUMP_ALL. */
		int active = -1;
		for (uint32_t i = 0; i < gpu_sent[k].count && i < GPU_KEPT_COMMANDS; i++) {
			if (ib >= gpu_sent[k].address[i] && ib < gpu_sent[k].address[i] + 4ull * gpu_sent[k].words[i]) {
				active = (int)i;
				printf("sgpu: gpu: ACTIVE submission %u, cb %u of %u: %#llx (%u words, ib1=%#llx +%#llx rem=%u)\n",
				    done, i + 1, gpu_sent[k].count, (unsigned long long)gpu_sent[k].address[i], gpu_sent[k].words[i],
				    (unsigned long long)ib, (unsigned long long)(ib - gpu_sent[k].address[i]), ib1_rem);
				gpu_dump(gpu_sent[k].address[i], gpu_sent[k].words[i], 2);
				break;
			}
		}
		if (ib2 != 0) {
			printf("sgpu: gpu: ACTIVE ib2=%#llx (rem=%u)\n", (unsigned long long)ib2, rd(gpu.base + CP_IB2_REM_SIZE));
			gpu_dump(ib2 & ~0xffull, 128, 0);
		}
		for (uint32_t i = 0; i < gpu_sent[k].count && i < GPU_KEPT_COMMANDS; i++) {
			if ((int)i == active) {
				continue;
			}
			printf("sgpu: gpu: submission %u, command buffer %u of %u: %#llx, %u words\n", done, i + 1,
			    gpu_sent[k].count, (unsigned long long)gpu_sent[k].address[i], gpu_sent[k].words[i]);
			gpu_dump(gpu_sent[k].address[i], gpu_sent[k].words[i], 2);
		}
	}
}

#define A7_RBBM_SW_RESET_CMD            GPU_WORD(0x0043)
#define A7_RBBM_INT_CLEAR_CMD           GPU_WORD(0x0038)
#define A7_GMU_PWR_COL_KEEPALIVE        GMU_WORD(0x1f8c3)
#define A7_GMU_AHB_FENCE_STATUS_CLR     GMU_WORD(0x23b14)
#define A7_GPU_RECOVERIES               64

bool
adreno_a750_gpu_recover(void)
{
	static uint32_t recoveries;
	uint32_t enabled = 0, fence_status;
	uint32_t was_step = step, was_newest = newest_step, was_pause = pause_ms;
	bool done;

	if (!PE_parse_boot_argn("gpu_recover", &enabled, sizeof(enabled)) || enabled == 0 || !gpu_kept) {
		return false;
	}
	if (recoveries >= A7_GPU_RECOVERIES) {
		printf("sgpu: the 3D core has been recovered %u times in this run already: no more\n", recoveries);
		return false;
	}
	recoveries++;
	printf("sgpu: recovering the 3D core (%u of at most %u in this run): status %#x, interrupts %#x, ring read up to %u of %u, "
	    "the last submission %u\n", recoveries, A7_GPU_RECOVERIES, rd(gpu.base + RBBM_STATUS), rd(gpu.base + RBBM_INT_0_STATUS),
	    rd(gpu.base + CP_RB_RPTR), ring_at, gpu_fence);
	step = 0;
	newest_step = 0;
	pause_ms = 0;
	wr(gpu.base + CP_SQE_CNTL, 3);
	wr(gmu.base + A7_GMU_PWR_COL_KEEPALIVE, 1);
	core_bus_halt();
	wr(gpu.base + A7_RBBM_SW_RESET_CMD, 1);
	rd(gpu.base + A7_RBBM_SW_RESET_CMD);
	sleep_us(101);
	wr(gpu.base + A7_RBBM_SW_RESET_CMD, 0);
	rd(gpu.base + A7_RBBM_SW_RESET_CMD);
	sleep_us(1);
	fence_status = rd(gmu.base + GMU_AHB_FENCE_STATUS);
	wr(gmu.base + A7_GMU_AHB_FENCE_STATUS_CLR, 7);
	wr(gmu.base + GMU_AO_AHB_FENCE_CTRL, 0);
	wr(gpu.base + A7_RBBM_INT_CLEAR_CMD, rd(gpu.base + RBBM_INT_0_STATUS));
	printf("sgpu: the 3D core's half has been reset: status %#x, interrupts %#x; the GMU had dropped writes of ours: %#x\n",
	    rd(gpu.base + RBBM_STATUS), rd(gpu.base + RBBM_INT_0_STATUS), fence_status);
	core_runs = false;
	done = step_core_start() && step_core_commands();
	wr(gmu.base + A7_GMU_PWR_COL_KEEPALIVE, 0);
	step = was_step;
	newest_step = was_newest;
	pause_ms = was_pause;
	if (!done) {
		printf("sgpu: THE 3D CORE DOES NOT TAKE COMMANDS AGAIN after the reset: it is given up for this run\n");
		return false;
	}
	*(volatile uint32_t *)(core_scratch.memory + GPU_FENCE_AT) = gpu_fence;
	to_memory(core_scratch.memory + GPU_FENCE_AT, 4);
	gpu_timed = gpu_fence;
	printf("sgpu: THE 3D CORE IS RECOVERED (%u time%s in this run); submissions up to %u are given up as done\n",
	    recoveries, recoveries == 1 ? "" : "s", gpu_fence);
	return true;
}

void
adreno_a750_quiesce(void)
{
	if (!cx_started && !gmu_runs && !core_runs && !gmu_space_is_on && !core_space_is_on) {
		return;
	}
	in_quiesce = true;
	if (gmu_runs && gmu.base != 0) {
		wr(gmu.base + GMU_CM3_SYSRESET, 1);
		gmu_runs = false;
	}
	if (core_runs && gpucc.base != 0 && gbif.base != 0) {
		if (rd(gpucc.base + GPUCC_GX_GDSCR) & GDSC_POWER_ON) {
			wr(gbif.base + GBIF_HALT, 1);
			for (int i = 0; i < 10000 && !(rd(gbif.base + GBIF_HALT_ACK) & 1); i++) {
			}
			wr(gbif.base + GBIF_HALT, 2);
			for (int i = 0; i < 10000 && !(rd(gbif.base + GBIF_HALT_ACK) & 2); i++) {
			}
			wr(gbif.base + GBIF_HALT, 0);
		}
		core_runs = false;
	}
	if (gmu_space_is_on && smmu.base != 0 && smmu_page != 0) {
		space_off(&gmu_space, GMU_MATCH);
		gmu_space_is_on = false;
	}
	if (lpac_stream_is_on && smmu.base != 0) {
		wr(smmu.base + SMMU_SMR(LPAC_MATCH), 0);
		wr(smmu.base + SMMU_S2CR(LPAC_MATCH), SMMU_S2CR_FAULT);
		lpac_stream_is_on = false;
	}
	if (core_space_is_on && smmu.base != 0 && smmu_page != 0) {
		space_off(&core_space, CORE_MATCH);
		core_space_is_on = false;
	}
}

/* ---- all of it ------------------------------------------------------------------------------------------ */

static bool (*const steps[])(void) = {
	step_outside, step_fuses, step_gpucc, step_cx_power, step_clocks, step_first_words, step_trustzone, step_smmu,
	step_smmu_context, step_gmu_memory, step_gmu_space, step_gmu_firmware, step_rpmh, step_gmu_start, step_hfi_start,
	step_gmu_talk, step_core_power, step_core_space, step_zap_load, step_core_start, step_core_commands,
	step_frame, step_triangle,
};
#define STEP_CORE_COMMANDS      21
static uint32_t keep;

static bool
sgpu_run(uint32_t last)
{
	const struct hakios_board *board = hakios_board();

	printf("sgpu: Adreno 750 of %s: steps 1 to %u (a pause of %u ms before each access of steps %u to %u)\n",
	    board ? board->name : "?", last, pause_ms, first_new_step, newest_step);
	for (step = 1; step <= last; step++) {
		if (!steps[step - 1]()) {
			printf("sgpu: step %u did not find what it needs: stopping here\n", step);
			return false;
		}
	}
	printf("sgpu: steps 1 to %u done\n", last);
	return true;
}

static void
sgpu_thread(void *parameter, __unused wait_result_t result)
{
	sgpu_run((uint32_t)(uintptr_t)parameter);
	if (!keep) {
		undo();
	}
	thread_terminate(current_thread());
}

static void
gpu_start(void)
{
	pause_ms = 0;
	newest_step = 0;
	first_new_step = 1;
	if (sgpu_run(STEP_CORE_COMMANDS) && core_runs) {
		gpu_keep();
		return;
	}
	undo();
	printf("sgpu: THE GPU IS NOT STARTED: step %u failed; the system draws with its software renderer\n", step);
}

void
adreno_a750_init(void)
{
	uint32_t last = 0, by_itself = 0;
	thread_t thread;

	if (!hakios_board_has(HAKIOS_HAS_GPU_A750)) {
		return;
	}
	PE_parse_boot_argn("gpu", &by_itself, sizeof(by_itself));
	if ((!PE_parse_boot_argn("sgpu", &last, sizeof(last)) || last == 0) && !by_itself) {
		return;
	}
	if (!blocks_of_board()) {
		printf("sgpu: disabled: the SoC file lacks adreno { }, clocks { } gcc, or rpmh { }\n");
		return;
	}
	PE_parse_boot_argn("sgpu_dcvs", &dcvs_on, sizeof(dcvs_on));
	if (PE_parse_boot_argn("sgpu_speed", &speed_index, sizeof(speed_index)) && (speed_index == 0 || speed_index >= GPU_SPEEDS)) {
		speed_index = 1;
	}
	if (by_itself) {
		gpu_start();
		return;
	}
	if (last > sizeof(steps) / sizeof(steps[0])) {
		last = sizeof(steps) / sizeof(steps[0]);
	}
	newest_step = last;
	if (!PE_parse_boot_argn("sgpu_new", &first_new_step, sizeof(first_new_step)) || first_new_step == 0 ||
	    first_new_step > last) {
		first_new_step = last;
	}
	PE_parse_boot_argn("sgpu_pause", &pause_ms, sizeof(pause_ms));
	PE_parse_boot_argn("sgpu_keep", &keep, sizeof(keep));
	if (kernel_thread_start(sgpu_thread, (void *)(uintptr_t)last, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
