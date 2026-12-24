/*
 * The virtio devices of an emulator, on its MMIO transports (the virtio specification, version 1: "Virtio Over MMIO"; Linux:
 * drivers/virtio/virtio_mmio.c, virtio_ring.c). Where the transports are is the SoC file's virtio { }. Finding a device of a kind, agreeing
 * with it and the rings its requests go through are here, once (bsd/dev/board/virtio/virtio.c); what a device does with them is its driver's
 * (bsd/dev/board/net/virtio_net.c, virtio_blk.c, virtio_input.c, virtio_sound.c).
 *
 * No interrupt is used: a driver asks its rings. Nothing here locks: one thread at a time has a ring.
 *
 *   1. darwin_virtio_find()      a transport with a device of the kind
 *   2. darwin_virtio_begin()     reset, and what it may do agreed on
 *   3. darwin_virtio_ring()      each ring it is to have
 *   4. darwin_virtio_ready()     it may read and write them from here on
 *      darwin_virtio_offer()     a chain of descriptors for it, darwin_virtio_notify() that there is one, darwin_virtio_used() one it is done with
 *   5. darwin_virtio_reset()     on the way back to the loader: it writes no more into rings and buffers whose memory is UEFI's or the next
 *                                kernel's from then on
 */
#ifndef _DARWIN_VIRTIO_H
#define _DARWIN_VIRTIO_H

#include <mach/mach_types.h>
#include <stdbool.h>
#include <stdint.h>

/* the kinds of device */
#define VIRTIO_ID_NET                   1
#define VIRTIO_ID_BLOCK                 2
#define VIRTIO_ID_INPUT                 18
#define VIRTIO_ID_SOUND                 25

struct virtio_device {
	const char *    name;           /* the driver's, before each line of the log */
	vm_offset_t     registers;
	int             slot;           /* which of the transports */
	bool            on;             /* it may read and write our memory: darwin_virtio_reset() has something to do */
	uint32_t        offered;        /* the low 32 of the features it offers */
};

/* A descriptor: a piece of memory of a request, and which of them comes next. */
struct virtio_descriptor {
	uint64_t        address;        /* physical */
	uint32_t        length;
	uint16_t        flags;
	uint16_t        next;
};
#define VIRTIO_NEXT                     1       /* the request goes on in .next */
#define VIRTIO_DEVICE_WRITES            2       /* the device writes into this piece; else it reads it */

#define VIRTIO_RING_ENTRIES             64u
#define VIRTIO_RING_BYTES               0xc00u  /* the memory one ring takes: zeroed, in one piece, its address a multiple of 16 */

struct virtio_ring {
	struct virtio_device *          device;
	uint32_t                        index;          /* which of the device's queues */
	struct virtio_descriptor *      descriptors;    /* VIRTIO_RING_ENTRIES of them, the driver's to fill */
	struct virtio_offered *         offered;
	struct virtio_returned *        returned;
	uint16_t                        seen;           /* how far the returned ones have been read */
};

/* The next transport from .slot on with a device of KIND that speaks version 1 of the protocol; false: none. The log says why one is not. */
extern bool darwin_virtio_find(struct virtio_device *device, uint32_t kind);
/* Reset, and of the low 32 features it offers those in WANTED taken. False: it refuses, which the log says. */
extern bool darwin_virtio_begin(struct virtio_device *device, uint32_t wanted);
/* Its queue INDEX given the ring at MEMORY, VIRTIO_RING_BYTES of it. False: it has no such queue, or a smaller one. */
extern bool darwin_virtio_ring(struct virtio_device *device, struct virtio_ring *ring, uint32_t index, vm_offset_t memory);
/* All rings are there: it may begin. */
extern void darwin_virtio_ready(struct virtio_device *device);
/* The chain that starts at descriptor FIRST is the device's, from the next darwin_virtio_notify() at the latest. */
extern void darwin_virtio_offer(struct virtio_ring *ring, uint16_t first);
extern void darwin_virtio_notify(struct virtio_ring *ring);
/*
 * One it is done with: the chain's first descriptor, and how many bytes it has written. What it wrote can be read. False: none.
 * FIRST is the device's word: below VIRTIO_RING_ENTRIES, or the entry has been left out, but perhaps none of those offered, or one twice.
 */
extern bool darwin_virtio_used(struct virtio_ring *ring, uint16_t *first, uint32_t *length);
/* A word or a byte of its own configuration. */
extern uint32_t darwin_virtio_config(const struct virtio_device *device, uint32_t offset);
extern uint8_t darwin_virtio_config8(const struct virtio_device *device, uint32_t offset);
/* It forgets the rings. Nothing is waited for; may be called from where nothing may sleep. */
extern void darwin_virtio_reset(struct virtio_device *device);

/*
 * Whether a driver of these devices is to start: its boot argument (virtio_net=1) given, and the board one of an emulator's. If only the
 * latter is wrong the log says so, after NAME.
 */
extern bool darwin_virtio_wanted(const char *argument, const char *name);

#endif /* _DARWIN_VIRTIO_H */
