/*
 * Darwin GSI: what the machine has, as the launcher found it and its device tree says it (tree.c), and the
 * descriptors the kernel is given by number.
 */
#ifndef _GSI_HOST_MACHINE_H_
#define _GSI_HOST_MACHINE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "input.h"
#include "gsi_boot.h"

#define GPU_CHANNEL_FD  128                     /* the kernel's ends of the GPU's channels, GSI_GPU_CHANNELS from here */
#define HAPTIC_FD       124                     /* the kernel's end of the vibration motor's socket */
#define WIFI_FD         125                     /* the kernel's end of the Wi-Fi's host's socket */
#define AUDIO_FD        126                     /* the kernel's end of the sound's host's socket */
#define CAMERA_FD       127                     /* the kernel's end of the cameras' host's socket */
#define CAMERA_MEM_FD   123                     /* the cameras' pictures (a memfd, the kernel's copy) */
#define GNSS_FD         122                     /* the kernel's end of the GNSS receiver's host's socket */
#define SENSORS_FD      121                     /* the kernel's end of the sensors' host's socket */
#define BT_FD           120                     /* the kernel's end of the Bluetooth controller's host's socket */
#define MODEM_FD        119                     /* the kernel's end of the cellular modem host's socket */

struct machine {
	uint64_t ram_size;
	unsigned ncpus;
	uint64_t timebase;              /* CNTFRQ_EL0: ticks a second */
	uint64_t rd_pa, rd_size;        /* the RAM disk (-r): /dev/md0 */
	uint64_t rd1_pa, rd1_size;      /* -R: /dev/md1 */
	struct {
		const char *name;
		uint64_t size;
		int writable;
	} disks[GSI_DISKS_MAX];         /* -d, -D */
	unsigned ndisks;
	struct input_dev inputs[8];
	int ninputs;
	uint64_t gpu_region_size;       /* the GPU's region (gpu_start()); 0: no GPU */
	uint32_t gpu_kind;              /* GSI_GPU_KIND_*: what gpud's hello said */
	int haptic_by;                  /* what plays the vibration motor (haptic_answer(): GSI_HAPTIC_BY_*); 0: nothing */
	uint32_t audio_can;             /* what the sound's host can do (audio_answer(): GSI_AUDIO_CAN_*); 0: nothing */
	bool camera_given;              /* the cameras' host runs, and the kernel has CAMERA_FD and CAMERA_MEM_FD */
	bool gnss_given;                /* the GNSS receiver's host runs, and the kernel has GNSS_FD */
	bool sensors_given;             /* the sensors' host runs, and the kernel has SENSORS_FD */
	bool bt_given;                  /* the Bluetooth controller's host runs, and the kernel has BT_FD */
	bool wifi_given;                /* darwin-wifid was started, and the kernel has its socket on WIFI_FD */
	bool modem_given;               /* darwin-modemd was started, and the kernel has its socket on MODEM_FD */
};

/*
 * Which iPhone the machine says it is (the identity's blob, NULL without one) and which unit of it (args, the boot-args,
 * or this Android's serial number); before tree_build().
 */
void tree_identity(const uint8_t *blob, uint32_t size, int nargs, char **args);
/* the device tree of machine at place, where room bytes are: how many it takes. One that does not fit ends darwin-launcher */
uint32_t tree_build(const struct machine *machine, uint8_t *place, size_t room);

#endif /* _GSI_HOST_MACHINE_H_ */
