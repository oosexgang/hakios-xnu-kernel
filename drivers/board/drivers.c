/*
 * Where the kernel's drivers are started: one list, in the order they start.
 *
 * bsd_init() calls darwin_drivers_init() once, when /dev is there. Every driver's start function is
 * called from here and from nowhere else, whatever the board: a driver decides for itself whether it
 * has anything to do -- its boot argument asks for it, the board lists its feature
 * (darwin_board_has()), the SoC file says where its blocks are -- and returns at once if not. So the
 * list has no conditions but one: which touch controller's driver feeds /dev/darwin-touch, since a
 * board has one.
 *
 * A new driver is one more line here, after what it needs: the board first, then the processor, then
 * what a person touches and sees, then what talks to the other processors -- and a symbol of its own in
 * drivers/board/Kconfig, which the kernel's configuration chooses (Documentation/kconfig.md): a driver
 * not chosen is compiled all the same, and never started.
 */
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/board/apfs_check.h>
#include <sys/board/audio.h>
#include <sys/board/input.h>
#include <sys/board/sparse.h>
#include <sys/board/virtio_blk.h>

#include "board.h"
#include "kconfig.h"                    /* (the configuration: CONFIG_NAME 1 or 0, tools/gen_headers.py) */
#include "log.h"

extern void darwin_bt_uart_init(void);
extern void darwin_bt_wcn6750_init(void);
extern void darwin_scmi_perf_init(void);
extern void darwin_prof_start(void);            /* osfmk/arm64/prof.c */
extern void darwin_backlight_init(void);        /* bsd/dev/board/backlight.c */
extern void darwin_thermal_init(void);          /* bsd/dev/board/thermal.c */
extern void darwin_imu_init(void);              /* bsd/dev/board/imu.c */
extern void darwin_rtc_init(void);              /* bsd/dev/board/rtc.c */

/* The touch screen: the driver of the controller this board has, if it lists one. */
static void
touch_controller_init(void)
{
	int32_t asked = 0;

	if (darwin_board_has(DARWIN_HAS_TOUCH_FT3658U)) {
		if (CONFIG_TOUCH_FTS) {
			darwin_fts_init();
		} else {
			darwin_say("touch: this board's FocalTech FT3658U has no driver in this kernel (CONFIG_TOUCH_FTS)\n");
		}
	} else if (darwin_board_has(DARWIN_HAS_TOUCH_SYNAPTICS)) {
		if (CONFIG_TOUCH_SYNAPTICS) {
			darwin_synaptics_init();
		} else {
			darwin_say("touch: this board's Synaptics TCM touch screen has no driver in this kernel (CONFIG_TOUCH_SYNAPTICS)\n");
		}
	} else if (darwin_board_has(DARWIN_HAS_TOUCH_FT5X06)) {
		if (CONFIG_TOUCH_FT5X06) {
			darwin_ft5x06_init();
		} else {
			darwin_say("touch: this board's FocalTech FT5x06-family touch screen has no driver in this kernel (CONFIG_TOUCH_FT5X06)\n");
		}
	} else if (darwin_board_has(DARWIN_HAS_TOUCH_GOODIX)) {
		if (CONFIG_TOUCH_GOODIX) {
			darwin_goodix_init();
		} else {
			darwin_say("touch: this board's Goodix touch screen has no driver in this kernel (CONFIG_TOUCH_GOODIX)\n");
		}
	} else if (darwin_board_has(DARWIN_HAS_TOUCH_SPI)) {
		if (CONFIG_TOUCH_SPI) {
			darwin_touch_spi_init();
		} else {
			darwin_say("touch: this board's touch screen on SPI has no driver in this kernel (CONFIG_TOUCH_SPI)\n");
		}
	} else if (PE_parse_boot_argn("touchscreen", &asked, sizeof(asked)) && asked != 0) {
		/* boot-arg touchscreen=1 asks for the touch screen; read here only to say that this board has none */
		darwin_say("touch: touchscreen=%d, but this board's board.dts lists no touch controller (\"touch-...\")\n", asked);
	}
}

