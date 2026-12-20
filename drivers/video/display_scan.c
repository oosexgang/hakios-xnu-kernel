/*
 * What the firmware left the display controller doing, read from its registers: where the panel's refresh is at this moment, for the display's
 * driver (drivers/iokit/MiniIOMobileFramebuffer.cpp, boot-arg fb_scan), and a look at all of it for a person (display_probe=1).
 *
 * Where the clocks and the panel's interface are is the SoC file's clocks { } and display { }. Nothing here is the GPU's.
 *
 *   display_probe=1    while the system starts: read the panel's timing, its counters and who reads the framebuffer (probe() below). Two
 *                      clocks are turned on, nothing else is written; every access is announced and waited for
 *   display_clocks=1   three registers that say whether the display's clocks are on. Nothing is written
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/board/display.h>
#include <sys/board/drivers.h>
#include "board.h"
#include "kernel.h"
#include "log.h"
#include "option.h"
#include "time.h"
#define DARWIN_MMIO_EXACT
#include "mmio.h"
#include "qcom_cc.h"

static bool quiet;                      /* repeating accesses that have been announced and seen to work: say nothing */

DARWIN_DEFINE_SAY(true)
#define printf say

#define BRINGUP_OF              "display"
#define BRINGUP_SILENT          quiet
#define BRINGUP_WATCH(what, physical)   darwin_mmio_watch((what), (physical))
#define BRINGUP_WATCHED()               darwin_mmio_watch(NULL, 0)
#include "bringup.h"                    /* registers read and written aloud */

/* ---- where it is --------------------------------------------------------------------------------------- */

static struct block gcc = { "gcc", 0, 0x200000 };                       /* soc: clocks { } gcc */
static struct block dispcc = { "dispcc", 0, 0x4000 };                   /* soc: clocks { } dispcc */
static struct block disp_intf;                                          /* the interface the panel hangs on */
#define GCC_DISP_AHB_CBCR       (darwin_board()->clocks.gcc_disp_ahb_cbcr)      /* gcc_disp_ahb_clk */
/*
 * Where the clocks and the panel's interface are differs between SoCs (on shima the DSI interfaces are
 * intf1 and intf2 at 0x6b800 and 0x6c000 in the display block; yupik has its one elsewhere), so it is
 * the board's data: its soc.dtsi, clocks { } and display { } intf1.
 */
struct display_layout {
	uint32_t core_gdscr, pclk0_cbcr, mdp_cbcr, ahb_cbcr;
	uint32_t intf_page, intf_at;                    /* the interface's page, and its registers within it */
};
/* the board's (board/board.h: clocks { } and display { } of its SoC's file), once display_layout_known() has said yes */
static struct display_layout display_of_board;
static const struct display_layout *display = &display_of_board;

static bool
display_layout_known(void)
{
	const struct darwin_board *board = darwin_board();

	if (board == NULL || board->display.intf == 0 || board->clocks.dispcc == 0) {
		return false;
	}
	gcc.phys = board->clocks.gcc;
	dispcc.phys = board->clocks.dispcc;
	display_of_board = (struct display_layout){
		.core_gdscr = board->clocks.dispcc_mdss_gdscr, .pclk0_cbcr = board->clocks.dispcc_mdss_pclk0_cbcr,
		.mdp_cbcr = board->clocks.dispcc_mdss_mdp_cbcr, .ahb_cbcr = board->clocks.dispcc_mdss_ahb_cbcr,
		.intf_page = board->display.intf & ~0xfffu, .intf_at = board->display.intf & 0xfffu,
	};
	return true;
}
#define DISPCC_MDSS_CORE_GDSCR  (display->core_gdscr)
#define DISPCC_MDSS_PCLK0_CBCR  (display->pclk0_cbcr)
#define DISPCC_MDSS_MDP_CBCR    (display->mdp_cbcr)
#define DISPCC_MDSS_AHB_CBCR    (display->ahb_cbcr)
#define INTF_TIMING_ENGINE_EN   (display->intf_at + 0x000)
#define INTF_HSYNC_CTL          (display->intf_at + 0x008)      /* clocks a line << 16 | of which the pulse */
#define INTF_VSYNC_PERIOD       (display->intf_at + 0x00c)      /* clocks a frame */
#define INTF_DISPLAY_V_START    (display->intf_at + 0x01c)      /* clocks before the first line shown, and */
#define INTF_DISPLAY_V_END      (display->intf_at + 0x024)      /* ... up to the last */
#define INTF_DISPLAY_HCTL       (display->intf_at + 0x03c)
#define INTF_FRAME_LINE_COUNT_EN (display->intf_at + 0x0a8)
#define INTF_FRAME_COUNT        (display->intf_at + 0x0ac)
#define INTF_LINE_COUNT         (display->intf_at + 0x0b0)

