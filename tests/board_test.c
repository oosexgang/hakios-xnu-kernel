/*
 * Which board the kernel takes itself for (bsd/dev/board/core/board.c), against the table
 * generated from the device packages: the row is picked by the loader's name, a board that is not known
 * has no feature at all, and hw.board.* says what was found. One scenario a process (the lookup is
 * done once), as the driver tests.
 */
#include "fakekernel.h"

extern char log_text[];

#include "board/board.c"
#include "board/adreno_profile.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

static void
known_phone(void)
{
	const struct darwin_board *b;

	board = "phone-cmd";
	b = darwin_board();
	CHECK(b != NULL && strcmp(b->name, "phone-cmd") == 0 && strcmp(b->soc, "sm7350") == 0, "the row of the phone");
	CHECK(darwin_board_has(DARWIN_HAS_CPUFREQ_EPSS) && darwin_board_has(DARWIN_HAS_ADSP), "its features");
	/* its own touch controller, and none of the parts only the other phone has */
	CHECK(darwin_board_has(DARWIN_HAS_TOUCH_FT3658U) && !darwin_board_has(DARWIN_HAS_TOUCH_GOODIX), "its touch controller");
	/* a command-mode panel, followed on the interface it hangs on */
	CHECK(darwin_board_has(DARWIN_HAS_DISPLAY_SCAN) && b != NULL && b->display.intf == 0x0ae6b800 && !b->backlight.video_mode,
	    "its panel's readout: %#x", b ? b->display.intf : 0);
	CHECK(!darwin_board_has(DARWIN_HAS_HAPTIC_AW86927) && !darwin_board_has(DARWIN_HAS_TORCH_PM8350C) &&
	    !darwin_board_has(DARWIN_HAS_SPEAKER_AW88261) && !darwin_board_has(DARWIN_HAS_CAMERA_SM7325) &&
	    !darwin_board_has(DARWIN_HAS_WIFI_WCN6750) && !darwin_board_has(DARWIN_HAS_MIC_WCD938X) &&
	    !darwin_board_has(DARWIN_HAS_IMU_LSM6DSO) && !darwin_board_has(DARWIN_HAS_IMU_BMI160),
	    "no driver wired for another phone's parts");
	CHECK(b != NULL && b->backlight.type == DARWIN_BACKLIGHT_DCS && b->backlight.dsi != 0 && b->clocks.dispcc != 0 &&
	    b->backlight.raw_min < b->backlight.raw_max, "a DCS panel has what the driver needs");
	CHECK(strcmp(get_string("name"), "phone-cmd") == 0, "hw.board.name %s", get_string("name"));
	CHECK(strcmp(get_string("soc"), "sm7350") == 0, "hw.board.soc %s", get_string("soc"));
	CHECK(strstr(get_string("features"), "cpufreq-epss") != NULL, "hw.board.features %s", get_string("features"));
	/* its keys: the PMK8350's power-on block and GPIO6 of the PM8350, through the arbiter of its SoC */
	CHECK(darwin_board_has(DARWIN_HAS_BUTTONS_PMIC) && b != NULL && b->spmi.core == 0x0c440000 && b->spmi.cnfg == 0x0c40a000 &&
	    b->spmi.observer == 0x0e600000 && b->spmi.ee == 0, "the PMIC arbiter");
	CHECK(b != NULL && b->buttons.pon == 0x013 && b->buttons.volume_up == 0x18d && b->buttons.volume_up_name != NULL &&
	    strcmp(b->buttons.volume_up_name, "GPIO6 of the PM8350") == 0, "its buttons { }");
	CHECK(b != NULL && b->rtc.peripheral == 0x061 && b->rtc.name != NULL && strcmp(b->rtc.name, "the PMK8350's RTC") == 0,
	    "its PMIC's clock (rtc { })");
	CHECK(b != NULL && b->pins.tlmm == 0x0f100000, "the SoC's pins");
	CHECK(darwin_board_has(DARWIN_HAS_ADSP) && b != NULL && b->ipc.aoss == 0x0c300000 && b->ipc.ipcc == 0x00408000 &&
	    b->ipc.smem == 0x80900000 && b->ipc.smem_size == 0x200000 && b->ipc.smem_lock == 0x01f43000,
	    "the way to the other processors, for its audio DSP");
	CHECK(darwin_board_has(DARWIN_HAS_DDR_RPMH) && b != NULL && b->rpmh.cmd_db == 0x80860000 && b->rpmh.cmd_db_size == 0x20000 &&
	    b->rpmh.rsc == 0x18220000 && b->rpmh.tcs_offset == 0xd00, "RPMh for the memory vote");
	/* its audio DSP: its own firmware, 48 MiB, a gauge that counts in hundredths */
	CHECK(b != NULL && b->adsp.firmware != NULL && strcmp(b->adsp.firmware, "fw-audio-cmd") == 0 &&
	    b->adsp.memory == 0x86700000 && b->adsp.memory_size == 0x03000000 && b->adsp.charge_counter_divisor == 100, "its adsp { }");
	/* its GPU's blocks, as its SoC's file has them */
	CHECK(b != NULL && b->adreno.gpu == 0x03d00000 && b->adreno.gmu == 0x03d6a000 && b->adreno.gpucc == 0x03d90000 &&
	    b->adreno.cx_misc == 0x03d9e000 && b->adreno.rscc == 0x03de0000 && b->adreno.smmu == 0x03da0000 &&
	    b->adreno.pdc == 0x0b290000 && b->adreno.qfprom == 0x00780000 && b->adreno.tsens == 0x0c265000, "adreno { }");
	/* its radio: the one on PCIe, with its pool kept early */
	CHECK(b != NULL && b->wifi.radio_model == 1 && b->wifi.early_pool_mb == 80, "its wifi { }");
	/* its groups of cores: four small, three big, one prime */
	CHECK(darwin_board_cpu_groups() == 3, "%u groups", darwin_board_cpu_groups());
	CHECK(darwin_board_cpu_group_of(0) == 0 && darwin_board_cpu_group_of(3) == 0 && darwin_board_cpu_group_of(4) == 1 &&
	    darwin_board_cpu_group_of(6) == 1 && darwin_board_cpu_group_of(7) == 2, "which core is in which group");
	CHECK(darwin_board_cpu_group_of(8) == -1, "a core beyond the groups is in none");
	darwin_board_init();
	CHECK(logged("board: phone-cmd (Test phone, command-mode panel, sm7350): cpufreq-epss"), "said in the log: %s", log_text);
}

