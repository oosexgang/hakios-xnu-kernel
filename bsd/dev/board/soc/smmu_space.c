/*
 * Address spaces of devices behind the SoC's SMMU (bsd/dev/board/soc/smmu_space.h says what they are and in which order the calls come).
 * It was the same code five times: in the drivers of the radio, the IPA, the sound, the sensors' domain and the camera.
 *
 * The SMMU's global registers are the hypervisor's: an access traps and is carried out on our behalf, or is not. So each
 * access is one plain load or store (board/mmio.h), and what was written is read back before a driver is told that its
 * device's streams are translated. Linux: drivers/iommu/arm/arm-smmu/arm-smmu.c, and for the tables io-pgtable-arm.c.
 */
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#define DARWIN_MMIO_EXACT
#include "mmio.h"
#include "kernel.h"
#include "board.h"
#include "cache.h"
#include "time.h"
#include "smmu_space.h"

#define SMMU_WHOLE              0x100000u       /* a megabyte of registers: its size on every SoC these drivers know */
#define SMMU_CONTEXTS           256u
#define SMMU_STREAM_BITS        0x7fffu
#define SMMU_FORGET_MS          100u            /* the longest the SMMU is waited for to drop old translations */

#define LOUD(space, ...)        ((space)->loud != NULL ? (space)->loud : (space)->say)(__VA_ARGS__)

/* on; faults recorded, no interrupt, and a fault does not hold up the requests after it */
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)

/* ---- page tables ------------------------------------------------------------------------------------------ */

#define TABLE_BYTES             4096u
#define TABLE_ENTRIES           512u
#define ENTRY_ADDRESS           0x0000fffffffff000ull
#define ENTRY_TABLE             3ull            /* in the first two levels: a table of the next */
#define ENTRY_PAGE              3ull            /* in the third: a page */
#define ENTRY_BLOCK             1ull            /* in the first two levels: memory, 1 GB or 2 MB of it */
#define ADDRESS_BITS            39u

/* how much an entry of each level stands for: 1 GB, 2 MB, 4 KB */
static const unsigned level_shift[3] = { 30, 21, 12 };

