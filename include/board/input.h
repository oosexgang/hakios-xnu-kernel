/*
 * /dev/darwin-touch: touch samples on their way from whoever produces them to the
 * program that turns them into HID events for the window server.
 *
 * Darwin expects touches from Apple's multitouch driver through IOHIDFamily; neither exists
 * here. Instead a producer -- a kernel driver for a real touch controller or for an emulated
 * pointer, or a user program replaying a script -- posts samples, and code of ours running
 * inside backboardd reads them and synthesizes the events. Both sides use the same record.
 *
 *   write(): one or more records (time is ignored; the kernel stamps them)
 *   read():  blocks until there is at least one record, returns as many whole ones as fit
 */
#ifndef _SYS_DARWIN_INPUT_H_
#define _SYS_DARWIN_INPUT_H_

#include <stdint.h>

#define DARWIN_TOUCH_DEVICE    "/dev/darwin-touch"

#define DARWIN_TOUCH_DOWN      1       /* a finger has landed */
#define DARWIN_TOUCH_MOVE      2
#define DARWIN_TOUCH_UP        3       /* it has lifted (x, y: where it was last) */
#define DARWIN_BUTTON_DOWN     4       /* a hardware button; `finger` says which (DARWIN_BUTTON_*), x and y are 0 */
#define DARWIN_BUTTON_UP       5

#define DARWIN_BUTTON_LOCK     1       /* the side button */
#define DARWIN_BUTTON_VOLUME_UP 2
#define DARWIN_BUTTON_VOLUME_DOWN 3
#define DARWIN_BUTTON_HOME     4

struct darwin_touch {
	uint64_t time;                  /* mach_absolute_time() when the sample was posted */
	uint32_t type;                  /* DARWIN_TOUCH_* or DARWIN_BUTTON_DOWN/UP */
	uint32_t finger;                /* which finger, from 0 (or which button) */
	uint32_t x, y;                  /* position on the display, 0 = left/top edge, 65535 = right/bottom edge */
};
/* (posted by the kernel, read by the Darwin side, built apart: its size changes in both or not at all) */
_Static_assert(sizeof(struct darwin_touch) == 24, "a touch sample is 24 bytes");

/*
 * /dev/darwin-hid: the HID devices programs make through IOHIDUserDevice (bluetoothd, for a Bluetooth keyboard, mouse or
 * game controller), from the stand-in for IOHIDResource (iokit/Kernel/MiniIOHIDResource.cpp) to backboardd
 * (bsd/dev/darwin_hid.c). read(): whole records, each a struct darwin_hid_record and its LENGTH bytes, padded to 8.
 */
#define DARWIN_HID_DEVICE      "/dev/darwin-hid"
#define DARWIN_HID_ADD         1       /* a device made: its properties as the program gave them (IOCFSerialize's XML) */
#define DARWIN_HID_REPORT      2       /* an input report of it */
#define DARWIN_HID_REMOVE      3       /* it is gone */

struct darwin_hid_record {
	uint32_t type;                  /* DARWIN_HID_* */
	uint32_t device;                /* which: a number from 1, the same from ADD to REMOVE */
	uint32_t length;                /* the bytes after this */
	uint32_t reserved;
	uint64_t time;                  /* mach_absolute_time() of the report (the program's), or when it was made */
};

