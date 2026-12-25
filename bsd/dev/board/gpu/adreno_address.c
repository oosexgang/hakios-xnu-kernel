/*
 * The 3D core's addresses: handed out a buffer at a time, the pages behind them put into the core's page tables, and both taken back.
 */
#include "adreno.h"

/* ---- the 3D core's addresses, and who owns them ---- */

/*
 * There is one address space for everything the 3D core reads and writes: context 0 of the
 * GPU's SMMU, 39 bits of it, three levels of 4K pages, made by step 18 (core_space above).
 * Below GPU_ADDRESSES_START the steps put their own blocks at constants of their own -- the
 * ring at 0x01000000, the microcode at 0x01100000, the scratch page at 0x01200000, the test's
 * target at 0x10000000 -- and those are constants and not allocations: there is one of each
 * for the whole run. From GPU_ADDRESSES_START up the addresses are handed out a buffer at a
 * time by darwin_gpu_address() out of gpu_free, which is this driver's whole allocator: a
 * list of what is not in use, lowest first, first fit, coalesced when given back.
 *
 * That division of labour is Linux's msm, not an invention here. There the kernel picks an
 * address out of a drm_mm when a buffer is first asked about and keeps it in the object until
 * the object goes (msm_gem_get_iova -> get_vma_locked), and userspace only asks:
 * MSM_INFO_GET_IOVA. Mesa's freedreno does exactly that and nothing else -- fd_bo_init_common
 * sets bo->iova from msm_bo_iova(), one GEM_INFO call per buffer -- so the kernel is the
 * allocator for both of this port's consumers and neither of them fights it.
 *
 * One thing to know before anything is built on these addresses: there is one space, so an
 * address is the same memory in every program. That is what makes an argument buffer possible
 * at all -- a buffer of addresses means something wherever it is read -- and it is also why
 * one program's shader can reach another's buffers by naming an address it was never given.
 * Nothing here can check an address a shader computes; only page tables of the client's own
 * could, and there is one context for everybody (space_on() above, context 0).
 *
 * boot-arg gpu_va:
 *   0 (the default)  as it has always been. Addresses packed one allocation after another,
 *                    and VA_START/VA_SIZE not answered.
 *   1                VA_START and VA_SIZE answered, and the space's state printed with the
 *                    other GPU numbers. Not one address changes.
 *   2               ... and a granule of addresses left unmapped after every buffer, so that a
 *                    read or a write that runs off the end of one buffer falls into nothing and
 *                    the SMMU says so with the address (space_faulted()) instead of landing
 *                    silently in whatever buffer was made next. This is for argument buffers
 *                    above all: there the GPU dereferences an address that a program wrote into
 *                    memory, and a wrong address is otherwise indistinguishable from wrong data.
 *                    Every address moves, so it is not the default.
 *
 * Why VA_START and VA_SIZE are behind the arg rather than always answered: in msm they mean
 * "this space is yours to place buffers in", and msm refuses them outright to a client that
 * does not have page tables of its own (adreno_gpu.c, adreno_get_param: -EINVAL when
 * ctx->aspace == gpu->aspace). Here every client is in the one context 0, so the honest
 * default is msm's refusal; with the arg they are answered as what they are here, which is
 * the range the kernel allocates out of -- a number to size a heap or maxBufferLength against,
 * not a licence to place anything. Nothing in Mesa is affected either way: freedreno asks
 * VA_SIZE only at drm version 9 and up (FD_VERSION_VA_SIZE), and userland/arcturus/compiler/mesa/darwin-drm says 1.7.
 */
uint32_t gpu_va;                        /* boot-arg gpu_va: 0 as before, 1 describe, 2 also guard */
#define GPU_ADDRESS_GRANULE     0x10000ull      /* what one allocation is rounded up to */
static struct {
	uint64_t start, size;
} gpu_free[1024];                       /* the addresses not in use, in order */
static unsigned gpu_free_count;
const struct darwin_gpu_far *adreno_far;         /* the GPU elsewhere (darwin_gpu_elsewhere()): every call goes there */
static uint64_t gpu_far_start, gpu_far_size;
static uint64_t gpu_va_used;            /* addresses handed out and not given back */
static uint32_t gpu_va_live;            /* ... to how many buffers */
static unsigned gpu_va_holes;           /* the most entries of gpu_free ever in use at once */
static uint64_t gpu_va_lost;            /* given back, and gpu_free had no room to remember it */
static uint32_t gpu_va_refused;         /* allocations that found no run long enough */

/*
 * How many addresses a buffer of so many bytes takes. Both ends of the allocator use this, so
 * the guard is part of the allocation and not a hole left between two: a buffer given back
 * returns its guard with it and the free list coalesces exactly as it did without the arg.
 * A hole per live buffer would instead fill the 1024 entries and start losing addresses.
 */
static uint64_t
gpu_address_span(uint64_t size)
{
	uint64_t span = (size + (GPU_ADDRESS_GRANULE - 1)) & ~(GPU_ADDRESS_GRANULE - 1);

	return gpu_va >= 2 ? span + GPU_ADDRESS_GRANULE : span;
}