/* a board is said with every feature it has, however many: the line is not cut */
static void
every_feature_said(void)
{
	char all[1024] = "";
	const struct darwin_board *b;

	board = "phone-video";
	b = darwin_board();
	CHECK(b != NULL, "the board is known");
	CHECK(b && darwin_board_has(DARWIN_HAS_BLUETOOTH_WCN_UART) && b->bluetooth.serial_engine == 0x898000 &&
	    b->bluetooth.clock_source == 0x1e77c && b->bluetooth.wrapper == 0x8c0000 && b->bluetooth.enable_ppid == 0x38a &&
	    b->bluetooth.supply_count == 6 && b->bluetooth.supply_mv[5] == 2156 &&
	    !strcmp(b->bluetooth.supplies[0], "L2D_E0") && !strcmp(b->bluetooth.rf_clock, "C1A_E0"), "Bluetooth board data");
	/* the motion sensor's mounting as the board file writes it ("-y", "x", "-z"): which of the chip's axes, and the sign */
	CHECK(b && darwin_board_has(DARWIN_HAS_IMU_LSM6DSO) && b->imu.sda == 116 && b->imu.scl == 117 && b->imu.address == 0x6a &&
	    b->imu.full_scale == 4 && b->imu.axis[0] == 1 && b->imu.axis[1] == 0 && b->imu.axis[2] == 2 && b->imu.sign[0] == -1 &&
	    b->imu.sign[1] == 1 && b->imu.sign[2] == -1, "the motion sensor's board data");
	darwin_board_init();
	for (unsigned bit = 0; b != NULL && bit < darwin_feature_count; bit++) {
		if (b->features & (1u << bit)) {
			char name[64];

			/* (as a word of its own: the name, then a space or the line's end) */
			snprintf(name, sizeof(name), " %s%s", darwin_feature_names[bit], "");
			CHECK(logged(name), "%s is not in the line: %s", darwin_feature_names[bit], log_text);
		}
	}
	CHECK(log_text[strlen(log_text) - 1] == '\n', "the line has its end");
	/* ... and so would a board that has all of them: the buffer the tool sized takes every name */
	for (unsigned bit = 0; bit < darwin_feature_count; bit++) {
		snprintf(all + strlen(all), sizeof(all) - strlen(all), "%s%s", bit ? " " : "", darwin_feature_names[bit]);
	}
	CHECK(strlen(all) + 1 == DARWIN_FEATURES_TEXT, "room for all the names is %u, they take %zu", DARWIN_FEATURES_TEXT, strlen(all) + 1);
}

/* the line of features into a buffer too small for it: cut where it ends, never past it; and a board whose
 * features word has bits past the names there are says the names there are and no more */
static void
features_cut_short(void)
{
	struct darwin_board all = { .features = 0xffffffffu };
	char text[64];
	size_t first = strlen(darwin_feature_names[0]);

	for (size_t size = 1; size < sizeof(text); size++) {
		memset(text, 0x5a, sizeof(text));
		features_text(&all, text, size);
		CHECK(strlen(text) < size && text[size] == 0x5a, "a buffer of %zu: %zu bytes of text, nothing past it", size,
		    strlen(text));
	}
	features_text(&all, text, first + 1);
	CHECK(strcmp(text, darwin_feature_names[0]) == 0, "room for the first name and its end: it alone: %s", text);
	{
		static char line[DARWIN_FEATURES_TEXT];

		features_text(&all, line, sizeof(line));
		CHECK(strlen(line) + 1 == DARWIN_FEATURES_TEXT, "every name, and none past the last: %zu", strlen(line));
	}
}

