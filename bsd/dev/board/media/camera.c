/*
 * Cameras on an SM7325's camera blocks. How each sensor is wired is the board's camera { } and its
 * sensor@N nodes; where the camera's blocks and clocks are, the SoC file's camera { }; what each sensor
 * chip is (camera_power.c's chips[]), and how the clock controller's PLLs are set up and its clocks divided,
 * camera_clock.c's. It was written on a phone with four: the macro one, an OmniVision OV02B10 (2 MP,
 * "<phone>_aac_ov02b10_macro"), the wide one, a Samsung S5KHM2SD (108 MP, "<phone>_sunny_s5khm2sd_wide"),
 * the front one and the ultra-wide one, described below as an example. Every number was found on
 * that phone, from Android's own device tree (cam-sensor0 to cam-sensor3 and
 * what they point to), the sensors' module files of Android's camera stack (/vendor/lib64/camera/com.qti.sensormodule.<phone>_*.bin:
 * the slave address, the chip ID and where it is read, the power sequence, the tables) and the drivers
 * of the phone's open kernel (its device package names the tree: cam_sensor_util.c, qcom_pm8008-regulator.c,
 * camcc-yupik.c, gdsc-regulator.c, pinctrl-yupik.c, pinctrl-spmi-gpio.c, cam_csiphy_*), read as
 * data. The macro one (the others' differences are in the board file, chips[] and capture_sensor()):
 *
 *   the sensor     on CCI 1, master 0 (GPIO 73 data, 74 clock, function cci_i2c, internal pull-ups),
 *                  slave address 0x3c; done by hand here, as the other drivers do their I2C (the
 *                  two pins taken for each transaction and given back as they were found)
 *   chip ID        Android reads it as a 16-bit register at the 16-bit address 0x0203 and wants
 *                  0x002b (mask 0xffff); done the same way here
 *   reset          GPIO 77, high = running
 *   MCLK           camcc's mclk2 (RCG 0xe038, branch 0xe050) at 19.2 MHz on GPIO 66 (function
 *                  cam_mclk, 4 mA); Android takes the 19.2 MHz from camcc's PLL2 (M/N 1/75), here
 *                  it is the crystal's own 19.2 MHz (the RCG's source 0), with no PLL to start.
 *                  Before it Android switches on the camera's top power domain ("cam_clk":
 *                  titan_top_gdsc, camcc 0xc194), and so does this.
 *   VDIG (DOVDD)   PM8008i's LDO6 at 1.8 V; VANA (AVDD) its LDO7 at 2.8 V (the device tree's
 *                  voltages, normal power mode for the load Android asks). The PM8008i is on the
 *                  serial engine 1's I2C (GPIO 4 data, 5 clock; addresses 0x08 for the chip, 0x09
 *                  for the regulators, 16-bit registers), done by hand too; its reset pin is
 *                  PM8350C GPIO 3 (output high, as Android's pinctrl "pm8008i_active" has it)
 *   power-up       (the module file's): reset low, 1 ms; VDIG on; VANA on, 2 ms; MCLK on, 4 ms;
 *                  reset high, 9 ms. Power-down: MCLK off; reset low, 1 ms; VANA off, 7 ms; VDIG off.
 *                  (Both are read from the sensor's table at run time, as the wide one's are.)
 *
 * The wide one: CCI 0 master 1 (GPIO 71/72), slave address 0x20, chip ID 0xfad2 at 0x0000, reset
 * GPIO 21, MCLK1 (RCG 0xe01c, branch 0xe034, GPIO 65); VDIG the PM8008i's LDO1 at 1.0 V, VIO its
 * LDO5 at 1.8 V, VANA a fixed 2.8 V regulator that GPIO 106 switches; three C-PHY trios into
 * CSIPHY 1.
 *
 * The front one, an OmniVision OV16A1Q (16 MP, cam-sensor1): CCI 0 master 0 (GPIO 69/70), slave
 * 0x10, chip ID 0x1641 at 0x300b, reset GPIO 20, MCLK0 (GPIO 64); VANA LDO3 at 2.8 V, VDIG LDO2 at
 * 1.2 V, VIO LDO5 at 1.8 V; four D-PHY lanes into CSIPHY 0.
 *
 * The ultra-wide one, a Samsung S5K4H7 (8 MP, cam-sensor3): CCI 1 master 1 (GPIO 75/76), slave
 * 0x2d, chip ID 0x487b at 0x0000, reset GPIO 78, MCLK3 (GPIO 67) at the 24 MHz its module file
 * asks for, from camcc's PLL2 (Android's 1440 MHz Zonda configuration); VANA LDO4 at 2.8 V, VIO
 * LDO5 at 1.8 V, VDIG a fixed 1.2 V regulator that GPIO 108 switches; four D-PHY lanes into CSIPHY 3.
 *
 * Nothing here is done unless a boot-arg asks for it:
 *
 *   cam=1   a look, reading only: the camera's clocks and power domain as they are, the pins, the
 *           PM8008i's reset pin, and if it is out of reset the PM8008i itself (its chip enable and
 *           the two LDOs)
 *   cam=2   ... and the sensor powered up as Android powers it, its chip ID read, and powered
 *           down again (every write read back)
 *   cam=3   the CSID's test pattern through RDI 0 and IFE-lite 0 into memory, which the loader hands
 *           to the host after the run (the first generation's xl camera): the camera subsystem's rails, PLL, clocks, SMMU
 *           and blocks without the sensor (capture_tpg() below)
 *   cam=4   the sensor's own frames that way, through its CSIPHY (capture_sensor() below)
 *   cam=5   /dev/darwin-camera, a sensor's frames for Darwin's camera stack for as long as a program reads
 *           (camera_darwin.c)
 *
 * Which sensor it works on is the board's: see camera_sensors_from_board() in camera_power.c.
 *
 * Limits, whatever asks: Android's voltages only (each sensor's supplies as the board's sensor@N gives
 * them, from the device tree; nothing else is ever written to the LDOs' set points); only the registers named
 * above are written (a list each, checked at every write) and each is read back; any write that does not read back, a regulator that
 * is not ready in time or reports over-current, a byte nobody acknowledges, and everything is switched off again
 * in the power-down's order and nothing more is done. At the run's end (and on a panic's way out)
 * whatever was switched on is switched off. Everything that was found switched on is left on.
 * The camera subsystem's own registers (camcc's PLL0 and the clocks named there, the sensor's CSIPHY,
 * CSID-lite 0, IFE-lite 0, one match register and context of the SMMU) are written the same way, read back
 * where they keep what they are given, and taken back in the reverse order.
 *
 * The driver's files, in the order a sensor is brought up:
 *
 *   camera_power.c     the board's sensors, their pins, I2C by hand, the PM8008i and its LDOs
 *   camera_clock.c     camcc's PLLs, the sensor's MCLK, the camera subsystem's power switch, clocks and rails
 *   camera_sensor.c    a sensor's tables, its power sequence, its chip ID, its exposure, its lens
 *   camera_csiphy.c    the PHY that receives its lanes
 *   camera_capture.c   the frames' memory and SMMU, CSID-lite, IFE-lite; cam=3
 *   camera_darwin.c    /dev/darwin-camera: cam=5
 *   camera.c           this: cam=4, the look of cam=1, and the thread
 *
 * camera.h is what they share, camera_regs.h the registers' names.
 */
