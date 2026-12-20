/*
 * The camera's frames on their way into memory: the memory itself and the SMMU that shows it to the blocks, CSID-lite 0 that takes the
 * sensor's lanes apart (or paints a test pattern: cam=3), and IFE-lite 0 whose write master puts the lines down.
 */
#include "camera.h"

/* ---- the frames' memory, and the SMMU ---------------------------------------------------------------- */

vm_offset_t camera_frames;
vm_offset_t camera_keep;                /* memory in one piece, taken at boot (darwin_camera_init()) */
uint64_t camera_keep_bytes;
uint64_t camera_frames_bytes;
/* what the IFEs see of memory (drivers/soc/smmu_space.h) */
static struct darwin_smmu_space frames_space = { .who = "camera", .say = say, .streams = 1 };

bool
camera_frames_alloc(uint32_t width, uint32_t height, uint32_t stride, uint32_t source)
{
	struct camera_header *h;
	uint32_t frame_bytes = stride * height;

	camera_frames_bytes = round_page(CAMERA_HEADER_BYTES + (uint64_t)CAMERA_FRAMES * frame_bytes);
	if (camera_keep != 0 && camera_keep_bytes >= camera_frames_bytes) {
		camera_frames = camera_keep;                  /* (the piece taken at boot: darwin_camera_init()) */
		bzero((void *)camera_frames, CAMERA_HEADER_BYTES);
	} else if (kmem_alloc_contig(kernel_map, &camera_frames, camera_frames_bytes, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("camera: no memory for %u frames (%llu KB)\n", CAMERA_FRAMES, camera_frames_bytes >> 10);
		return false;
	}
	h = (struct camera_header *)camera_frames;
	memcpy(h->magic, "RWCAM001", 8);
	h->width = width;
	h->height = height;
	h->stride = stride;
	h->format = 1;
	h->bayer = 0;                   /* (RGGB: the CSID's test pattern; a sensor's picture: capture_sensor()) */
	h->frame_bytes = frame_bytes;
	h->source = source;
	strlcpy(h->sensor, !source ? "CSID TPG" : camera_hw->chip, sizeof(h->sensor));
	/* (what the processor wrote out of its caches; the IFE writes past them) */
	darwin_cache_flush(camera_frames, camera_frames + camera_frames_bytes);
	loader_recording[0] = kvtophys(camera_frames);
	loader_recording[1] = camera_frames_bytes;
	loader_recording[2] = (uint64_t)camera_frames;
	say("camera: %llu KB of memory for %u frames at %#llx, handed to the loader for the host\n", camera_frames_bytes >> 10,
	    CAMERA_FRAMES, loader_recording[0]);
	return true;
}

/* The frames' memory behind FRAME_ADDRESSES for the IFEs' streams; other memory than the last session's, so entered afresh. */
bool
camera_smmu_up(void)
{
	bool on;

	lck_mtx_lock(&darwin_smmu_lock);
	frames_space.stream[0].id = IFE_STREAM;
	frames_space.stream[0].mask = IFE_STREAM_MASK;
	darwin_smmu_unmap_all(&frames_space);
	on = darwin_smmu_map_kernel(&frames_space, CAMERA_FRAME_ADDRESSES, camera_frames, camera_frames_bytes, SMMU_MEMORY) &&
	    darwin_smmu_find(&frames_space) && darwin_smmu_on(&frames_space);
	lck_mtx_unlock(&darwin_smmu_lock);
	if (!on) {
		camera_give_up("the frames' memory is not shown to the IFEs by the SMMU");
	}
	return on;
}

bool
camera_smmu_faults(void)
{
	return darwin_smmu_faults(&frames_space, "so far");
}

/* (on the way back to the loader no lock is taken) */
static void
smmu_down(void)
{
	if (!camera_leaving) {
		lck_mtx_lock(&darwin_smmu_lock);
	}
	darwin_smmu_off(&frames_space);
	if (!camera_leaving) {
		lck_mtx_unlock(&darwin_smmu_lock);
	}
}

/* ---- CSID-lite 0 and IFE-lite 0 ----------------------------------------------------------------------- */

vm_offset_t camera_csid, camera_ife, camera_csiphy;
bool camera_csid_running, camera_ife_running;
static bool tpg_running;

/* A register of the three camera blocks: written, and read back where it is one that keeps what it is given. */
bool
camera_put(vm_offset_t base, const char *what, uint32_t offset, uint32_t value, bool check)
{
	wr(base + offset, value);
	darwin_barrier();
	if (check && rd(base + offset) != value) {
		say("camera: %s %#x <- %#x, but it reads %#x\n", what, offset, value, rd(base + offset));
		camera_give_up("a camera register that did not read back");
		return false;
	}
	return true;
}

static bool
wait_reg(vm_offset_t base, uint32_t offset, uint32_t mask, uint32_t want, uint32_t us)
{
	for (uint32_t waited = 0; waited <= us; waited += 10) {
		if ((rd(base + offset) & mask) == want) {
			return true;
		}
		spin_us(10);
	}
	return false;
}

/* cam_ife_csid_global_reset() and reset_regs(): interrupts masked and cleared, then the registers, then the hardware. */
bool
camera_csid_reset(void)
{
	camera_put(camera_csid, "CSID", CSID_CSI2_RX_IRQ_MASK, 0, false);
	for (unsigned r = 0; r < 4; r++) {
		camera_put(camera_csid, "CSID", CSID_RDI0_IRQ_MASK + 0x10 * r, 0, false);
	}
	camera_put(camera_csid, "CSID", CSID_TOP_IRQ_CLEAR, 1, false);
	camera_put(camera_csid, "CSID", CSID_CSI2_RX_IRQ_CLEAR, 0xfffffff, false);
	for (unsigned r = 0; r < 4; r++) {
		camera_put(camera_csid, "CSID", CSID_RDI0_IRQ_CLEAR + 0x10 * r, 0x7fff, false);
	}
	camera_put(camera_csid, "CSID", CSID_IRQ_CMD, 1, false);
	camera_put(camera_csid, "CSID", CSID_CSI2_RX_CFG1, 0x80, false);
	for (unsigned r = 0; r < 4; r++) {
		camera_put(camera_csid, "CSID", CSID_RDI0_CFG0 + 0x100 * r, 2, false);
	}
	for (unsigned camera_hw = 0; camera_hw < 2; camera_hw++) {
		camera_put(camera_csid, "CSID", CSID_TOP_IRQ_CLEAR, 1, false);
		camera_put(camera_csid, "CSID", CSID_IRQ_CMD, 1, false);
		if (camera_hw) {
			camera_put(camera_csid, "CSID", CSID_TOP_IRQ_MASK, 1, false);
			camera_put(camera_csid, "CSID", CSID_IRQ_CMD, 1, false);
		}
		camera_put(camera_csid, "CSID", CSID_RST_STROBES, camera_hw ? 0x1e : 0x1, false);
		if (!camera_hw) {
			camera_put(camera_csid, "CSID", CSID_TOP_IRQ_MASK, 1, false);
			camera_put(camera_csid, "CSID", CSID_IRQ_CMD, 1, false);
		}
		if (!wait_reg(camera_csid, CSID_TOP_IRQ_STATUS, 1, 1, 100000)) {
			say("camera: the CSID's %s reset does not finish (top irq %#x)\n", camera_hw ? "hardware" : "registers'",
			    rd(camera_csid + CSID_TOP_IRQ_STATUS));
			camera_give_up("a CSID that does not reset");
			return false;
		}
		camera_put(camera_csid, "CSID", CSID_TOP_IRQ_CLEAR, 1, false);
		camera_put(camera_csid, "CSID", CSID_IRQ_CMD, 1, false);
	}
	say("camera: CSID-lite 0 reset (version %#x)\n", rd(camera_csid + CSID_HW_VERSION));
	return true;
}

/* The RX (from a PHY, or the test pattern generator: `phy' -1) and RDI 0, for RAW10 of vc/dt, written as it comes (packed). */
bool
camera_csid_config(int phy, unsigned lanes, uint32_t lane_cfg, uint32_t vc, uint32_t width, uint32_t height, bool cphy)
{
	uint32_t cfg0 = vc << 22 | RAW10_DT << 16 | 0u << 27 | 0xfu << 12 | 0u << 10 | 1u << 2 | 3u;

	if (!camera_put(camera_csid, "CSID", CSID_CSI2_RX_CFG0, (lanes - 1) | lane_cfg << 4 | (uint32_t)cphy << 24 |
	    (uint32_t)(phy < 0 ? 0 : phy & 3) << 20, true) || !camera_put(camera_csid, "CSID", CSID_CSI2_RX_CFG1, 1u << 6 | 1u, true)) {
		return false;
	}
	if (phy < 0) {
		/*
		 * cam_ife_csid_config_tpg(): one data type, frames without end, blanking 0x3ff lines and 0x740 pixels, RAW10, colour
		 * bars
		 */
		if (!camera_put(camera_csid, "CSID", CSID_TPG_VC_CFG0, 0u << 16 | 1u << 10 | vc, true) ||
		    !camera_put(camera_csid, "CSID", CSID_TPG_VC_CFG1, 0x3ffu << 12 | 0x740, true) ||
		    !camera_put(camera_csid, "CSID", CSID_TPG_LFSR_SEED, 0x12345678, true) ||
		    !camera_put(camera_csid, "CSID", CSID_TPG_DT0_CFG0, width << 16 | height, true) ||
		    !camera_put(camera_csid, "CSID", CSID_TPG_DT0_CFG1, RAW10_DT, true) ||
		    !camera_put(camera_csid, "CSID", CSID_TPG_DT0_CFG2, (3u - 1) << 16 | 0x8, true) ||
		    !camera_put(camera_csid, "CSID", CSID_TPG_COLOR_BARS_CFG, 1u << 5, true) ||
		    !camera_put(camera_csid, "CSID", CSID_TPG_COMMON_GEN_CFG, 0, true)) {
			return false;
		}
	}
	/* cam_ife_csid_init_config_rdi_path() */
	if (!camera_put(camera_csid, "CSID", CSID_RDI0_CFG0, cfg0, true) || !camera_put(camera_csid, "CSID", CSID_RDI0_CFG1, 2, true) ||
	    !camera_put(camera_csid, "CSID", CSID_RDI0_FRM_DROP_PERIOD, 1, true) || !camera_put(camera_csid, "CSID",
	    CSID_RDI0_FRM_DROP_PATTERN, 0, true) ||
	    !camera_put(camera_csid, "CSID", CSID_RDI0_IRQ_SUB_PERIOD, 1, true) || !camera_put(camera_csid, "CSID",
	    CSID_RDI0_IRQ_SUB_PATTERN, 0, true) ||
	    !camera_put(camera_csid, "CSID", CSID_RDI0_PIX_DROP_PATTERN, 0, true) || !camera_put(camera_csid, "CSID",
	    CSID_RDI0_PIX_DROP_PERIOD, 1, true) || !camera_put(camera_csid, "CSID", CSID_RDI0_LINE_DROP_PATTERN, 0, true) ||
	    !camera_put(camera_csid, "CSID", CSID_RDI0_LINE_DROP_PERIOD, 1, true) || !camera_put(camera_csid, "CSID", CSID_RDI0_CTRL,
	    0, true) || !camera_put(camera_csid, "CSID", CSID_RDI0_CFG0, cfg0 | 1u << 31, true)) {
		return false;
	}
	camera_csid_running = true;
	/* cam_ife_csid_enable_rdi_path(): resume at the frame's boundary; the reset, overflow and count errors seen */
	return camera_put(camera_csid, "CSID", CSID_RDI0_CTRL, 1, true) &&
	       camera_put(camera_csid, "CSID", CSID_RDI0_IRQ_MASK, 1u << 1 | 1u << 2 | 1u << 3 | 1u << 4 | 1u << 5 | 1u << 6, true);
}

bool
camera_tpg_start(void)
{
	/* cam_ife_csid_tpg_start(): four lanes' worth */
	if (!camera_put(camera_csid, "CSID", CSID_TPG_CTRL, 4u << 20 | 0x80u << 8 | 3u << 4 | 7u, true)) {
		return false;
	}
	tpg_running = true;
	return true;
}

/* cam_vfe_top_reset(), cam_vfe_bus_init_hw(), cam_vfe_bus_start_wm() and update_wm() for RDI 0 in frame mode. */
bool
camera_ife_config(uint64_t address, uint32_t frame_bytes, uint32_t frame_inc)
{
	camera_put(camera_ife, "IFE", IFE_IRQ_MASK0, 1u << 31, false);
	camera_put(camera_ife, "IFE", IFE_GLOBAL_RESET, 0x3f9f, false);
	if (!wait_reg(camera_ife, IFE_IRQ_STATUS0, 1u << 31, 1u << 31, 100000)) {
		say("camera: the IFE does not reset (irq %#x)\n", rd(camera_ife + IFE_IRQ_STATUS0));
		camera_give_up("an IFE that does not reset");
		return false;
	}
	camera_put(camera_ife, "IFE", IFE_IRQ_CLEAR0, 0xffffffff, false);
	camera_put(camera_ife, "IFE", IFE_IRQ_CLEAR1, 0xffffffff, false);
	camera_put(camera_ife, "IFE", IFE_IRQ_GLOBAL_CLEAR, 1, false);
	say("camera: IFE-lite 0 reset (version %#x, bus %#x)\n", rd(camera_ife + IFE_HW_VERSION), rd(camera_ife + BUS_HW_VERSION));
	if (!camera_put(camera_ife, "IFE", BUS_ADDR_SYNC_FRAME_HDR, 0, true) || !camera_put(camera_ife, "IFE", BUS_CGC_OVD, 0xfffff,
	    false) ||
	    !camera_put(camera_ife, "IFE", BUS_TEST_CTRL, 0, false) || !camera_put(camera_ife, "IFE", BUS_ADDR_SYNC_NO_SYNC, 0xffffff,
	    false) ||
	    !camera_put(camera_ife, "IFE", WM0_BURST_LIMIT, 0xf, true) || !camera_put(camera_ife, "IFE", WM0_WIDTH, 0xff01, true) ||
	    !camera_put(camera_ife, "IFE", WM0_HEIGHT, 0, true) || !camera_put(camera_ife, "IFE", WM0_PACKER, 0, true) ||
	    !camera_put(camera_ife, "IFE", WM0_STRIDE, 0xff01, true) || !camera_put(camera_ife, "IFE", WM0_FRAMEDROP_PERIOD, 0, true) ||
	    !camera_put(camera_ife, "IFE", WM0_FRAMEDROP_PATTERN, 1, true) || !camera_put(camera_ife, "IFE", WM0_IRQ_SUB_PERIOD, 0,
	    true) ||
	    !camera_put(camera_ife, "IFE", WM0_IRQ_SUB_PATTERN, 1, true) || !camera_put(camera_ife, "IFE", BUS_IRQ_MASK1, 1, false) ||
	    !camera_put(camera_ife, "IFE", WM0_IMAGE_ADDR, (uint32_t)address, false) || !camera_put(camera_ife, "IFE", WM0_FRAME_INC,
	    frame_inc, true) || !camera_put(camera_ife, "IFE", WM0_CFG, 3, true)) {
		return false;
	}
	camera_ife_running = true;
	/* the RDI 0 resource's start: its register update */
	return camera_put(camera_ife, "IFE", IFE_REG_UPDATE, 0x2, false);
}

void
camera_show_paths(const char *when)
{
	say("camera: %s: CSID rx irq %#x, packets %u, ecc %#x, crc %u; RDI0 irq %#x status %#x, bytes %u/%u; IFE irq %#x %#x, "
	    "violation %#x; bus irq %#x %#x %#x, comp error %#x; WM0 status %#x %#x\n", when, rd(camera_csid + CSID_CSI2_RX_IRQ_STATUS),
	    rd(camera_csid + CSID_CSI2_RX_PKTS), rd(camera_csid + CSID_CSI2_RX_ECC), rd(camera_csid + CSID_CSI2_RX_CRC),
	    rd(camera_csid + CSID_RDI0_IRQ_STATUS),
	    rd(camera_csid + CSID_RDI0_STATUS), rd(camera_csid + CSID_RDI0_BYTES_PING), rd(camera_csid + CSID_RDI0_BYTES_PONG),
	    rd(camera_ife + IFE_IRQ_STATUS0),
	    rd(camera_ife + IFE_IRQ_STATUS1), rd(camera_ife + IFE_VIOLATION_STATUS), rd(camera_ife + BUS_IRQ_STATUS0),
	    rd(camera_ife + BUS_IRQ_STATUS1),
	    rd(camera_ife + BUS_IRQ_STATUS2), rd(camera_ife + BUS_COMP_ERROR), rd(camera_ife + WM0_STATUS0),
	    rd(camera_ife + WM0_STATUS1));
}

static void
paths_down(void)
{
	if (tpg_running) {
		wr(camera_csid + CSID_TPG_CTRL, 0);
		tpg_running = false;
	}
	if (camera_csid_running) {
		/* cam_ife_csid_disable_rdi_path(): halted at once, then the path off */
		wr(camera_csid + CSID_RDI0_IRQ_MASK, 0);
		wr(camera_csid + CSID_RDI0_CTRL, (rd(camera_csid + CSID_RDI0_CTRL) & ~3u) | 2);
		wr(camera_csid + CSID_RDI0_CFG0, rd(camera_csid + CSID_RDI0_CFG0) & ~(1u << 31));
		wr(camera_csid + CSID_CSI2_RX_CFG0, 0);
		camera_csid_running = false;
	}
	if (camera_ife_running) {
		wr(camera_ife + WM0_CFG, 0);
		wr(camera_ife + IFE_REG_UPDATE, 0x2);
		spin_us(1000);
		camera_ife_running = false;
	}
}

/* The camera's blocks up to their clocks; false (and everything taken back by titan_down()) on any fault. */
bool
camera_titan_up(void)
{
	/* (a mapping each: as many CSIPHYs as camera { } may list, and sensors_from_board() takes none past its count) */
	static vm_offset_t csiphys[DARWIN_CAMERA_CLOCKS];

	if (camera_csid == 0) {
		camera_csid = ml_io_map(CSID_PHYS, 0x1000);
		camera_ife = ml_io_map(IFE_PHYS, 0x4000);
	}
	if (csiphys[camera_hw->csiphy] == 0) {
		csiphys[camera_hw->csiphy] = ml_io_map(CSIPHY_PHYS(camera_hw->csiphy), 0x2000);
	}
	camera_csiphy = csiphys[camera_hw->csiphy];   /* (the sensor's: another one after a change of sensor) */
	if (!(rd(camera_camcc + TITAN_TOP_GDSCR) & GDSC_ON) && !camera_gdsc_on()) {
		return false;
	}
	if (!camera_rails(true)) {
		camera_give_up("RPMh did not take the camera's rails");
		return false;
	}
	return camera_pll0_up() && camera_clocks_up();
}

void
camera_titan_down(void)
{
	paths_down();
	smmu_down();
	camera_clocks_down();
	camera_pll0_down();
	if (camera_rails_voted) {
		/* (still marked when RPMh did not say done: asked again next time, at the latest at the run's end) */
		(void)camera_rails(false);
	}
}

/* cam=3: a few frames of the CSID's test pattern through RDI 0 and IFE-lite 0 into memory. */
void
camera_capture_tpg(void)
{
	const uint32_t width = 1600, height = 1200, stride = width * 10 / 8;
	struct camera_header *h;

	if (!camera_frames_alloc(width, height, stride, 0) || !camera_titan_up() || !camera_smmu_up() || !camera_csid_reset() ||
	    !camera_csid_config(-1, 4, 0x3210, TPG_VC, width, height, false) ||
	    !camera_ife_config(CAMERA_FRAME_ADDRESSES + CAMERA_HEADER_BYTES, stride * height, stride * height)) {
		camera_titan_down();
		return;
	}
	camera_show_paths("configured");
	if (!camera_tpg_start()) {
		camera_titan_down();
		return;
	}
	h = (struct camera_header *)camera_frames;
	for (unsigned ms = 0; ms < 2000; ms += 100) {
		wait_ms(100);
		if (rd(camera_ife + BUS_IRQ_STATUS1) & 1) {
			h->frames = 1;
			say("camera: write master 0 says its frame is done after %u ms\n", ms + 100);
			break;
		}
	}
	camera_show_paths("after the frames");
	(void)camera_smmu_faults();
	camera_titan_down();
	/* (what the IFE wrote, a look: the first bytes of the frame, past the processor's caches) */
	darwin_cache_flush(camera_frames, camera_frames + CAMERA_HEADER_BYTES + 256);
	const uint8_t *p = (const uint8_t *)(camera_frames + CAMERA_HEADER_BYTES);
	say("camera: the frame's first bytes: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x ... (frames done: %u)\n", p[0], p[1],
	    p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], h->frames);
	darwin_cache_clean(camera_frames, camera_frames + CAMERA_HEADER_BYTES);
}
