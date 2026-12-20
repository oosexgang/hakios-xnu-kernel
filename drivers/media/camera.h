/*
 * What the files of the camera's driver share (camera.c says what it does, and the limits it keeps to): the sensor being worked on, the
 * log, and each file's part that the others use.
 */
#ifndef DARWIN_CAMERA_H
#define DARWIN_CAMERA_H

#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <sys/board/loader.h>
#include <sys/board/drivers.h>
#include <sys/board/audio.h>
#include <sys/board/uapi/camera.h>

#include "firmware.h"
#include "kernel.h"
#include "smmu_space.h"
#include "camera_regs.h"
#include "cache.h"
#include "board.h"
#include "log.h"

extern uint32_t camera_level;           /* boot-arg cam: how far to go (camera.c's first page) */
extern bool camera_broken;              /* something did not do as it should have: nothing more is written in this run */
extern bool camera_leaving;             /* the run is ending, or panicking: no lock is taken and nothing sleeps */

DARWIN_DEFINE_SAY(!camera_leaving && ml_get_interrupts_enabled())

#include "mmio.h"
#include "time.h"

#define wait_ms(ms)             darwin_wait_ms((ms), camera_leaving)   /* (spun on the way out) */

/* says why, once, and from then on only what switches off is written */
void camera_give_up(const char *why);

/* a pin's two registers, and the four things done with them */
extern vm_offset_t camera_tlmm;
#define DARWIN_TLMM             camera_tlmm
#include "tlmm.h"

#endif /* DARWIN_CAMERA_H */