#include "camera.h"

uint32_t camera_level;
bool camera_broken, camera_leaving;

void
camera_give_up(const char *why)
{
	if (!camera_broken) {
		camera_broken = true;
		say("camera: %s: nothing more is written in this run\n", why);
	}
}

/* ---- cam=4: the sensor's own frames ------------------------------------------------------------------ */

/*
 * The sensor's tables are Android's, read at run time: userland/components/camera/tools/camsensor.py makes camera-ov02b10.tab
 * and camera-s5khm2sd.tab out of the module files (userland/build.sh puts them into fw/ of the small
 * image). The sequence is Android's: power up, the chip ID, the initialisation ("init": the macro's
 * 108 writes, a soft reset and then its registers page by page; the wide one's 1441), the mode's own
 * table ("resN": the one cam_mode names, or the mode with the fewest pixels: the macro's 1600x1200 RAW10
 * on one lane at 665.6 Mbit/s, 30 frames a second; the wide one's 1920x1080 RAW10 on three C-PHY
 * trios at 3.11 Gbit/s each, 120 frames a second); the sensor's CSIPHY, CSID-lite 0's RX from that
 * PHY and RDI 0, IFE-lite 0's write master as for cam=3; then "on", the frames, "off" (and its 30 ms),
 * and everything down again. The sensor's writes are not read back (some of its registers start
 * something and clear themselves, a soft reset among them); each byte must be acknowledged.
 */

