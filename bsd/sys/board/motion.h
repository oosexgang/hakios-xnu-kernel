/*
 * The sensors' hub on the audio DSP, inside the kernel: who brings it up and takes it down (bsd/dev/board/sensors/ssc.c, fastrpc.c). The samples as
 * programs read them: sys/board/uapi/motion.h.
 */
#ifndef _SYS_BOARD_MOTION_H_
#define _SYS_BOARD_MOTION_H_

#include <stdbool.h>
#include <stdint.h>
#include <sys/board/uapi/motion.h>

/*
 * A source of samples other than the sensor hub (bsd/dev/board/ssc.c), which kern.darwin.motion and its kin then also
 * serve: the GSI's, Android's Sensors HAL through darwin-sensord (bsd/dev/gsi/gsi_sensors.c). found(): the source has
 * sensor s (DARWIN_MOTION_*), at rate_bits (Hz, float bits; 0 on change); streaming(): whether s now streams;
 * input(): a sample, in Android's frame and units as the hub's are (float bits; the proximity sensor's near as 1 and
 * far as 0, then its reading). wanted(): the sensors that are to stream now -- what Darwin's users want
 * (kern.darwin.sensors_wanted), the accelerometer and the light left out while the display is dark if they said
 * DARWIN_MOTION_LIT_ONLY.
 */
void darwin_motion_found(unsigned s, uint32_t rate_bits);
void darwin_motion_streaming(unsigned s, bool on);
void darwin_motion_input(unsigned s, const uint32_t v[3], int32_t accuracy);
uint32_t darwin_motion_wanted(void);

struct darwin_qrtr_ops;
/* The audio DSP is up and linked: with boot-arg sensors=1, the sensors are asked for over its router. */
void darwin_ssc_dsp_up(const struct darwin_qrtr_ops *transport);
/* Before the DSP goes: the streams stopped and the port given back. */
void darwin_ssc_dsp_down(void);
/* The sensors' domain on the audio DSP served its files over FastRPC (bsd/dev/board/soc/fastrpc.c, boot-arg sensors=1). */
void darwin_fastrpc_dsp_up(void);
void darwin_fastrpc_dsp_down(void);
void darwin_fastrpc_input(const uint8_t *data, uint32_t length);        /* a message on its channel (the link's thread) */
/* Its channel, "fastrpcglink-apps-dsp" (bsd/dev/board/soc/adsp.c). */
bool darwin_adsp_fastrpc_open(void);
int darwin_adsp_fastrpc_send(const void *message, uint32_t length);

#endif /* _SYS_BOARD_MOTION_H_ */
