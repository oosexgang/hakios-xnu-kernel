/*
 * Darwin GSI: between the parts of osfmk/gsi (doc/gsi/gsi-internals.md).
 */
#ifndef _GSI_CPU_H_
#define _GSI_CPU_H_

#include <stdint.h>

/* what can be pending on a processor (cpu_data's gsi_pending) */
#define GSI_IRQ_TIMER   0x1     /* the decrementer's deadline passed */
#define GSI_IRQ_IPI     0x2     /* another processor signalled this one (cpu_signal()) */
#define GSI_IRQ_INPUT   0x4     /* the phone's touch screen or keys said something (bsd/dev/gsi/gsi_input.c) */
#define GSI_IRQ_GPU     0x8     /* gpud answered on a channel a thread sleeps on (gsi_gpu.c) */
#define GSI_IRQ_WIFI    0x10    /* darwin-wifid said something, or frames arrived (bsd/dev/gsi/gsi_wifi.c) */
#define GSI_IRQ_BT      0x20    /* darwin-btd said something: a packet of the controller's, or its HELLO (bsd/dev/gsi/gsi_bt.c) */
#define GSI_IRQ_MODEM   0x40    /* darwin-modemd or cellular packet socket updated (bsd/dev/gsi/gsi_modem.c) */

struct arm_saved_state;
struct cpu_data;

uint64_t gsi_timebase(void);
boolean_t gsi_masked(void);
void gsi_cpu_raise(struct cpu_data *cdp, uint32_t bits);
void gsi_input_irq(void);               /* bsd/dev/gsi/gsi_input.c */
void gsi_gpu_irq(void);                 /* gsi_gpu.c */
void gsi_wifi_irq(void);                /* bsd/dev/gsi/gsi_wifi.c */
void gsi_bt_irq(void);                  /* bsd/dev/gsi/gsi_bt.c */
void gsi_modem_irq(void);               /* bsd/dev/gsi/gsi_modem.c */
void gsi_cpu_raise_master(uint32_t bits);
void gsi_take_interrupts(struct arm_saved_state *from);

/* a thread of the launcher's process, on stack (the top), running fn(arg): its tid, or -errno (gsi_gate.s) */
long gsi_clone_thread(void *stack, void (*fn)(void *), void *arg);

#endif /* _GSI_CPU_H_ */