static void
capture_sensor(void)
{
	uint32_t width, height, stride, settle = 0, pattern = 0, wanted = 8, mode_n = ~0u;
	const struct camera_tab_mode *mode;
	struct camera_header *h;
	char res[8];
	uint64_t rate;

	if (!camera_tab_load()) {
		return;
	}
	/* boot-arg cam_mode=N: the sensor's mode N of its module file's table; else, or past its end, the one with the fewest
	 * pixels */
	if (!PE_parse_boot_argn("cam_mode", &mode_n, sizeof(mode_n)) || mode_n >= camera_tab->modes) {
		mode_n = 0;
		for (uint32_t m = 1; m < camera_tab->modes; m++) {
			if ((uint64_t)camera_tab_modes[m].width * camera_tab_modes[m].height <
			    (uint64_t)camera_tab_modes[mode_n].width * camera_tab_modes[mode_n].height) {
				mode_n = m;
			}
		}
	}
	mode = &camera_tab_modes[mode_n];
	snprintf(res, sizeof(res), "res%u", mode_n);
	width = mode->width;
	height = mode->height;
	stride = RAW10_STRIDE(width);
	rate = (uint64_t)mode->pixel_clock * 10 / (mode->lanes ? mode->lanes : 1);
	/* boot-arg cam_frames=N: how many frames are taken, 1 to 300 (default 8) */
	(void)PE_parse_boot_argn("cam_frames", &wanted, sizeof(wanted));
	wanted = wanted < 1 ? 1 : wanted > 300 ? 300 : wanted;
	/* boot-arg cam_settle=N: the CSIPHY's settle count, in periods of its 300 MHz timer, instead of the module file's */
	if (!PE_parse_boot_argn("cam_settle", &settle, sizeof(settle)) || settle == 0) {
		settle = mode->settle;  /* (the module file's, for this mode) */
	}
	if (mode->lanes < 1 || mode->lanes > (mode->cphy ? 3u : 4u) || mode->data_type != RAW10_DT || width % 4 != 0) {
		say("camera: mode %u: %u lanes, data type %#x: not what this is written for\n", mode_n, mode->lanes, mode->data_type);
		return;
	}
	say("camera: mode %u: %ux%u, %u %s at %llu bit/s each, settle count %u\n", mode_n, width, height, mode->lanes,
	    mode->cphy ? "trio(s)" : "lane(s)", rate, settle);
	if (!camera_frames_alloc(width, height, stride, 1)) {
		return;
	}
	if (!camera_power_up() || !camera_healthy() || !camera_read_chip_id() || !camera_sensor_table("init") ||
	    !camera_sensor_table(res) || !camera_healthy() ||
	    !camera_titan_up() || !camera_smmu_up() || !camera_csid_reset() ||
	    !camera_csid_config((int)camera_hw->csiphy, mode->lanes, camera_tab->lane_assign & ((1u << (4 * mode->lanes)) - 1), 0,
	    width,
	    height,
	    mode->cphy != 0) || !camera_ife_config(CAMERA_FRAME_ADDRESSES + CAMERA_HEADER_BYTES, stride * height, stride * height) ||
	    !camera_csiphy_up(mode->lanes, mode->cphy != 0, camera_tab->lane_assign, settle, rate)) {
		camera_csiphy_down();
		camera_titan_down();
		return;
	}
	camera_show_paths("configured");
	h = (struct camera_header *)camera_frames;
	/* boot-arg cam_pattern=1: the sensor's own colour bars, where its module file has them, rather than its picture */
	(void)PE_parse_boot_argn("cam_pattern", &pattern, sizeof(pattern));
	/*
	 * The picture's order is the one each sensor's module file gives its modes (resolutionData's
	 * colorFilterArrangement, in CamX's order: 0 BGGR, 1 GBRG, 2 GRBG, 3 RGGB -- camera.qcom.so's
	 * TranslateColorFilterArrangement turns it into Android's by the table 3, 2, 1, 0): the OV02B10's
	 * and the OV16A1Q's BGGR, the S5KHM2SD's and the S5K4H7's GRBG (userland/components/camera/tools/camsensor.py lists it).
	 * Their greens are where a picture of a room has them (the sites of a cell that track each
	 * other); red against blue had been guessed from raw levels under a warm light, the other way
	 * round, and every picture had the two swapped. The OV02B10's own colour bars (cam_pattern=1)
	 * are still taken for GBRG, as before: the module file says nothing of them. A sensor whose
	 * module file has no colour bars (the wide one's and the ultra-wide's have none) gives its
	 * picture instead.
	 */
	uint32_t tpg_count = 0;
	const struct camera_tab_entry *tpgon = camera_tab_find("tpgon", &tpg_count);

	if (pattern && (tpgon == NULL || tpg_count == 0 || tpgon[0].address == 0)) {
		say("camera: cam_pattern=1: the %s sensor's module file has no colour bars of its own: its picture\n", camera_hw->name);
		pattern = 0;
	}
	h->bayer = pattern ? camera_hw->pattern_bayer : camera_hw->bayer;
	if ((pattern == 0 || camera_sensor_table("tpgon")) && camera_sensor_table("on") && camera_exposure(mode)) {
		/*
		 * frames one after the other into the two places, the last of `wanted' kept (the first ones come before the exposure)
		 */
		for (unsigned ms = 0, done = 0; ms < 5000 && done < wanted; ms += 2) {
			camera_sensor_delay(2000);
			if (!(rd(camera_ife + BUS_IRQ_STATUS1) & 1)) {
				continue;
			}
			done++;
			if (done <= 3 || done == wanted) {
				say("camera: frame %u written, %u ms after the sensor was started\n", done, ms + 2);
			}
			camera_put(camera_ife, "IFE", BUS_IRQ_CLEAR1, 1, false);
			camera_put(camera_ife, "IFE", BUS_IRQ_GLOBAL_CLEAR, 1, false);
			if (done < wanted) {
				camera_put(camera_ife, "IFE", WM0_IMAGE_ADDR,
				    (uint32_t)(CAMERA_FRAME_ADDRESSES + CAMERA_HEADER_BYTES + (uint64_t)(done & 1) *
				    stride * height), false);
				camera_put(camera_ife, "IFE", IFE_REG_UPDATE, 0x2, false);
			}
			h->frames = done < CAMERA_FRAMES ? done : CAMERA_FRAMES;
			h->last = (done - 1) & 1;
			if ((done & 7) == 0 && !camera_healthy()) {
				break;
			}
		}
		camera_show_paths("after the frames");
		camera_show_csiphy("after the frames");
		(void)camera_sensor_table("off");
	}
	(void)camera_smmu_faults();
	camera_csiphy_down();
	camera_titan_down();
	darwin_cache_flush(camera_frames, camera_frames + CAMERA_HEADER_BYTES + 256);
	const uint8_t *p = (const uint8_t *)(camera_frames + CAMERA_HEADER_BYTES);
	say("camera: the frame's first bytes: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x ... (frames done: %u)\n", p[0], p[1],
	    p[2],
	    p[3], p[4], p[5], p[6], p[7], p[8], p[9], h->frames);
	darwin_cache_clean(camera_frames, camera_frames + CAMERA_HEADER_BYTES);
}