/* ---- a look at all of it (display_probe=1) ------------------------------------------------------------------ */

/*
 * Who reads the framebuffer: the source pipes' fetch (their address, sizes, format, stride), the control path's
 * layer and flush registers and the first mixer's stages -- for showing a frame by its address (flipping) rather
 * than by writing it into the one buffer the firmware set going. The blocks as the device tree's sde node gives
 * them, from the display block at 0xae00000: sspp vig0 0x5000, dma0-2 0x25000 0x27000 0x29000; ctl0 0x16000;
 * mixer0 0x45000. Reads only.
 */
static void
probe_pipes(void)
{
	/* (a pipe that is not fetching has its clock gated by the hardware, and a read of it hangs the bus -- seen of dma1,
	 * and of dma0, which had answered once: the gating follows the pipe's idling. So each
	 * pipe's clock is forced on first, as Linux's dpu_hw_top setup_clk_force_ctrl does it -- the device tree's
	 * qcom,sde-sspp-clk-ctrl: vig0 0x2ac bit 0, dma0 0x2ac bit 8, dma1 0x2b4 bit 8, dma2 0x2c4 bit 8 in the top
	 * block at 0xae01000; its clk-status beside them -- and put back as it was after.) */
	const uint32_t block = darwin_board()->display.intf & ~0xfffffu;     /* (the interface is in the display block's megabyte) */
	struct block pipes[4] = { { "sspp_vig0", block + 0x5000, 0x1000 }, { "sspp_dma0", block + 0x25000, 0x1000 },
				  { "sspp_dma1", block + 0x27000, 0x1000 }, { "sspp_dma2", block + 0x29000, 0x1000 } };
	struct block mdp_top = { "mdp_top", block + 0x1000, 0x1000 };
	static const uint32_t clk_ctrl[4] = { 0x2ac, 0x2ac, 0x2b4, 0x2c4 }, clk_bit[4] = { 0, 8, 8, 8 };
	static const uint32_t clk_status[4] = { 0x2b0, 0x2b0, 0x2b8, 0x2c8 }, status_bit[4] = { 0, 12, 12, 12 };
	struct block ctl0 = { "ctl0", block + 0x16000, 0x1000 }, lm0 = { "lm0", block + 0x45000, 0x1000 };
	static const struct { const char *name; uint32_t at; } pipe_regs[] = {
		{ "src_size", 0x00 }, { "src_img_size", 0x04 }, { "src_xy", 0x08 }, { "out_size", 0x0c }, { "out_xy", 0x10 },
		{ "src0_addr", 0x14 }, { "src1_addr", 0x18 }, { "src_ystride0", 0x24 }, { "src_ystride1", 0x28 },
		{ "src_format", 0x30 }, { "src_unpack", 0x34 }, { "src_op_mode", 0x38 }, { "src_constant_color", 0x3c },
		{ "fetch_config", 0x48 }, { "danger_lut", 0x60 }, { "safe_lut", 0x64 }, { "sw_pix_ext_c0_lr", 0x100 },
		{ "traffic_shaper", 0x80 }, { "ubwc_static", 0x144 }, { "cdp_cntl", 0x134 }, { "multirect_opmode", 0x170 },
	};
	static const struct { const char *name; uint32_t at; } ctl_regs[] = {
		{ "layer0", 0x00 }, { "layer1", 0x04 }, { "layer2", 0x08 }, { "top", 0x14 }, { "flush", 0x18 }, { "start", 0x1c },
		{ "prepare", 0xd0 }, { "sw_reset", 0x30 }, { "layer0_ext", 0x40 }, { "layer0_ext2", 0x70 }, { "layer0_ext3", 0xa0 },
		{ "intf_active", 0xf4 }, { "cdm_active", 0xf8 }, { "fetch_pipe_active", 0xfc }, { "merge_3d_active", 0xe4 },
		{ "dsc_active", 0xe8 }, { "wb_active", 0xec }, { "intf_flush", 0x110 }, { "dsc_flush", 0x114 }, { "periph_flush", 0x128 },
	};
	announce("who reads the framebuffer: the source pipes, ctl0 and mixer 0 (0xae05000..0xae45000: NOT READ BEFORE)");
	for (int i = 0; i < 4; i++) {
		const uint32_t was = get(&mdp_top, "clk_ctrl", clk_ctrl[i]);

		get(&mdp_top, "clk_status", clk_status[i]);
		if (!(was & (1u << clk_bit[i]))) {
			put(&mdp_top, "clk_ctrl (the pipe's clock forced on)", clk_ctrl[i], was | (1u << clk_bit[i]));
			sleep_us(50);
		}
		printf("display: %s: clock status %#x (bit %u)\n", pipes[i].name, get(&mdp_top, "clk_status", clk_status[i]), status_bit[i]);
		for (unsigned r = 0; r < sizeof(pipe_regs) / sizeof(pipe_regs[0]); r++) {
			get(&pipes[i], pipe_regs[r].name, pipe_regs[r].at);
		}
		if (!(was & (1u << clk_bit[i]))) {
			put(&mdp_top, "clk_ctrl (as it was)", clk_ctrl[i], was);
		}
	}
	/* (vig0's scaler, QSEED3lite at 0xa00, answers its version, 0x3000, and the word after it; the third read hung
	 * the bus: not read) */
	for (unsigned r = 0; r < sizeof(ctl_regs) / sizeof(ctl_regs[0]); r++) {
		get(&ctl0, ctl_regs[r].name, ctl_regs[r].at);
	}
	get(&lm0, "op_mode", 0x00);
	get(&lm0, "out_size", 0x04);
	get(&lm0, "border_color_0", 0x08);
	for (int stage = 0; stage < 3; stage++) {
		get(&lm0, "stage_op", 0x20 + 0x18 * stage);
		get(&lm0, "stage_fg_alpha", 0x24 + 0x18 * stage);
		get(&lm0, "stage_bg_alpha", 0x28 + 0x18 * stage);
	}
}