/* the GPU as its driver is handed it: the board's gpu { }, with "off" before the speeds */
static void
gpu_a642(void)
{
	const struct adreno_board_profile *p;

	board = "phone-cmd";
	p = adreno_profile_for_board();
	CHECK(p != NULL, "the phone has a GPU profile");
	if (p == NULL) {
		return;
	}
	CHECK(strcmp(p->board, "phone-cmd") == 0 && strcmp(p->model, "Adreno 642") == 0 &&
	    strcmp(p->firmware_directory, "fw-cmd") == 0, "%s, %s, %s", p->board, p->model, p->firmware_directory);
	CHECK(p->chip_id == 0x06060010 && p->gmem_bytes == 1536 * 1024, "chip %#x, GMEM %u", p->chip_id, p->gmem_bytes);
	CHECK(adreno642_gmu_chip_id(p->chip_id) == 0x16060000, "as the GMU wants it: %#x", adreno642_gmu_chip_id(p->chip_id));
	CHECK(p->primitive_fifo == 0x00300000 && p->hang_cycles == 0x3ffff && p->uche_cmdq_config == 0x66906, "register values");
	CHECK(p->speed_fuse == 0x1e1 && p->gaming_fuse == 0x1ed && p->highest_bank_bit == 14 && p->gcc_debug_gpucc == 0x13c,
	    "fuses, bank bit, debug multiplexer");
	CHECK(p->zap_must_authenticate, "nothing to fall back on when the zap shader is refused");
	CHECK(p->alt_model == NULL, "one name");
	CHECK(p->speed_count == 5 && p->default_speed == 4, "%u speeds, default %u", p->speed_count, p->default_speed);
	CHECK(adreno_speed_for_bin(p, 117) == 4, "a board that does not tell its bins apart: the default");
	CHECK(p->speeds[0].khz == 0 && p->speeds[0].level == 0, "speed 0 is off");
	CHECK(p->speeds[1].khz == 285000 && p->speeds[1].level == 64 && p->speeds[2].khz == 365000 && p->speeds[2].level == 80 &&
	    p->speeds[3].khz == 443000 && p->speeds[3].level == 128 && p->speeds[4].khz == 490000 && p->speeds[4].level == 144,
	    "the speeds and their supply levels");
}

static void
gpu_a642l(void)
{
	const struct adreno_board_profile *p;

	board = "phone-video";
	p = adreno_profile_for_board();
	CHECK(p != NULL, "the phone has a GPU profile");
	if (p == NULL) {
		return;
	}
	CHECK(strcmp(p->model, "Adreno 642L") == 0 && strcmp(p->firmware_directory, "fw-video") == 0, "%s, %s", p->model,
	    p->firmware_directory);
	CHECK(p->alt_model != NULL && strcmp(p->alt_model, "Adreno 643") == 0 && p->alt_bins[0] == 0xac && p->alt_bins[1] == 0xbe,
	    "the speed bins sold as the 643");
	CHECK(p->chip_id == 0x06030500 && p->gmem_bytes == 512 * 1024, "chip %#x, GMEM %u", p->chip_id, p->gmem_bytes);
	CHECK(p->primitive_fifo == 0x00200000 && p->hang_cycles == 0x1fffff && p->uche_cmdq_config == 0, "register values");
	CHECK(p->speed_fuse == 0x1e9 && p->gaming_fuse == 0x1f5 && p->highest_bank_bit == 14 && p->gcc_debug_gpucc == 0x146,
	    "fuses, bank bit, debug multiplexer");
	CHECK(!p->zap_must_authenticate, "the firmware's zap shader is fallen back on");
	CHECK(darwin_board()->wifi.radio_model == 0 && darwin_board()->wifi.early_pool_mb == 0 &&
	    darwin_board()->wifi.dsp_memory == 0x9ae00000 && darwin_board()->wifi.dsp_memory_size == 0x01900000,
	    "a radio on the SoC's own DSP, and where that DSP's memory is");
	CHECK(strcmp(darwin_board()->adsp.firmware, "fw-audio-video") == 0 && darwin_board()->adsp.memory_size == 0x04000000 &&
	    darwin_board()->adsp.charge_counter_divisor == 1, "its adsp { }");
	CHECK(p->speed_count == 4 && p->default_speed == 3, "%u speeds, default %u", p->speed_count, p->default_speed);
	CHECK(adreno_speed_for_bin(p, 117) == 3 && adreno_speed_for_bin(p, 96) == 2, "each speed bin's own speed");
	CHECK(adreno_speed_for_bin(p, 0) == 2, "a bin nobody knows: what the slowest known one may have, not %u", adreno_speed_for_bin(p, 0));
	CHECK(p->speeds[1].khz == 315000 && p->speeds[1].level == 64 && p->speeds[2].khz == 450000 && p->speeds[2].level == 128 &&
	    p->speeds[3].khz == 550000 && p->speeds[3].level == 192, "the speeds and their supply levels");
}

static void
emulator(void)
{
	board = "qemu-virt";
	CHECK(adreno_profile_for_board() == NULL, "no GPU to start");
	CHECK(darwin_board() != NULL && darwin_board()->backlight.type == DARWIN_BACKLIGHT_SOFT, "the row of QEMU");
	for (unsigned bit = 0; bit < 32; bit++) {
		CHECK(darwin_board_has(1u << bit) == ((1u << bit) == DARWIN_HAS_VIRTIO), "QEMU has its virtio devices and no "
		    "feature of a phone (bit %u)", bit);
	}
	CHECK(strcmp(get_string("features"), "virtio") == 0, "hw.board.features \"%s\"", get_string("features"));
	CHECK(darwin_board_cpu_groups() == 0 && darwin_board_cpu_group_of(0) == -1, "no groups of cores to clock");
}