/* ---- the look, and the thread ----------------------------------------------------------------------- */

static void
show_ldos(void)
{
	const struct darwin_camera_supply *all[3] = { &camera_hw->vana, &camera_hw->vdig, &camera_hw->vio };

	for (int i = 0; i < 3; i++) {
		if (all[i]->kind == DARWIN_SUPPLY_LDO) {
			camera_show_ldo(all[i]->ldo);
		}
	}
}

static void
look(void)
{
	uint8_t regs[5], type = 0, subtype = 0, sts = 0, revid[4] = { 0 }, enable = 0;

	camera_show_clocks();
	camera_show_pin(camera_pmic_bus.pins.sda, "the PM8008i's I2C data");
	camera_show_pin(camera_pmic_bus.pins.scl, "the PM8008i's I2C clock");
	camera_show_pin(camera_hw->mclk_pin, "the sensor's MCLK");
	camera_show_pin(camera_hw->sda, "the sensor's CCI data");
	camera_show_pin(camera_hw->scl, "the sensor's CCI clock");
	camera_show_pin(camera_hw->reset, "the sensor's reset");
	if (camera_hw->vana.kind == DARWIN_SUPPLY_GPIO) {
		camera_show_pin(camera_hw->vana.gpio, "the sensor's VANA switch");
	}
	if (!camera_pgpio_found || camera_pgpio_read(PGPIO_TYPE, &type) != NULL || camera_pgpio_read(PGPIO_SUBTYPE, &subtype) != NULL ||
	    camera_pgpio_read(PGPIO_RT_STS, &sts) != NULL || !camera_pgpio_read_all(regs)) {
		say("camera: the PM8008i's reset GPIO cannot be read\n");
		return;
	}
	say("camera: the PM8008i's reset GPIO: type 0x%02x subtype 0x%02x, at %u; vin 0x%02x pull 0x%02x mode 0x%02x "
	    "source 0x%02x enable 0x%02x: %s\n", type, subtype, sts & 1, regs[0], regs[1], regs[2], regs[3], regs[4],
	    camera_pgpio_active(regs) ? "as Android's pm8008i_active (out of reset)" : "not as Android's pm8008i_active");
	if (!camera_pm8008_get(PM8008_CHIP, REVID_BASE, revid, 4)) {
		say("camera: the PM8008i does not answer (in reset, or its bus is not at rest)\n");
		return;
	}
	(void)camera_pm8008_get(PM8008_CHIP, MISC_CHIP_ENABLE, &enable, 1);
	say("camera: the PM8008i: revision %02x %02x %02x %02x, chip enable 0x%02x\n", revid[0], revid[1], revid[2], revid[3], enable);
	show_ldos();
}

