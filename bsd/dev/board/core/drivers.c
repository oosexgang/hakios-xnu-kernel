/*
 * Where the kernel's drivers are started, stopped and put away: one list of each, in their order.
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
 * bsd/dev/board/core/Kconfig, which the kernel's configuration chooses (doc/building/kconfig.md): a driver
 * not chosen is compiled all the same, and never started.
 */
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/board/drivers.h>
#include <sys/board/input.h>

#include "kernel.h"
#include "board.h"
#include "kconfig.h"                    /* (the configuration: CONFIG_NAME 1 or 0, tools/gen_headers.py) */
#include "log.h"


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
	/* (its straps and its analog supply's switch are a board's own: a phone known by its device tree alone may have neither) */
	bool goodix_wired = board->touch.reset >= 0 && board->touch.io_supply != NULL && board->touch.max_x > 1 &&
	    board->touch.max_y > 1;
	bool fts_wired = board->touch.reset >= 0 && board->touch.io_supply != NULL && board->touch.analog_supply != NULL;

	tried |= feature;
	for (unsigned i = 0; i < countof(drivers); i++) {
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
		darwin_hid_init();     /* /dev/darwin-hid: the HID devices programs make (bsd/dev/board/input/hid.c, MiniIOHIDResource.cpp) */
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
	if (CONFIG_DISPLAY_PROBE) {
		darwin_display_scan_init();  /* boot-args display_probe=1, display_clocks=1: a look at what the panel is sent */
	}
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
#if DARWIN_GSI
	darwin_gsi_disk_init(); /* /dev/gsi_NAME: the files the launcher was given as disks (bsd/dev/gsi/gsi_disk.c) */
	darwin_gsi_input_init(); /* the touch screen and keys of the phone, from Linux's input devices (bsd/dev/gsi/gsi_input.c) */
	darwin_gsi_gpu_init();  /* the GPU, darwin-gpud's channels (osfmk/gsi/gsi_gpu.c) */
	darwin_gsi_haptic_init(); /* the phone's vibration motor, darwin-hapticd's (bsd/dev/gsi/gsi_haptic.c) */
	darwin_gsi_audio_init(); /* the phone's sound and microphone, darwin-audiod's (bsd/dev/gsi/gsi_audio.c) */
	darwin_gsi_camera_init(); /* the phone's cameras, darwin-camerad's (bsd/dev/gsi/gsi_camera.c) */
	darwin_gsi_gnss_init();  /* the phone's GNSS receiver, darwin-gnssd's (bsd/dev/gsi/gsi_gnss.c) */
	darwin_gsi_sensors_init(); /* the phone's sensors (the light), darwin-sensord's (bsd/dev/gsi/gsi_sensors.c) */
	darwin_gsi_wifi_init(); /* the phone's Wi-Fi, darwin-wifid's, and en0 on it (bsd/dev/gsi/gsi_wifi.c) */
	darwin_gsi_bt_init();   /* the phone's Bluetooth, darwin-btd's, for bluetoothd (bsd/dev/gsi/gsi_bt.c) */
	darwin_gsi_modem_init(); /* the phone's cellular modem, darwin-modemd's (bsd/dev/gsi/gsi_modem.c) */
	darwin_gsi_battery_init(); /* the phone's battery, Linux's power supply class (bsd/dev/gsi/gsi_battery.c) */
#endif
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

void
darwin_drivers_stop(void)
{
	darwin_adreno_stop();           /* a GPU kept for the system is given back while there is a thread to wait in */
	darwin_wifi_stop();
	darwin_adsp_stop();
	darwin_mpss_stop();
}

#define PUT_AWAY(driver)        { #driver, darwin_##driver##_quiesce }
static const struct {
	const char *name;
	void (*quiesce)(void);
} endings[] = {
	PUT_AWAY(bt_uart),             /* Bluetooth enable low and its power/clock votes dropped */
	PUT_AWAY(ufs),                 /* this kernel's requests to the storage done, UEFI's list as it was, for the log */
	PUT_AWAY(adreno),              /* the GPU block, if it was started, has tables in memory that is about to be reused */
	PUT_AWAY(wifi),                /* the Wi-Fi DSP, if it still runs (a panic), is not left to itself */
	PUT_AWAY(bt_wcn6750),          /* the WCN6750 held in reset, its UART stopped */
	PUT_AWAY(adsp),                /* nor the audio DSP */
	PUT_AWAY(mpss),                /* nor the modem */
	PUT_AWAY(ddr),                 /* the vote for the memory's bandwidth taken away */
	PUT_AWAY(haptic),              /* the vibration motor's chip back into reset, if it was let out */
	PUT_AWAY(imu),                 /* the motion sensor's chip powered down, if it was switched on */
	PUT_AWAY(goodix),              /* the touch controllers: the polling stopped, the chip powered off, if it was powered up ... */
	PUT_AWAY(fts),
	PUT_AWAY(synaptics),
	PUT_AWAY(ft5x06),              /* ... this one's bus's pins given back as they were found */
	PUT_AWAY(touch_spi),
	PUT_AWAY(torch),               /* the flashlight off, if it was lit */
	PUT_AWAY(backlight),           /* the panel's light back where the loader expects it */
	PUT_AWAY(display),             /* the panel back on the firmware's framebuffer, the frame on it copied there (iokit/Kernel/MiniIOMobileFramebuffer.cpp) */
	PUT_AWAY(thermal),             /* the processors' groups back at the rows they were found at */
	PUT_AWAY(scmi_perf),           /* ... and, where the firmware sets them (SCMI), at the levels they were found at */
	PUT_AWAY(camera),              /* the camera powered down, if it was powered up */
	PUT_AWAY(mic),                 /* (what the microphones' path did, said again: it happens in the log's middle) */
	PUT_AWAY(virtio_net),          /* (the emulator's devices reset: they write no more into memory about to be reused) */
	PUT_AWAY(virtio_input),
	PUT_AWAY(virtio_sound),
	PUT_AWAY(virtio_blk),
};

/*
 * Each is begun once. A panic in one of them comes back here, deeper in the same stack: what it was doing is left, and the others, whose
 * hardware writes into memory that is about to be reused, have their turn all the same.
 */
bool
darwin_drivers_quiesce(void)
{
	static unsigned next;
	static bool entered;
	const bool again = entered;

	entered = true;
	if (again && next == countof(endings)) {
		return false;
	}
	if (again) {
		darwin_say("drivers: a panic while \"%s\" was put away: on with the next\n", endings[next - 1].name);
	}
	while (next < countof(endings)) {
		endings[next++].quiesce();
	}
	return true;
}
