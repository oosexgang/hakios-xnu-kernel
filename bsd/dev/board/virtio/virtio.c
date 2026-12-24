/*
 * The transport and the rings of an emulator's virtio devices (bsd/dev/board/virtio/virtio.h has what they are for and in which order).
 *
 * A device is QEMU, or whatever stands in its place: what it writes into the rings is data, and an index of its is checked before it is one.
 */
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include "board.h"
#include "kernel.h"
#include "option.h"
#include "virtio.h"
#define DARWIN_MMIO_EXACT
#include "mmio.h"

#define SLOT_BYTES              0x200           /* from one transport to the next */

/* a transport's registers */
#define MAGIC                   0x000
#define MAGIC_VALUE             0x74726976      /* "virt" */
#define VERSION                 0x004           /* 2: the modern transport; 1 is called "legacy" */
#define DEVICE_ID               0x008           /* the kind; 0: no device here */
#define DEVICE_FEATURES         0x010
#define DEVICE_FEATURES_SEL     0x014
#define DRIVER_FEATURES         0x020
#define DRIVER_FEATURES_SEL     0x024
#define QUEUE_SEL               0x030
#define QUEUE_NUM_MAX           0x034
#define QUEUE_NUM               0x038
#define QUEUE_READY             0x044
#define QUEUE_NOTIFY            0x050
#define STATUS                  0x070
#define QUEUE_DESC              0x080
#define QUEUE_DRIVER            0x090
#define QUEUE_DEVICE            0x0a0
#define CONFIG                  0x100           /* the device's own configuration */

/* STATUS: how far the driver has come */
#define ACKNOWLEDGE             1u
#define DRIVER                  2u
#define DRIVER_OK               4u
#define FEATURES_OK             8u
#define FAILED                  128u

#define VERSION_1               1u              /* of the features' second word, bit 32: the protocol as it is here */
#define NO_INTERRUPT            1u              /* .flags of the offered ones: it need not raise one */

struct virtio_offered {
	uint16_t flags;
	uint16_t index;                         /* how many have ever been offered */
	uint16_t entry[VIRTIO_RING_ENTRIES];
};
struct virtio_returned {
	uint16_t flags;
	uint16_t index;                         /* how many have ever come back */
	struct {
		uint32_t first;
		uint32_t length;
	} entry[VIRTIO_RING_ENTRIES];
};

/* where the three parts are in a ring's memory */
#define AT_DESCRIPTORS          0x000
#define AT_OFFERED              0x400
#define AT_RETURNED             0x800
_Static_assert(sizeof(struct virtio_descriptor) == 16 && VIRTIO_RING_ENTRIES * 16 <= AT_OFFERED, "the descriptors fit");
_Static_assert(AT_OFFERED + sizeof(struct virtio_offered) + 2 <= AT_RETURNED, "the offered ones fit, and the word the protocol has after them");
_Static_assert(AT_RETURNED + sizeof(struct virtio_returned) + 2 <= VIRTIO_RING_BYTES, "and so do the returned ones");

static uint32_t
reg(const struct virtio_device *device, uint32_t offset)
{
	return rd(device->registers + offset);
}

static void
set_reg(const struct virtio_device *device, uint32_t offset, uint32_t value)
{
	wr(device->registers + offset, value);
}

static void
set_address(const struct virtio_device *device, uint32_t offset, uint64_t physical)
{
	set_reg(device, offset, (uint32_t)physical);
	set_reg(device, offset + 4, (uint32_t)(physical >> 32));
}

bool
darwin_virtio_wanted(const char *argument, const char *name)
{
	if (!darwin_boot_option(argument)) {
		return false;
	}
	if (!darwin_board_has(DARWIN_HAS_VIRTIO)) {
		printf("%s: disabled: this board's board.dts lists no \"virtio\" (an emulator's MMIO transport)\n", name);
		return false;
	}
	return true;
}

bool
darwin_virtio_find(struct virtio_device *device, uint32_t kind)
{
	const struct darwin_board *board = darwin_board();
	const int slots = board != NULL ? (int)board->virtio.transports : 0;
	static vm_offset_t bus;

	if (slots == 0 || (bus == 0 && (bus = ml_io_map(board->virtio.mmio, (vm_size_t)slots * SLOT_BYTES)) == 0)) {
		return false;
	}
	for (; device->slot < slots; device->slot++) {
		device->registers = bus + (vm_offset_t)device->slot * SLOT_BYTES;
		if (reg(device, MAGIC) != MAGIC_VALUE || reg(device, DEVICE_ID) != kind) {
			continue;
		}
		if (reg(device, VERSION) == 2) {
			return true;
		}
		printf("%s: slot %d is a legacy transport; start QEMU with -global virtio-mmio.force-legacy=false\n", device->name, device->slot);
	}
	return false;
}

