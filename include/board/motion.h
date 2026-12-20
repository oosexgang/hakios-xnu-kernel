/*
 * The sensors' hub on the audio DSP, inside the kernel: who brings it up and takes it down (drivers/sensors/ssc.c, fastrpc.c). The samples as
 * programs read them: sys/board/uapi/motion.h.
 */
#ifndef _SYS_BOARD_MOTION_H_
#define _SYS_BOARD_MOTION_H_

#include <stdbool.h>
#include <stdint.h>
#include <sys/board/uapi/motion.h>

struct darwin_qrtr_ops;
/* The audio DSP is up and linked: with boot-arg sensors=1, the sensors are asked for over its router. */
void darwin_ssc_dsp_up(const struct darwin_qrtr_ops *transport);
/* Before the DSP goes: the streams stopped and the port given back. */
void darwin_ssc_dsp_down(void);
/* The sensors' domain on the audio DSP served its files over FastRPC (drivers/soc/fastrpc.c, boot-arg sensors=1). */
void darwin_fastrpc_dsp_up(void);
void darwin_fastrpc_dsp_down(void);
void darwin_fastrpc_input(const uint8_t *data, uint32_t length);        /* a message on its channel (the link's thread) */
/* Its channel, "fastrpcglink-apps-dsp" (drivers/soc/adsp.c). */
bool darwin_adsp_fastrpc_open(void);
int darwin_adsp_fastrpc_send(const void *message, uint32_t length);

#endif /* _SYS_BOARD_MOTION_H_ */
