/*
 * The start and the end of every driver (bsd/dev/board/core/drivers.c), declared once: for that file, which has them in their order, and for
 * the drivers, whose definitions the compiler then compares with these.
 *
 * A driver has three moments here. It is started, once, and decides for itself whether it has anything to do. Where a run ends in order
 * a few are stopped, with threads to wait in: those that have another processor at work. And on every way back to the loader, a panic's
 * too, each is put away: on one processor, with interrupts off, so it may not sleep or take a lock.
 */
#ifndef _SYS_BOARD_DRIVERS_H_
#define _SYS_BOARD_DRIVERS_H_

#include <stdbool.h>
#include <sys/cdefs.h>

__BEGIN_DECLS
/* Every driver started, in order: bsd_init() calls it, when /dev is there. */
void darwin_drivers_init(void);
/* Prepare root/cryptex/var mounts, vnode cache, clock, and exec_inject before PID 1 /sbin/launchd. */
void darwin_early_boot(void);
/* A run ends in order: the processors that are at work for this kernel shut down. From a thread, which may wait. */
void darwin_drivers_stop(void);
/*
 * Every driver put away. False: it was called a second time, by a panic after the last of them, and there is nothing left to do but to go
 * back; a panic in one of them goes on with the next.
 */
bool darwin_drivers_quiesce(void);

/* ---- started, in this order ---- */

void darwin_input_init(void);          /* /dev/darwin-touch: the queue every source of touches and keys feeds */
void darwin_hid_init(void);            /* /dev/darwin-hid */
void darwin_board_init(void);          /* which board this is and what it has, in the log */
void darwin_scmi_perf_init(void);      /* the firmware's performance levels and limits */
void darwin_cpufreq_init(void);        /* cpufreq=1: the phone's processor at full speed */
void darwin_virtio_input_init(void);   /* virtio_input=1: QEMU's virtio pointer and keyboard */
void darwin_fts_init(void);            /* touchscreen=1: FocalTech FT3658U (feature touch-ft3658u) */
void darwin_synaptics_init(void);      /* touchscreen=1: Synaptics TCM (feature touch-synaptics); -1 logs, posts nothing */
void darwin_ft5x06_init(void);         /* touchscreen=1: a FocalTech FT5x06-family controller on I2C (feature touch-ft5x06) */
void darwin_goodix_init(void);         /* touchscreen=1: the phone's Goodix or FocalTech touch screen (feature touch-goodix) */
void darwin_touch_spi_init(void);      /* touchscreen=1: a Synaptics or a Novatek, whichever answers (feature touch-spi) */
void darwin_prof_start(void);          /* darwin_prof=NAME: a sampling profiler (osfmk/arm64/prof.c) */
void darwin_buttons_init(void);        /* buttons=1: the power and volume keys */
void darwin_rtc_init(void);            /* the PMIC's clock, read once (rtc=0: not read) */
void darwin_battery_init(void);        /* battery=1: the charger's state, which the loader shares */
void darwin_ufs_init(void);            /* ufs=2 to xnuloader: the phone's storage, read only, through the loader */
void darwin_net_init(void);            /* en0, if there is something to carry its frames: sys/board/net.h */
void darwin_display_scan_init(void);   /* display_probe=1, display_clocks=1: what the firmware left the display doing, in the log */
void darwin_adreno_init(void);         /* adreno=N: the first N steps of waking the phone's GPU */
#if DARWIN_GSI
/* the GSI (doc/gsi/gsi-internals.md): each the phone's own, through the launcher or a daemon of Android's side */
void darwin_gsi_disk_init(void);        /* /dev/gsi_NAME: the files the launcher was given as disks */
void darwin_gsi_input_init(void);       /* the touch screen and the keys */
void darwin_gsi_gpu_init(void);         /* osfmk/gsi/gsi_gpu.c: darwin-gpud's channels */
void darwin_gsi_haptic_init(void);      /* darwin-hapticd's */
void darwin_gsi_audio_init(void);       /* darwin-audiod's */
void darwin_gsi_camera_init(void);      /* darwin-camerad's */
void darwin_gsi_gnss_init(void);        /* darwin-gnssd's */
void darwin_gsi_sensors_init(void);     /* darwin-sensord's */
void darwin_gsi_wifi_init(void);        /* darwin-wifid's */
void darwin_gsi_bt_init(void);          /* darwin-btd's */
void darwin_gsi_modem_init(void);       /* darwin-modemd's */
void darwin_gsi_battery_init(void);     /* Linux's power supply class */
#endif
void darwin_backlight_init(void);      /* backlight=N: the panel's light */
void darwin_thermal_init(void);        /* thermal=N: held back when hot */
void darwin_wifi_init(void);           /* wifi=1: the phone's Wi-Fi; wifi_step=N: the first N steps of it */
void darwin_adsp_init(void);           /* adsp=1: the audio DSP started and linked; adsp_step=N: the first N steps */
void darwin_mpss_init(void);           /* modem=1: the modem started and linked; modem_step=N: the first N steps */
void darwin_audio_init(void);          /* /dev/darwin-audio */
void darwin_virtio_sound_init(void);   /* virtio_sound=1: QEMU's virtio sound device */
void darwin_speaker_init(void);        /* speaker_probe=N: a look at the speaker amplifiers */
void darwin_haptic_init(void);         /* haptic=N: the vibration motor */
void darwin_imu_init(void);            /* sensors=N: the motion sensor, the phone's orientation */
void darwin_torch_init(void);          /* torch=N: the flashlight */
void darwin_camera_init(void);         /* cam=N: the cameras */
void darwin_bt_uart_init(void);        /* bt=1: a Bluetooth controller of the WCN family on a UART */
void darwin_bt_wcn6750_init(void);     /* bt=N: a WCN6750 wired as redwood's, for bluetoothd */
void darwin_virtio_blk_init(void);     /* /dev/rvblk0: a disk image of the host (QEMU) */
void darwin_sparse_init(void);         /* /dev/rsp0: part of an image too big to hold */
void darwin_apfs_check_init(void);     /* (APFS) the checks of the file system asked for */