/* A table more, empty. The kernel's memory comes in its own pages, which may hold several; they are kept for the next time. */
static bool
smmu_table_take(struct darwin_smmu_space *space)
{
	if (space->table_count == SMMU_SPACE_TABLES) {
		return false;
	}
	if (space->table_count == space->tables_made) {
		const vm_size_t bytes = round_page(TABLE_BYTES);
		vm_offset_t memory = 0;

		if (kmem_alloc(kernel_map, &memory, bytes, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			return false;
		}
		for (vm_size_t at = 0; at < bytes && space->tables_made < SMMU_SPACE_TABLES; at += TABLE_BYTES) {
			space->tables[space->tables_made].at = (uint64_t *)(memory + at);
			space->tables[space->tables_made].physical = kvtophys(memory + at);
			space->tables_made++;
		}
	}
	bzero(space->tables[space->table_count].at, TABLE_BYTES);
	darwin_cache_flush((uintptr_t)space->tables[space->table_count].at, (uintptr_t)space->tables[space->table_count].at + TABLE_BYTES);
	space->table_count++;
	return true;
}

static void
smmu_entry_set(uint64_t *entry, uint64_t value)
{
	*entry = value;
	darwin_cache_flush((uintptr_t)entry, (uintptr_t)(entry + 1));
}

/* The table of the next level behind an entry, made if there is none yet; NULL if it is a block, or no table is left. */
static uint64_t *
smmu_table_behind(struct darwin_smmu_space *space, uint64_t *entry)
{
	if (*entry == 0) {
		if (!smmu_table_take(space)) {
			return NULL;
		}
		smmu_entry_set(entry, space->tables[space->table_count - 1].physical | ENTRY_TABLE);
		return space->tables[space->table_count - 1].at;
	}
	for (unsigned n = 1; n < space->table_count && (*entry & 3) == ENTRY_TABLE; n++) {
		if (space->tables[n].physical == (*entry & ENTRY_ADDRESS)) {
			return space->tables[n].at;
		}
	}
	return NULL;
}

/*
 * `size' bytes from `physical' at the device's `address', all whole pages of 4 KB. False: they are not, an address is in use
 * already for something else, or there is no table left; what was entered until then stays.
 */
static bool
smmu_enter(struct darwin_smmu_space *space, uint64_t address, uint64_t physical, uint64_t size, uint64_t attributes)
{
	if (((address | physical | size) & (TABLE_BYTES - 1)) != 0 || size > 1ull << ADDRESS_BITS ||
	    address > (1ull << ADDRESS_BITS) - size || (physical & ~ENTRY_ADDRESS) != 0) {
		return false;
	}
	if (space->table_count == 0 && !smmu_table_take(space)) {
		return false;
	}
	while (size != 0) {
		uint64_t *table = space->tables[0].at;

		for (unsigned level = 0; level < 3; level++) {
			const uint64_t piece = 1ull << level_shift[level];
			uint64_t *entry = &table[address >> level_shift[level] & (TABLE_ENTRIES - 1)];

			if (level == 2 || (((address | physical) & (piece - 1)) == 0 && size >= piece && *entry == 0)) {
				const uint64_t value = physical | attributes | (level == 2 ? ENTRY_PAGE : ENTRY_BLOCK);

				if (*entry != 0 && *entry != value) {
					return false;
				}
				smmu_entry_set(entry, value);
				address += piece;
				physical += piece;
				size -= piece;
				break;
			}
			table = smmu_table_behind(space, entry);
			if (table == NULL) {
				return false;
			}
		}
	}
	return true;
}

/* What the SMMU remembers of the context's translations is dropped. False: it does not say that it has. */
static bool
smmu_forget(struct darwin_smmu_space *space)
{
	wr(space->bank + SMMU_CB_TLBIASID, space->context);
	wr(space->bank + SMMU_CB_TLBSYNC, 1);
	for (unsigned waited = 0; rd(space->bank + SMMU_CB_TLBSTATUS) & 1; waited++) {
		if (waited == SMMU_FORGET_MS * 20) {
			return false;
		}
		spin_us(50);                            /* (not slept: also on the way back to the loader) */
	}
	return true;
}


/* (What is entered while the space is on is seen at once; the SMMU is told to look again all the same, as Linux tells it.) */
bool
darwin_smmu_map(struct darwin_smmu_space *space, uint64_t address, uint64_t physical, uint64_t size, uint64_t attributes)
{
	const bool entered = smmu_enter(space, address, physical, size, attributes);

	return entered && (!space->on || smmu_forget(space));
}

bool
darwin_smmu_map_kernel(struct darwin_smmu_space *space, uint64_t address, vm_offset_t memory, uint64_t size, uint64_t attributes)
{
	for (uint64_t at = 0; at < size; at += TABLE_BYTES) {
		if (!smmu_enter(space, address + at, kvtophys(memory + at), TABLE_BYTES, attributes)) {
			return false;
		}
	}
	return !space->on || smmu_forget(space);
}

void
darwin_smmu_unmap_all(struct darwin_smmu_space *space)
{
	if (!space->on) {
		space->table_count = 0;
	}
}

/* ---- a context and match registers ------------------------------------------------------------------------- */

static uint32_t
smmu_stream_match(const struct darwin_smmu_space *space, unsigned stream)
{
	return SMMU_SMR_VALID | (space->stream[stream].mask & SMMU_STREAM_BITS) << 16 | (space->stream[stream].id & SMMU_STREAM_BITS);
}

/* Whether some stream goes to both: to the match register and to ours. */
static bool
smmu_streams_meet(uint32_t smr, uint32_t ours)
{
	return ((smr ^ ours) & ~(smr >> 16 | ours >> 16) & SMMU_STREAM_BITS) == 0;
}

/* The SMMU's registers are mapped once, for whoever comes: the first two pages, and the page of each context that is taken. */
static vm_offset_t first_page;

static vm_offset_t
smmu_registers(vm_offset_t *mapped, uint32_t offset)
{
	if (*mapped == 0) {
		*mapped = ml_io_map(darwin_board()->smmu.apps + offset, 0x1000);
	}
	return *mapped;
}

/*
 * A match register for one of our streams that is not free: whether that is the end of it. Set exactly as ours would be, it
 * may have been left by a kernel before this one that ended without a word (.take_over): the stream is sent to fault at once
 * and the register taken, with its context.
 */
static bool
smmu_covered(struct darwin_smmu_space *space, unsigned stream, uint32_t match, uint32_t smr, uint32_t s2cr, uint32_t contexts, uint32_t *left)
{
	const uint32_t kind = s2cr >> 16 & 3;

	if (kind == 1 && space->pass_will_do) {
		space->say("%s: match register %u lets stream %#x through untranslated (smr %#x, s2cr %#x): left so\n", space->who, match,
		    space->stream[stream].id, smr, s2cr);
		space->passed = true;
		return true;
	}
	if (!space->take_over || smr != smmu_stream_match(space, stream)) {
		LOUD(space, "%s: MATCH REGISTER %u COVERS STREAM %#x already (smr %#x, s2cr %#x): it is somebody's, and is left alone\n",
		    space->who, match, space->stream[stream].id, smr, s2cr);
		return false;
	}
	space->say("%s: MATCH REGISTER %u IS STREAM %#x'S ALREADY (smr %#x, s2cr %#x), left by a kernel before this one: the stream is "
	    "sent to fault, and the register taken over\n", space->who, match, space->stream[stream].id, smr, s2cr);
	wr(space->global + SMMU_S2CR(match), SMMU_S2CR_FAULT);
	space->taken[stream].match = match;
	space->taken[stream].old_smr = 0;               /* (put back as it should have been left: invalid, faulting) */
	space->taken[stream].old_s2cr = SMMU_S2CR_FAULT;
	space->left_over = true;
	if (kind == 0 && (s2cr & 0xff) < contexts) {
		*left = s2cr & 0xff;
	}
	return true;
}

bool
darwin_smmu_find(struct darwin_smmu_space *space)
{
	static vm_offset_t second_page, context_page[SMMU_CONTEXTS];
	bool used[SMMU_CONTEXTS] = { false };
	uint32_t scr0, idr1, matches, contexts, page_bytes, pages, left = ~0u;

	space->found = space->passed = space->left_over = space->unmatched_said = false;
	if (darwin_board()->smmu.apps == 0 || space->streams == 0 || space->streams > SMMU_SPACE_STREAMS) {
		return false;
	}
	space->global = smmu_registers(&first_page, 0);
	scr0 = rd(space->global + SMMU_SCR0);
	idr1 = rd(space->global + SMMU_IDR1);
	matches = rd(space->global + SMMU_IDR0) & 0xff;
	contexts = idr1 & 0xff;
	page_bytes = idr1 >> 31 ? 0x10000 : 0x1000;
	pages = 2u << (idr1 >> 28 & 7);
	if (matches > (SMMU_S2CR(0) - SMMU_SMR(0)) / 4) {
		matches = (SMMU_S2CR(0) - SMMU_SMR(0)) / 4;
	}
	if ((scr0 & 1u << 3) || 2 * pages * page_bytes != SMMU_WHOLE) {
		LOUD(space, "%s: this SMMU numbers its streams with 16 bits or is not a megabyte, which nothing here is written for (scr0 %#x, "
		    "idr1 %#x)\n", space->who, scr0, idr1);
		return false;
	}

	/* those in use first: what covers a stream of ours, and which contexts streams are sent to */
	for (unsigned s = 0; s < space->streams; s++) {
		space->taken[s].match = ~0u;
	}
	for (uint32_t n = 0; n < matches; n++) {
		const uint32_t smr = rd(space->global + SMMU_SMR(n)), s2cr = rd(space->global + SMMU_S2CR(n));

		if (!(smr & SMMU_SMR_VALID)) {
			continue;
		}
		used[s2cr & 0xff] = true;
		for (unsigned s = 0; s < space->streams; s++) {
			if (smmu_streams_meet(smr, smmu_stream_match(space, s)) && !smmu_covered(space, s, n, smr, s2cr, contexts, &left)) {
				return false;
			}
		}
	}
	if (space->passed) {
		return true;
	}
	/* then a free one for each stream that has none, and the lowest free context, as Linux takes them */
	for (uint32_t n = 0, s = 0; n < matches && s < space->streams; n++) {
		const uint32_t smr = rd(space->global + SMMU_SMR(n));

		while (s < space->streams && space->taken[s].match != ~0u) {
			s++;
		}
		if (s < space->streams && !(smr & SMMU_SMR_VALID)) {
			bool ours = false;

			for (unsigned other = 0; other < space->streams; other++) {
				ours = ours || space->taken[other].match == n;
			}
			if (!ours) {
				space->taken[s].match = n;
				space->taken[s].old_smr = smr;
				space->taken[s].old_s2cr = rd(space->global + SMMU_S2CR(n));
			}
		}
	}
	for (space->context = 0; space->context < contexts && used[space->context]; space->context++) {
	}
	if (left != ~0u) {
		space->context = left;
	}
	for (unsigned s = 0; s < space->streams; s++) {
		if (space->taken[s].match == ~0u || space->context >= contexts) {
			LOUD(space, "%s: the SMMU has no match register or no context left\n", space->who);
			return false;                   /* (a register taken over stays as it is now: faulting) */
		}
	}
	space->second = smmu_registers(&second_page, page_bytes);
	space->bank = smmu_registers(&context_page[space->context], (pages + space->context) * page_bytes);
	space->old_sctlr = rd(space->bank + SMMU_CB_SCTLR);
	if ((space->old_sctlr & 1) && left == ~0u) {
		LOUD(space, "%s: CONTEXT %u OF THE SMMU IS SWITCHED ON although no stream is sent through it: it is somebody's, and is left "
		    "alone\n", space->who, space->context);
		return false;
	}
	if (left != ~0u) {
		space->old_sctlr = 0;
	}
	space->found = true;
	for (unsigned s = 0; s < space->streams; s++) {
		space->say("%s: %s in the SMMU for stream %#x (mask %#x): match register %u (smr %#x, s2cr %#x), context %u (sctlr %#x)\n",
		    space->who, space->left_over ? "taken over" : "free", space->stream[s].id, space->stream[s].mask, space->taken[s].match,
		    space->taken[s].old_smr, space->taken[s].old_s2cr, space->context, space->old_sctlr);
	}
	return true;
}

/* ---- on and off ------------------------------------------------------------------------------------------- */

static void
smmu_put_back(struct darwin_smmu_space *space, bool streams)
{
	for (unsigned s = 0; s < space->streams && streams; s++) {
		wr(space->global + SMMU_SMR(space->taken[s].match), space->taken[s].old_smr);
		wr(space->global + SMMU_S2CR(space->taken[s].match), space->taken[s].old_s2cr);
	}
	wr(space->bank + SMMU_CB_SCTLR, space->old_sctlr);
	(void)smmu_forget(space);                            /* (the next user of this context number is not to find our translations) */
	space->on = space->found = space->left_over = false;
}

/* The streams through a context with our tables; the root's address is tagged with the context's number. */
bool
darwin_smmu_on(struct darwin_smmu_space *space)
{
	uint64_t root;
	bool taken;

	if (space->on || !space->found || space->table_count == 0) {
		return space->on;
	}
	root = space->tables[0].physical | (uint64_t)space->context << 48;
	space->say("%s: THE SMMU IS ABOUT TO BE WRITTEN: context %u gets page tables of ours (root %#llx, %u tables)\n", space->who,
	    space->context, space->tables[0].physical, space->table_count);
	wr(space->bank + SMMU_CB_SCTLR, 0);
	wr(space->second + SMMU_CBA2R(space->context), SMMU_CBA2R_64_BIT);
	wr(space->second + SMMU_CBAR(space->context), SMMU_CBAR_STAGE_1);
	wr(space->bank + SMMU_CB_TCR2, SMMU_TCR2);
	wr(space->bank + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	wr(space->bank + SMMU_CB_TTBR0, (uint32_t)root);
	wr(space->bank + SMMU_CB_TTBR0 + 4, (uint32_t)(root >> 32));
	wr(space->bank + SMMU_CB_TTBR1, 0);
	wr(space->bank + SMMU_CB_TTBR1 + 4, 0);
	wr(space->bank + SMMU_CB_MAIR0, SMMU_MAIR0);
	wr(space->bank + SMMU_CB_MAIR1, 0);
	wr(space->bank + SMMU_CB_FSR, SMMU_FSR_ALL);
	if (!smmu_forget(space)) {
		LOUD(space, "%s: the SMMU does not finish forgetting old translations\n", space->who);
		smmu_put_back(space, false);
		return false;
	}
	wr(space->bank + SMMU_CB_SCTLR, SMMU_SCTLR_ON);
	for (unsigned s = 0; s < space->streams; s++) {
		wr(space->global + SMMU_S2CR(space->taken[s].match), space->context);
		wr(space->global + SMMU_SMR(space->taken[s].match), smmu_stream_match(space, s));
	}

	/* the global ones are the hypervisor's to grant: see what it made of them */
	taken = (rd(space->second + SMMU_CBAR(space->context)) & 0x30000) == (SMMU_CBAR_STAGE_1 & 0x30000) &&
	    (rd(space->bank + SMMU_CB_SCTLR) & 1) && rd(space->bank + SMMU_CB_TTBR0) == (uint32_t)root &&
	    rd(space->bank + SMMU_CB_TTBR0 + 4) == (uint32_t)(root >> 32);
	for (unsigned s = 0; s < space->streams; s++) {
		const uint32_t smr = rd(space->global + SMMU_SMR(space->taken[s].match));
		const uint32_t s2cr = rd(space->global + SMMU_S2CR(space->taken[s].match));

		if (!taken || smr != smmu_stream_match(space, s) || (s2cr & 0x300ff) != space->context) {
			LOUD(space, "%s: THE SMMU DID NOT TAKE WHAT WAS WRITTEN: stream %#x is not going through context %u (smr %#x, s2cr %#x, "
			    "cbar %#x, sctlr %#x, ttbr0 %#x%08x)\n", space->who, space->stream[s].id, space->context, smr, s2cr,
			    rd(space->second + SMMU_CBAR(space->context)), rd(space->bank + SMMU_CB_SCTLR),
			    rd(space->bank + SMMU_CB_TTBR0 + 4), rd(space->bank + SMMU_CB_TTBR0));
			smmu_put_back(space, true);
			return false;
		}
	}
	space->on = true;
	space->say("%s: STREAM %#x GOES THROUGH CONTEXT %u of the SMMU, with our page tables\n", space->who, space->stream[0].id,
	    space->context);
	return true;
}

/*
 * What the SMMU has recorded of the device's requests that it could not serve: said, and cleared for the next look. What it
 * refused as a whole is of streams that no match register knew, anybody's: it counts when it names one of ours, and is said
 * once, as it stays there.
 */
bool
darwin_smmu_faults(struct darwin_smmu_space *space, const char *when)
{
	uint32_t status, whole, stream;
	bool refused, ours = false;

	if (!space->on) {
		return false;
	}
	status = rd(space->bank + SMMU_CB_FSR);
	refused = (status & SMMU_FSR_ALL) != 0;
	whole = rd(space->global + SMMU_SGFSR);
	stream = rd(space->global + SMMU_SGFSYNR1);
	for (unsigned s = 0; s < space->streams && whole != 0; s++) {
		ours = ours || smmu_streams_meet(stream & SMMU_STREAM_BITS, smmu_stream_match(space, s));
	}
	if (ours && !space->unmatched_said) {
		space->unmatched_said = refused = true;
		LOUD(space, "%s: %s: THE SMMU HAS REFUSED STREAM %#x AS A WHOLE: status %#x, syndrome %#x\n", space->who, when,
		    stream & SMMU_STREAM_BITS, whole, rd(space->global + SMMU_SGFSYNR0));
	}
	if ((status & SMMU_FSR_ALL) != 0) {
		LOUD(space, "%s: %s: THE SMMU HAS REFUSED A REQUEST: context %u: status %#x, address %#llx, syndrome %#x\n", space->who, when,
		    space->context, status, (uint64_t)rd(space->bank + SMMU_CB_FAR + 4) << 32 | rd(space->bank + SMMU_CB_FAR),
		    rd(space->bank + SMMU_CB_FSYNR0));
		wr(space->bank + SMMU_CB_FSR, status);
	}
	return refused;
}

void
darwin_smmu_refuse(struct darwin_smmu_space *space)
{
	for (unsigned s = 0; s < space->streams && space->on; s++) {
		wr(space->global + SMMU_S2CR(space->taken[s].match), SMMU_S2CR_FAULT);
	}
}

/*
 * The match registers and the context are as they were found, and free: another driver may take them before this one comes
 * again, which is why it looks for free ones anew then (.found is false) and writes into nobody's.
 */
void
darwin_smmu_off(struct darwin_smmu_space *space)
{
	bool refused;

	if (!space->on) {
		if (space->left_over) {                 /* (taken over and never switched on: not left pointing at old tables) */
			smmu_put_back(space, true);
		}
		return;
	}
	refused = darwin_smmu_faults(space, "at the end");
	smmu_put_back(space, true);
	space->say("%s: the stream's match register and context %u of the SMMU are put back as they were found%s\n", space->who,
	    space->context, refused ? "" : "; it has refused nothing");
}

int
darwin_smmu_show(const char *who, int (*say)(const char *format, ...) __printflike(1, 2), const struct darwin_smmu_stream *streams,
    unsigned count)
{
	static const char *const kinds[] = { "translated by context", "passed untranslated, its number", "made to fault, its number",
		                             "of a reserved kind, its number" };
	vm_offset_t global;
	uint32_t scr0, idr1, matches, contexts, valid = 0, used_contexts = 0;
	bool used[SMMU_CONTEXTS] = { false }, wide;
	int covering = 0;

	if (darwin_board()->smmu.apps == 0) {
		return -1;
	}
	global = smmu_registers(&first_page, 0);
	scr0 = rd(global + SMMU_SCR0);
	matches = rd(global + SMMU_IDR0) & 0xff;
	idr1 = rd(global + SMMU_IDR1);
	contexts = idr1 & 0xff;
	/* with 16-bit stream numbers switched on "valid" moves from bit 31 of the one register to bit 10 of the other */
	wide = (scr0 & 1u << 3) != 0;
	if (matches > (SMMU_S2CR(0) - SMMU_SMR(0)) / 4) {
		matches = (SMMU_S2CR(0) - SMMU_SMR(0)) / 4;
	}
	for (uint32_t n = 0; n < matches; n++) {
		const uint32_t smr = rd(global + SMMU_SMR(n)), s2cr = rd(global + SMMU_S2CR(n)), bits = wide ? 0xffff : 0x7fff;
		const uint32_t stream = smr & bits, mask = smr >> 16 & bits;

		if (!(wide ? s2cr & 1u << 10 : smr & SMMU_SMR_VALID)) {
			continue;
		}
		valid++;
		used[s2cr & 0xff] = used[s2cr & 0xff] || (s2cr >> 16 & 3) == 0;
		for (unsigned s = 0; s < count; s++) {
			if (((stream ^ streams[s].id) & ~(mask | streams[s].mask) & bits) == 0) {
				say("%s: the SMMU's match register %u (stream %#x, mask %#x) covers stream %#x: %s %u\n", who, n, stream, mask,
				    streams[s].id, kinds[s2cr >> 16 & 3], s2cr & 0xff);
				covering++;
				break;
			}
		}
	}
	for (uint32_t c = 0; c < contexts; c++) {
		used_contexts += used[c];
	}
	say("%s: the SMMU is %s (scr0 %#x): a stream nobody matches %s; %u of %u match registers and %u of %u contexts are in use%s\n", who,
	    scr0 & 1 ? "OFF" : "on", scr0, scr0 & 1u << 10 ? "faults" : "passes untranslated", valid, matches, used_contexts, contexts,
	    count != 0 && covering == 0 ? ", none for this device" : "");
	return covering;
}
