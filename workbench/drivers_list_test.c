/*
 * The list of drivers itself (drivers/board/drivers.c), run as a host program with a
 * stand-in for every driver's start function that only writes its name down. What is tested: each
 * start function is called once, in the order the drivers depend on each other, on every board; and
 * a board gets the driver of the touch controller it lists, and no other (one of four); and when that driver finds nobody,
 * the next of those on SPI that the board is wired for, each once.
 *
 *   drivers_list_test SCENARIO      one scenario a process
 */
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

static char started[1024];
#define STARTS(name) void name(void); void name(void) { strcat(started, #name " "); }
STARTS(darwin_bt_uart_init)
STARTS(darwin_bt_wcn6750_init) STARTS(darwin_hid_init)
STARTS(darwin_scmi_perf_init)
STARTS(darwin_input_init) STARTS(darwin_cpufreq_init) STARTS(darwin_virtio_input_init) STARTS(darwin_fts_init) STARTS(darwin_synaptics_init)
STARTS(darwin_ft5x06_init) STARTS(darwin_touch_spi_init)
STARTS(darwin_goodix_init) STARTS(darwin_prof_start) STARTS(darwin_buttons_init) STARTS(darwin_rtc_init) STARTS(darwin_battery_init)
STARTS(darwin_ufs_init) STARTS(darwin_net_init) STARTS(darwin_adreno_init) STARTS(darwin_backlight_init)
STARTS(darwin_thermal_init) STARTS(darwin_wifi_init) STARTS(darwin_adsp_init) STARTS(darwin_mpss_init) STARTS(darwin_audio_init)
STARTS(darwin_virtio_sound_init) STARTS(darwin_speaker_init) STARTS(darwin_haptic_init) STARTS(darwin_imu_init) STARTS(darwin_torch_init)
STARTS(darwin_camera_init) STARTS(darwin_virtio_blk_init) STARTS(darwin_sparse_init) STARTS(darwin_apfs_check_init)

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define APFS 1
#define darwin_board_init real_board_init
#include "board/board.c"
#undef darwin_board_init
/* (the board is looked up as on a phone; that it was asked for is written down like the rest) */
void darwin_board_init(void);
void darwin_board_init(void) { strcat(started, "darwin_board_init "); real_board_init(); }
#include "board/drivers.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* each of them once, and `first' before `then' */
static void
before(const char *first, const char *then)
{
	const char *a = strstr(started, first), *b = strstr(started, then);

	CHECK(a != NULL && b != NULL && a < b, "%s is to start before %s: %s", first, then, started);
}

static unsigned
times(const char *name)
{
	unsigned count = 0;

	for (const char *at = started; (at = strstr(at, name)) != NULL; at += strlen(name)) {
		count++;
	}
	return count;
}

static void
all_once(const char *touch)
{
	static const char *const every[] = {
		"darwin_bt_uart_init ", "darwin_input_init ", "darwin_board_init ", "darwin_scmi_perf_init ", "darwin_cpufreq_init ", "darwin_virtio_input_init ", "darwin_prof_start ",
		"darwin_buttons_init ", "darwin_rtc_init ", "darwin_battery_init ", "darwin_ufs_init ", "darwin_net_init ", "darwin_adreno_init ",
		"darwin_backlight_init ", "darwin_thermal_init ", "darwin_wifi_init ", "darwin_adsp_init ", "darwin_mpss_init ", "darwin_audio_init ",
		"darwin_virtio_sound_init ", "darwin_speaker_init ", "darwin_haptic_init ", "darwin_imu_init ", "darwin_torch_init ", "darwin_camera_init ",
		"darwin_virtio_blk_init ", "darwin_sparse_init ", "darwin_apfs_check_init ", "darwin_bt_wcn6750_init ", "darwin_hid_init ",
	};

	for (unsigned i = 0; i < sizeof(every) / sizeof(every[0]); i++) {
		CHECK(times(every[i]) == 1, "%sis started %u times", every[i], times(every[i]));
	}
	CHECK(times("darwin_fts_init ") == (strcmp(touch, "darwin_fts_init ") == 0), "the FT3658U's driver: %s", started);
	CHECK(times("darwin_goodix_init ") == (strcmp(touch, "darwin_goodix_init ") == 0), "the Goodix driver: %s", started);
	CHECK(times("darwin_ft5x06_init ") == (strcmp(touch, "darwin_ft5x06_init ") == 0), "the FT5x06 family's driver: %s", started);
	CHECK(times("darwin_touch_spi_init ") == (strcmp(touch, "darwin_touch_spi_init ") == 0), "Synaptics' and Novatek's: %s", started);
	/* what the order is for */
	before("darwin_input_init ", "darwin_virtio_input_init ");    /* the queue before whoever feeds it */
	before("darwin_input_init ", "darwin_buttons_init ");
	before("darwin_board_init ", "darwin_cpufreq_init ");          /* the board before whoever asks what it has */
	before("darwin_cpufreq_init ", "darwin_thermal_init ");        /* the clock tables before what holds them back */
	before("darwin_buttons_init ", "darwin_wifi_init ");          /* the PMIC arbiter's lock before the others that use the bus */
	before("darwin_adsp_init ", "darwin_audio_init ");
	before("darwin_adsp_init ", "darwin_mpss_init ");             /* the modem after the audio DSP, as drivers.c has it */
	before("darwin_buttons_init ", "darwin_bt_uart_init ");
	before("darwin_board_init ", "darwin_rtc_init ");            /* the board says where the clock is */
	before("darwin_torch_init ", "darwin_bt_uart_init ");
	before("darwin_camera_init ", "darwin_bt_uart_init ");
	before("darwin_camera_init ", "darwin_bt_wcn6750_init ");     /* (the same RPMh and pins as the UART's driver) */
	before("darwin_input_init ", "darwin_hid_init ");             /* the queue before the HID devices that feed it */
	before("darwin_audio_init ", "darwin_virtio_sound_init ");    /* the device before its sinks */
	before("darwin_virtio_blk_init ", "darwin_apfs_check_init "); /* the disk before what mounts it */
	if (*touch) {
		before("darwin_input_init ", touch);
		before("darwin_board_init ", touch);
	}
}

