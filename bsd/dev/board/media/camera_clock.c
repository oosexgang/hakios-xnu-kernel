/*
 * The camera's clocks and power domains: camcc's PLLs, the sensor's MCLK, the clocks and the power switch of the camera subsystem
 * (Titan), the two rails RPMh is asked for, and a look at all of it that writes nothing.
 */
#include "camera.h"
#include "cmd_db.h"
#include "qcom_cc.h"

/* ---- the sensor's clock, and the power switch ------------------------------------------------------- */

#define MCLK_CMD_RCGR           (camera_hw->mclk_cmd)          /* [0] update, [31] the root is off */
#define MCLK_CFG_RCGR           (camera_hw->mclk_cmd + 4)      /* [4:0] divider (2n - 1), [10:8] source (0: the crystal), [13:12] M/N mode */
#define MCLK_M                  (camera_hw->mclk_cmd + 8)
#define MCLK_N                  (camera_hw->mclk_cmd + 12)
#define MCLK_D                  (camera_hw->mclk_cmd + 16)
#define MCLK_CBCR               (camera_hw->mclk_cbcr)         /* [0] enable, [31] the clock is off */

vm_offset_t camera_gcc, camera_camcc;
bool camera_gdsc_switched, camera_mclk_switched;
static bool pll2_switched;

/*
 * camcc's PLL2 (Zonda), for the 24 MHz MCLK the ultra-wide sensor's module file asks for. Where it is and
 * how it is configured are the SoC file's camera { } (pll2, pll2-config: camcc-CODENAME.c's cam_cc_pll2_config;
 * on an SM7325 its "1440MHz Configuration"); it is set as clk_zonda_pll_configure() and started as
 * clk_zonda_pll_enable() do it. The MCLK RCG takes its early output (camera { } pll2-source) divided by 10 and
 * by M/N 1/n, n what makes 24 MHz of the PLL's rate (6 of 1440 MHz: ftbl_cam_cc_mclk0_clk_src's 24 MHz).
 * Taken down as clk_zonda_pll_disable() does, with the MCLK.
 */

/* PLL2's rate: L times the crystal (a Zonda PLL here has no fraction) */
static uint32_t
pll2_khz(void)
{
	return CAMERA.pll2_config[0] * XO_KHZ;
}

/* n of the M/N 1/n that makes a 24 MHz MCLK of PLL2 after a divider of 10; 0 (and said why) when none does */
static uint32_t
mclk_24mhz_n(void)
{
	uint32_t n = pll2_khz() / 10 / 24000;

	if (n < 2 || n > 255 || n * 10 * 24000 != pll2_khz()) {
		say("camera: PLL2 at %u kHz (the SoC file's pll2-config) makes no 24 MHz by 10 and a whole 1/n\n", pll2_khz());
		return 0;
	}
	return n;
}

void
camera_show_clocks(void)
{
	say("camera: GCC: camera AHB %#x, camera XO %#x\n", rd(camera_gcc + GCC_CAMERA_AHB_CBCR), rd(camera_gcc + GCC_CAMERA_XO_CBCR));
	say("camera: camcc: titan top GDSC %#x; the sensor's MCLK RCG cmd %#x cfg %#x m %#x n %#x d %#x, branch %#x\n",
	    rd(camera_camcc + TITAN_TOP_GDSCR),
	    rd(camera_camcc + MCLK_CMD_RCGR), rd(camera_camcc + MCLK_CFG_RCGR), rd(camera_camcc + MCLK_M), rd(camera_camcc + MCLK_N),
	    rd(camera_camcc + MCLK_D),
	    rd(camera_camcc + MCLK_CBCR));
}

/* camcc's registers: only these, each read back (an RCG's update bit and a GDSC's status by waiting for them) */
static bool
camcc_put(uint32_t offset, uint32_t value, uint32_t check_mask)
{
	if (offset != TITAN_TOP_GDSCR && offset != MCLK_CFG_RCGR && offset != MCLK_CMD_RCGR && offset != MCLK_CBCR &&
	    offset != MCLK_M &&
	    offset != MCLK_N && offset != MCLK_D && !(offset >= PLL2_BASE && offset <= PLL2_BASE + PLL2_STATUS)) {
		camera_give_up("a camcc register that is not to be written");
		return false;
	}
	wr(camera_camcc + offset, value);
	if ((rd(camera_camcc + offset) & check_mask) != (value & check_mask)) {
		say("camera: camcc %#x <- %#x, but it reads %#x\n", offset, value, rd(camera_camcc + offset));
		camera_give_up("a camcc register that did not read back");
		return false;
	}
	return true;
}