/*
 * A touch screen's driver found no controller where the board says one is, and has powered off what it powered: phones of
 * one name are sold with one maker's panel or another's, on the same wires, so the next driver of a controller on SPI is
 * tried that this kernel has and the board's touch { } says enough for, each once. (One that is there and cannot be used
 * is the answer, and its driver does not come here.)
 */
void
darwin_touch_absent(uint32_t feature)
{
	static const struct {
		uint32_t feature;
		const char *name;
		void (*start)(void);
		bool made;                      /* this kernel has it */
	} drivers[] = {
		{ DARWIN_HAS_TOUCH_SPI, "Synaptics and Novatek", darwin_touch_spi_init, CONFIG_TOUCH_SPI },
		{ DARWIN_HAS_TOUCH_GOODIX, "Goodix GT9916 and FocalTech FT3680", darwin_goodix_init, CONFIG_TOUCH_GOODIX },
		{ DARWIN_HAS_TOUCH_FT3658U, "FocalTech FT3658U", darwin_fts_init, CONFIG_TOUCH_FTS },
	};
	static uint32_t tried;                  /* (one driver at a time is at it) */
	const struct darwin_board *board = darwin_board();
	bool goodix_wired = board->touch.reset >= 0 && board->touch.io_supply != NULL && board->touch.analog_enable >= 0 &&
	    board->touch.vendor_pin[0] >= 0 && board->touch.vendor_pin[1] >= 0 && board->touch.max_x > 1 && board->touch.max_y > 1;
	bool fts_wired = board->touch.reset >= 0 && board->touch.io_supply != NULL && board->touch.analog_supply != NULL;

	tried |= feature;
	for (unsigned i = 0; i < sizeof(drivers) / sizeof(drivers[0]); i++) {
		if ((tried & drivers[i].feature) || !drivers[i].made || board->touch.serial_engine == 0 ||
		    (drivers[i].feature == DARWIN_HAS_TOUCH_GOODIX && !goodix_wired) ||
		    (drivers[i].feature == DARWIN_HAS_TOUCH_FT3658U && !fts_wired)) {
			continue;
		}
		tried |= drivers[i].feature;
		darwin_say("touch: no controller so far; trying %s on the same wires\n", drivers[i].name);
		drivers[i].start();
		return;
	}
	darwin_say("touch: no touch controller this kernel knows answers: touching the screen does nothing\n");
}