/* ---- scenarios ---------------------------------------------------------------------------------- */

static void
board_with_ft3658u(void)
{
	board = "phone-cmd";
	boot_args = "touchscreen=1";
	darwin_drivers_init();
	all_once("darwin_fts_init ");
}

static void
board_with_ft5x06(void)
{
	board = "phone-i2c";
	boot_args = "touchscreen=-1";
	darwin_drivers_init();
	all_once("darwin_ft5x06_init ");
	CHECK(!logged("touch:"), "nothing is said of a board that has its driver: %s", log_text);
}

static void
board_with_goodix(void)
{
	board = "phone-video";
	boot_args = "";
	darwin_drivers_init();
	all_once("darwin_goodix_init ");
}

static void
board_with_spi(void)
{
	board = "phone-spi";
	boot_args = "touchscreen=1";
	darwin_drivers_init();
	all_once("darwin_touch_spi_init ");
}

/* the driver a board lists finds nobody: the others it is wired for, one after the other, and then an end */
static void
nobody_answers(void)
{
	board = "phone-cmd";                    /* (the FT3658U's, with no pin for an analog supply: not Goodix's wiring) */
	darwin_touch_absent(DARWIN_HAS_TOUCH_FT3658U);
	CHECK(strcmp(started, "darwin_touch_spi_init ") == 0, "Synaptics and Novatek next: %s", started);
	CHECK(logged("trying Synaptics and Novatek on the same wires"), "said: %s", log_text);
	darwin_touch_absent(DARWIN_HAS_TOUCH_SPI);
	CHECK(strcmp(started, "darwin_touch_spi_init ") == 0 && logged("no touch controller this kernel knows answers"), "and no more: %s",
	    started);
}

static void
nobody_answers_wired_for_all(void)
{
	board = "phone-keys";
	darwin_touch_absent(DARWIN_HAS_TOUCH_GOODIX);
	darwin_touch_absent(DARWIN_HAS_TOUCH_SPI);
	darwin_touch_absent(DARWIN_HAS_TOUCH_FT3658U);
	CHECK(strcmp(started, "darwin_touch_spi_init darwin_fts_init ") == 0, "each once: %s", started);
	CHECK(logged("no touch controller this kernel knows answers"), "and then an end: %s", log_text);
}

/* a board without a touch controller: no touch driver, and that is said when one was asked for */
static void
board_without_touch(void)
{
	board = "qemu-virt";
	boot_args = "touchscreen=1";
	darwin_drivers_init();
	all_once("");
	CHECK(logged("touch: touchscreen=1, but this board's board.dts lists no touch controller"), "said: %s", log_text);
}

/* ... and touchscreen=-1, the look, is said as it was asked for */
static void
board_without_touch_looked_at(void)
{
	board = "qemu-virt";
	boot_args = "touchscreen=-1";
	darwin_drivers_init();
	CHECK(logged("touch: touchscreen=-1, but this board's board.dts lists no touch controller"), "said: %s", log_text);
}

/* touchscreen=0 is not asking for it: nothing said either */
static void
board_without_touch_turned_off(void)
{
	board = "phone-keys";
	boot_args = "touchscreen=0";
	darwin_drivers_init();
	all_once("");
	CHECK(!logged("touch:"), "nothing is said: %s", log_text);
}

static void
board_without_touch_not_asked(void)
{
	board = "phone-keys";
	boot_args = "";
	darwin_drivers_init();
	all_once("");
	CHECK(!logged("touch:"), "nothing is said when nothing was asked: %s", log_text);
}

/* a board the kernel does not know: every driver is still asked, each finds nothing to do */
static void
unknown_board(void)
{
	board = "nobody";
	boot_args = "";
	darwin_drivers_init();
	all_once("");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "board_with_ft3658u", board_with_ft3658u }, { "board_with_goodix", board_with_goodix },
		{ "board_with_ft5x06", board_with_ft5x06 }, { "board_with_spi", board_with_spi },
		{ "nobody_answers", nobody_answers }, { "nobody_answers_wired_for_all", nobody_answers_wired_for_all },
		{ "board_without_touch", board_without_touch }, { "board_without_touch_looked_at", board_without_touch_looked_at }, { "board_without_touch_not_asked", board_without_touch_not_asked },
		{ "board_without_touch_turned_off", board_without_touch_turned_off },
		{ "unknown_board", unknown_board },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