static bool
wait_bits(uint32_t offset, uint32_t mask, uint32_t want, uint32_t us)
{
	for (uint32_t waited = 0; waited <= us; waited += 10) {
		if ((rd(camera_camcc + offset) & mask) == want) {
			return true;
		}
		spin_us(10);
	}
	return false;
}

/* camcc as qcom_cc.h switches it for the sensor: written only through camcc_put() (its list, each write read back) */
static bool
sensor_put(const struct darwin_cc *cc __unused, uint32_t offset, uint32_t value, uint32_t check, const char *name __unused)
{
	return camcc_put(offset, value, check);
}

static struct darwin_cc camcc_sensor = { .name = "camcc", .put = sensor_put };
static struct darwin_cc_journal mclk_rcg;      /* the MCLK RCG as mclk_on() found it */

static const struct darwin_cc *
sensor_cc(void)
{
	camcc_sensor.base = camera_camcc;      /* (as mapped now) */
	return &camcc_sensor;
}

bool
camera_gdsc_on(void)
{
	uint32_t found = rd(camera_camcc + TITAN_TOP_GDSCR);
	bool on;

	if (!(found & GDSC_COLLAPSE) && (found & GDSC_ON)) {
		say("camera: the titan top power domain was on already\n");
		return true;
	}
	on = darwin_cc_gdsc_on(NULL, sensor_cc(), TITAN_TOP_GDSCR, "titan top GDSC");
	/* (switched once the collapse bit is cleared, whether or not the power came) */
	camera_gdsc_switched = !(rd(camera_camcc + TITAN_TOP_GDSCR) & GDSC_COLLAPSE);
	if (!on) {
		if (camera_gdsc_switched) {
			camera_give_up("a power domain that does not come on");
		}
		return false;
	}
	say("camera: the titan top power domain on (%#x)\n", rd(camera_camcc + TITAN_TOP_GDSCR));
	return true;
}

void
camera_gdsc_off(void)
{
	bool off;

	if (!camera_gdsc_switched) {
		return;
	}
	off = darwin_cc_gdsc_off(sensor_cc(), TITAN_TOP_GDSCR, "titan top GDSC");
	camera_gdsc_switched = false;
	say("camera: the titan top power domain %s (%#x)\n", off ? "off" : "NOT OFF", rd(camera_camcc + TITAN_TOP_GDSCR));
}

/* MCLK at 19.2 MHz: the RCG from the crystal, divider 1, no M/N; then the branch; then the pin. */
static bool
pll2_up(void)
{
	uint32_t mode = rd(camera_camcc + PLL2_BASE + PLL2_MODE);

	if (mode & (1u | 1u << 20)) {
		camera_give_up("camcc's PLL2 is running or voted for already (somebody else's)");
		return false;
	}
	pll2_switched = true;
	/* clk_zonda_pll_configure() */
	const uint32_t *config = CAMERA.pll2_config;      /* L, config, config_u, config_u1, user */

	if (!camcc_put(PLL2_BASE + PLL2_L_VAL, config[0], ~0u) || !camcc_put(PLL2_BASE + PLL2_CONFIG_CTL, config[1], ~0u) ||
	    !camcc_put(PLL2_BASE + PLL2_CONFIG_CTL_U, config[2], ~0u) || !camcc_put(PLL2_BASE + PLL2_CONFIG_CTL_U1, config[3], ~0u) ||
	    !camcc_put(PLL2_BASE + PLL2_USER_CTL, config[4], ~0u) ||
	    !camcc_put(PLL2_BASE + PLL2_MODE, rd(camera_camcc + PLL2_BASE + PLL2_MODE) & ~2u, 2) ||
	    !camcc_put(PLL2_BASE + PLL2_MODE, rd(camera_camcc + PLL2_BASE + PLL2_MODE) & ~1u, 1) ||
	    !camcc_put(PLL2_BASE + PLL2_OPMODE, 0, 1) ||
	    !camcc_put(PLL2_BASE + PLL2_MODE, rd(camera_camcc + PLL2_BASE + PLL2_MODE) | 4u, 4)) {
		return false;
	}
	/* clk_zonda_pll_enable(): out of bypass, 1 us, out of reset, run, locked, the outputs on */
	if (!camcc_put(PLL2_BASE + PLL2_MODE, rd(camera_camcc + PLL2_BASE + PLL2_MODE) | 2u, 2)) {
		return false;
	}
	spin_us(1);
	if (!camcc_put(PLL2_BASE + PLL2_MODE, rd(camera_camcc + PLL2_BASE + PLL2_MODE) | 4u, 4) ||
	    !camcc_put(PLL2_BASE + PLL2_OPMODE, 1, 1)) {
		return false;
	}
	uint32_t locked = rd(camera_camcc + PLL2_BASE + PLL2_TEST_CTL) & (1u << 16) ? 1u << 29 : 1u << 31;

	if (!wait_bits(PLL2_BASE + PLL2_MODE, locked, locked, 1000)) {
		say("camera: camcc's PLL2 does not lock (mode %#x)\n", rd(camera_camcc + PLL2_BASE + PLL2_MODE));
		camera_give_up("a PLL that does not lock");
		return false;
	}
	if (!camcc_put(PLL2_BASE + PLL2_USER_CTL, rd(camera_camcc + PLL2_BASE + PLL2_USER_CTL) | 0xf, 0xf) ||
	    !camcc_put(PLL2_BASE + PLL2_MODE, rd(camera_camcc + PLL2_BASE + PLL2_MODE) | 1u, 1)) {
		return false;
	}
	say("camera: camcc's PLL2 locked at %u MHz (mode %#x, user_ctl %#x)\n", pll2_khz() / 1000,
	    rd(camera_camcc + PLL2_BASE + PLL2_MODE),
	    rd(camera_camcc + PLL2_BASE + PLL2_USER_CTL));
	return true;
}

