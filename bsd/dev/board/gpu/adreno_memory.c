/*
 * Memory the GPU block reaches: the SMMU in front of it, page tables of ours, and the blocks of memory that the GMU and the 3D core see
 * at addresses of their own.
 */
#include "adreno.h"

/* ---- steps 8 and 9: the SMMU --------------------------------------------------------------------------- */

/*
 * dt: kgsl-smmu@3da0000 (qcom,qsmmu-v500: an Arm MMU-500), 0x20000 long, with "qcom,skip-init":
 * the vendor's driver leaves its stream table as it finds it. Its streams (dt: qcom,kgsl-iommu
 * and qcom,gmu, "iommus"): 0 the GPU, 1 its low-priority twin, 2 secure content, 5 the GMU.
 * The global registers here are the ones the hypervisor imitates; offsets: arm-smmu.h.
 */
struct block adreno_smmu = { "smmu", 0, 0x20000 };                      /* soc: adreno { } smmu */
#define SMMU_IDR2               0x028
#define SMMU_IDR7               0x03c

static uint32_t smmu_page, smmu_pages, smmu_contexts, smmu_matches;

/* The layout of the SMMU's register space from its ID registers; false if it is not what the device tree says. */
bool
adreno_smmu_layout(void)
{
	uint32_t idr0 = get(&adreno_smmu, "idr0", SMMU_IDR0), idr1 = get(&adreno_smmu, "idr1", SMMU_IDR1);

	smmu_page = idr1 >> 31 ? 0x10000 : 0x1000;
	smmu_pages = 2u << (idr1 >> 28 & 7);
	smmu_contexts = idr1 & 0xff;
	smmu_matches = idr0 & 0xff;
	step_say("SMMU: %u stream match registers, %u contexts, %u pages of %#x before the contexts' own\n", smmu_matches,
	    smmu_contexts, smmu_pages, smmu_page);
	if (2 * smmu_pages * smmu_page != adreno_smmu.size) {
		step_say("that makes %#x of registers, the device tree says %#x: not reading further\n",
		    2 * smmu_pages * smmu_page, adreno_smmu.size);
		return false;
	}
	return true;
}

bool
adreno_step_smmu(void)
{
	if (!adreno_cx_ready()) {
		return false;
	}
	announce("read the ID registers of the GPU's SMMU: global registers, which the hypervisor answers for");
	if (!adreno_smmu_layout()) {
		return false;
	}
	get(&adreno_smmu, "idr2", SMMU_IDR2);
	get(&adreno_smmu, "idr7", SMMU_IDR7);
	get(&adreno_smmu, "scr0", SMMU_SCR0);
	get(&adreno_smmu, "sgfsr", SMMU_SGFSR);

	announce("read the SMMU's stream table and the kinds of its contexts, as the boot loader and hypervisor left them");
	for (uint32_t i = 0; i < smmu_matches && i < 16; i++) {
		get(&adreno_smmu, "smr", SMMU_SMR(i));
		get(&adreno_smmu, "s2cr", SMMU_S2CR(i));
	}
	for (uint32_t i = 0; i < smmu_contexts && i < 16; i++) {
		get(&adreno_smmu, "cbar", smmu_page + SMMU_CBAR(i));
	}
	return true;
}

/*
 * Only context 0, the one both the vendor's driver and Linux give the GPU itself: of the others
 * at least one belongs to TrustZone (secure content), and not all can be expected to answer.
 */
bool
adreno_step_smmu_context(void)
{
	uint32_t context;

	if (!adreno_cx_ready()) {
		return false;
	}
	announce("read translation context 0 of the SMMU: registers of the hardware itself, not the hypervisor's");
	if (!adreno_smmu_layout()) {
		return false;
	}
	context = smmu_pages * smmu_page;
	get(&adreno_smmu, "cb0 sctlr", context + SMMU_CB_SCTLR);
	get(&adreno_smmu, "cb0 ttbr0, low", context + SMMU_CB_TTBR0);
	get(&adreno_smmu, "cb0 ttbr0, high", context + SMMU_CB_TTBR0 + 4);
	get(&adreno_smmu, "cb0 tcr", context + SMMU_CB_TCR);
	get(&adreno_smmu, "cb0 fsr", context + SMMU_CB_FSR);
	return true;
}

/* ---- memory the GPU block reaches ------------------------------------------------------------------- */