/*
 * The panel is a DSI video panel (dt: qcom,mdss_dsi_m20_36_02_0a_dsc_vid: 1080 x 2400 at 120
 * frames a second, 2432 lines with the porches; or at 60 with a longer vertical front porch):
 * the display controller sends it the framebuffer over and over at the rate of its timing
 * registers, which nobody has touched since the firmware. This reads them. Each read is behind
 * a check that what it reads has its clock: the bus clock of the display's clock controller (by
 * GCC, which answers always; the firmware leaves it off, Linux keeps it on always, and so it is
 * turned on here: one write), in that controller the display block's power switch and the bus
 * clock of its registers (the firmware set the panel going and took that clock away again; it
 * is turned on here: the other write, and the last), then the timing of the interface the panel
 * hangs on (Linux's dpu_hw_intf.c has the registers' meaning) and its two counters, read twice a
 * known time apart: how many frames a second the panel is really sent. Neither clock is turned
 * off again. Every access is announced and waited for (adreno_pause), as in the newest step.
 *
 * Seen: 476 clocks a line (360 of them picture: the panel takes it compressed three to one),
 * 2432 lines a frame of which 2400 are shown, and 119.93 frames a second: the panel runs in
 * its 120 Hz mode, whatever is put into the framebuffer 60 times a second. The two counters
 * count although the register that enables them reads 0; the line counter goes from 0 to 2431,
 * 429 lines in 1.47 ms. (The first clock is found off again by the next kernel.)
 */