static void
pll2_down(void)
{
	if (!pll2_switched) {
		return;
	}
	wr(camera_camcc + PLL2_BASE + PLL2_MODE, rd(camera_camcc + PLL2_BASE + PLL2_MODE) & ~1u);
	wr(camera_camcc + PLL2_BASE + PLL2_USER_CTL, rd(camera_camcc + PLL2_BASE + PLL2_USER_CTL) & ~0xfu);
	wr(camera_camcc + PLL2_BASE + PLL2_MODE, rd(camera_camcc + PLL2_BASE + PLL2_MODE) & ~6u);
	wr(camera_camcc + PLL2_BASE + PLL2_OPMODE, 0);
	pll2_switched = false;
	say("camera: camcc's PLL2 off (mode %#x)\n", rd(camera_camcc + PLL2_BASE + PLL2_MODE));
}

/* MCLK at 19.2 MHz from the crystal itself, or at 24 MHz from PLL2 (khz: the module file's rate) */
bool
camera_mclk_on(uint32_t khz)
{
	bool pll = khz == 24000;
	uint32_t n = pll ? mclk_24mhz_n() : 0;

	if (pll && n == 0) {
		camera_give_up("an MCLK the PLL cannot make");
		return false;
	}

	if (rd(camera_camcc + MCLK_CBCR) & 1) {
		camera_give_up("MCLK is on already (somebody else's)");
		return false;
	}
	/*
	 * __clk_rcg2_configure() (darwin_cc_rcg_set()): from PLL2, M 1, N as ~(n - m), D as ~2d (2d = n), PLL2's source,
	 * divider 10, dual-edge M/N; or from the crystal, divider 1, journaled: mclk_off() puts the RCG back as found,
	 * M, N and D with its configuration, all taken by one update. Then the branch, which mclk_off() switches off
	 * first and waits for.
	 */
	const struct darwin_cc_rcg rcg = pll ? (struct darwin_cc_rcg){ .source = CAMERA.pll2_source, .halves = 20, .m = 1, .n = n } :
	    (struct darwin_cc_rcg){ .source = 0, .halves = 2 };

	if (pll && !pll2_up()) {
		camera_mclk_switched = true;
		return false;
	}
	camera_mclk_switched = true;
	if (!darwin_cc_rcg_set(&mclk_rcg, sensor_cc(), MCLK_CMD_RCGR, &rcg, 8, "MCLK's RCG")) {
		camera_give_up("an RCG that does not update");         /* (or a register that did not read back, said already) */
		return false;
	}
	if (!darwin_cc_branch_on(NULL, sensor_cc(), MCLK_CBCR, "MCLK's branch")) {
		camera_give_up("a clock that does not come on");
		return false;
	}
	/* cam_mclk, no pull, 4 mA: cam_macro_mclk_active, cam_wide_mclk_active */
	wr(GPIO_CFG(camera_hw->mclk_pin), CFG_FUNCTION(1) | CFG_DRIVE_MA(4));
	say("camera: MCLK on at %u.%u MHz (RCG cfg %#x, branch %#x)\n", khz / 1000, khz % 1000 / 100, rd(camera_camcc + MCLK_CFG_RCGR),
	    rd(camera_camcc + MCLK_CBCR));
	return true;
}