static void
unknown(void)
{
	board = "a-phone-nobody-described";
	CHECK(darwin_board() == NULL, "no row");
	CHECK(adreno_profile_for_board() == NULL, "no GPU to start");
	for (unsigned bit = 0; bit < 32; bit++) {
		CHECK(!darwin_board_has(1u << bit), "no feature (bit %u)", bit);
	}
	CHECK(strcmp(get_string("name"), "unknown") == 0, "hw.board.name %s", get_string("name"));
	darwin_board_init();
	CHECK(logged("not one of the"), "said in the log");
}

/* every row: the names are what a loader can pass, and a feature has the addresses it needs */
static void
table(void)
{
	CHECK(darwin_board_count >= 3, "%u boards", darwin_board_count);
	CHECK(darwin_feature_count >= 12 && strcmp(darwin_feature_names[0], "cpufreq-epss") == 0 &&
	    strcmp(darwin_feature_names[11], "wifi-wcn6750") == 0, "the features' names, by bit");
	for (unsigned i = 0; i < darwin_board_count; i++) {
		const struct darwin_board *b = &darwin_boards[i];

		CHECK(b->name[0] != 0 && b->description[0] != 0 && b->soc[0] != 0, "row %u is named", i);
		CHECK(!(b->features & DARWIN_HAS_CPUFREQ_EPSS) || (b->cpufreq.epss != 0 && b->cpufreq.epss_domain_size != 0),
		    "%s: cpufreq-epss without cpufreq { }", b->name);
		CHECK(b->backlight.type != DARWIN_BACKLIGHT_DCS || (b->backlight.bytes >= 1 && b->backlight.bytes <= 2),
		    "%s: DCS bytes %u", b->name, b->backlight.bytes);
		CHECK(!(b->features & DARWIN_HAS_DISPLAY_SCAN) || (b->display.intf != 0 && b->clocks.dispcc != 0),
		    "%s: display-scan without an interface (a video panel's readout is followed too)", b->name);
		CHECK(!(b->features & DARWIN_HAS_BUTTONS_PMIC) || (b->spmi.core != 0 && b->spmi.cnfg != 0 && b->spmi.observer != 0 &&
		    b->buttons.pon != 0 && b->buttons.volume_up != 0), "%s: buttons-pmic without spmi { } or buttons { }", b->name);
		CHECK(b->rtc.peripheral == 0 || b->spmi.core != 0, "%s: rtc { } without spmi { }", b->name);
		CHECK(!(b->features & (DARWIN_HAS_TORCH_PM8350C | DARWIN_HAS_CAMERA_SM7325)) || (b->spmi.core != 0 &&
		    b->spmi.channels != 0), "%s: a driver that writes to a PMIC without the arbiter's channels", b->name);
		CHECK(!(b->features & (DARWIN_HAS_TOUCH_GOODIX | DARWIN_HAS_TOUCH_FT3658U | DARWIN_HAS_SPEAKER_AW88261 |
		    DARWIN_HAS_HAPTIC_AW86927 | DARWIN_HAS_CAMERA_SM7325 | DARWIN_HAS_MIC_WCD938X | DARWIN_HAS_WIFI_WCN6750 |
		    DARWIN_HAS_IMU_LSM6DSO | DARWIN_HAS_IMU_BMI160 | DARWIN_HAS_TOUCH_FT5X06 | DARWIN_HAS_TOUCH_SPI)) || b->pins.tlmm != 0,
		    "%s: a driver that drives the SoC's pins without pins { }", b->name);
		CHECK(!(b->features & (DARWIN_HAS_TOUCH_GOODIX | DARWIN_HAS_TOUCH_FT3658U | DARWIN_HAS_SPEAKER_AW88261 |
		    DARWIN_HAS_CAMERA_SM7325)) || b->clocks.gcc != 0, "%s: a driver that switches a bus's clocks on without clocks { }",
		    b->name);
		CHECK(!(b->features & (DARWIN_HAS_TOUCH_GOODIX | DARWIN_HAS_TOUCH_FT3658U | DARWIN_HAS_SPEAKER_AW88261 |
		    DARWIN_HAS_CAMERA_SM7325 | DARWIN_HAS_ADSP | DARWIN_HAS_WIFI_WCN6750)) || (b->rpmh.cmd_db != 0 &&
		    b->rpmh.cmd_db_size != 0 && b->rpmh.rsc != 0 && b->rpmh.tcs_offset != 0),
		    "%s: a driver that asks RPMh for a supply without rpmh { }", b->name);
		CHECK(!(b->features & (DARWIN_HAS_SPEAKER_AW88261 | DARWIN_HAS_CAMERA_SM7325 | DARWIN_HAS_WIFI_WCN6750)) ||
		    b->smmu.apps != 0, "%s: a driver that gives a device its addresses without smmu { }", b->name);
		CHECK(!(b->features & (DARWIN_HAS_ADSP | DARWIN_HAS_WIFI_WCN6750)) || (b->ipc.aoss != 0 && b->ipc.ipcc != 0 &&
		    b->ipc.smem != 0 && b->ipc.smem_size != 0 && b->ipc.smem_lock != 0),
		    "%s: a driver that talks to another processor without ipc { }", b->name);
		CHECK(!(b->features & DARWIN_HAS_WIFI_WCN6750) || (b->wifi.dsp_memory != 0 && b->wifi.dsp_memory_size != 0),
		    "%s: a radio on the SoC's DSP without the DSP's memory", b->name);
		CHECK(!(b->features & DARWIN_HAS_CAMERA_SM7325) || (b->camera.camcc != 0 && b->camera.ife != 0 && b->camera.csid != 0 &&
		    b->camera.csiphy != 0), "%s: the cameras' driver without the camera subsystem's blocks", b->name);
		CHECK(!(b->features & DARWIN_HAS_MIC_WCD938X) || (b->lpass.tx_macro != 0 && b->lpass.va_macro != 0 &&
		    b->lpass.tx_swr != 0 && b->lpass.tx_swr_hctl != 0 && b->lpass.lpi != 0 && b->lpass.lpi_slew != 0),
		    "%s: the microphones' driver without the audio subsystem's blocks", b->name);
		CHECK(!(b->features & DARWIN_HAS_HAPTIC_AW86927) || (b->haptic.sda != b->haptic.scl && b->haptic.reset != b->haptic.sda &&
		    b->haptic.reset != b->haptic.scl), "%s: the vibration motor's driver without its pins", b->name);
		CHECK(!(b->features & (DARWIN_HAS_IMU_LSM6DSO | DARWIN_HAS_IMU_BMI160)) || (b->imu.sda != b->imu.scl && b->imu.address != 0 &&
		    b->imu.axis[0] + b->imu.axis[1] + b->imu.axis[2] == 3 && b->imu.axis[0] != b->imu.axis[1] &&
		    b->imu.axis[1] != b->imu.axis[2] && b->imu.axis[0] != b->imu.axis[2]), "%s: the motion sensor's driver without its "
		    "pins, its address or a turn of the chip", b->name);
		CHECK((b->features & (DARWIN_HAS_IMU_LSM6DSO | DARWIN_HAS_IMU_BMI160)) != (DARWIN_HAS_IMU_LSM6DSO | DARWIN_HAS_IMU_BMI160),
		    "%s: two motion sensors' chips for the one imu { }", b->name);
		CHECK(!(b->features & (DARWIN_HAS_TOUCH_GOODIX | DARWIN_HAS_TOUCH_FT3658U)) || (b->touch.serial_engine != 0 &&
		    b->touch.se_clock != 0 && b->touch.io_supply != NULL && b->touch.data_in != b->touch.data_out &&
		    b->touch.clock != b->touch.chip_select && b->touch.interrupt != b->touch.reset),
		    "%s: a touch controller's driver without its wiring", b->name);
		CHECK(!(b->features & DARWIN_HAS_TOUCH_GOODIX) || (b->touch.analog_enable >= 0 && b->touch.vendor_pin[0] >= 0 &&
		    b->touch.vendor_pin[1] >= 0), "%s: the Goodix driver without its analog supply's pin and the two straps", b->name);
		CHECK(!(b->features & (DARWIN_HAS_TOUCH_GOODIX | DARWIN_HAS_TOUCH_FT3658U)) || b->touch.reset >= 0,
		    "%s: a touch controller's driver without its reset", b->name);
		CHECK(!(b->features & DARWIN_HAS_TOUCH_SPI) || (b->touch.serial_engine != 0 && b->touch.se_clock != 0 &&
		    b->touch.data_in != b->touch.data_out && b->touch.clock != b->touch.chip_select && b->rpmh.cmd_db != 0),
		    "%s: the driver of a touch controller on SPI without its wiring", b->name);
		CHECK(!(b->features & DARWIN_HAS_TOUCH_FT3658U) || b->touch.analog_supply != NULL,
		    "%s: the FT3658U's driver without its analog supply", b->name);
		CHECK(!(b->features & DARWIN_HAS_TOUCH_FT5X06) || (b->touch_i2c.sda != b->touch_i2c.scl && b->touch_i2c.address != 0 &&
		    b->touch_i2c.interrupt != b->touch_i2c.reset && b->touch_i2c.contacts >= 1 && b->touch_i2c.contacts <= 10 &&
		    b->touch_i2c.max_x != 0 && b->touch_i2c.max_x <= 0xfff && b->touch_i2c.max_y != 0 && b->touch_i2c.max_y <= 0xfff),
		    "%s: the FT5x06 family's driver without its bus, address, fingers or coordinates", b->name);
		CHECK(!(b->features & DARWIN_HAS_TOUCH_FT5X06) || (b->touch_i2c.io_supply == NULL && b->touch_i2c.analog_supply == NULL) ||
		    (b->rpmh.cmd_db != 0 && b->rpmh.rsc != 0), "%s: a touch controller's supplies named without rpmh { }", b->name);
		CHECK((b->touch_i2c.analog_supply != NULL) == (b->touch_i2c.analog_mv != 0), "%s: touch-i2c { }: an analog supply and its "
		    "voltage go together", b->name);
		CHECK(b->storage.blocks == 0 || (b->storage.first_lba != 0 && b->storage.write_first != 0 &&
		    b->storage.write_first < b->storage.blocks), "%s: a partition to write into that begins at 0, or from a block outside it", b->name);
		CHECK(!(b->features & DARWIN_HAS_SPEAKER_AW88261) || (b->speaker.sda != b->speaker.scl &&
		    b->speaker.address[0] != 0 && b->speaker.address[1] != 0 && b->speaker.address[0] != b->speaker.address[1]),
		    "%s: the speaker amplifiers' driver without their bus and addresses", b->name);
		CHECK(!(b->features & DARWIN_HAS_TORCH_PM8350C) || (b->torch.flash != 0 && b->torch.temp_alarm != 0),
		    "%s: the flashlight's driver without its peripherals", b->name);
		CHECK(!(b->features & DARWIN_HAS_DDR_RPMH) || (b->rpmh.cmd_db != 0 && b->rpmh.cmd_db_size != 0 && b->rpmh.rsc != 0 &&
		    b->rpmh.tcs_offset != 0), "%s: ddr-rpmh without rpmh { }", b->name);
		CHECK(!(b->features & DARWIN_HAS_ADSP) || (b->adsp.firmware != NULL && b->adsp.memory != 0 && b->adsp.memory_size != 0 &&
		    b->adsp.charge_counter_divisor != 0), "%s: adsp without adsp { }", b->name);
		CHECK(!(b->features & DARWIN_HAS_GPU_A660) || (b->adreno.gpu != 0 && b->adreno.gmu != 0 && b->adreno.gpucc != 0 &&
		    b->adreno.cx_misc != 0 && b->adreno.rscc != 0 && b->adreno.smmu != 0 && b->adreno.pdc != 0 &&
		    b->adreno.qfprom != 0 && b->clocks.gcc != 0 && b->rpmh.cmd_db != 0), "%s: gpu-a660 without the GPU's blocks",
		    b->name);
		if (b->features & DARWIN_HAS_GPU_A660) {
			CHECK(b->gpu.chip_id != 0 && b->gpu.model != NULL && b->gpu.firmware != NULL, "%s: gpu-a660 without gpu { }", b->name);
			CHECK(b->gpu.speed_count >= 1 && b->gpu.speed_count <= 6 && b->gpu.default_speed >= 1 &&
			    b->gpu.default_speed <= b->gpu.speed_count, "%s: %u GPU speeds, default %u", b->name, b->gpu.speed_count,
			    b->gpu.default_speed);
			for (unsigned s = 1; s < b->gpu.speed_count && s < 6; s++) {
				CHECK(b->gpu.speeds_khz[s - 1] < b->gpu.speeds_khz[s], "%s: GPU speeds from the slowest up", b->name);
			}
		}
		CHECK(!(b->features & DARWIN_HAS_VIRTIO) || !(b->features & ~DARWIN_HAS_VIRTIO), "%s: virtio beside a phone's parts",
		    b->name);
		CHECK(__builtin_popcount(b->features & (DARWIN_HAS_TOUCH_GOODIX | DARWIN_HAS_TOUCH_FT3658U | DARWIN_HAS_TOUCH_FT5X06 |
		    DARWIN_HAS_TOUCH_SPI)) <= 1,
		    "%s lists two touch controllers", b->name);
		for (unsigned j = 0; j < i; j++) {
			CHECK(strcmp(b->name, darwin_boards[j].name) != 0, "%s is there twice", b->name);
		}
	}
}