static void
camera_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t secs = 20;
	char which[16] = "";

	/* boot-arg cam_after=N: how many seconds after the start the camera is looked at (default 20: the system up first) */
	(void)PE_parse_boot_argn("cam_after", &secs, sizeof(secs));
	if (camera_level == 5) {
		camera_dev_make();
	}
	camera_select_sensor(camera_level == 5 ? darwin_board()->cameras.darwin_sensor : darwin_board()->cameras.test_sensor);
	if (PE_parse_boot_arg_str("cam_sensor", which, sizeof(which))) {
		for (unsigned i = 0; i < camera_sensor_count; i++) {
			if (strncmp(which, camera_sensors[i].name, strlen(which)) == 0 &&
			    (camera_sensors[i].name[strlen(which)] == ' ' ||
			    camera_sensors[i].name[strlen(which)] == '-')) {
				camera_select_sensor(i);
			}
		}
	}
	if (camera_fake) {
		say("camera: cam=5 cam_fake=1: the %s camera's frames for Darwin are a chart made here; nothing of the phone is touched\n",
		    camera_hw->name);
		camera_serve_darwin();
		say("camera: done\n");
		thread_terminate(current_thread());
	}
	wait_ms(secs * 1000);           /* (the system up first: nothing else is on these buses then) */
	camera_tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	camera_gcc = ml_io_map(GCC_PHYS, 0x30000);
	camera_camcc = ml_io_map(CAMCC_PHYS, CAMCC_SIZE);
	if (!darwin_spmi_map(&camera_spmi)) {
		say("camera: PMIC arbiter version %#x, not 5, 7 or 8: the PM8008i's reset GPIO is left alone\n", camera_spmi.version);
		camera_spmi.channels = 0;       /* (no channel is looked for, so nothing of a PMIC is read or written) */
	}
	say("camera: cam=%u: the %s camera%s\n", camera_level, camera_hw->name, camera_level == 5 ? ": its frames for Darwin" :
	    camera_level == 4 ? ": its frames through its CSIPHY and RDI 0 into memory" :
	    camera_level == 3 ? ": the CSID's test pattern through RDI 0 into memory" :
	    camera_level == 2 ? ": powered up, its chip ID read, powered down" : ": a look, reading only");
	camera_pgpio_find();
	camera_find_pins();
	look();
	camera_look_around();
	if (camera_level == 3) {
		camera_capture_tpg();
		camera_power_down();
	} else if (camera_level == 5) {
		camera_serve_darwin();
		camera_power_down();
	} else if (camera_level == 4) {
		capture_sensor();
		camera_power_down();
	} else if (camera_level >= 2) {
		if (camera_tab_load() && camera_power_up() && camera_healthy()) {
			(void)camera_read_chip_id();
			(void)camera_healthy();
			show_ldos();
		}
		camera_power_down();
		look();
	}
	say("camera: done\n");
	thread_terminate(current_thread());
}