void
camera_mclk_off(void)
{
	if (!camera_mclk_switched) {
		return;
	}
	if (camera_pins_found) {
		wr(GPIO_CFG(camera_hw->mclk_pin), camera_found_mclk_cfg);
	}
	(void)darwin_cc_branch_off(sensor_cc(), MCLK_CBCR, "MCLK's branch");
	(void)darwin_cc_undo(&mclk_rcg);
	pll2_down();
	camera_mclk_switched = false;
	say("camera: MCLK off (branch %#x, RCG cfg %#x as found)\n", rd(camera_camcc + MCLK_CBCR), rd(camera_camcc + MCLK_CFG_RCGR));
}

/* ---- the camera subsystem's surroundings, read only: rails, the SMMU, camcc's PLLs ------------------- */

/*
 * What the camera's blocks need beyond the sensor (a look first, nothing written): the CX and MX
 * rails' levels (camcc's clocks at Android's rates want CX at SVS and, for PLL0's 1.2 GHz, MX at
 * SVS_L1), asked of RPMh by level positions from the boot loader's command database; what the
 * application processors' RPMh sequencer (DRV 2) holds for them; the two rails' set points in their
 * regulators (PM8350C S2 and S10); what the SMMU has for the IFEs' streams (dt: 0x800 and 0xc00 with
 * the mask 0x4e0); camcc's PLL0 and PLL6.
 */
#define RSC_PHYS                (darwin_board()->rpmh.rsc)      /* DRV 2's (dt: rsc@18200000, drv-id 2) */
#define RSC_TCS_BASE            (darwin_board()->rpmh.tcs_offset)
#define RSC_TCS(n)              (RSC_TCS_BASE + 672 * (n))
#define TCS_CONTROL             0x14
#define TCS_STATUS              0x18
#define TCS_ENABLED             0x1c
#define TCS_COMMAND(c)          (0x30 + 20 * (c))       /* message id, address, value, status */
#define RSC_TCS_COUNT           8               /* dt qcom,tcs-config: 2 active, 3 sleep, 3 wake */

static vm_offset_t rsc;                 /* (only looked at: what is sent goes through bsd/dev/board/soc/soc.c) */

static void
show_rail(const char *name, uint32_t *address)
{
	uint16_t levels[16];
	unsigned count;
	char line[200];
	int at;

	*address = darwin_cmd_db_levels(darwin_soc_cmd_db(), darwin_board()->rpmh.cmd_db_size, name, levels, 16, &count);
	at = snprintf(line, sizeof(line), "camera: RPMh's %s at %#x, levels:", name, *address);
	for (unsigned l = 0; l < count && at < (int)sizeof(line) - 8; l++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %u", levels[l]);
	}
	say("%s\n", line);
	/* what DRV 2's sequencer holds for it, in any of its TCSs */
	for (unsigned t = 0; *address != 0 && t < RSC_TCS_COUNT; t++) {
		uint32_t enabled = rd(rsc + RSC_TCS(t) + TCS_ENABLED);

		for (unsigned c = 0; c < 16; c++) {
			uint32_t where = rd(rsc + RSC_TCS(t) + TCS_COMMAND(c) + 4);

			if (where == *address) {
				say("camera:   TCS %u command %u: value %u (position), %senabled, message id %#x, status %#x\n", t, c,
				    rd(rsc + RSC_TCS(t) + TCS_COMMAND(c) + 8), (enabled >> c) & 1 ? "" : "not ",
				    rd(rsc + RSC_TCS(t) + TCS_COMMAND(c)), rd(rsc + RSC_TCS(t) + TCS_COMMAND(c) + 12));
			}
		}
	}
}