#ifdef KERNEL
/* For drivers; not from interrupt context. */
void darwin_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y);
void darwin_drivers_init(void);         /* every driver started, in order: bsd_init() calls it (bsd/dev/board/drivers.c) */
void darwin_input_init(void);          /* /dev/darwin-touch */
void darwin_hid_init(void);            /* /dev/darwin-hid */
void darwin_hid_post(uint32_t type, uint32_t device, uint64_t time, const void *data, uint32_t length);
void darwin_virtio_input_init(void);   /* boot-arg virtio_input=1: QEMU's virtio pointer and keyboard */
void darwin_rpmh_lock(void);          /* APPS DRV2/TCS0 transaction; thread context only */
void darwin_rpmh_unlock(void);
void darwin_synaptics_init(void);       /* touchscreen=1: Synaptics TCM (feature touch-synaptics); -1 logs, posts nothing */
void darwin_fts_init(void);             /* touchscreen=1: FocalTech FT3658U (feature touch-ft3658u) */
void darwin_ft5x06_init(void);          /* touchscreen=1: a FocalTech FT5x06-family controller on I2C (feature touch-ft5x06) */
void darwin_ft5x06_quiesce(void);       /* its polling stopped, the chip powered off: at the run's end and on a panic's way out */
void darwin_goodix_init(void);         /* boot-arg touchscreen=1: the phone's Goodix or FocalTech touch screen */
void darwin_goodix_quiesce(void);      /* its polling stopped, the chip powered down: at the run's end and on a panic's way out */
void darwin_touch_spi_init(void);       /* touchscreen=1: a Synaptics or a Novatek touch screen, whichever answers (feature touch-spi) */
void darwin_touch_spi_quiesce(void);    /* its polling stopped, the chip powered off: at the run's end and on a panic's way out */
void darwin_touch_absent(uint32_t feature); /* the driver of that feature found no controller: the next one is tried (board/drivers.c) */
void darwin_buttons_init(void);        /* boot-arg buttons=1: the phone's power and volume keys */
void darwin_ufs_init(void);           /* ufs=2 to xnuloader: the phone's storage, read only, through the loader (ufs_shared_pa=) */
void darwin_ufs_report(const char *when); /* where reading the storage has spent its time so far */
bool darwin_ufs_dev(dev_t dev);           /* one of the storage's devices */
int darwin_ufs_read_partition(const char *name, uint64_t offset, uint8_t *dst, uint64_t len, uint64_t *bytes); /* for drivers */
void darwin_battery_init(void);        /* boot-arg battery=1: Qualcomm UEFI charger state shared by xnuloader */
/* one transfer at a time through the PMIC arbiter for this system (bsd/dev/board/buttons.c) */
void darwin_spmi_lock(void);
void darwin_spmi_unlock(void);
void darwin_net_init(void);            /* en0, if there is something to carry its frames: sys/board/net.h */
void darwin_cpufreq_init(void);        /* boot-arg cpufreq=1: the phone's processor at full speed */
void darwin_ddr_init(bool with_cpufreq); /* boot-arg ddr=: the memory's bandwidth, asked of RPMh (bsd/dev/board/ddr.c) */
void darwin_ddr_quiesce(void);         /* ... and given back on the way to the loader */
void darwin_cpuload_start(void);        /* boot-arg cpuload=MS: how busy each core is, to the loader's log (bsd/dev/board/bench.c) */
void darwin_membench(void);             /* boot-arg membench=: how fast the cores get at memory */
void darwin_adreno_init(void);         /* boot-arg adreno=N: the first N steps of waking the phone's GPU */
void darwin_adreno_quiesce(void);      /* on the way back to the loader: the GPU block stopped, out of our memory */
void darwin_adreno_stop(void);         /* before that, where the ending is no panic's: the GPU given back in order */
void darwin_adreno_minute(void);       /* once a minute: a line about how warm the GPU is, if it is in use */
void darwin_wifi_init(void);           /* boot-arg wifi=1: the phone's Wi-Fi; wifi_step=N: the first N steps of it */
void darwin_adsp_init(void);           /* boot-arg adsp=1: the phone's audio DSP started and linked; adsp_step=N: the first N steps */
void darwin_mpss_init(void);           /* boot-arg modem=1: the phone's modem started and linked; modem_step=N: the first N steps */
void darwin_wifi_stop(void);           /* where a run ends in order: the Wi-Fi DSP, if it was started, shut down */
void darwin_wifi_quiesce(void);        /* on the way back to the loader: the Wi-Fi DSP, if it still runs, shut down */
#endif

#endif /* _SYS_DARWIN_INPUT_H_ */