void
darwin_camera_init(void)
{
	thread_t thread;

	/*
	 * boot-arg cam=N: how far the cameras are taken (the list at the top of this file says more): 1 a look, reading only;
	 * 2 the sensor powered up, its chip ID read, and down again; 3 the CSID's test pattern into memory; 4 the sensor's own
	 * frames through its CSIPHY; 5 /dev/darwin-camera for Darwin's camera stack (camera_darwin.c); 0 or none: nothing
	 */
	if (!PE_parse_boot_argn("cam", &camera_level, sizeof(camera_level)) || camera_level == 0) {
		return;
	}
	if (!darwin_board_has(DARWIN_HAS_CAMERA_SM7325)) {
		/* the camera blocks are an SM7325's, the sensors' supplies a PM8008's: not on a board that does not say so */
		say("camera: disabled: this board's board.dts lists no \"camera-sm7325\"\n");
		camera_level = 0;
		return;
	}
	if (!camera_sensors_from_board()) {
		camera_level = 0;
		return;
	}
	camera_pmic_bus.pins.sda = darwin_board()->cameras.pmic_sda;
	camera_pmic_bus.pins.scl = darwin_board()->cameras.pmic_scl;
	if (darwin_board()->spmi.core == 0 || darwin_board()->spmi.channels == 0) {
		say("camera: disabled: the SoC file's spmi { } does not say where the arbiter and its channels are\n");
		camera_level = 0;
		return;
	}
	if (darwin_board()->pins.tlmm == 0 || darwin_board()->clocks.gcc == 0 || darwin_board()->rpmh.cmd_db == 0 ||
	    darwin_board()->smmu.apps == 0 || darwin_board()->camera.camcc == 0 || darwin_board()->camera.ife == 0 ||
	    darwin_board()->camera.csid == 0 || darwin_board()->camera.csiphy == 0) {
		say("camera: disabled: the SoC file does not say where the pins, the clock controller, RPMh, the SMMU and the "
		    "camera subsystem's blocks are (pins { }, clocks { }, rpmh { }, smmu { }, camera { })\n");
		camera_level = 0;
		return;
	}
	camera_level = camera_level > 5 ? 5 : camera_level;
	uint32_t fake_n = 0;

	/* boot-arg cam_fake=1 (with cam=5; for QEMU): /dev/darwin-camera without the phone's camera (camera_darwin.c) */
	camera_fake = camera_level == 5 && PE_parse_boot_argn("cam_fake", &fake_n, sizeof(fake_n)) && fake_n != 0;
	if (camera_level >= 3) {
		/*
		 * Memory in one piece for the host (cam_keep_mb, default 24: a 12-megapixel NV12 picture of cam=5,
		 * or two frames of cam=3 and cam=4 up to 12 MB each), taken now, while the system's memory still
		 * is in large pieces.
		 */
		uint32_t keep_mb = 24;

		(void)PE_parse_boot_argn("cam_keep_mb", &keep_mb, sizeof(keep_mb));
		camera_keep_bytes = (uint64_t)(keep_mb > 64 ? 64 : keep_mb) << 20;
		if (camera_keep_bytes != 0 && kmem_alloc_contig(kernel_map, &camera_keep, camera_keep_bytes, PAGE_MASK, 0, 0,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA,
		    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			printf("camera: no memory in one piece for a picture for the host (%u MB)\n", keep_mb);
			camera_keep = 0;
			camera_keep_bytes = 0;
		}
	}
	if (kernel_thread_start(camera_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* At the run's end and on a panic's way out: whatever was switched on, off. */
void
darwin_camera_quiesce(void)
{
	if (camera_level < 2 || camera_tlmm == 0) {
		return;
	}
	camera_leaving = true;
	camera_broken = false;                 /* (one last time, whatever went before) */
	camera_csiphy_down();
	camera_titan_down();
	camera_af_down();                      /* (the lens motor's supply vote too: it stayed on after the kernel had left) */
	camera_power_down();
}