bool
darwin_virtio_begin(struct virtio_device *device, uint32_t wanted)
{
	set_reg(device, STATUS, 0);
	set_reg(device, STATUS, ACKNOWLEDGE);
	set_reg(device, STATUS, ACKNOWLEDGE | DRIVER);
	set_reg(device, DEVICE_FEATURES_SEL, 0);
	device->offered = reg(device, DEVICE_FEATURES);
	set_reg(device, DRIVER_FEATURES_SEL, 0);
	set_reg(device, DRIVER_FEATURES, device->offered & wanted);
	set_reg(device, DRIVER_FEATURES_SEL, 1);
	set_reg(device, DRIVER_FEATURES, VERSION_1);
	set_reg(device, STATUS, ACKNOWLEDGE | DRIVER | FEATURES_OK);
	if (!(reg(device, STATUS) & FEATURES_OK)) {
		printf("%s: slot %d: features refused (the device offers %#x)\n", device->name, device->slot, device->offered);
		set_reg(device, STATUS, FAILED);
		return false;
	}
	return true;
}

bool
darwin_virtio_ring(struct virtio_device *device, struct virtio_ring *ring, uint32_t index, vm_offset_t memory)
{
	const uint64_t physical = kvtophys(memory);

	set_reg(device, QUEUE_SEL, index);
	if (reg(device, QUEUE_NUM_MAX) < VIRTIO_RING_ENTRIES) {
		printf("%s: slot %d: its queue %u holds only %u\n", device->name, device->slot, index, reg(device, QUEUE_NUM_MAX));
		return false;
	}
	*ring = (struct virtio_ring){
		.device = device, .index = index, .descriptors = (struct virtio_descriptor *)(memory + AT_DESCRIPTORS),
		.offered = (struct virtio_offered *)(memory + AT_OFFERED), .returned = (struct virtio_returned *)(memory + AT_RETURNED),
	};
	ring->offered->flags = NO_INTERRUPT;
	set_reg(device, QUEUE_NUM, VIRTIO_RING_ENTRIES);
	set_address(device, QUEUE_DESC, physical + AT_DESCRIPTORS);
	set_address(device, QUEUE_DRIVER, physical + AT_OFFERED);
	set_address(device, QUEUE_DEVICE, physical + AT_RETURNED);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	set_reg(device, QUEUE_READY, 1);
	return true;
}

void
darwin_virtio_ready(struct virtio_device *device)
{
	device->on = true;
	set_reg(device, STATUS, ACKNOWLEDGE | DRIVER | FEATURES_OK | DRIVER_OK);
}

void
darwin_virtio_offer(struct virtio_ring *ring, uint16_t first)
{
	ring->offered->entry[ring->offered->index % VIRTIO_RING_ENTRIES] = first;
	/* (the entry, and the descriptors and what they lead to, before the count that says they are there) */
	__atomic_store_n(&ring->offered->index, (uint16_t)(ring->offered->index + 1), __ATOMIC_RELEASE);
}

void
darwin_virtio_notify(struct virtio_ring *ring)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);        /* (the count before the bell) */
	set_reg(ring->device, QUEUE_NOTIFY, ring->index);
}

bool
darwin_virtio_used(struct virtio_ring *ring, uint16_t *first, uint32_t *length)
{
	/* (what the device wrote before it moved the count is read after the count is: an acquire, for an ARM would serve it earlier) */
	while (ring->seen != __atomic_load_n(&ring->returned->index, __ATOMIC_ACQUIRE)) {
		const unsigned at = ring->seen++ % VIRTIO_RING_ENTRIES;
		const uint32_t chain = *(volatile uint32_t *)&ring->returned->entry[at].first;

		if (chain >= VIRTIO_RING_ENTRIES) {
			printf("%s: the device is done with request %u, and there are %u: left out\n", ring->device->name, chain,
			    VIRTIO_RING_ENTRIES);
			continue;
		}
		*first = (uint16_t)chain;
		*length = ring->returned->entry[at].length;
		return true;
	}
	return false;
}

uint32_t
darwin_virtio_config(const struct virtio_device *device, uint32_t offset)
{
	return reg(device, CONFIG + offset);
}

uint8_t
darwin_virtio_config8(const struct virtio_device *device, uint32_t offset)
{
#if defined(DARWIN_MMIO_TEST)
	return (uint8_t)(reg(device, CONFIG + (offset & ~3u)) >> 8 * (offset & 3));
#else
	return *(volatile uint8_t *)(device->registers + CONFIG + offset);
#endif
}

void
darwin_virtio_reset(struct virtio_device *device)
{
	if (device->on) {
		set_reg(device, STATUS, 0);
		device->on = false;
	}
}