/* The SMMU as the boot chain leaves it, and whether it has anything for the IFEs' streams: 0x800 to 0x8e0 and 0xc00 to 0xce0. */
static void
show_smmu(void)
{
	struct darwin_smmu_stream ife[16];

	for (uint32_t i = 0; i < countof(ife); i++) {
		ife[i] = (struct darwin_smmu_stream){ .id = (i < 8 ? 0x800 : 0xc00) + 0x20 * (i & 7) };
	}
	(void)darwin_smmu_show("camera", say, ife, countof(ife));
}

static void
show_plls(void)
{
	for (unsigned p = 0; p <= 6; p += 6) {
		vm_offset_t pll = camera_camcc + 0x1000UL * p;

		say("camera: camcc PLL%u: mode %#x, l %#x, cal_l %#x, user_ctl %#x %#x, config_ctl %#x %#x %#x, opmode %#x, status %#x, "
		    "alpha %#x\n", p, rd(pll + 0x00), rd(pll + 0x04), rd(pll + 0x08), rd(pll + 0x0c), rd(pll + 0x10), rd(pll + 0x18),
		    rd(pll + 0x1c), rd(pll + 0x20), rd(pll + 0x38), rd(pll + 0x30), rd(pll + 0x40));
	}
}

void
camera_look_around(void)
{
	uint32_t cx = 0, mx = 0;

	if (rsc == 0) {
		rsc = ml_io_map(RSC_PHYS, 0x10000);
	}
	show_rail("cx.lvl", &cx);
	show_rail("mx.lvl", &mx);
	show_smmu();
	show_plls();
}

/* ---- the camera subsystem (Titan 165): rails, PLL0, clocks ------------------------------------------- */

/*
 * cam=3: the path a picture takes, tried first with the CSID's own test pattern generator, so that
 * nothing outside the SoC is involved: CSID-lite 0 (0xacc8000, "csid-lite165": the register layout
 * of Android's cam_ife_csid_lite17x.h) makes RAW10 frames of a colour bar and sends them down its
 * RDI 0 path to IFE-lite 0 (0xacc4000, "vfe-lite165": cam_vfe_lite16x.h, the bus of
 * cam_vfe_bus_ver2.c), whose write master 0 writes each frame as it comes (Android's RDI frame mode)
 * to memory through the SMMU, as stream 0x800 with the mask 0x4e0 (dt: msm_cam_smmu_ife), into a
 * context of ours. The memory is one physically contiguous piece that the loader hands to the host
 * after the run ("the first generation's xl camera"; userland/components/camera/tools/camraw.py makes pictures of it).
 *
 * What it takes, in Android's order and with Android's numbers (camcc-yupik.c, gcc-yupik.c, the
 * device tree's clock rates at the "svs" level of csid-lite 0, the sensor's csiphy and cpas):
 *   RPMh   CX at SVS (128) for camcc's clocks at 400 MHz, MX at SVS_L1 (192) for PLL0's 1.2 GHz --
 *          asked of RPMh as camcc's vdd_cx and vdd_mx
 *          votes are, and given back (position 0) at the end: DRV 2 holds no other vote on them
 *          (cam=1 looks: none of its TCSs has a command for either)
 *   GCC    camera_hf_axi, camera_sf_axi (where each is: the SoC file's camera { }, as all the clocks below)
 *   camcc  PLL0 (Lucid, as the SoC file's pll0-config: 1200 MHz on an SM7325), then the RCGs
 *          slow_ahb 80 MHz, camnoc_axi 150, cphy_rx 400, csiNphytimer 300, ife_lite_0_csid 400,
 *          ife_lite_0 400 (all from PLL0's even (600) or odd (400) output) and the branches
 *          cpas_ahb, camnoc_axi, csiphyN, csiNphytimer, ife_lite_0_csid, ife_lite_0_cphy_rx,
 *          ife_lite_0 (the clocks the device tree gives cpas, the csiphy and csid-lite 0; N is the
 *          sensor's CSIPHY: 2 for the macro one and for the test pattern, 1 for the wide one)
 * Everything is taken back in the reverse order at the end, and on any fault.
 */
#define CX_LEVEL                128                     /* SVS */
#define MX_LEVEL                192                     /* SVS_L1 */

bool camera_rails_voted;

/*
 * CX and MX at the camera's levels, or given back (`on' false). True: RPMh has said done. The vote is marked
 * (rails_voted) once it was sent, answered or not, and the mark goes only when RPMh has said done to its
 * withdrawal: one that was not answered is made again (titan_down(), and at the run's end).
 */