/* a loader that named no board, and one whose name only begins like a board's */
static void
unnamed(void)
{
	board = NULL;
	CHECK(darwin_board() == NULL && !darwin_board_has(DARWIN_HAS_CPUFREQ_EPSS), "no name, no board");
	CHECK(strcmp(get_string("name"), "unknown") == 0, "hw.board.name %s", get_string("name"));
}

static void
almost_named(void)
{
	board = "phone-cmd-2";          /* (not "phone-cmd": the whole name is compared, with its end) */
	CHECK(darwin_board() == NULL, "a name that begins like a board's is not that board");
}

static void
opencore_board_import(void)
{
	static const char data[] =
	    "darwin-board 1\n"
	    "loader.name foreign-phone\n"
	    "loader.ufs 0x1d84000\n"
	    "name foreign-phone\n"
	    "description Foreign Snapdragon Phone\n"
	    "soc sm9999\n"
	    "features cpufreq-epss battery-uefi imu-lsm6dso\n"
	    "platform.ufs 0x1d84000\n"
	    "platform.ufs_irq 265\n"
	    "cpufreq.epss 0x18591000\n"
	    "cpufreq.domain_cores[0] 4\n"
	    "cpufreq.domain_cores[1] 4\n"
	    "imu.sign[0] -1\n"
	    "gpu.speeds_khz[2] 550000\n"
	    "wifi.supply[0] vdd-cx\n"
	    "future.unknown_field 12345\n";
	const struct darwin_board *b;

	board = NULL;
	fake_chosen_set("opencore-board", data, (unsigned int)sizeof(data));
	b = darwin_board();
	CHECK(b != NULL, "imported runtime board from /chosen/opencore-board");
	CHECK(b && strcmp(b->name, "foreign-phone") == 0 && strcmp(b->soc, "sm9999") == 0, "strings imported");
	CHECK(darwin_board_has(DARWIN_HAS_CPUFREQ_EPSS) && darwin_board_has(DARWIN_HAS_BATTERY_UEFI) &&
	    darwin_board_has(DARWIN_HAS_IMU_LSM6DSO), "features imported");
	CHECK(b && b->platform.ufs == 0x1d84000ULL && b->platform.ufs_irq == 265, "UFS metadata imported");
	CHECK(b && b->imu.sign[0] == -1 && b->gpu.speeds_khz[2] == 550000 && strcmp(b->wifi.supply[0], "vdd-cx") == 0,
	    "signed ints, arrays, and fixed char strings imported");
	CHECK(darwin_board_cpu_groups() == 2 && darwin_board_cpu_group_of(5) == 1, "CPU topology imported");
	CHECK(strcmp(get_string("source"), "opencore-board") == 0, "hw.board.source is opencore-board");
}