static void
display_probe(void)
{
	uint32_t saved_fine = bringup.fine, line, frame, shown, counting, frames[2], lines[2], bus;
	uint64_t times[2];

	bringup.step = bringup.new_from = 0;
	bringup.fine = 1;
	disp_intf = (struct block){ "intf1", display->intf_page, 0x1000 };
	announce("the display: has its clock controller its bus clock (gcc 0x127004; GCC answers always)");
	if (get(&gcc, "disp_ahb_cbcr", GCC_DISP_AHB_CBCR) & CC_CBCR_OFF) {
		announce("turn the bus clock of the display's clock controller on (gcc 0x127004 bit 0: THE ONE WRITE)");
		put(&gcc, "disp_ahb_cbcr", GCC_DISP_AHB_CBCR, rd(gcc.base + GCC_DISP_AHB_CBCR) | CC_CBCR_ENABLE);
		sleep_ms(10);
	}
	/*
	 * Turned on, the register still says the clock is off (seen: 0x8000000b). Its bit 1 is
	 * set as the firmware left it: the clock is gated by the hardware itself while nobody
	 * talks to the block, and that is what "off" then means. Linux turns the clock on the same
	 * way, never looks at this bit and reads the clock controller next; so does this, if the
	 * clock is at least asked for.
	 */
	if (!(get(&gcc, "disp_ahb_cbcr", GCC_DISP_AHB_CBCR) & CC_CBCR_ENABLE)) {
		printf("display: the display's clock controller has no bus clock, and does not get one: nothing more is read\n");
		goto out;
	}
	announce("the display block's power switch and clocks, in its clock controller (NOT READ BEFORE)");
	get(&dispcc, "mdss_mdp_cbcr", DISPCC_MDSS_MDP_CBCR);
	get(&dispcc, "mdss_pclk0_cbcr", DISPCC_MDSS_PCLK0_CBCR);
	if (!(get(&dispcc, "mdss_core_gdscr", DISPCC_MDSS_CORE_GDSCR) & CC_GDSC_PWR_ON)) {
		printf("display: the display block is without power: nothing more is read\n");
		goto out;
	}
	bus = get(&dispcc, "mdss_ahb_cbcr", DISPCC_MDSS_AHB_CBCR);
	if (bus & CC_CBCR_OFF) {
		/* (seen: the power switch on, the display's own clock and the pixel clock running, this one off: 0x80000000) */
		announce("turn the bus clock of the display block's registers on (dispcc mdss_ahb_cbcr bit 0: THE ONE WRITE THERE)");
		put(&dispcc, "mdss_ahb_cbcr", DISPCC_MDSS_AHB_CBCR, bus | CC_CBCR_ENABLE);
		sleep_ms(10);
		bus = get(&dispcc, "mdss_ahb_cbcr", DISPCC_MDSS_AHB_CBCR);
	}
	if (bus & CC_CBCR_OFF) {
		/* (Linux waits for this bit to go, and gives up if it does not: there is no clock to read the block with) */
		printf("display: the bus clock of the display block's registers does not run (%#x): nothing more is read\n", bus);
		goto out;
	}
	announce("the timing of the interface the panel hangs on (NOT READ BEFORE)");
	get(&disp_intf, "timing_engine_en", INTF_TIMING_ENGINE_EN);
	line = get(&disp_intf, "hsync_ctl", INTF_HSYNC_CTL) >> 16;
	frame = get(&disp_intf, "vsync_period", INTF_VSYNC_PERIOD);
	shown = get(&disp_intf, "display_v_end", INTF_DISPLAY_V_END) - get(&disp_intf, "display_v_start", INTF_DISPLAY_V_START);
	get(&disp_intf, "display_hctl", INTF_DISPLAY_HCTL);
	counting = get(&disp_intf, "frame_line_count_en", INTF_FRAME_LINE_COUNT_EN);
	frames[0] = get(&disp_intf, "frame_count", INTF_FRAME_COUNT);
	lines[0] = get(&disp_intf, "line_count", INTF_LINE_COUNT);
	/* the two counters together, twice, a second apart by our own clock */
	quiet = true;
	for (int i = 0, again = 0; i < 2; i++) {
		frames[i] = rd(disp_intf.base + INTF_FRAME_COUNT);
		lines[i] = rd(disp_intf.base + INTF_LINE_COUNT);
		absolutetime_to_nanoseconds(mach_absolute_time(), &times[i]);
		/* (a frame began between the two reads: once more; but not for ever, for a counter that never holds still) */
		if (rd(disp_intf.base + INTF_FRAME_COUNT) != frames[i] && again++ < 16) {
			i--;
			continue;
		}
		if (i == 0) {
			sleep_ms(1000);
		}
	}
	quiet = false;
	if (line != 0) {
		printf("display: THE DISPLAY: %u lines a frame, of which %u shown, %u clocks a line (the device tree's timing "
		    "for 120 frames a second has 2432 lines; for 60, about twice that)\n", frame / line, (shown + 1) / line, line);
	}
	printf("display: the interface's counters (frame_line_count_en %#x): frame %u line %u, then frame %u line %u %llu us "
	    "later\n", counting, frames[0], lines[0], frames[1], lines[1], (times[1] - times[0]) / 1000);
	if (line != 0 && frame >= line && frames[1] != frames[0] && times[1] > times[0]) {
		/* in thousandths of a frame a second: the frames gone by, and the part of one that the lines say */
		uint64_t per_frame = frame / line;
		uint64_t gone = (uint64_t)(frames[1] - frames[0]) * per_frame + lines[1] - lines[0];
		uint64_t rate = gone * 1000000000ull / per_frame * 1000 / (times[1] - times[0]);

		printf("display: THE PANEL IS SENT %llu.%03llu FRAMES A SECOND (%llu lines in that time)\n", rate / 1000, rate % 1000,
		    gone);
	}
	/* where the scan is, read eight times a millisecond and a bit apart: how fast it goes down the panel */
	for (int i = 0; i < 8; i++) {
		uint64_t nanos;

		absolutetime_to_nanoseconds(mach_absolute_time(), &nanos);
		printf("display: the scan: at %llu us line %u of frame %u\n", nanos / 1000 % 1000000, rd(disp_intf.base + INTF_LINE_COUNT),
		    rd(disp_intf.base + INTF_FRAME_COUNT));
		sleep_us(1300);
	}
	probe_pipes();
out:
	bringup.fine = saved_fine;
	bringup.new_from = 0;
}