bool
camera_rails(bool on)
{
	uint32_t addresses[2], values[2];
	const int cx = darwin_soc_rail("cx.lvl", CX_LEVEL, &addresses[0]), mx = darwin_soc_rail("mx.lvl", MX_LEVEL, &addresses[1]);
	const char *problem;

	if (cx < 0 || mx < 0) {
		say("camera: RPMh has no position for CX %u or MX %u\n", CX_LEVEL, MX_LEVEL);
		return false;
	}
	values[0] = on ? (uint32_t)cx : 0;
	values[1] = on ? (uint32_t)mx : 0;
	problem = darwin_soc_rpmh_ask(addresses, values, 2, camera_leaving);
	if (on && darwin_soc_rpmh_sent(problem)) {
		camera_rails_voted = true;
	} else if (!on && problem == NULL) {
		camera_rails_voted = false;
	}
	say("camera: CX (%#x) position %u and MX (%#x) position %u %s: %s%s\n", addresses[0], values[0], addresses[1], values[1],
	    on ? "asked of RPMh" : "given back", problem == NULL ? "done" : problem, !on &&
	    camera_rails_voted ? " (to be asked again)" : "");
	return problem == NULL;
}

static bool pll_on;

/* PLL0's rate: L and the fraction alpha / 2^16 times the crystal (pll0-config's first and third values) */
static uint32_t
pll0_khz(void)
{
	return CAMERA.pll0_config[0] * XO_KHZ + (uint32_t)(((uint64_t)CAMERA.pll0_config[2] * XO_KHZ) >> 16);
}

/*
 * ... and of its even and odd outputs, divided as USER_CTL's [11:8] and [15:12] say (clk-alpha-pll.c's Lucid
 * post-dividers: the even one's field is the divider less one, the odd one's the divider itself; 2 and 3 on
 * an SM7325)
 */
static uint32_t
pll0_output_khz(bool odd)
{
	uint32_t field = (CAMERA.pll0_config[6] >> (odd ? 12 : 8)) & 0xf;

	return pll0_khz() / (odd ? (field ? field : 1) : field + 1);
}

static bool
camcc_any(uint32_t offset, uint32_t value, uint32_t check)
{
	wr(camera_camcc + offset, value);
	if ((rd(camera_camcc + offset) & check) != (value & check)) {
		say("camera: camcc %#x <- %#x, but it reads %#x\n", offset, value, rd(camera_camcc + offset));
		camera_give_up("a camcc register that did not read back");
		return false;
	}
	return true;
}

bool
camera_pll0_up(void)
{
	/* the SoC file's camera { } pll0-config, in this order (camcc-CODENAME.c's cam_cc_pll0_config) */
	static const uint32_t config[] = { PLL_L_VAL, PLL_CAL_L_VAL, PLL_ALPHA_VAL, PLL_CONFIG_CTL, PLL_CONFIG_CTL_U,
	                                   PLL_CONFIG_CTL_U1, PLL_USER_CTL, PLL_USER_CTL_U, PLL_USER_CTL_U1 };

	_Static_assert(sizeof(config) / sizeof(config[0]) == sizeof(CAMERA.pll0_config) / sizeof(CAMERA.pll0_config[0]),
	    "a value each");

	if (rd(camera_camcc + PLL0 + PLL_MODE) & 1) {
		camera_give_up("camcc's PLL0 is running already (somebody else's)");
		return false;
	}
	for (unsigned i = 0; i < sizeof(config) / sizeof(config[0]); i++) {
		if (!camcc_any(PLL0 + config[i], CAMERA.pll0_config[i], ~0u)) {
			return false;
		}
	}
	pll_on = true;
	/* clk_lucid_pll_configure(): update bypass, outputs off, standby, out of reset */
	if (!camcc_any(PLL0 + PLL_MODE, rd(camera_camcc + PLL0 + PLL_MODE) | 1u << 23, 1u << 23) ||
	    !camcc_any(PLL0 + PLL_MODE, rd(camera_camcc + PLL0 + PLL_MODE) & ~1u, 1) || !camcc_any(PLL0 + PLL_OPMODE, 0, 1) ||
	    !camcc_any(PLL0 + PLL_MODE, rd(camera_camcc + PLL0 + PLL_MODE) | 1u << 2, 1u << 2)) {
		return false;
	}
	/* alpha_pll_lucid_enable(): run, locked, the outputs on */
	if (!camcc_any(PLL0 + PLL_OPMODE, 1, 1)) {
		return false;
	}
	if (!wait_bits(PLL0 + PLL_MODE, 1u << 31, 1u << 31, 1000)) {
		say("camera: camcc's PLL0 does not lock (mode %#x)\n", rd(camera_camcc + PLL0 + PLL_MODE));
		camera_give_up("a PLL that does not lock");
		return false;
	}
	if (!camcc_any(PLL0 + PLL_USER_CTL, rd(camera_camcc + PLL0 + PLL_USER_CTL) | 7, 7) ||
	    !camcc_any(PLL0 + PLL_MODE, rd(camera_camcc + PLL0 + PLL_MODE) | 1, 1)) {
		return false;
	}
	say("camera: camcc's PLL0 locked at %u MHz (mode %#x, user_ctl %#x)\n", pll0_khz() / 1000, rd(camera_camcc + PLL0 + PLL_MODE),
	    rd(camera_camcc + PLL0 + PLL_USER_CTL));
	return true;
}