static void
opencore_board_bad_rejected(void)
{
	static const char bad_magic[] = "wrong-magic\nname x\n";
	static const char bad_oob[] = "darwin-board 1\ngpu.speeds_khz[99] 100\n";
	struct darwin_board tmp;

	CHECK(!opencore_import_text(bad_magic, sizeof(bad_magic), &tmp), "wrong magic refused");
	CHECK(!opencore_import_text(bad_oob, sizeof(bad_oob), &tmp), "out-of-bounds array index refused");
	fake_chosen_set("opencore-board", bad_magic, (unsigned int)sizeof(bad_magic));
	board = NULL;
	CHECK(darwin_board() == NULL, "invalid /chosen/opencore-board yields NULL");
}

/* what tools/boards.py would not have let into the table is not let in from a text either, and the log says what it was */
static void
opencore_board_limits(void)
{
	static const struct { const char *lines, *said; } bad[] = {
		{ "camera.mclk_count 9\n", "camera.mclk_count" },
		{ "camera.csiphy_count 9\n", "camera.csiphy_count" },
		{ "lpass.swr_tx_pin_count 5\n", "lpass.swr_tx_pin_count" },
		{ "bluetooth.supply_count 9\n", "bluetooth.supply_count" },
		{ "bluetooth.supply_count 2\nbluetooth.supplies[0] ldob1\n", "bluetooth.supplies" },
		{ "cameras.sensor_count 5\n", "cameras.sensor_count" },
		{ "cameras.sensor_count 1\ncameras.sensors[0].name wide\n", "cameras.sensors" },
		{ "cpufreq.domain_cores[0] 4\ncpufreq.domain_cores[1] 5\n", "cpufreq.domain_cores" },
		/* eight letters where seven and an end fit: not cut to another regulator's name */
		{ "wifi.supply[1] abcdefgh\n", "\"abcdefgh\" is no value for wifi.supply[1]" },
		{ "platform.ufs_irq many\n", "\"many\" is no value for platform.ufs_irq" },
		{ "cpufreq.domain_cores[0] 256\n", "\"256\" is no value for cpufreq.domain_cores[0]" },
	};
	static const char good[] = "darwin-board 1\ncamera.mclk_count 8\ncamera.csiphy_count 8\nlpass.swr_tx_pin_count 4\n"
	    "bluetooth.supply_count 1\nbluetooth.supplies[0] ldob1\ncameras.sensor_count 1\ncameras.sensors[0].name wide\n"
	    "cameras.sensors[0].chip imx582\ncpufreq.domain_cores[0] 4\ncpufreq.domain_cores[1] 4\nwifi.supply[1] abcdefg\n";
	struct darwin_board b;
	char text[256];

	CHECK(opencore_import_text(good, sizeof(good), &b), "the most of each is taken: %s", log_text);
	CHECK(strcmp(b.wifi.supply[1], "abcdefg") == 0 && strcmp(b.cameras.sensors[0].chip, "imx582") == 0, "as given");
	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		int length = snprintf(text, sizeof(text), "darwin-board 1\n%s", bad[i].lines);

		log_forget();
		CHECK(!opencore_import_text(text, (size_t)length, &b), "%s is taken", bad[i].lines);
		CHECK(logged(bad[i].said), "%s: the log says why: %s", bad[i].lines, log_text);
	}
	/* a text padded with zeros to more than the limit is as long as its letters; one letter past it is too long */
	static char big[OC_TEXT_MAX + 64];

	memset(big, '\n', sizeof(big));
	memcpy(big, "darwin-board 1", 14);
	memset(big + OC_TEXT_MAX, 0, 64);
	CHECK(opencore_import_text(big, sizeof(big), &b), "%u letters and their padding", OC_TEXT_MAX);
	big[OC_TEXT_MAX] = '\n';
	CHECK(!opencore_import_text(big, sizeof(big), &b), "a letter more");
}