/* ---- stopped ---- */

void darwin_var_save_on_return(void);  /* first of all, while the system is still whole: the data volume into the flash (ufs.c) */
void darwin_adreno_stop(void);         /* the GPU kept for the system given back */
void darwin_wifi_stop(void);           /* the Wi-Fi DSP shut down, if it was started */
void darwin_adsp_stop(void);           /* ... and the audio DSP */
void darwin_mpss_stop(void);           /* ... and the modem */

/* ---- put away, in this order ---- */

void darwin_ufs_close(void);           /* before the other processors are stopped: no read of the storage in flight from here on */
void darwin_bt_uart_quiesce(void);
void darwin_ufs_quiesce(void);
void darwin_adreno_quiesce(void);
void darwin_wifi_quiesce(void);
void darwin_bt_wcn6750_quiesce(void);
void darwin_adsp_quiesce(void);
void darwin_mpss_quiesce(void);
void darwin_ddr_quiesce(void);
void darwin_haptic_quiesce(void);
void darwin_imu_quiesce(void);
void darwin_goodix_quiesce(void);
void darwin_fts_quiesce(void);
void darwin_synaptics_quiesce(void);
void darwin_ft5x06_quiesce(void);
void darwin_touch_spi_quiesce(void);
void darwin_torch_quiesce(void);
void darwin_backlight_quiesce(void);
void darwin_display_quiesce(void);
void darwin_thermal_quiesce(void);
void darwin_scmi_perf_quiesce(void);
void darwin_camera_quiesce(void);
void darwin_mic_quiesce(void);
void darwin_virtio_net_quiesce(void);
void darwin_virtio_input_quiesce(void);
void darwin_virtio_sound_quiesce(void);
void darwin_virtio_blk_quiesce(void);
__END_DECLS

#endif /* _SYS_BOARD_DRIVERS_H_ */
