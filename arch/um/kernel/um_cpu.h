/*
 * Darwin arch/um: between the parts of osfmk/um (Documentation/um.md).
 */
#ifndef _UM_UM_CPU_H_
#define _UM_UM_CPU_H_

#include <stdint.h>

/* what can be pending on a processor (cpu_data's um_pending) */
#define UM_IRQ_TIMER    0x1     /* the decrementer's deadline passed */
#define UM_IRQ_IPI      0x2     /* another processor signalled this one (cpu_signal()) */
#define UM_IRQ_INPUT    0x4     /* the phone's touch screen or keys said something (bsd/dev/um/um_input.c) */
#define UM_IRQ_GPU      0x8     /* gpud answered on a channel a thread sleeps on (um_gpu.c) */
#define UM_IRQ_WIFI     0x10    /* darwin-wifid said something, or frames arrived (bsd/dev/um/um_wifi.c) */
#define UM_IRQ_BT       0x20    /* darwin-btd said something: a packet of the controller's, or its HELLO (bsd/dev/um/um_bt.c) */

struct arm_saved_state;
struct cpu_data;

uint64_t um_timebase(void);
boolean_t um_masked(void);
void um_cpu_raise(struct cpu_data *cdp, uint32_t bits);
void um_input_irq(void);                /* bsd/dev/um/um_input.c */
void um_gpu_irq(void);                  /* um_gpu.c */
void um_wifi_irq(void);                 /* bsd/dev/um/um_wifi.c */
void um_bt_irq(void);                   /* bsd/dev/um/um_bt.c */
void um_cpu_raise_master(uint32_t bits);
void um_take_interrupts(struct arm_saved_state *from);

/* a thread of the launcher's process, on stack (the top), running fn(arg): its tid, or -errno (um_gate.s) */
long um_clone_thread(void *stack, void (*fn)(void *), void *arg);

#endif /* _UM_UM_CPU_H_ */