/*
 * A good text spoilt at random, 20000 times: whatever becomes of it, what is taken keeps to the limits the drivers rely
 * on, its strings end inside the pool, and the sanitizers find nothing read or written outside (the text is a block of
 * its own length).
 */
static void
opencore_board_spoilt(void)
{
	static const char good[] = "darwin-board 1\nname p\ndescription A phone\nsoc sm1\nfeatures cpufreq-epss adsp\n"
	    "cpufreq.domain_cores[0] 4\ncpufreq.domain_cores[3] 4\ncamera.mclk_count 8\nlpass.swr_tx_pins[3] 9\n"
	    "bluetooth.supply_count 1\nbluetooth.supplies[0] ldob1\ncameras.sensor_count 1\ncameras.sensors[0].name w\n"
	    "cameras.sensors[0].chip imx582\nwifi.supply[2] ldoe2\nimu.sign[1] -1\ngpu.speeds_khz[4] 0x100\n";
	uint32_t seed = 20261223;
	unsigned taken = 0;

	for (unsigned round = 0; round < 20000; round++) {
		size_t length = sizeof(good) - 1;
		char *text;
		struct darwin_board b;

		seed = seed * 1103515245u + 12345u;
		if (seed >> 30 == 0) {
			length = (seed >> 8) % length + 1;      /* cut short */
		}
		text = malloc(length);
		memcpy(text, good, length);
		for (unsigned n = (seed >> 16) % 4; n > 0; n--) {
			seed = seed * 1103515245u + 12345u;
			text[(seed >> 8) % length] = "0129x[]. \n\t-z\377"[(seed >> 24) % 15];
		}
		log_forget();
		if (opencore_import_text(text, length, &b)) {
			taken++;
			CHECK(oc_wrong(&b) == NULL && oc_strings_used <= sizeof(oc_strings), "round %u", round);
			CHECK(b.name != NULL && b.description != NULL && b.soc != NULL && strlen(b.name) < length, "round %u", round);
		} else {
			CHECK(logged("board: the description given"), "round %u: refused without a word", round);
		}
		free(text);
		if (failures) {
			break;
		}
	}
	CHECK(taken > 2000 && taken < 18000, "%u of 20000 taken: the spoiling spoils neither all nor nothing", taken);
}

