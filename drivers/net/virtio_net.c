/*
 * QEMU's virtio network device as the link behind en0 (see sys/board/net.h for what a link is).
 *
 * "-device virtio-net-device" on the virt machine's virtio-mmio bus, which must be the current
 * one, not "legacy" (-global virtio-mmio.force-legacy=false), with any "-netdev" behind it;
 * qemu/run-darwin.sh does that with QEMU_NET=1. Only with boot-arg virtio_net=1: the bus address is
 * QEMU's and means nothing on the phone.
 *
 * Nothing of what the device offers is taken (no checksums or segmentation left to it, no
 * merged receive buffers): a 12-byte header nobody reads, then the frame, one buffer each.
 * No interrupt is used; the interface's thread asks (virtio_poll()).
 */
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <net/ethernet.h>
#include <pexpert/pexpert.h>
#include <sys/kpi_mbuf.h>
#include <sys/board/drivers.h>
#include <sys/board/net.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "kernel.h"
#include "virtio.h"

#define VIRTIO_NET_F_MAC        (1u << 5)       /* the device has an address of its own */

#define QUEUE_RECEIVE           0
#define QUEUE_TRANSMIT          1
#define BUFFERS                 VIRTIO_RING_ENTRIES     /* each way, one for a descriptor */
#define BUFFER_SIZE             2048            /* a buffer never crosses a page: one address will do for it */

/* before every frame, either way; nothing of it is used (no checksum or segmentation is left to the device) */
struct virtio_net_header {
	uint8_t flags, gso_type;
	uint16_t header_length, gso_size, checksum_start, checksum_offset, buffers;
};

struct queue {
	struct virtio_ring      ring;
	uint8_t *               buffers;                /* BUFFERS of BUFFER_SIZE */
	bool                    with_device[BUFFERS];   /* which of them it has */
	uint16_t                free[BUFFERS];          /* transmit: those it has not */
	unsigned                free_count;
};

static struct virtio_device device = { .name = "net" };
static struct queue receive_queue, transmit_queue;

static bool
queue_make(struct queue *q, uint32_t index, bool device_writes)
{
	vm_offset_t ring = 0, buffers = 0;

	if (kmem_alloc(kernel_map, &ring, round_page(VIRTIO_RING_BYTES), KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		return false;
	}
	if (kmem_alloc(kernel_map, &buffers, round_page(BUFFERS * BUFFER_SIZE), KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS || !darwin_virtio_ring(&device, &q->ring, index, ring)) {
		/* (the device has not been told to begin: it has seen none of this) */
		kmem_free(kernel_map, ring, round_page(VIRTIO_RING_BYTES));
		if (buffers != 0) {
			kmem_free(kernel_map, buffers, round_page(BUFFERS * BUFFER_SIZE));
		}
		return false;
	}
	q->buffers = (uint8_t *)buffers;
	for (uint16_t i = 0; i < BUFFERS; i++) {
		q->ring.descriptors[i] = (struct virtio_descriptor){ .address = kvtophys(buffers + (vm_offset_t)i * BUFFER_SIZE),
			                                             .length = BUFFER_SIZE,
			                                             .flags = device_writes ? VIRTIO_DEVICE_WRITES : 0 };
		if (device_writes) {
			q->with_device[i] = true;       /* the device gets them all, to fill */
			darwin_virtio_offer(&q->ring, i);
		} else {
			q->free[q->free_count++] = i;
		}
	}
	return true;
}

/* One of our buffers the device is done with; one it does not have is not taken back, or it would be in use twice. */
static bool
queue_took_back(struct queue *q, uint16_t *id, uint32_t *length)
{
	while (darwin_virtio_used(&q->ring, id, length)) {
		if (q->with_device[*id]) {
			q->with_device[*id] = false;
			return true;
		}
	}
	return false;
}

/* A frame to send. */
static bool
virtio_transmit(mbuf_t packet, size_t length)
{
	struct queue *q = &transmit_queue;
	uint8_t *buffer;
	uint32_t written;
	uint16_t id;

	while (queue_took_back(q, &id, &written)) {
		q->free[q->free_count++] = id;
	}
	if (q->free_count == 0 || length > BUFFER_SIZE - sizeof(struct virtio_net_header)) {
		return false;
	}
	id = q->free[q->free_count - 1];
	buffer = q->buffers + (size_t)id * BUFFER_SIZE;
	bzero(buffer, sizeof(struct virtio_net_header));
	if (mbuf_copydata(packet, 0, length, buffer + sizeof(struct virtio_net_header)) != 0) {
		return false;
	}
	q->free_count--;
	q->with_device[id] = true;
	q->ring.descriptors[id].length = (uint32_t)(sizeof(struct virtio_net_header) + length);
	darwin_virtio_offer(&q->ring, id);
	darwin_virtio_notify(&q->ring);
	return true;
}

/* Hand up what has arrived; returns how many frames that was. */
static unsigned
virtio_poll(void)
{
	struct queue *q = &receive_queue;
	unsigned frames = 0;
	uint32_t length;
	uint16_t id;

	while (queue_took_back(q, &id, &length)) {
		if (length > sizeof(struct virtio_net_header) && length <= BUFFER_SIZE) {
			darwin_net_input(q->buffers + (size_t)id * BUFFER_SIZE + sizeof(struct virtio_net_header),
			    length - sizeof(struct virtio_net_header));
		}
		q->with_device[id] = true;
		darwin_virtio_offer(&q->ring, id);
		frames++;
	}
	if (frames) {
		darwin_virtio_notify(&q->ring);
	}
	return frames;
}

static bool
virtio_net_start(uint8_t address[ETHER_ADDR_LEN])
{
	if (!darwin_virtio_find(&device, VIRTIO_ID_NET)) {
		printf("net: no virtio network device (start QEMU with -device virtio-net-device)\n");
		return false;
	}
	/* (and nothing else of what it offers) */
	if (!darwin_virtio_begin(&device, VIRTIO_NET_F_MAC) || !queue_make(&receive_queue, QUEUE_RECEIVE, true) ||
	    !queue_make(&transmit_queue, QUEUE_TRANSMIT, false)) {
		return false;
	}
	if (device.offered & VIRTIO_NET_F_MAC) {
		for (uint32_t i = 0; i < ETHER_ADDR_LEN; i++) {
			address[i] = darwin_virtio_config8(&device, i);
		}
	}
	darwin_virtio_ready(&device);
	darwin_virtio_notify(&receive_queue.ring);
	printf("net: virtio network device in slot %d (it offers features %#x)\n", device.slot, device.offered);
	return true;
}

static struct darwin_net_link virtio_link = {
	.name = "QEMU's virtio network device",
	.address = { 0x02, 'r', 'e', 'd', 'w', 'd' },   /* if the device has none: one "locally administered" */
	.up = true,
	.transmit = virtio_transmit,
	.poll = virtio_poll,
};

void
darwin_virtio_net_init(void)
{
	if (!darwin_virtio_wanted("virtio_net", "net")) {
		return;
	}
	if (!virtio_net_start(virtio_link.address) || !darwin_net_attach(&virtio_link)) {
		printf("net: no network interface\n");
	}
}

void
darwin_virtio_net_quiesce(void)
{
	darwin_virtio_reset(&device);           /* no more frames written into this kernel's buffers */
}