/*
 * Whatever in the GPU block reads or writes memory -- the GMU's processor, later the 3D core --
 * does it through the SMMU, which makes of the address it uses ("the GPU's address" below) a
 * physical one by walking page tables of ours, as a processor's MMU does: here always three
 * levels of 4K pages, 39 bits of address (dt: qcom,use-3-lvl-tables). The SMMU has seven such
 * translations ("contexts") and a table of which stream of requests -- 0 is the 3D core, 5 the
 * GMU (dt: iommus) -- goes through which. Formats and the order of programming: Linux
 * drivers/iommu/io-pgtable-arm.c and arm-smmu.c.
 */
#define SMMU_S2CR_FAULT         (2u << 16)
#define SMMU_SMR_VALID          (1u << 31)
#define SMMU_STREAM_MASK        0x400           /* dt: the second cell of every "iommus" of this SMMU */
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 12) /* on; faults recorded, no interrupt */

/* Push what this processor has written to a stretch of memory out of its cache, and forget it: the GPU block reads memory. */
void
adreno_to_memory(vm_offset_t start, vm_size_t size)
{
	darwin_cache_flush(start, start + size);
	darwin_barrier();
}

uint64_t *
adreno_space_new_table(struct gpu_space *space)
{
	static vm_offset_t spare;
	static unsigned spare_left;
	uint64_t *table;

	if (space->table_count == SPACE_TABLES) {
		return NULL;
	}
	if (spare_left == 0) {
		if (kmem_alloc(kernel_map, &spare, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
		    KERN_SUCCESS) {
			return NULL;
		}
		spare_left = PAGE_SIZE / 4096;
	}
	table = (uint64_t *)(spare + PAGE_SIZE - 4096 * spare_left--);
	space->tables[space->table_count].phys = kvtophys((vm_offset_t)table);
	/*
	 * (zeroed in this processor's cache: memory under it holds whatever was there before. Once an entry leads here
	 * the SMMU reads that, so it goes out with the next commit even if nothing is ever written into it -- a mapping
	 * that fails at the level below leaves it so)
	 */
	space->tables[space->table_count].changed = true;
	space->tables[space->table_count++].table = table;
	return table;
}

/* An entry of one of the tables has been written: that table is to go out to memory. */
static void
space_changed(struct gpu_space *space, const uint64_t *entry)
{
	for (uint32_t i = space->table_count; i-- > 0;) {
		if ((uintptr_t)entry - (uintptr_t)space->tables[i].table < 4096) {
			space->tables[i].changed = true;
			return;
		}
	}
}

/* The SMMU reads the tables from memory, not from this processor's cache. */
void
adreno_space_commit(struct gpu_space *space)
{
	for (uint32_t i = 0; i < space->table_count; i++) {
		if (space->tables[i].changed) {
			adreno_to_memory((vm_offset_t)space->tables[i].table, 4096);
			space->tables[i].changed = false;
		}
	}
}

/* The table an entry of a higher table leads to; made if the entry is empty. */
static uint64_t *
space_next(struct gpu_space *space, uint64_t *entry, bool make)
{
	uint64_t *table;

	if (*entry & 1) {
		for (uint32_t i = 0; i < space->table_count; i++) {
			if (space->tables[i].phys == (*entry & PTE_ADDRESS)) {
				return space->tables[i].table;
			}
		}
		return NULL;
	}
	if (!make) {
		return NULL;
	}
	table = adreno_space_new_table(space);
	if (table != NULL) {
		*entry = kvtophys((vm_offset_t)table) | PTE_TABLE;
		space_changed(space, entry);
	}
	return table;
}

/* One 4K page; with phys and attributes 0, none there any more (an address without tables had none: none are made for it). */
bool
adreno_space_map(struct gpu_space *space, uint64_t address, uint64_t phys, uint64_t attributes)
{
	bool unmap = phys == 0 && attributes == 0;
	const uint64_t place = address >> 21;
	uint64_t *level2, *level3;

	if (address >> 39) {
		return false;
	}
	if (place < SPACE_LAST_TABLES && space->last_level[place] != 0) {
		const uint32_t i = space->last_level[place];

		space->tables[i].table[address >> 12 & 0x1ff] = unmap ? 0 : phys | attributes | PTE_PAGE;
		space->tables[i].changed = true;
		return true;
	}
	if (space->root == NULL && (unmap || (space->root = adreno_space_new_table(space)) == NULL)) {
		return unmap;
	}
	level2 = space_next(space, &space->root[address >> 30 & 0x1ff], !unmap);
	if (level2 == NULL) {
		return unmap;
	}
	level3 = space_next(space, &level2[address >> 21 & 0x1ff], !unmap);
	if (level3 == NULL) {
		return unmap;
	}
	/* (one made just now is the last there is; its place is kept, as no table is ever given back) */
	if (place < SPACE_LAST_TABLES && space->tables[space->table_count - 1].table == level3) {
		space->last_level[place] = (uint16_t)(space->table_count - 1);
	}
	level3[address >> 12 & 0x1ff] = unmap ? 0 : phys | attributes | PTE_PAGE;
	space_changed(space, level3);
	return true;
}

bool
adreno_block_new(struct gpu_space *space, struct gpu_block *block, uint64_t address, uint32_t size, uint64_t attributes)
{
	block->address = address;
	block->size = (size + 4095) & ~4095u;
	if (kmem_alloc(kernel_map, &block->memory, round_page(block->size), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	for (uint32_t offset = 0; offset < block->size; offset += 4096) {
		if (!adreno_space_map(space, address + offset, kvtophys(block->memory + offset), attributes)) {
			return false;
		}
	}
	adreno_to_memory(block->memory, block->size);
	step_say("%s sees %#llx..%#llx in memory of ours (%#llx)\n", space->name, address, address + block->size - 1,
	    kvtophys(block->memory));
	return true;
}

/*
 * A second view of a block without this processor's cache in between, for memory that both
 * sides write a word at a time. Only blocks of one page of ours: those are in one piece.
 */
vm_offset_t
adreno_block_uncached(const struct gpu_block *block)
{
	uint64_t phys = kvtophys(block->memory);

	for (uint32_t offset = 0; offset < block->size; offset += 4096) {
		if (kvtophys(block->memory + offset) != phys + offset) {
			return 0;
		}
	}
	return ml_io_map_wcomb(phys, block->size);
}

uint32_t
adreno_smmu_context(const struct gpu_space *space)
{
	return (smmu_pages + space->context) * smmu_page;
}

/* What a context has recorded of a request it could not serve. */
bool
adreno_space_faulted(const struct gpu_space *space)
{
	uint32_t context = adreno_smmu_context(space), status = rd(adreno_smmu.base + context + SMMU_CB_FSR);

	if ((status & SMMU_FSR_ALL) == 0) {             /* bits 10:9 only tell the format of the syndrome */
		return false;
	}
	step_say("THE SMMU REFUSED %s: status %#x, address %#llx, syndrome %#x\n", space->name, status,
	    (uint64_t)rd(adreno_smmu.base + context + SMMU_CB_FAR + 4) << 32 | rd(adreno_smmu.base + context + SMMU_CB_FAR),
	    rd(adreno_smmu.base + context + SMMU_CB_FSYNR0));
	return true;
}

/*
 * One more stream through a context that is on. A match is taken only as the device tree has
 * it, a stream and the mask 0x400: one entry for streams 0 and 1 (mask 0x401) reads back 0.
 */
bool
adreno_space_stream(struct gpu_space *space, uint32_t match, uint32_t stream)
{
	put(&adreno_smmu, "s2cr", SMMU_S2CR(match), space->context);
	put(&adreno_smmu, "smr", SMMU_SMR(match), SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream);
	if (get(&adreno_smmu, "smr", SMMU_SMR(match)) != (SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream) ||
	    (get(&adreno_smmu, "s2cr", SMMU_S2CR(match)) & 0x300ff) != space->context) {
		step_say("the SMMU did not take what was written: stream %u is not going through context %u\n", stream,
		    space->context);
		return false;
	}
	return true;
}

/* Give a context our tables and send a stream through it; `match` is the entry of the stream table to use. */
bool
adreno_space_on(struct gpu_space *space, uint32_t match, uint32_t stream)
{
	uint32_t context = adreno_smmu_context(space);
	uint64_t root = space->tables[0].phys | (uint64_t)space->context << 48;        /* tagged with the context's number */

	for (uint32_t i = 0; i < space->table_count; i++) {
		adreno_to_memory((vm_offset_t)space->tables[i].table, 4096);
	}
	put(&adreno_smmu, "cb sctlr", context + SMMU_CB_SCTLR, 0);
	put(&adreno_smmu, "cba2r", smmu_page + SMMU_CBA2R(space->context), SMMU_CBA2R_64_BIT);
	put(&adreno_smmu, "cbar", smmu_page + SMMU_CBAR(space->context), SMMU_CBAR_STAGE_1);
	put(&adreno_smmu, "cb tcr2", context + SMMU_CB_TCR2, SMMU_TCR2);
	put(&adreno_smmu, "cb tcr", context + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	put(&adreno_smmu, "cb ttbr0, low", context + SMMU_CB_TTBR0, (uint32_t)root);
	put(&adreno_smmu, "cb ttbr0, high", context + SMMU_CB_TTBR0 + 4, (uint32_t)(root >> 32));
	put(&adreno_smmu, "cb ttbr1, low", context + SMMU_CB_TTBR1, 0);
	put(&adreno_smmu, "cb ttbr1, high", context + SMMU_CB_TTBR1 + 4, 0);
	put(&adreno_smmu, "cb mair0", context + SMMU_CB_MAIR0, SMMU_MAIR0);
	put(&adreno_smmu, "cb mair1", context + SMMU_CB_MAIR1, 0);
	put(&adreno_smmu, "cb fsr", context + SMMU_CB_FSR, SMMU_FSR_ALL);
	put(&adreno_smmu, "cb tlbiasid", context + SMMU_CB_TLBIASID, space->context);
	put(&adreno_smmu, "cb tlbsync", context + SMMU_CB_TLBSYNC, 1);
	if (!wait_for(&adreno_smmu, context + SMMU_CB_TLBSTATUS, 1, 0, 100)) {
		step_say("the SMMU does not finish forgetting old translations (%#x)\n",
		    rd(adreno_smmu.base + context + SMMU_CB_TLBSTATUS));
		return false;
	}
	put(&adreno_smmu, "cb sctlr", context + SMMU_CB_SCTLR, SMMU_SCTLR_ON | space->control);
	put(&adreno_smmu, "s2cr", SMMU_S2CR(match), space->context);
	put(&adreno_smmu, "smr", SMMU_SMR(match), SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream);

	/* the global ones are the hypervisor's to grant: see what it made of them */
	if (get(&adreno_smmu, "smr", SMMU_SMR(match)) != (SMMU_SMR_VALID | SMMU_STREAM_MASK << 16 | stream) ||
	    (get(&adreno_smmu, "s2cr", SMMU_S2CR(match)) & 0x300ff) != space->context ||
	    (get(&adreno_smmu, "cbar", smmu_page + SMMU_CBAR(space->context)) & 0x30000) != (SMMU_CBAR_STAGE_1 & 0x30000) ||
	    !(get(&adreno_smmu, "cb sctlr", context + SMMU_CB_SCTLR) & 1) ||
	    get(&adreno_smmu, "cb ttbr0, low", context + SMMU_CB_TTBR0) != (uint32_t)root ||
	    get(&adreno_smmu, "cb ttbr0, high", context + SMMU_CB_TTBR0 + 4) != (uint32_t)(root >> 32)) {
		step_say("the SMMU did not take what was written: stream %u is not going through context %u\n", stream,
		    space->context);
		return false;
	}
	get(&adreno_smmu, "cb tcr", context + SMMU_CB_TCR);
	get(&adreno_smmu, "cba2r", smmu_page + SMMU_CBA2R(space->context));
	get(&adreno_smmu, "cb tcr2", context + SMMU_CB_TCR2);
	get(&adreno_smmu, "cb fsr", context + SMMU_CB_FSR);
	get(&adreno_smmu, "sgfsr", SMMU_SGFSR);
	return true;
}

/* A stream goes nowhere again ... */
void
adreno_stream_off(uint32_t match)
{
	put(&adreno_smmu, "smr", SMMU_SMR(match), 0);
	put(&adreno_smmu, "s2cr", SMMU_S2CR(match), SMMU_S2CR_FAULT);
}

/* ... and its context translates nothing; what the SMMU refused it is said before. */
void
adreno_space_off(struct gpu_space *space, uint32_t match)
{
	adreno_space_faulted(space);
	adreno_stream_off(match);
	put(&adreno_smmu, "cb sctlr", adreno_smmu_context(space) + SMMU_CB_SCTLR, 0);
}

/*
 * Both without a word, for a kernel that is on its way back to the loader: the match is taken away and the stream sent to fault, not the
 * context switched off alone. One whose SCTLR is cleared is skipped, and what the core or the GMU still writes would go to the physical
 * memory its addresses name: somebody else's after the run.
 */
void
adreno_stream_cut(uint32_t match)
{
	wr(adreno_smmu.base + SMMU_SMR(match), 0);
	wr(adreno_smmu.base + SMMU_S2CR(match), SMMU_S2CR_FAULT);
}

void
adreno_space_cut(const struct gpu_space *space, uint32_t match)
{
	adreno_stream_cut(match);
	wr(adreno_smmu.base + adreno_smmu_context(space) + SMMU_CB_SCTLR, 0);
}

/* The same for the first COUNT of both, whoever left them: without spaces of ours at hand. */
void
adreno_smmu_off(uint32_t count)
{
	for (uint32_t match = 0; match < count; match++) {
		adreno_stream_off(match);
		put(&adreno_smmu, "cb sctlr", (smmu_pages + match) * smmu_page + SMMU_CB_SCTLR, 0);
	}
}