static void
uefi_dt_synthesis(void)
{
	static const char uefi_name[] = "unknown-uefi-device";
	static const char uefi_desc[] = "Generic UEFI ARM64";
	static const char uefi_soc[] = "qcom-fdt";
	uint32_t one = 1, irq = 277, epss = 0x18591000, tlmm = 0x0f100000;
	uint64_t ufs = 0x1d84000ULL;
	uint8_t doms[4] = { 4, 4, 0, 0 };
	const struct darwin_board *b;

	board = "unknown-uefi-device";
	fake_chosen_set("uefi-fdt-found", &one, sizeof(one));
	fake_chosen_set("uefi-board-name", uefi_name, sizeof(uefi_name));
	fake_chosen_set("uefi-board-desc", uefi_desc, sizeof(uefi_desc));
	fake_chosen_set("uefi-soc", uefi_soc, sizeof(uefi_soc));
	fake_chosen_set("uefi-ufs-base", &ufs, sizeof(ufs));
	fake_chosen_set("uefi-ufs-irq", &irq, sizeof(irq));
	fake_chosen_set("uefi-charger", &one, sizeof(one));
	fake_chosen_set("uefi-cpufreq-epss", &epss, sizeof(epss));
	fake_chosen_set("uefi-cpufreq-domain-cores", doms, 2);
	fake_chosen_set("uefi-tlmm", &tlmm, sizeof(tlmm));
	fake_chosen_set("uefi-fb-present", &one, sizeof(one));

	b = darwin_board();
	CHECK(b != NULL, "synthesized board from /chosen/uefi-* properties");
	CHECK(b && strcmp(b->name, "unknown-uefi-device") == 0 && b->platform.ufs == 0x1d84000ULL &&
	    b->platform.ufs_irq == 277 && b->cpufreq.epss == 0x18591000 && b->pins.tlmm == 0x0f100000,
	    "UEFI hardware addresses populated");
	CHECK(darwin_board_has(DARWIN_HAS_BATTERY_UEFI) && darwin_board_has(DARWIN_HAS_CPUFREQ_EPSS) &&
	    b && b->backlight.type == DARWIN_BACKLIGHT_SOFT, "UEFI features set");
	CHECK(strcmp(get_string("source"), "uefi-fdt") == 0, "hw.board.source is uefi-fdt");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "known_phone", known_phone }, { "every_feature_said", every_feature_said }, { "features_cut_short", features_cut_short }, { "gpu_a642", gpu_a642 }, { "gpu_a642l", gpu_a642l },
		{ "emulator", emulator }, { "unknown", unknown }, { "unnamed", unnamed }, { "almost_named", almost_named }, { "table", table },
		{ "opencore_board_import", opencore_board_import }, { "opencore_board_bad_rejected", opencore_board_bad_rejected },
		{ "opencore_board_limits", opencore_board_limits }, { "opencore_board_spoilt", opencore_board_spoilt },
		{ "uefi_dt_synthesis", uefi_dt_synthesis },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			printf("%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures != 0;
		}
	}
	return 2;
}
