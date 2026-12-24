/*
 * Darwin GSI: a fault in the launcher's process, reported (fault.c).
 */
#ifndef _GSI_HOST_FAULT_H_
#define _GSI_HOST_FAULT_H_

#include <signal.h>
#include <stdint.h>

#include "image.h"

/* the image's symbols, for the report: its addresses are named from lo to hi (the static region) */
void fault_symbols(const struct kernel_image *image, uint64_t lo, uint64_t hi);
/* the signals of a fault taken from here on, until the kernel takes them itself */
void fault_catch(void);
/* the report, and the end of the process (gsi_boot's fault_report: the kernel calls it too) */
void fault_report(int sig, siginfo_t *si, void *ctx);

#endif /* _GSI_HOST_FAULT_H_ */