/* The whole range free, and the boot-arg read: before any client exists, as gpu_address_span() must not change under a live buffer. */
void
adreno_addresses_start(void)
{
	gpu_free[0].start = GPU_ADDRESSES_START;
	gpu_free[0].size = GPU_ADDRESSES_SIZE;
	gpu_free_count = 1;
	PE_parse_boot_argn("gpu_va", &gpu_va, sizeof(gpu_va));
	if (gpu_va != 0) {
		printf("adreno: the 3D core's addresses: %#llx..%#llx are the kernel's to give, %llu KB a time%s (gpu_va=%u)\n",
		    GPU_ADDRESSES_START, GPU_ADDRESSES_START + GPU_ADDRESSES_SIZE - 1, GPU_ADDRESS_GRANULE >> 10,
		    gpu_va >= 2 ? ", with that much again left unmapped after every buffer" : "", gpu_va);
	}
}

/*
 * Addresses for a buffer of so many bytes; 0: none left. The address is the buffer's from here
 * until darwin_gpu_address_free(): nothing moves a live buffer, which is what userspace is
 * promised when it asks MSM_INFO_GET_IOVA once and keeps the answer (as freedreno does).
 */
uint64_t
darwin_gpu_address(uint64_t size)
{
	/*
	 * (a size of 0, or one within a granule of 2^64, made a span of 0: an address given and not taken from the free
	 * list, given again to the next buffer, and its free later a hole of nothing that made the real one's look freed twice)
	 */
	if (size == 0 || size > UINT64_MAX - 2 * GPU_ADDRESS_GRANULE) {
		gpu_va_refused++;
		return 0;
	}
	size = gpu_address_span(size);
	for (unsigned i = 0; i < gpu_free_count; i++) {
		if (gpu_free[i].size >= size) {
			uint64_t address = gpu_free[i].start;

			gpu_free[i].start += size;
			gpu_free[i].size -= size;
			if (gpu_free[i].size == 0) {
				memmove(&gpu_free[i], &gpu_free[i + 1], (--gpu_free_count - i) * sizeof(gpu_free[0]));
			}
			gpu_va_used += size;
			gpu_va_live++;
			return address;
		}
	}
	gpu_va_refused++;
	return 0;
}

uint64_t
darwin_gpu_fixed(uint64_t phys, uint64_t size)
{
	return adreno_far != NULL && adreno_far->fixed != NULL ? adreno_far->fixed(phys, size) : 0;
}

/* (the GPU elsewhere: an address not out of the range given here is one of memory it has for good, darwin_gpu_fixed()) */
static bool
gpu_far_fixed(uint64_t address)
{
	return adreno_far != NULL && (address < gpu_far_start || address - gpu_far_start >= gpu_far_size);
}

/* VA_START and VA_SIZE of the GPU elsewhere, by boot-arg gpu_va as here; false: not answered */
bool
adreno_far_range(bool start, uint64_t *value)
{
	if (gpu_va == 0) {
		return false;
	}
	*value = start ? gpu_far_start : gpu_far_size;
	return true;
}

/*
 * The GPU elsewhere (sys/board/gpu.h): from here on every darwin_gpu_* asks FAR, the addresses excepted, which are given
 * out of START..START + SIZE; then DarwinGPU is started, as darwin_adreno_init() starts it on a phone.
 */
void
darwin_gpu_elsewhere(const struct darwin_gpu_far *far, uint64_t start, uint64_t size)
{
	gpu_free[0].start = start;
	gpu_free[0].size = size;
	gpu_free_count = 1;
	gpu_far_start = start;
	gpu_far_size = size;
	PE_parse_boot_argn("gpu_log", &gpu_log, sizeof(gpu_log));
	PE_parse_boot_argn("gpu_va", &gpu_va, sizeof(gpu_va));
	adreno_far = far;
	DarwinGPUStart();
}