void
darwin_drivers_init(void)
{
	/* (a kernel made without some drivers says so first: a part that does nothing for that is not a fault) */
	if (KCONFIG_OFF[0] != 0) {
		darwin_say("kconfig: made of %s, without %s\n", KCONFIG_MADE_OF, KCONFIG_OFF);
	}
	/* what everything else reads */
	darwin_input_init();           /* /dev/darwin-touch: the queue every source of touches and keys feeds */
	if (CONFIG_IOKIT_HID_RESOURCE) {
		darwin_hid_init();     /* /dev/darwin-hid: the HID devices programs make (board/hid.c, MiniIOHIDResource.cpp) */
	}
	darwin_board_init();            /* which board this is and what it has, in the log (board/board.c) */

	/* the processor */
	if (CONFIG_QCOM_SCMI_PERF) {
		darwin_scmi_perf_init();  /* firmware performance levels and limits */
	}
	if (CONFIG_QCOM_CPUFREQ) {
		darwin_cpufreq_init();  /* boot-arg cpufreq=1: full speed; with it the memory's vote (ddr=) and cpuload=, membench= */
	}

	/* what a person touches and sees */
	if (CONFIG_VIRTIO_INPUT) {
		darwin_virtio_input_init();  /* boot-arg virtio_input=1: QEMU's pointer and keyboard */
	}
	touch_controller_init();        /* boot-arg touchscreen=1: the touch screen, by the driver of the controller the board lists */
	if (CONFIG_PROFILER) {
		darwin_prof_start();  /* boot-arg darwin_prof=NAME: a sampling profiler */
	}
	if (CONFIG_QCOM_BUTTONS) {
		darwin_buttons_init();  /* boot-arg buttons=1: the power and volume keys */
	}
	if (CONFIG_QCOM_RTC) {
		darwin_rtc_init();  /* the PMIC's clock, read once for process 1: hw.rtc_seconds (rtc=0: not read) */
	}
	if (CONFIG_BATTERY_FROM_LOADER) {
		darwin_battery_init();  /* boot-arg battery=1: the charger's state, from the loader */
	}
	if (CONFIG_QCOM_UFS) {
		darwin_ufs_init();  /* the phone's storage, read only */
	}
	darwin_net_init();             /* en0, if something carries its frames */
	if (CONFIG_ADRENO_A6XX) {
		darwin_adreno_init();  /* boot-arg adreno=N: the GPU */
	}
	if (CONFIG_BACKLIGHT) {
		darwin_backlight_init();  /* boot-arg backlight=N: the panel's light, hw.backlight.* */
	}
	if (CONFIG_QCOM_THERMAL) {
		darwin_thermal_init();  /* boot-arg thermal=N: held back when hot, hw.thermal.* */
	}

	/* what talks to the other processors */
	if (CONFIG_WIFI_WCN6750) {
		darwin_wifi_init();  /* boot-arg wifi=1 */
	}
	if (CONFIG_AUDIO_DSP) {
		darwin_adsp_init();  /* boot-arg adsp=1: the audio DSP; sound, the microphones and the battery's details follow it */
	}
	if (CONFIG_MODEM_SM7325) {
		darwin_mpss_init();  /* boot-arg modem=1: the modem started and linked (board feature "modem-sm7325") */
	}

	/* sound, and the parts that are looked at or switched by hand */
	darwin_audio_init();           /* /dev/darwin-audio: what Darwin plays, to a sink */
	if (CONFIG_VIRTIO_SOUND) {
		darwin_virtio_sound_init();  /* boot-arg virtio_sound=1: QEMU's sound device */
	}
	if (CONFIG_SPEAKER_AMPS) {
		darwin_speaker_init();  /* boot-arg speaker_probe=N: a look at the speaker amplifiers */
	}
	if (CONFIG_HAPTIC) {
		darwin_haptic_init();  /* boot-arg haptic=N: the vibration motor */
	}
	if (CONFIG_IMU_LSM6DSO) {
		darwin_imu_init();  /* boot-arg sensors=N: the motion sensor, the phone's orientation */
	}
	if (CONFIG_TORCH) {
		darwin_torch_init();  /* boot-arg torch=N: the flashlight */
	}
	if (CONFIG_CAMERA_SM7325) {
		darwin_camera_init();  /* boot-arg cam=N: the cameras */
	}
	if (CONFIG_BT_WCN_UART) {
		darwin_bt_uart_init();  /* boot-arg bt=1: Bluetooth UART identification, after RPMh/SPMI users */
	}
	if (CONFIG_BT_WCN6750) {
		darwin_bt_wcn6750_init();  /* boot-arg bt=N: a WCN6750 wired as redwood's, for bluetoothd */
	}

	/* storage that is not the phone's own */
	if (CONFIG_VIRTIO_BLK) {
		darwin_virtio_blk_init();  /* /dev/rvblk0: a disk image of the host (QEMU) */
	}
	if (CONFIG_SPARSE_IMAGE) {
		darwin_sparse_init();  /* /dev/rsp0: part of an image too big to hold */
	}
#if APFS
	if (CONFIG_APFS_CHECK) {
		darwin_apfs_check_init();  /* mounts and walks /dev/rvblk0 once userland has /private/var up */
	}
#endif
}
