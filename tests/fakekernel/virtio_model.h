/*
 * An emulator's virtio-mmio transports with one device, for the tests of its drivers (bsd/dev/board/core/virtio*.c): the registers as the
 * specification has them, and the rings read and written as the device does, from the addresses the driver gave. What the device does with a
 * request is the test's: model_take() a chain, model_piece() its pieces, model_return() it; model_notified() is called at each bell.
 *
 * Whatever a driver may not do -- a ring used before the device was told to begin, an address in no ring, a register that is none -- is
 * counted in model_faults and said.
 *
 * Include after fakekernel.h and before the driver. The test gives a board with virtio { }: "qemu-virt" of tests/devices.
 */
#ifndef VIRTIO_MODEL_H
#define VIRTIO_MODEL_H

#include <stdlib.h>

#define MODEL_BUS       0x0a000000ul            /* (the SoC file's) */
#define MODEL_SLOTS     32
#define MODEL_RING      64

struct model_descriptor { uint64_t address; uint32_t length; uint16_t flags, next; };
static struct {
	uint32_t number, ready;
	uint64_t descriptors, driver, device;
	uint16_t taken, returned;               /* how many of the offered have been read, how many given back */
	unsigned bells;
} model_queues[4];
static struct {
	uint32_t kind, version, features, number_max, slot;
	uint32_t config[64];
	bool refuse;                            /* the features are not to its liking */
	/* what the driver has said */
	uint32_t status, taken_features[2], features_sel, queue_sel, resets;
} model = { .version = 2, .number_max = 256, .slot = 3 };
static unsigned model_faults;
static void model_notified(uint32_t queue);

#define MODEL_FAULT(...) do { model_faults++; fprintf(stderr, "virtio model: " __VA_ARGS__); fprintf(stderr, "\n"); } while (0)

uint32_t
darwin_test_rd(vm_offset_t address)
{
	const uint32_t slot = (uint32_t)((address - MODEL_BUS) / 0x200), offset = (uint32_t)((address - MODEL_BUS) % 0x200);

	if (address < MODEL_BUS || slot >= MODEL_SLOTS || (offset & 3)) {
		MODEL_FAULT("read at %#lx", (unsigned long)address);
		return 0;
	}
	if (slot != model.slot || model.kind == 0) {
		return offset == 0 ? 0x74726976 : offset == 4 ? 2 : 0;         /* a transport with nothing on it */
	}
	switch (offset) {
	case 0x000: return 0x74726976;
	case 0x004: return model.version;
	case 0x008: return model.kind;
	case 0x010: return model.features_sel == 0 ? model.features : 1;
	case 0x034: return model.queue_sel < 4 ? model.number_max : 0;
	case 0x070: return model.status;
	}
	if (offset >= 0x100) {
		return model.config[(offset - 0x100) / 4];
	}
	MODEL_FAULT("read of register %#x", offset);
	return 0;
}

void
darwin_test_wr(vm_offset_t address, uint32_t value)
{
	const uint32_t slot = (uint32_t)((address - MODEL_BUS) / 0x200), offset = (uint32_t)((address - MODEL_BUS) % 0x200);
	const uint32_t q = model.queue_sel;

	if (address < MODEL_BUS || slot != model.slot || (offset & 3)) {
		MODEL_FAULT("write of %#x at %#lx", value, (unsigned long)address);
		return;
	}
	switch (offset) {
	case 0x014: model.features_sel = value; return;
	case 0x020: model.taken_features[model.features_sel & 1] = value; return;
	case 0x024: model.features_sel = value; return;
	case 0x030: model.queue_sel = value; return;
	case 0x050:
		if (value >= 4 || !model_queues[value].ready || !(model.status & 4)) {
			MODEL_FAULT("queue %u notified, which is not ready", value);
			return;
		}
		model_queues[value].bells++;
		model_notified(value);
		return;
	case 0x070:
		if (value == 0) {
			model.resets++;
			memset(model_queues, 0, sizeof(model_queues));
		} else if ((value & model.status) != model.status && !(value & 128)) {
			MODEL_FAULT("status %#x after %#x: a bit taken back", value, model.status);
		}
		model.status = model.refuse ? value & ~8u : value;
		return;
	}
	if (q < 4 && !model_queues[q].ready) {
		switch (offset) {
		case 0x038: model_queues[q].number = value; return;
		case 0x044: model_queues[q].ready = value; return;
		case 0x080: model_queues[q].descriptors = value; return;
		case 0x084: model_queues[q].descriptors |= (uint64_t)value << 32; return;
		case 0x090: model_queues[q].driver = value; return;
		case 0x094: model_queues[q].driver |= (uint64_t)value << 32; return;
		case 0x0a0: model_queues[q].device = value; return;
		case 0x0a4: model_queues[q].device |= (uint64_t)value << 32; return;
		}
	}
	MODEL_FAULT("write of %#x to register %#x (queue %u)", value, offset, q);
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
uint64_t kvtophys(vm_offset_t va) { return va; }

/* the next chain the driver has offered in a queue: its first descriptor. False: none */
static bool __attribute__((unused))
model_take(uint32_t q, uint16_t *first)
{
	const uint16_t *offered = (const uint16_t *)model_queues[q].driver;

	if (!(model.status & 4) || !model_queues[q].ready || offered == NULL ||
	    __atomic_load_n(&offered[1], __ATOMIC_ACQUIRE) == model_queues[q].taken) {
		return false;
	}
	*first = offered[2 + model_queues[q].taken++ % model_queues[q].number];
	if (*first >= model_queues[q].number) {
		MODEL_FAULT("queue %u offers descriptor %u", q, *first);
		return false;
	}
	return true;
}

/* a descriptor of that queue */
static struct model_descriptor *__attribute__((unused))
model_piece(uint32_t q, uint16_t at)
{
	return (struct model_descriptor *)model_queues[q].descriptors + at % model_queues[q].number;
}

/* a chain given back, so many bytes written into it */
static void __attribute__((unused))
model_return(uint32_t q, uint32_t first, uint32_t length)
{
	uint16_t *returned = (uint16_t *)model_queues[q].device;
	uint32_t *entry = (uint32_t *)(returned + 2) + 2 * (model_queues[q].returned % model_queues[q].number);

	entry[0] = first;
	entry[1] = length;
	__atomic_store_n(&returned[1], ++model_queues[q].returned, __ATOMIC_RELEASE);
}

#endif /* VIRTIO_MODEL_H */