void
camera_pll0_down(void)
{
	if (!pll_on) {
		return;
	}
	/* alpha_pll_lucid_disable(), then back into reset as it was found */
	wr(camera_camcc + PLL0 + PLL_MODE, rd(camera_camcc + PLL0 + PLL_MODE) & ~1u);
	wr(camera_camcc + PLL0 + PLL_USER_CTL, rd(camera_camcc + PLL0 + PLL_USER_CTL) & ~7u);
	wr(camera_camcc + PLL0 + PLL_OPMODE, 0);
	wr(camera_camcc + PLL0 + PLL_MODE, rd(camera_camcc + PLL0 + PLL_MODE) & ~(1u << 2));
	pll_on = false;
	say("camera: camcc's PLL0 off (mode %#x)\n", rd(camera_camcc + PLL0 + PLL_MODE));
}

/*
 * An RCG set (source, divider field 2n - 1, no M/N) and updated; then branches on. The rates are the
 * device tree's at the "svs" level; the source is one of PLL0's outputs (camera { } pll0-even-source,
 * pll0-odd-source) and the divider what makes the rate of it, in halves.
 */
struct rcg {
	const char *    name;
	uint32_t        khz;
	bool            odd;            /* from PLL0's odd output, not its even one */
	uint32_t        cmd, source, divider;
};
static struct rcg rcgs[] = {                    /* (where each is: the SoC file's camera { }, in clocks_up()) */
	{ .name = "slow_ahb", .khz = 80000, .odd = false },            /* (an SM7325's PLL0 even, 600 MHz, / 7.5) */
	{ .name = "camnoc_axi", .khz = 150000, .odd = false },         /* / 4 */
	{ .name = "cphy_rx", .khz = 400000, .odd = false },            /* / 1.5 */
	{ .name = "csiNphytimer", .khz = 300000, .odd = false },       /* / 2 (the sensor's CSIPHY's) */
	{ .name = "ife_lite_0_csid", .khz = 400000, .odd = false },    /* / 1.5 */
	{ .name = "ife_lite_0", .khz = 400000, .odd = true },          /* (PLL0 odd, 400 MHz, / 1) */
};

/* each RCG's source and divider, of PLL0's outputs; false (and said which) when a rate is not to be had */
static bool
rcg_plan(void)
{
	for (unsigned i = 0; i < sizeof(rcgs) / sizeof(rcgs[0]); i++) {
		struct rcg *r = &rcgs[i];
		uint32_t parent = pll0_output_khz(r->odd), halves = 2 * parent / r->khz;

		r->source = r->odd ? CAMERA.pll0_odd_source : CAMERA.pll0_even_source;
		if (halves < 2 || halves > 32 || halves * r->khz != 2 * parent) {
			say("camera: %s at %u kHz is no whole number of halves of PLL0's %s output (%u kHz)\n", r->name, r->khz,
			    r->odd ? "odd" : "even", parent);
			return false;
		}
		r->divider = halves - 1;
	}
	return true;
}

struct branch {
	const char *    name;
	bool            gcc;
	uint32_t        cbcr;
};
static struct branch branches[] = {            /* (the same) */
	{ .name = "gcc camera_hf_axi", .gcc = true }, { .name = "gcc camera_sf_axi", .gcc = true },
	{ .name = "cpas_ahb" }, { .name = "camnoc_axi" }, { .name = "csiphyN" }, { .name = "csiNphytimer" },
	{ .name = "ife_lite_0_csid" }, { .name = "ife_lite_0_cphy_rx" }, { .name = "ife_lite_0" },
};