/* ---- where the panel's refresh is ---------------------------------------------------------------------------- */

/*
 * Where the panel's own refresh is, for the display driver (drivers/iokit/MiniIOMobileFramebuffer.cpp,
 * boot-arg fb_scan). Renoir's panel is a command-mode one (redwood's a video one: darwin_display_scan_video() below) (the probe there, 30 October: intf1's
 * timing engine off, its frame counter counting 60.0 a second): at every tearing-effect edge of the
 * panel the display controller reads the framebuffer out to it, about 8.6 ms, its line counter going
 * 1 to 2400, and stands still at line 1 in between. The same chain of checks as the probe comes
 * first, quietly: the clock controller's bus clock (GCC), the display block's power switch, the bus
 * clock of its registers -- turned on where off, exactly the two writes the probe makes, nothing
 * else written -- and every read after that looks again that the last of them still runs.
 */
static bool scan_ready, scan_video;

/*
 * A video panel (redwood's, the probe there: intf1's timing engine on, 476 clocks a line, 2432 lines a refresh at
 * 119.93 Hz, the picture's rows on lines 12 to 2411) is read out without pause: the line counter goes 0 to 2431 and
 * round again, a row read 12 lines after its number. What follows is the same -- a band of rows written between two
 * readouts of it -- with the readouts back to back.
 */