void
darwin_gpu_address_free(uint64_t address, uint64_t size)
{
	unsigned at;

	if (gpu_far_fixed(address)) {
		return;
	}
	size = gpu_address_span(size);
	for (at = 0; at < gpu_free_count && gpu_free[at].start < address; at++) {
	}
	/* a range that overlaps one that is free already was given back twice: leave the list as it is, instead of merging it into nonsense */
	if ((at > 0 && gpu_free[at - 1].start + gpu_free[at - 1].size > address) ||
	    (at < gpu_free_count && address + size > gpu_free[at].start)) {
		printf("adreno: the addresses %#llx (%#llx bytes) are free already: not given back again\n", address, size);
		return;
	}
	gpu_va_used -= size;
	gpu_va_live--;
	if (at > 0 && gpu_free[at - 1].start + gpu_free[at - 1].size == address) {
		gpu_free[at - 1].size += size;
		if (at < gpu_free_count && address + size == gpu_free[at].start) {
			gpu_free[at - 1].size += gpu_free[at].size;
			memmove(&gpu_free[at], &gpu_free[at + 1], (--gpu_free_count - at) * sizeof(gpu_free[0]));
		}
	} else if (at < gpu_free_count && address + size == gpu_free[at].start) {
		gpu_free[at].start = address;
		gpu_free[at].size += size;
	} else if (gpu_free_count < sizeof(gpu_free) / sizeof(gpu_free[0])) {
		memmove(&gpu_free[at + 1], &gpu_free[at], (gpu_free_count++ - at) * sizeof(gpu_free[0]));
		gpu_free[at].start = address;
		gpu_free[at].size = size;
	} else {
		/*
		 * These addresses are lost: there is no room to remember the hole, and handing
		 * them out again without remembering would hand out somebody's live buffer. It
		 * is counted rather than passed over in silence, because a program that makes
		 * and frees buffers in an order that leaves 1024 holes loses address space
		 * steadily and nothing else would say so.
		 */
		gpu_va_lost += size;
	}
	if (gpu_free_count > gpu_va_holes) {
		gpu_va_holes = gpu_free_count;
	}
}

/*
 * What the 3D core's address space holds, for whoever prints the GPU's numbers (gpu_va=1).
 * `largest` is the longest run of addresses still free -- what the biggest buffer that can
 * still be made is bounded by -- and `most` is the most holes there have ever been at once,
 * which is the distance to the one way this allocator fails: at 1024 it starts losing them.
 */
void
darwin_gpu_space(uint64_t *used, uint32_t *live, uint64_t *largest, unsigned *holes, unsigned *most, uint64_t *lost,
    uint32_t *refused)
{
	*largest = 0;
	for (unsigned i = 0; i < gpu_free_count; i++) {
		if (gpu_free[i].size > *largest) {
			*largest = gpu_free[i].size;
		}
	}
	*used = gpu_va_used;
	*live = gpu_va_live;
	*holes = gpu_free_count;
	*most = gpu_va_holes;
	*lost = gpu_va_lost;
	*refused = gpu_va_refused;
}

/*
 * One 4K page of ours at an address of the 3D core's; after the last of a buffer's, darwin_gpu_mapped(). A page the
 * kernel does not manage (not memory it hands out: a carve-out, or a device's registers) is said, the first few of a
 * run: a 3D core writing where no memory answers would stop the bus behind it, every core of the SoC with it.
 */
static unsigned gpu_unmanaged_said;

bool
darwin_gpu_map(uint64_t address, uint64_t phys, bool read_only)
{
	if (adreno_far != NULL) {
		return adreno_far->map(address, phys, read_only);
	}
	if (gpu_unmanaged_said < 8 && !pmap_valid_page((ppnum_t)(phys >> PAGE_SHIFT))) {
		gpu_unmanaged_said++;
		printf("adreno: gpu: %#llx mapped to %#llx%s, a page the kernel does not manage\n", address, phys,
		    read_only ? " (read only)" : "");
	}
	return adreno_space_map(&adreno_core_space, address, phys, PTE_CORE | (read_only ? PTE_READ_ONLY : 0));
}

bool
darwin_gpu_mapped(void)
{
	if (adreno_far != NULL) {
		return adreno_far->mapped();
	}
	adreno_space_commit(&adreno_core_space);
	return true;
}

bool
darwin_gpu_unmap(uint64_t address, uint64_t size)
{
	uint32_t context;

	if (gpu_far_fixed(address)) {
		return true;
	}
	if (adreno_far != NULL) {
		return adreno_far->unmap(address, size);
	}
	context = adreno_smmu_context(&adreno_core_space);
	for (uint64_t offset = 0; offset < size; offset += 4096) {
		adreno_space_map(&adreno_core_space, address + offset, 0, 0);
	}
	adreno_space_commit(&adreno_core_space);
	if (!adreno_is.kept) {
		return true;            /* (the GPU given back: its SMMU context is off, and its registers not to be touched) */
	}
	wr(adreno_smmu.base + context + SMMU_CB_TLBIASID, adreno_core_space.context);
	wr(adreno_smmu.base + context + SMMU_CB_TLBSYNC, 1);
	/* (the pages go back to the system once this returns: what the TLB held of them is gone first, 10 ms at most) */
	for (int i = 0; i < 1000 && (rd(adreno_smmu.base + context + SMMU_CB_TLBSTATUS) & 1); i++) {
		spin_us(10);
	}
	if (rd(adreno_smmu.base + context + SMMU_CB_TLBSTATUS) & 1) {
		printf("adreno: gpu: the SMMU's TLB did not say it had forgotten %#llx..%#llx: the 3D core may yet reach them, and they "
		    "stay its own\n", address, address + size);
		return false;
	}
	return true;
}

/* Memory that the 3D core and a program see without this processor's cache in between: out of that cache. */
void
darwin_gpu_to_memory(void *start, uint64_t size)
{
	adreno_to_memory((vm_offset_t)start, size);
}