/*
 * The writes of clocks_up(), through qcom_cc.h: what each sets read back (an RCG's configuration as camcc_any(),
 * a branch's enable), a fault when it is not kept; an RCG's update as it is. Journaled: clocks_down() is the undo.
 */
static bool
titan_put(const struct darwin_cc *cc, uint32_t offset, uint32_t value, uint32_t check, const char *name)
{
	wr(cc->base + offset, value);
	if (check == 0 || (rd(cc->base + offset) & check) == (value & check)) {
		return true;
	}
	if (check == CC_CBCR_ENABLE) {
		say("camera: the branch %s does not take its enable (%#x)\n", name, rd(cc->base + offset));
		camera_give_up("a clock that does not read back");
	} else {
		say("camera: camcc %#x <- %#x, but it reads %#x\n", offset, value, rd(cc->base + offset));
		camera_give_up("a camcc register that did not read back");
	}
	return false;
}

static struct darwin_cc titan_camcc = { .name = "camcc", .put = titan_put }, titan_gcc = { .name = "gcc", .put = titan_put };
static struct darwin_cc_journal titan_clocks;

bool
camera_clocks_up(void)
{
	const uint32_t rcg_at[] = { CAMERA.slow_ahb_rcg, CAMERA.camnoc_axi_rcg, CAMERA.cphy_rx_rcg, camera_hw->timer_cmd,
	                            CAMERA.ife_csid_rcg, CAMERA.ife_rcg };
	const uint32_t branch_at[] = { CAMERA.gcc_hf_axi_branch, CAMERA.gcc_sf_axi_branch, CAMERA.cpas_ahb_branch,
	                               CAMERA.camnoc_axi_branch, camera_hw->phy_cbcr, camera_hw->timer_cbcr, CAMERA.ife_csid_branch,
	                               CAMERA.ife_cphy_rx_branch, CAMERA.ife_branch };

	_Static_assert(sizeof(rcg_at) / sizeof(rcg_at[0]) == sizeof(rcgs) / sizeof(rcgs[0]), "an RCG's place each");
	_Static_assert(sizeof(branch_at) / sizeof(branch_at[0]) == sizeof(branches) / sizeof(branches[0]), "a branch's each");
	if (!rcg_plan()) {
		camera_give_up("a clock the PLL cannot make");
		return false;
	}
	for (unsigned i = 0; i < sizeof(rcgs) / sizeof(rcgs[0]); i++) {
		rcgs[i].cmd = rcg_at[i];
	}
	for (unsigned i = 0; i < sizeof(branches) / sizeof(branches[0]); i++) {
		branches[i].cbcr = branch_at[i];
	}
	titan_camcc.base = camera_camcc;       /* (as mapped now) */
	titan_gcc.base = camera_gcc;
	for (unsigned i = 0; i < sizeof(rcgs) / sizeof(rcgs[0]); i++) {
		const struct darwin_cc_rcg c = { .source = rcgs[i].source, .halves = rcgs[i].divider + 1 };

		if (!darwin_cc_rcg_set(&titan_clocks, &titan_camcc, rcgs[i].cmd, &c, 8, rcgs[i].name)) {
			camera_give_up("an RCG that does not update");         /* (or one that did not read back, said already) */
			return false;
		}
	}
	/* (a branch on already is left on at the end too) */
	for (unsigned i = 0; i < sizeof(branches) / sizeof(branches[0]); i++) {
		if (!darwin_cc_branch_on(&titan_clocks, branches[i].gcc ? &titan_gcc : &titan_camcc, branches[i].cbcr,
		    branches[i].name)) {
			camera_give_up("a clock that does not come on");
			return false;
		}
	}
	say("camera: the camera's clocks on (%u RCGs, %u branches)\n", (unsigned)(sizeof(rcgs) / sizeof(rcgs[0])),
	    (unsigned)(sizeof(branches) / sizeof(branches[0])));
	return true;
}

/* the branches off, then the RCGs as they were and updated, last first */
void
camera_clocks_down(void)
{
	(void)darwin_cc_undo(&titan_clocks);
	say("camera: the camera's clocks off\n");
}