bool
darwin_display_scan_video(void)
{
	return scan_ready && scan_video;
}

bool
darwin_display_scan_start(void)
{
	uint32_t clock;

	if (scan_ready) {
		return true;
	}
	if (!darwin_board_has(DARWIN_HAS_DISPLAY_SCAN) || !display_layout_known()) {
		return false;                   /* (the board does not say where) */
	}
	need(&gcc);
	need(&dispcc);
	if (gcc.base == 0 || dispcc.base == 0) {
		return false;
	}
	clock = rd(gcc.base + GCC_DISP_AHB_CBCR);
	if (!(clock & CC_CBCR_ENABLE)) {
		wr(gcc.base + GCC_DISP_AHB_CBCR, clock | CC_CBCR_ENABLE);
		sleep_ms(10);
		if (!(rd(gcc.base + GCC_DISP_AHB_CBCR) & CC_CBCR_ENABLE)) {
			return false;
		}
	}
	if (!(rd(dispcc.base + DISPCC_MDSS_CORE_GDSCR) & CC_GDSC_PWR_ON)) {
		return false;
	}
	clock = rd(dispcc.base + DISPCC_MDSS_AHB_CBCR);
	if (clock & CC_CBCR_OFF) {
		wr(dispcc.base + DISPCC_MDSS_AHB_CBCR, clock | CC_CBCR_ENABLE);
		sleep_ms(10);
		if (rd(dispcc.base + DISPCC_MDSS_AHB_CBCR) & CC_CBCR_OFF) {
			return false;
		}
	}
	disp_intf = (struct block){ "intf1", display->intf_page, 0x1000 };
	need(&disp_intf);
	scan_ready = disp_intf.base != 0;
	scan_video = scan_ready && rd(disp_intf.base + INTF_TIMING_ENGINE_EN) != 0;   /* (its own timing: a video panel) */
	return scan_ready;
}

/* The panel interface's frame counter and the line it is reading out now (1 between frames). */
bool
darwin_display_scan(uint32_t *frame, uint32_t *line)
{
	if (!scan_ready) {
		return false;
	}
	if (dispcc.base == 0 || (rd(dispcc.base + DISPCC_MDSS_AHB_CBCR) & CC_CBCR_OFF)) {
		scan_ready = false;             /* somebody took the registers' clock: never read them again */
		return false;
	}
	*line = rd(disp_intf.base + INTF_LINE_COUNT);
	*frame = rd(disp_intf.base + INTF_FRAME_COUNT);
	return true;
}

/* ---- while the system starts ---------------------------------------------------------------------------- */

static void
show_clocks(void)
{
	uint32_t bus;

	need(&gcc);
	if (gcc.base == 0) {
		return;
	}
	bus = rd(gcc.base + GCC_DISP_AHB_CBCR);
	printf("display: the bus clock of the display's clock controller: %#x\n", bus);
	if (!(bus & CC_CBCR_ENABLE)) {
		printf("display: it is off: that controller is not read\n");
		return;
	}
	need(&dispcc);
	if (dispcc.base != 0) {
		printf("display: the display block's power switch %#x, its registers' clock %#x\n", rd(dispcc.base + DISPCC_MDSS_CORE_GDSCR),
		    rd(dispcc.base + DISPCC_MDSS_AHB_CBCR));
	}
}

void
darwin_display_scan_init(void)
{
	const bool clocks = darwin_boot_option("display_clocks"), all = darwin_boot_option("display_probe");

	if (!clocks && !all) {
		return;
	}
	if (!display_layout_known()) {
		printf("display: this board's SoC file has no display { } intf1 and clocks { }: nothing read\n");
		return;
	}
	if (clocks) {
		show_clocks();
	}
	if (all) {
		display_probe();
	}
}
