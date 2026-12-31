/*
 * Darwin GSI: the processes that have the phone's devices for the kernel (hosts.c). Each is started with its end of a
 * socket and is as if it were not there where it cannot be; what there is of them goes into the machine, and its device
 * tree.
 */
#ifndef _GSI_HOST_HOSTS_H_
#define _GSI_HOST_HOSTS_H_

#include <stdbool.h>
#include <stdint.h>

#include "machine.h"

/*
 * darwin-gpud started with the machine's memory, and waited for: sfshow is the socket to darwin-sfshow, the layer on
 * SurfaceFlinger, or -1; scanout, whether there is the display's memory
 */
void gpu_start(struct machine *machine, const char *gpud, uint32_t width, uint32_t height, int scanout, int sfshow);

/* the vibration motor's, the sound's and the cameras': started, to look for their devices while the GPU's starts, and then
 * asked: the kernel is given the socket (and the pictures' memory) of one that has any */
void haptic_start(const char *hapticd);
void haptic_answer(struct machine *machine);
void audio_start(const char *audiod);
void audio_answer(struct machine *machine);
void camera_start(const char *camerad);
void camera_answer(struct machine *machine);

/* the Wi-Fi's: the kernel is given the socket at once. The radio takes seconds to come up, and darwin-wifid tells the
 * kernel itself when it has (GSI_WIFI_READY), or that there is none */
void wifi_start(struct machine *machine, const char *wifid);

/* the cellular modem's: the kernel is given the socket at once and receives GSI_MODEM_READY / GSI_MODEM_STATE */
void modem_start(struct machine *machine, const char *modemd);

/* a host in Java -- darwin-gnssd, darwin-sensord, darwin-btd -- run by app_process with CLASSPATH its dex, as root (the
 * HALs' callbacks come to it through binder and hwbinder). The kernel is given the socket at once too, on kernel_fd:
 * what the host found, it says later (its HELLO). false: it could not be started */
bool java_start(const char *what, const char *dex, const char *class_name, int kernel_fd);

#endif /* _GSI_HOST_HOSTS_H_ */
