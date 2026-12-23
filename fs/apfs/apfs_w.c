/*
 * Writing APFS: a container's transaction. See apfs_w.h.
 */

#include "apfs_w.h"
#include "apfs_node.h"

#define SM(w)           ((struct apfs_spaceman_phys *)(void *)(w)->sm)
#define NXSB(w)         ((struct apfs_nx_superblock *)(void *)(w)->nxsb)
#define MAIN(w)         (&SM(w)->sm_dev[APFS_SD_MAIN])
#ifndef MIN
#define MIN(a, b)       ((a) < (b) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b)       ((a) > (b) ? (a) : (b))
#endif

static int
fail(struct apfs_w *w, int err, const char *why)
{
	w->why = why;
	apfs_log("write: %s\n", why);
	return err;
}

void
apfs_w_obj_init(uint8_t *blk, uint64_t oid, apfs_xid_t xid, uint32_t type, uint32_t subtype)
{
	struct apfs_obj_phys *o = (struct apfs_obj_phys *)(void *)blk;

	memset(o->o_cksum, 0, sizeof(o->o_cksum));
	o->o_oid = oid;
	o->o_xid = xid;
	o->o_type = type;
	o->o_subtype = subtype;
}

static void
seal(uint8_t *blk, uint32_t bs)
{
	uint64_t sum = apfs_fletcher64(blk + 8, bs - 8);

	memcpy(blk, &sum, 8);
}

static void io_free(struct apfs_wiolist *l, uint32_t bs);

/* ---- the transaction's blocks ---- */

static inline void
clk(struct apfs_w *w)
{
	if (w->cache_lock != NULL) {
		w->cache_lock(w->cache_ctx);
	}
}

static inline void
cul(struct apfs_w *w)
{
	if (w->cache_unlock != NULL) {
		w->cache_unlock(w->cache_ctx);
	}
}

static struct apfs_wblk *
blk_find(struct apfs_w *w, uint64_t addr)
{
	for (struct apfs_wblk *b = w->hash[addr & (APFS_W_HASH - 1)]; b != NULL; b = b->next) {
		if (b->addr == addr) {
			return b;
		}
	}
	return NULL;
}

static void
lru_unlink(struct apfs_w *w, struct apfs_wblk *b)
{
	if (b->lru_prev != NULL) {
		b->lru_prev->lru_next = b->lru_next;
	} else {
		w->blocks = b->lru_next;
	}
	if (b->lru_next != NULL) {
		b->lru_next->lru_prev = b->lru_prev;
	} else {
		w->blocks_tail = b->lru_prev;
	}
	b->lru_prev = b->lru_next = NULL;
}

static void
lru_front(struct apfs_w *w, struct apfs_wblk *b)
{
	b->lru_prev = NULL;
	b->lru_next = w->blocks;
	if (w->blocks != NULL) {
		w->blocks->lru_prev = b;
	} else {
		w->blocks_tail = b;
	}
	w->blocks = b;
}

static struct apfs_wblk *
blk_new(struct apfs_w *w, uint64_t addr)
{
	struct apfs_wblk *b = apfs_alloc(sizeof(*b));

	if (b == NULL || (b->data = apfs_alloc(w->bs)) == NULL) {
		if (b != NULL) {
			apfs_free(b, sizeof(*b));
		}
		return NULL;
	}
	b->addr = addr;
	return b;
}

static void
blk_insert(struct apfs_w *w, struct apfs_wblk *b)
{
	b->next = w->hash[b->addr & (APFS_W_HASH - 1)];
	w->hash[b->addr & (APFS_W_HASH - 1)] = b;
	lru_front(w, b);
	w->nblocks++;
}

static struct apfs_wblk *
blk_add(struct apfs_w *w, uint64_t addr)
{
	struct apfs_wblk *b = blk_new(w, addr);

	if (b != NULL) {
		blk_insert(w, b);
	}
	return b;
}

static void
blk_free(struct apfs_w *w, struct apfs_wblk *b)
{
	apfs_free(b->data, w->bs);
	apfs_free(b, sizeof(*b));
}

/* B out of the table (its hash chain and the list) and freed */
static void
blk_drop(struct apfs_w *w, struct apfs_wblk *b)
{
	struct apfs_wblk **link = &w->hash[b->addr & (APFS_W_HASH - 1)];

	while (*link != NULL && *link != b) {
		link = &(*link)->next;
	}
	if (*link == b) {
		*link = b->next;
	}
	lru_unlink(w, b);
	if (b->dirty) {
		w->ndirty--;
	}
	w->nblocks--;
	blk_free(w, b);
}

static void
blk_drop_all(struct apfs_w *w)
{
	struct apfs_wblk *b = w->blocks, *next;

	for (; b != NULL; b = next) {
		next = b->lru_next;
		blk_free(w, b);
	}
	w->blocks = w->blocks_tail = NULL;
	w->nblocks = w->ndirty = 0;
	memset(w->hash, 0, sizeof(w->hash));
}

static void
blk_set_dirty(struct apfs_w *w, struct apfs_wblk *b)
{
	if (!b->dirty) {
		b->dirty = true;
		w->ndirty++;
	}
}

void
apfs_w_trim(struct apfs_w *w, uint64_t keep)
{
	clk(w);
	for (struct apfs_wblk *b = w->blocks_tail, *prev; b != NULL && w->nblocks > keep; b = prev) {
		prev = b->lru_prev;
		if (!b->dirty && !b->fresh) {
			blk_drop(w, b);
		}
	}
	cul(w);
}

uint64_t
apfs_w_space(struct apfs_w *w)
{
	return MAIN(w)->sm_free_count;
}

/*
 * Block ADDR: from the table (made the one used last), or read from the device -- without the table's lock, so
 * that readers sharing the writer's go on meanwhile -- and put in (unless another reader put it in first).
 */
int
apfs_w_read(struct apfs_w *w, uint64_t addr, uint8_t **out)
{
	struct apfs_wblk *b, *mine;
	int err;

	clk(w);
	if ((b = blk_find(w, addr)) != NULL) {
		lru_unlink(w, b);
		lru_front(w, b);
		*out = b->data;
		cul(w);
		return 0;
	}
	cul(w);
	if (addr >= w->block_count) {
		return fail(w, EIO, "a block past the container's end");
	}
	if ((mine = blk_new(w, addr)) == NULL) {
		return ENOMEM;
	}
	if ((err = w->dev.read(w->dev.ctx, addr * w->bs, mine->data, w->bs)) != 0) {
		blk_free(w, mine);
		return err;
	}
	clk(w);
	if ((b = blk_find(w, addr)) == NULL) {
		blk_insert(w, mine);
		b = mine;
		mine = NULL;
	}
	*out = b->data;
	cul(w);
	if (mine != NULL) {
		blk_free(w, mine);
	}
	return 0;
}

int
apfs_w_read_obj(struct apfs_w *w, uint64_t addr, uint8_t **out)
{
	struct apfs_wblk *b;
	bool check;
	int err;

	if ((err = apfs_w_read(w, addr, out)) != 0) {
		return err;
	}
	/* (once a block: what the transaction has made or changed is sealed at the commit, not before) */
	clk(w);
	b = blk_find(w, addr);
	check = b != NULL && !b->checked && !b->dirty && !b->fresh;
	cul(w);
	if (!check) {
		return 0;
	}
	if (!apfs_checksum_ok(*out, w->bs)) {
		apfs_log("write: block %llu: its checksum is wrong\n", (unsigned long long)addr);
		w->why = "an object whose checksum is wrong (its block written over?)";
		return EIO;
	}
	clk(w);
	if ((b = blk_find(w, addr)) != NULL) {
		b->checked = true;
	}
	cul(w);
	return 0;
}

bool
apfs_w_fresh(struct apfs_w *w, uint64_t addr)
{
	struct apfs_wblk *b;
	bool fresh;

	clk(w);
	b = blk_find(w, addr);
	fresh = b != NULL && b->fresh;
	cul(w);
	return fresh;
}

void
apfs_w_dirty(struct apfs_w *w, uint64_t addr)
{
	struct apfs_wblk *b;

	clk(w);
	if ((b = blk_find(w, addr)) != NULL) {
		blk_set_dirty(w, b);
	}
	cul(w);
}

/* ---- the free queues ---- */

/* Room in Q for one more entry */
static int
fq_room(struct apfs_wfq *q)
{
	if (q->count == q->room) {
		uint32_t room = q->room ? q->room * 2 : 64;
		struct apfs_wfq_ent *ent = apfs_alloc(room * sizeof(*ent));

		if (ent == NULL) {
			return ENOMEM;
		}
		if (q->ent != NULL) {
			memcpy(ent, q->ent, q->count * sizeof(*ent));
			apfs_free(q->ent, q->room * sizeof(*ent));
		}
		q->ent = ent;
		q->room = room;
	}
	return 0;
}

static int
fq_add(struct apfs_wfq *q, apfs_xid_t xid, uint64_t paddr, uint64_t count)
{
	uint32_t i = q->count;
	int err;

	if ((err = fq_room(q)) != 0) {
		return err;
	}
	/* sorted by (xid, paddr): a new one goes in its place */
	while (i > 0 && (q->ent[i - 1].xid > xid || (q->ent[i - 1].xid == xid && q->ent[i - 1].paddr > paddr))) {
		q->ent[i] = q->ent[i - 1];
		i--;
	}
	q->ent[i].xid = xid;
	q->ent[i].paddr = paddr;
	q->ent[i].count = count;
	q->count++;
	return 0;
}

static uint64_t
fq_blocks(const struct apfs_wfq *q)
{
	uint64_t n = 0;

	for (uint32_t i = 0; i < q->count; i++) {
		n += q->ent[i].count;
	}
	return n;
}

/* The records of an ephemeral free-queue tree node (and of its children) into Q */
static int fq_read_node(struct apfs_w *w, struct apfs_wfq *q, uint64_t oid, const uint8_t *cpm, uint32_t cpm_count, int depth);

/* ---- the checkpoint map of the live checkpoint ---- */

struct cpm_list {
	struct apfs_checkpoint_mapping *map;
	uint32_t count;
};

static uint64_t
cpm_find(const struct cpm_list *l, uint64_t oid, uint32_t *size)
{
	for (uint32_t i = 0; i < l->count; i++) {
		if (l->map[i].cpm_oid == oid) {
			if (size != NULL) {
				*size = l->map[i].cpm_size;
			}
			return (uint64_t)l->map[i].cpm_paddr;
		}
	}
	return 0;
}

static struct cpm_list w_cpm;   /* (the live checkpoint's map while apfs_w_open reads the ephemeral objects) */

static int
fq_read_node(struct apfs_w *w, struct apfs_wfq *q, uint64_t oid, const uint8_t *unused, uint32_t unused_count, int depth)
{
	uint64_t addr = cpm_find(&w_cpm, oid, NULL);
	uint8_t *blk = apfs_alloc(w->bs), *data = apfs_alloc(w->bs);
	struct apfs_enode *n = apfs_alloc(sizeof(*n));
	int err = 0;

	(void)unused;
	(void)unused_count;
	if (blk == NULL || data == NULL || n == NULL) {
		err = ENOMEM;
		goto out;
	}
	if (addr == 0 || depth > 4) {
		err = fail(w, EIO, "a free queue's node is not in the checkpoint map");
		goto out;
	}
	if ((err = w->dev.read(w->dev.ctx, addr * w->bs, blk, w->bs)) != 0) {
		goto out;
	}
	if (!apfs_checksum_ok(blk, w->bs) || apfs_enode_load(n, data, blk, w->bs, 16, 8) != 0) {
		err = fail(w, EIO, "a free queue's node does not read");
		goto out;
	}
	for (uint32_t i = 0; i < n->nrec && err == 0; i++) {
		const uint8_t *k = apfs_enode_key(n, i);
		apfs_xid_t xid;
		uint64_t paddr, count = 1;

		memcpy(&xid, k, 8);
		memcpy(&paddr, k + 8, 8);
		if (n->level > 0) {
			uint64_t child;

			memcpy(&child, apfs_enode_val(n, i), 8);
			err = fq_read_node(w, q, child, NULL, 0, depth + 1);
			continue;
		}
		if (!n->rec[i].ghost && n->rec[i].vlen == 8) {
			memcpy(&count, apfs_enode_val(n, i), 8);
		}
		err = fq_add(q, xid, paddr, count);
	}
out:
	if (blk != NULL) {
		apfs_free(blk, w->bs);
	}
	if (data != NULL) {
		apfs_free(data, w->bs);
	}
	if (n != NULL) {
		apfs_free(n, sizeof(*n));
	}
	return err;
}

/* ---- chunks ---- */

static struct apfs_chunk_info *
chunk_info(struct apfs_w *w, uint64_t chunk, struct apfs_wcib **cibp)
{
	uint32_t per = SM(w)->sm_chunks_per_cib;
	uint64_t c = chunk / per;
	struct apfs_chunk_info_block *cib;

	if (c >= w->cib_count) {
		return NULL;
	}
	cib = (struct apfs_chunk_info_block *)(void *)w->cib[c].data;
	if (chunk % per >= cib->cib_chunk_info_count) {
		return NULL;
	}
	if (cibp != NULL) {
		*cibp = &w->cib[c];
	}
	return &cib->cib_chunk_info[chunk % per];
}

/* Chunk CHUNK's bitmap, read or made (all zeroes for a chunk that has none) */
static int
chunk_bitmap(struct apfs_w *w, uint64_t chunk, struct apfs_wblk **out)
{
	struct apfs_chunk_info *ci = chunk_info(w, chunk, NULL);
	struct apfs_wblk *b;
	int err;

	if (ci == NULL) {
		return fail(w, EIO, "a chunk past the chunk-info blocks");
	}
	if (w->chunk_bm[chunk] != NULL) {
		*out = w->chunk_bm[chunk];
		return 0;
	}
	/* (kept apart from the block table: the bitmap moves at the commit, its old block freed) */
	b = apfs_alloc(sizeof(*b));
	if (b == NULL || (b->data = apfs_alloc(w->bs)) == NULL) {
		if (b != NULL) {
			apfs_free(b, sizeof(*b));
		}
		return ENOMEM;
	}
	b->addr = (uint64_t)ci->ci_bitmap_addr;
	if (b->addr != 0 && (err = w->dev.read(w->dev.ctx, b->addr * w->bs, b->data, w->bs)) != 0) {
		apfs_free(b->data, w->bs);
		apfs_free(b, sizeof(*b));
		return err;
	}
	w->chunk_bm[chunk] = b;
	*out = b;
	return 0;
}

/* A chunk bitmap changed: one more block of the pool the commit gives back, if it is one the live checkpoint has */
static inline void
bm_dirty(struct apfs_w *w, struct apfs_wblk *bm)
{
	if (!bm->dirty) {
		bm->dirty = true;
		w->moves += bm->addr != 0 && !bm->fresh;
	}
}

/* ...and a chunk-info block */
static inline void
cib_dirty(struct apfs_w *w, struct apfs_wcib *cib)
{
	if (!cib->dirty) {
		cib->dirty = true;
		w->moves += cib->addr != 0 && !cib->fresh;
	}
}

static inline bool
bit_get(const uint8_t *bm, uint64_t i)
{
	return (bm[i >> 3] >> (i & 7)) & 1;
}

static inline void
bit_set(uint8_t *bm, uint64_t i, bool on)
{
	if (on) {
		bm[i >> 3] |= (uint8_t)(1u << (i & 7));
	} else {
		bm[i >> 3] &= (uint8_t)~(1u << (i & 7));
	}
}

/* Blocks ADDR..+COUNT marked used (ON) or free in the main device's bitmaps, the counts kept */
static int
mark_main(struct apfs_w *w, uint64_t addr, uint64_t count, bool on)
{
	uint32_t bpc = SM(w)->sm_blocks_per_chunk;

	for (uint64_t a = addr; a < addr + count; a++) {
		uint64_t chunk = a / bpc;
		struct apfs_wcib *cib;
		struct apfs_chunk_info *ci = chunk_info(w, chunk, &cib);
		struct apfs_wblk *bm;
		int err;

		if (ci == NULL) {
			return fail(w, EIO, "a block past the chunks");
		}
		if ((err = chunk_bitmap(w, chunk, &bm)) != 0) {
			return err;
		}
		if (bit_get(bm->data, a % bpc) == on) {
			return fail(w, EIO, on ? "a block allocated twice" : "a block freed twice");
		}
		bit_set(bm->data, a % bpc, on);
		bm_dirty(w, bm);
		ci->ci_free_count += on ? -1 : 1;
		ci->ci_xid = w->xid;
		cib_dirty(w, cib);
		MAIN(w)->sm_free_count += on ? (uint64_t)-1 : 1;
	}
	return 0;
}

/* ---- the internal pool ---- */

static uint64_t
ip_alloc(struct apfs_w *w)
{
	struct apfs_spaceman_phys *sm = SM(w);

	for (uint64_t i = 0; i < sm->sm_ip_block_count; i++) {
		if (!bit_get(w->ipbm, i)) {
			bit_set(w->ipbm, i, true);
			return (uint64_t)sm->sm_ip_base + i;
		}
	}
	return 0;
}

static bool
in_ip(struct apfs_w *w, uint64_t addr)
{
	struct apfs_spaceman_phys *sm = SM(w);

	return addr >= (uint64_t)sm->sm_ip_base && addr < (uint64_t)sm->sm_ip_base + sm->sm_ip_block_count;
}

/* ---- opening ---- */

static uint16_t *
sm16(struct apfs_w *w, uint32_t off)
{
	return off + 2 <= w->sm_size ? (uint16_t *)(void *)(w->sm + off) : NULL;
}

static uint64_t *
sm64(struct apfs_w *w, uint32_t off)
{
	return off + 8 <= w->sm_size ? (uint64_t *)(void *)(w->sm + off) : NULL;
}

/*
 * Records the internal pool's free queue may hold within its node limit: a root alone, or a root over LIMIT - 1
 * leaves (counted as records of 16-byte keys and 8-byte values, though the pool's are ghosts and take less)
 */
static uint64_t
ip_queue_room(struct apfs_w *w)
{
	const uint64_t limit = SM(w)->sm_fq[APFS_SFQ_IP].sfq_tree_node_limit;

	if (limit == 0) {
		return UINT64_MAX / 4;
	}
	return limit == 1 ? (w->bs - 56 - 40) / 28 : (limit - 1) * ((w->bs - 56) / 28);
}

/* What giving back ADDR..+COUNT to the bitmaps would add to the moves (struct apfs_w): bitmaps and chunk-info blocks not yet changed */
static uint64_t
flush_moves(struct apfs_w *w, uint64_t addr, uint64_t count)
{
	const uint64_t bpc = SM(w)->sm_blocks_per_chunk, per = SM(w)->sm_chunks_per_cib;
	uint64_t n = 0, last_cib = UINT64_MAX;

	for (uint64_t c = addr / bpc; count != 0 && c <= (addr + count - 1) / bpc && c < w->chunk_count; c++) {
		struct apfs_wcib *cib;
		struct apfs_chunk_info *ci = chunk_info(w, c, &cib);
		struct apfs_wblk *bm = w->chunk_bm[c];

		if (ci == NULL) {
			break;
		}
		if (bm != NULL ? !bm->dirty && bm->addr != 0 && !bm->fresh : ci->ci_bitmap_addr != 0) {
			n++;
		}
		if (c / per != last_cib) {
			last_cib = c / per;
			n += !cib->dirty && cib->addr != 0 && !cib->fresh;
		}
	}
	return n;
}

/*
 * The blocks the queue Q holds that the transaction about to begin may have again: back to their bitmap -- the main
 * queue's only as far as the bitmaps they change leave the pool's queue room at the commit, the rest kept for later
 */
static int
fq_flush(struct apfs_w *w, int which)
{
	struct apfs_wfq *q = &w->fq[which];
	const uint64_t room = ip_queue_room(w), budget = room > 64 ? room - 32 : room / 2;
	uint32_t kept = 0;
	int err;

	for (uint32_t i = 0; i < q->count; i++) {
		struct apfs_wfq_ent *e = &q->ent[i];

		/* (a block freed in transaction N is one N-1 used: free again once N is on the medium) */
		if (e->xid > w->durable) {
			q->ent[kept++] = *e;
			continue;
		}
		if (which == APFS_SFQ_MAIN && w->moves != 0 && w->moves + flush_moves(w, e->paddr, e->count) > budget) {
			q->ent[kept++] = *e;
			continue;
		}
		if (which == APFS_SFQ_IP) {
			for (uint64_t a = e->paddr; a < e->paddr + e->count; a++) {
				if (!in_ip(w, a)) {
					return fail(w, EIO, "the internal pool's free queue holds a block outside it");
				}
				bit_set(w->ipbm, a - (uint64_t)SM(w)->sm_ip_base, false);
			}
		} else if ((err = mark_main(w, e->paddr, e->count, false)) != 0) {
			return err;
		}
	}
	q->count = kept;
	return 0;
}

int
apfs_w_open(struct apfs_w *w, const struct apfs_dev *dev)
{
	uint8_t *blk = NULL;
	uint64_t best = 0, desc_base;
	apfs_xid_t best_xid = 0;
	uint32_t desc_blocks, desc_index, desc_len;
	struct apfs_nx_superblock *nx;
	int err;

	memset(w, 0, sizeof(*w));
	w->dev = *dev;
	w->bs = APFS_NX_MINIMUM_BLOCK_SIZE;
	if ((w->nxsb = apfs_alloc(w->bs)) == NULL || (blk = apfs_alloc(w->bs)) == NULL) {
		err = ENOMEM;
		goto out;
	}
	if ((err = dev->read(dev->ctx, 0, blk, w->bs)) != 0) {
		goto out;
	}
	nx = (struct apfs_nx_superblock *)(void *)blk;
	if (nx->nx_magic != APFS_NX_MAGIC || nx->nx_block_size != APFS_NX_MINIMUM_BLOCK_SIZE) {
		err = fail(w, EINVAL, "not an APFS container of 4096-byte blocks");
		goto out;
	}
	w->block_count = nx->nx_block_count;
	desc_base = (uint64_t)nx->nx_xp_desc_base;
	desc_blocks = nx->nx_xp_desc_blocks;
	if (desc_blocks == 0 || (desc_blocks & 0x80000000u) || desc_base + desc_blocks > w->block_count ||
	    (nx->nx_xp_data_blocks & 0x80000000u)) {
		err = fail(w, EINVAL, "a checkpoint ring this writer does not handle (not contiguous)");
		goto out;
	}
	for (uint32_t i = 0; i < desc_blocks; i++) {
		if (dev->read(dev->ctx, (desc_base + i) * w->bs, blk, w->bs) != 0 || !apfs_checksum_ok(blk, w->bs)) {
			continue;
		}
		if ((nx->nx_o.o_type & APFS_OBJECT_TYPE_MASK) == APFS_OBJECT_TYPE_NX_SUPERBLOCK && nx->nx_magic == APFS_NX_MAGIC &&
		    nx->nx_o.o_xid > best_xid) {
			best_xid = nx->nx_o.o_xid;
			best = desc_base + i;
		}
	}
	if (best == 0) {
		err = fail(w, EIO, "no container superblock in the descriptor ring");
		goto out;
	}
	if ((err = dev->read(dev->ctx, best * w->bs, w->nxsb, w->bs)) != 0) {
		goto out;
	}
	nx = NXSB(w);
	w->xid = nx->nx_next_xid;
	w->durable = best_xid;
	w->live = (struct apfs_wlive){ best, 0, best_xid, desc_base, desc_blocks };
	memcpy(&w->live.sum, w->nxsb, 8);
	if (w->xid != best_xid + 1) {
		err = fail(w, EIO, "the live superblock's next xid is not its own plus one");
		goto out;
	}
	/* the live checkpoint's maps: the descriptor blocks before its superblock */
	desc_index = nx->nx_xp_desc_index;
	desc_len = nx->nx_xp_desc_len;
	w_cpm.count = 0;
	w_cpm.map = NULL;
	for (uint32_t i = 0; i + 1 < desc_len; i++) {
		uint64_t at = desc_base + (desc_index + i) % desc_blocks;
		struct apfs_checkpoint_map_phys *cpm = (struct apfs_checkpoint_map_phys *)(void *)blk;
		struct apfs_checkpoint_mapping *more;

		if ((err = dev->read(dev->ctx, at * w->bs, blk, w->bs)) != 0) {
			goto out;
		}
		if (!apfs_checksum_ok(blk, w->bs) || (cpm->cpm_o.o_type & APFS_OBJECT_TYPE_MASK) != APFS_OBJECT_TYPE_CHECKPOINT_MAP ||
		    cpm->cpm_o.o_xid != best_xid || cpm->cpm_count > (w->bs - 40) / sizeof(struct apfs_checkpoint_mapping)) {
			err = fail(w, EIO, "the live checkpoint's map does not read");
			goto out;
		}
		more = apfs_alloc((w_cpm.count + cpm->cpm_count + 1) * sizeof(*more));
		if (more == NULL) {
			err = ENOMEM;
			goto out;
		}
		if (w_cpm.map != NULL) {
			memcpy(more, w_cpm.map, w_cpm.count * sizeof(*more));
			apfs_free(w_cpm.map, (w_cpm.count + 1) * sizeof(*more));
		}
		memcpy(more + w_cpm.count, cpm->cpm_map, cpm->cpm_count * sizeof(*more));
		w_cpm.map = more;
		w_cpm.count += cpm->cpm_count;
		/* (allocated one entry long, so that the free above always knows the size) */
		w_cpm.map = more;
	}
	/* the space manager and the reaper */
	w->sm_oid = nx->nx_spaceman_oid;
	w->reaper_oid = nx->nx_reaper_oid;
	{
		uint32_t size = 0;
		uint64_t addr = cpm_find(&w_cpm, w->sm_oid, &size);

		if (addr == 0 || size == 0 || size % w->bs != 0 || size > 16 * w->bs) {
			err = fail(w, EIO, "no space manager in the checkpoint map");
			goto out;
		}
		w->sm_size = size;
		if ((w->sm = apfs_alloc(size)) == NULL) {
			err = ENOMEM;
			goto out;
		}
		for (uint32_t k = 0; k < size / w->bs; k++) {
			uint64_t at = addr + k;

			/* (an ephemeral object of several blocks is contiguous in the data ring, or wraps) */
			if (at >= (uint64_t)nx->nx_xp_data_base + nx->nx_xp_data_blocks) {
				at -= nx->nx_xp_data_blocks;
			}
			if ((err = dev->read(dev->ctx, at * w->bs, w->sm + k * w->bs, w->bs)) != 0) {
				goto out;
			}
		}
		addr = cpm_find(&w_cpm, w->reaper_oid, &size);
		if (addr == 0 || size != w->bs || (w->reaper = apfs_alloc(w->bs)) == NULL ||
		    dev->read(dev->ctx, addr * w->bs, w->reaper, w->bs) != 0) {
			err = fail(w, EIO, "no reaper in the checkpoint map");
			goto out;
		}
	}
	if (MAIN(w)->sm_cab_count != 0 || SM(w)->sm_dev[APFS_SD_TIER2].sm_block_count != 0) {
		err = fail(w, ENOTSUP, "cib-address blocks or a second device: not handled");
		goto out;
	}
	/* the free queues */
	for (int q = 0; q < 2; q++) {
		w->fq[q].tree_oid = SM(w)->sm_fq[q].sfq_tree_oid;
		if (w->fq[q].tree_oid != 0 && (err = fq_read_node(w, &w->fq[q], w->fq[q].tree_oid, NULL, 0, 0)) != 0) {
			goto out;
		}
	}
	/* the internal pool's bitmap: block i of it at the ring slot sm_ip_bitmap_offset[i] says */
	{
		struct apfs_spaceman_phys *sm = SM(w);
		uint32_t n = sm->sm_ip_bm_size_in_blocks;

		if (n == 0 || n > 16 || sm->sm_ip_block_count > (uint64_t)n * w->bs * 8) {
			err = fail(w, EIO, "the internal pool's bitmap makes no sense");
			goto out;
		}
		if ((w->ipbm = apfs_alloc(n * w->bs)) == NULL) {
			err = ENOMEM;
			goto out;
		}
		for (uint32_t i = 0; i < n; i++) {
			uint16_t *slot = sm16(w, sm->sm_ip_bitmap_offset + 2 * i);

			if (slot == NULL || *slot >= sm->sm_ip_bm_block_count ||
			    (err = dev->read(dev->ctx, ((uint64_t)sm->sm_ip_bm_base + *slot) * w->bs, w->ipbm + i * w->bs, w->bs)) != 0) {
				err = err ? err : fail(w, EIO, "the internal pool's bitmap does not read");
				goto out;
			}
		}
	}
	/* the chunk-info blocks */
	{
		struct apfs_spaceman_device *d = MAIN(w);

		w->cib_count = d->sm_cib_count;
		w->chunk_count = d->sm_chunk_count;
		w->cib = apfs_alloc(w->cib_count * sizeof(*w->cib));
		w->chunk_bm = apfs_alloc(w->chunk_count * sizeof(*w->chunk_bm));
		if (w->cib == NULL || w->chunk_bm == NULL) {
			err = ENOMEM;
			goto out;
		}
		for (uint32_t c = 0; c < w->cib_count; c++) {
			uint64_t *addr = sm64(w, d->sm_addr_offset + 8 * c);

			if (addr == NULL || (w->cib[c].data = apfs_alloc(w->bs)) == NULL) {
				err = addr == NULL ? fail(w, EIO, "the chunk-info addresses run past the space manager") : ENOMEM;
				goto out;
			}
			w->cib[c].addr = *addr;
			if ((err = dev->read(dev->ctx, *addr * w->bs, w->cib[c].data, w->bs)) != 0) {
				goto out;
			}
		}
	}
	/* what the queues hold from before this transaction: free again */
	if ((err = fq_flush(w, APFS_SFQ_IP)) != 0 || (err = fq_flush(w, APFS_SFQ_MAIN)) != 0) {
		goto out;
	}
	err = 0;
out:
	if (w_cpm.map != NULL) {
		apfs_free(w_cpm.map, (w_cpm.count + 1) * sizeof(*w_cpm.map));
		w_cpm.map = NULL;
		w_cpm.count = 0;
	}
	if (blk != NULL) {
		apfs_free(blk, APFS_NX_MINIMUM_BLOCK_SIZE);
	}
	if (err != 0) {
		apfs_w_close(w);
	}
	return err;
}

void
apfs_w_close(struct apfs_w *w)
{
	io_free(w->pending, w->bs);
	w->pending = NULL;
	blk_drop_all(w);
	if (w->chunk_bm != NULL) {
		for (uint64_t i = 0; i < w->chunk_count; i++) {
			if (w->chunk_bm[i] != NULL) {
				apfs_free(w->chunk_bm[i]->data, w->bs);
				apfs_free(w->chunk_bm[i], sizeof(struct apfs_wblk));
			}
		}
		apfs_free(w->chunk_bm, w->chunk_count * sizeof(*w->chunk_bm));
	}
	if (w->cib != NULL) {
		for (uint32_t c = 0; c < w->cib_count; c++) {
			if (w->cib[c].data != NULL) {
				apfs_free(w->cib[c].data, w->bs);
			}
		}
		apfs_free(w->cib, w->cib_count * sizeof(*w->cib));
	}
	for (int q = 0; q < 2; q++) {
		if (w->fq[q].ent != NULL) {
			apfs_free(w->fq[q].ent, w->fq[q].room * sizeof(*w->fq[q].ent));
		}
	}
	if (w->ipbm != NULL) {
		apfs_free(w->ipbm, SM(w)->sm_ip_bm_size_in_blocks * w->bs);
	}
	if (w->sm != NULL) {
		apfs_free(w->sm, w->sm_size);
	}
	if (w->reaper != NULL) {
		apfs_free(w->reaper, w->bs);
	}
	if (w->nxsb != NULL) {
		apfs_free(w->nxsb, w->bs);
	}
	memset(w, 0, sizeof(*w));
}

/* ---- allocation ---- */

/* In chunk bitmap BM of BLOCKS bits, the first run of COUNT clear bits from FROM on, before TO; -1 if none */
static int64_t
bm_find_run(const uint8_t *bm, uint64_t blocks, uint64_t from, uint64_t to, uint64_t count)
{
	uint64_t run = 0, i = from;

	if (to > blocks) {
		to = blocks;
	}
	while (i < to) {
		if ((i & 63) == 0 && i + 64 <= to) {
			uint64_t word;

			memcpy(&word, bm + i / 8, 8);
			if (word == ~0ULL) {
				run = 0;
				i += 64;
				continue;
			}
			if (word == 0) {
				if (run + 64 >= count) {
					return (int64_t)(i + (count - run) - count);
				}
				run += 64;
				i += 64;
				continue;
			}
		}
		run = (bm[i / 8] >> (i % 8)) & 1 ? 0 : run + 1;
		i++;
		if (run == count) {
			return (int64_t)(i - count);
		}
	}
	return -1;
}

int
apfs_w_alloc_run(struct apfs_w *w, uint64_t count, uint64_t *addr)
{
	uint32_t bpc = SM(w)->sm_blocks_per_chunk;
	uint64_t first, start_off;
	int err;

	if (count == 0 || count > bpc) {
		return fail(w, EINVAL, "a run of no blocks, or longer than a chunk");
	}
	/* from where the last one ended, round the chunks once (the first again, from its start, at the end) */
	first = (w->hint / bpc) % (w->chunk_count ? w->chunk_count : 1);
	start_off = w->hint % bpc;
	for (uint64_t k = 0; k <= w->chunk_count; k++) {
		uint64_t c = (first + k) % w->chunk_count;
		struct apfs_chunk_info *ci = chunk_info(w, c, NULL);
		struct apfs_wblk *bm;
		uint64_t from = k == 0 ? start_off : 0, to = k == w->chunk_count ? start_off + count : ~0ULL;
		int64_t at;

		if (ci == NULL || ci->ci_free_count < count) {
			continue;
		}
		if ((err = chunk_bitmap(w, c, &bm)) != 0) {
			return err;
		}
		if ((at = bm_find_run(bm->data, ci->ci_block_count, from, to, count)) < 0) {
			continue;
		}
		*addr = (uint64_t)ci->ci_addr + (uint64_t)at;
		if ((err = mark_main(w, *addr, count, true)) != 0) {
			return err;
		}
		w->hint = *addr + count;
		w->allocated += count;
		if (w->account != NULL) {
			*w->account += (int64_t)count;
		}
		return 0;
	}
	return fail(w, ENOSPC, "no free run of blocks that long");
}

int
apfs_w_alloc(struct apfs_w *w, uint64_t *addr, uint8_t **out)
{
	struct apfs_wblk *b;
	int err = apfs_w_alloc_run(w, 1, addr);

	if (err != 0) {
		return err;
	}
	clk(w);
	if ((b = blk_find(w, *addr)) == NULL && (b = blk_add(w, *addr)) == NULL) {
		cul(w);
		return ENOMEM;
	}
	memset(b->data, 0, w->bs);
	blk_set_dirty(w, b);
	b->fresh = true;
	*out = b->data;
	cul(w);
	return 0;
}

int
apfs_w_free(struct apfs_w *w, uint64_t addr, uint64_t count)
{
	struct apfs_wblk *b;

	/* a block allocated in this transaction and freed in it: free at once (nothing on disk names it) */
	clk(w);
	if (count == 1 && (b = blk_find(w, addr)) != NULL && b->fresh) {
		blk_drop(w, b);
		cul(w);
		w->allocated--;
		if (w->account != NULL) {
			*w->account -= 1;
		}
		return mark_main(w, addr, 1, false);
	}
	/* a block of metadata made over: the copy held of what it was is of no use to anybody any more */
	for (uint64_t a = addr; count <= 16 && a < addr + count; a++) {
		if ((b = blk_find(w, a)) != NULL && !b->dirty && !b->fresh) {
			blk_drop(w, b);
		}
	}
	cul(w);
	w->freed += count;
	if (w->account != NULL) {
		*w->account -= (int64_t)count;
	}
	return fq_add(&w->fq[APFS_SFQ_MAIN], w->xid, addr, count);
}

int
apfs_w_cow(struct apfs_w *w, uint64_t addr, uint64_t *new_addr, uint8_t **out)
{
	struct apfs_wblk *old;
	uint8_t *from, *to;
	int err;

	clk(w);
	if ((old = blk_find(w, addr)) != NULL && old->fresh) {
		blk_set_dirty(w, old);
		*new_addr = addr;
		*out = old->data;
		cul(w);
		return 0;
	}
	cul(w);
	if ((err = apfs_w_read(w, addr, &from)) != 0) {
		return err;
	}
	if ((err = apfs_w_alloc(w, new_addr, &to)) != 0) {
		return err;
	}
	if ((err = apfs_w_read(w, addr, &from)) != 0) {        /* (the table may have grown: again) */
		return err;
	}
	memcpy(to, from, w->bs);
	((struct apfs_obj_phys *)(void *)to)->o_xid = w->xid;
	if ((((struct apfs_obj_phys *)(void *)to)->o_type & APFS_OBJ_STORAGETYPE_MASK) == APFS_OBJ_PHYSICAL) {
		((struct apfs_obj_phys *)(void *)to)->o_oid = *new_addr;
	}
	*out = to;
	return apfs_w_free(w, addr, 1);
}

uint64_t
apfs_w_next_oid(struct apfs_w *w)
{
	return NXSB(w)->nx_next_oid++;
}

/* ---- growing ---- */

/* newfs_apfs's node limits of the free queues, for a container of so many chunks, so many blocks (apfsck holds to them) */
static uint16_t
ip_queue_limit(uint64_t chunks)
{
	uint64_t n = 3 * (chunks + 751) / 1127 - 1;

	return (uint16_t)(n == 2 ? 3 : MIN(n, 0xffff));
}

static uint16_t
main_queue_limit(uint64_t blocks)
{
	uint64_t n = blocks < 0x40000 ? 1 + (blocks - 1) / 4544 : blocks < 0x100000 ? 116 + (blocks - 261281) / 2272 : 512;

	return (uint16_t)(n == 2 ? 3 : n);
}

/* The chunk bitmap for a chunk the transaction adds (all free: no bits, no block yet) */
static struct apfs_wblk *
bm_new(struct apfs_w *w)
{
	struct apfs_wblk *b = apfs_alloc(sizeof(*b));

	if (b != NULL && (b->data = apfs_alloc(w->bs)) == NULL) {
		apfs_free(b, sizeof(*b));
		b = NULL;
	}
	return b;
}

int
apfs_w_grow(struct apfs_w *w, uint64_t want, uint64_t *now)
{
	struct apfs_spaceman_phys *sm = SM(w);
	struct apfs_spaceman_device *d = MAIN(w);
	const uint64_t bpc = sm->sm_blocks_per_chunk, per = sm->sm_chunks_per_cib, old = w->block_count;
	const uint64_t ip_old = sm->sm_ip_block_count, ip_base_old = sm->sm_ip_base;
	const uint64_t old_chunks = w->chunk_count, old_cibs = w->cib_count;
	uint64_t blocks = want, chunks, cibs, ip, max_chunks, max_cibs;
	struct apfs_wcib *cib = NULL;
	struct apfs_wblk **bms = NULL;
	bool move_ip;
	int err = 0;

	*now = old;
	if (want <= old) {
		return 0;
	}
	if (bpc != (uint64_t)w->bs * 8 || per == 0 || d->sm_block_count != old || d->sm_cab_count != 0 ||
	    d->sm_chunk_count != old_chunks || d->sm_cib_count != old_cibs || old_chunks == 0 ||
	    d->sm_addr_offset > w->sm_size || w->fq[APFS_SFQ_IP].count != 0 || w->ndirty != 0) {
		return fail(w, EINVAL, "a container this writer does not grow (or a transaction that changed something)");
	}
	/* what the space manager can say: its chunk-info blocks' addresses in its own object, the pool within its bitmap */
	max_cibs = (w->sm_size - d->sm_addr_offset) / 8;
	max_chunks = MIN(max_cibs * per, (uint64_t)sm->sm_ip_bm_size_in_blocks * w->bs * 8 / 3);
	while (max_chunks != 0 && 3 * (max_chunks + (max_chunks + per - 1) / per) > MIN((uint64_t)sm->sm_ip_bm_size_in_blocks * w->bs * 8, bpc)) {
		max_chunks--;
	}
	blocks = MIN(blocks, max_chunks * bpc);
	if (blocks <= old) {
		return 0;
	}
	chunks = (blocks + bpc - 1) / bpc;
	cibs = (chunks + per - 1) / per;
	ip = 3 * (chunks + cibs);
	move_ip = ip > ip_old;
	if ((move_ip && blocks - old < ip) || (!move_ip && (chunks != old_chunks || cibs != old_cibs))) {
		return 0;                       /* (too little added to hold the pool it would need) */
	}

	/* what may fail, before anything changes: the memory, every chunk bitmap the pool holds read (and the last one) */
	cib = apfs_alloc(cibs * sizeof(*cib));
	bms = apfs_alloc(chunks * sizeof(*bms));
	if (cib == NULL || bms == NULL || fq_room(&w->fq[APFS_SFQ_MAIN]) != 0) {
		err = ENOMEM;
		goto undo;
	}
	for (uint64_t c = old_cibs; c < cibs; c++) {
		if ((cib[c].data = apfs_alloc(w->bs)) == NULL) {
			err = ENOMEM;
			goto undo;
		}
	}
	for (uint64_t c = 0; c < old_chunks; c++) {
		struct apfs_chunk_info *ci = chunk_info(w, c, NULL);
		struct apfs_wblk *bm;

		if (ci == NULL || (uint64_t)ci->ci_addr != c * bpc) {
			err = fail(w, EIO, "the chunk-info blocks do not cover the container");
			goto undo;
		}
		if ((move_ip && ci->ci_bitmap_addr != 0) || c == old_chunks - 1) {
			if ((err = chunk_bitmap(w, c, &bm)) != 0) {
				goto undo;
			}
			if (move_ip && bm->addr != 0 && (bm->addr < ip_base_old || bm->addr >= ip_base_old + ip_old || bm->fresh)) {
				err = fail(w, EINVAL, "a chunk bitmap outside the internal pool: the container is not grown");
				goto undo;
			}
		}
	}
	for (uint64_t c = 0; move_ip && c < old_cibs; c++) {
		if (w->cib[c].addr < ip_base_old || w->cib[c].addr >= ip_base_old + ip_old || w->cib[c].fresh) {
			err = fail(w, EINVAL, "a chunk-info block outside the internal pool: the container is not grown");
			goto undo;
		}
	}
	/* (the bitmaps of the chunks the new pool goes in, made now) */
	for (uint64_t c = old / bpc; move_ip && c <= (old + ip - 1) / bpc; c++) {
		if (c >= old_chunks && (bms[c] = bm_new(w)) == NULL) {
			err = ENOMEM;
			goto undo;
		}
	}

	/* from here on nothing fails: the new chunks and chunk-info blocks */
	memcpy(cib, w->cib, old_cibs * sizeof(*cib));
	memcpy(bms, w->chunk_bm, old_chunks * sizeof(*bms));
	apfs_free(w->cib, old_cibs * sizeof(*w->cib));
	apfs_free(w->chunk_bm, old_chunks * sizeof(*w->chunk_bm));
	w->cib = cib;
	w->chunk_bm = bms;
	w->cib_count = (uint32_t)cibs;
	w->chunk_count = chunks;
	for (uint64_t c = old_cibs; c < cibs; c++) {
		((struct apfs_chunk_info_block *)(void *)cib[c].data)->cib_index = (uint32_t)c;
	}
	{
		/* the last chunk, if it was short: the blocks past its end were no blocks, nor were their bits */
		struct apfs_wcib *lc;
		struct apfs_chunk_info *ci = chunk_info(w, old_chunks - 1, &lc);
		struct apfs_wblk *bm = w->chunk_bm[old_chunks - 1];
		const uint64_t n = MIN(bpc - ci->ci_block_count, blocks - old);

		if (n != 0) {
			for (uint64_t i = ci->ci_block_count; i < ci->ci_block_count + n; i++) {
				bit_set(bm->data, i, false);
			}
			if (bm->addr != 0) {
				bm_dirty(w, bm);
			}
			ci->ci_block_count += (uint32_t)n;
			ci->ci_free_count += (uint32_t)n;
			ci->ci_xid = w->xid;
			cib_dirty(w, lc);
			d->sm_free_count += n;
		}
	}
	for (uint64_t c = old_chunks; c < chunks; c++) {
		struct apfs_chunk_info_block *b = (struct apfs_chunk_info_block *)(void *)cib[c / per].data;
		struct apfs_chunk_info *ci = &b->cib_chunk_info[c % per];
		const uint64_t n = MIN(bpc, blocks - c * bpc);

		ci->ci_xid = w->xid;
		ci->ci_addr = (apfs_paddr_t)(c * bpc);
		ci->ci_block_count = (uint32_t)n;
		ci->ci_free_count = (uint32_t)n;
		ci->ci_bitmap_addr = 0;
		b->cib_chunk_info_count = (uint32_t)(c % per + 1);
		cib_dirty(w, &cib[c / per]);
		d->sm_free_count += n;
	}
	if (sm->sm_dev[APFS_SD_TIER2].sm_addr_offset == d->sm_addr_offset + 8 * old_cibs) {
		sm->sm_dev[APFS_SD_TIER2].sm_addr_offset = (uint32_t)(d->sm_addr_offset + 8 * cibs);   /* (newfs_apfs's: right after) */
	}
	d->sm_block_count = blocks;
	d->sm_chunk_count = chunks;
	d->sm_cib_count = (uint32_t)cibs;

	/*
	 * The pool, to the start of what is added, the same block where it was in it: the bitmaps and chunk-info blocks
	 * in it written there (none of them into the pool's free queue, the old pool given back whole to the main one,
	 * from the next transaction on), its bitmap as it was
	 */
	if (move_ip) {
		const uint64_t to = old;

		(void)mark_main(w, to, ip, true);       /* (new blocks, their bitmaps made above: it cannot fail) */
		(void)fq_add(&w->fq[APFS_SFQ_MAIN], w->xid, ip_base_old, ip_old);
		for (uint64_t i = ip_old; i < ip; i++) {
			bit_set(w->ipbm, i, false);
		}
		for (uint64_t c = 0; c < old_chunks; c++) {
			struct apfs_chunk_info *ci = chunk_info(w, c, NULL);
			struct apfs_wblk *bm = w->chunk_bm[c];

			if (bm == NULL || bm->addr == 0) {
				continue;
			}
			bm->addr = bm->addr - ip_base_old + to;
			ci->ci_bitmap_addr = (apfs_paddr_t)bm->addr;
			bm->fresh = true;
			bm->dirty = true;
		}
		sm->sm_ip_base = to;
		sm->sm_ip_block_count = ip;
		for (uint64_t c = 0; c < cibs; c++) {
			cib[c].addr = c < old_cibs ? cib[c].addr - ip_base_old + to : ip_alloc(w);
			cib[c].fresh = true;
			cib[c].dirty = true;
		}
		w->moves = 0;                   /* (all of the pool's are written where they are now) */
	}
	NXSB(w)->nx_block_count = blocks;
	w->block_count = blocks;
	{
		const uint64_t vols = MIN((blocks * w->bs + (512ull << 20) - 1) / (512ull << 20), 100);

		if (vols > NXSB(w)->nx_max_file_systems) {
			NXSB(w)->nx_max_file_systems = (uint32_t)vols;
		}
	}
	sm->sm_fq[APFS_SFQ_IP].sfq_tree_node_limit = MAX(sm->sm_fq[APFS_SFQ_IP].sfq_tree_node_limit, ip_queue_limit(chunks));
	sm->sm_fq[APFS_SFQ_MAIN].sfq_tree_node_limit = MAX(sm->sm_fq[APFS_SFQ_MAIN].sfq_tree_node_limit, main_queue_limit(blocks));
	*now = blocks;
	return 0;

undo:
	if (cib != NULL) {
		for (uint64_t c = old_cibs; c < cibs; c++) {
			if (cib[c].data != NULL) {
				apfs_free(cib[c].data, w->bs);
			}
		}
		apfs_free(cib, cibs * sizeof(*cib));
	}
	if (bms != NULL) {
		for (uint64_t c = old_chunks; c < chunks; c++) {
			if (bms[c] != NULL) {
				apfs_free(bms[c]->data, w->bs);
				apfs_free(bms[c], sizeof(*bms[c]));
			}
		}
		apfs_free(bms, chunks * sizeof(*bms));
	}
	return err;
}

/* ---- the commit ---- */

/* The ephemeral objects written at the commit: their oid, type, subtype and contents */
struct eph {
	uint64_t oid;
	uint32_t type, subtype;
	uint8_t *data;
	uint32_t size;
};

/* The ephemeral objects of a commit, a growing list */
struct ephs {
	struct eph *e;
	uint32_t    n, room;
};

static int
eph_push(struct ephs *l, struct eph e)
{
	if (l->n == l->room) {
		uint32_t room = l->room ? l->room * 2 : 16;
		struct eph *m = apfs_alloc(room * sizeof(*m));

		if (m == NULL) {
			return ENOMEM;
		}
		if (l->e != NULL) {
			memcpy(m, l->e, l->n * sizeof(*m));
			apfs_free(l->e, l->room * sizeof(*m));
		}
		l->e = m;
		l->room = room;
	}
	l->e[l->n++] = e;
	return 0;
}

/* A record of a free queue's tree as it is built: a leaf's (xid, paddr) -> count (a ghost for 1), an index's -> child */
struct fqrec {
	uint8_t  key[16];
	uint64_t val;
	bool     ghost;
};

/*
 * A free queue as an ephemeral tree, built from the bottom: its records into leaves as full as they go, the leaves'
 * first keys and identifiers into index nodes, and so on up until one node, the root, holds a level. (The root has
 * less room than the others, for its btree_info: a level is tried as the root first.)
 */
static int
fq_build(struct apfs_w *w, int which, struct ephs *out)
{
	struct apfs_wfq *q = &w->fq[which];
	struct apfs_spaceman_free_queue *sfq = &SM(w)->sm_fq[which];
	struct apfs_enode *n = apfs_alloc(sizeof(*n));
	uint8_t *data = apfs_alloc(w->bs);
	struct fqrec *lv = NULL, *up = NULL;
	uint32_t nlv = q->count, nup, nodes = 0, room = q->count + 1;
	uint16_t level = 0;
	int err = 0;

	lv = apfs_alloc(room * sizeof(*lv));
	up = apfs_alloc(room * sizeof(*up));
	if (n == NULL || data == NULL || lv == NULL || up == NULL) {
		err = ENOMEM;
		goto out;
	}
	for (uint32_t i = 0; i < q->count; i++) {
		memcpy(lv[i].key, &q->ent[i].xid, 8);
		memcpy(lv[i].key + 8, &q->ent[i].paddr, 8);
		lv[i].val = q->ent[i].count;
		lv[i].ghost = q->ent[i].count == 1;
	}
	for (;;) {
		bool root;
		uint32_t i = 0;

		/* does the level fit in a root? */
		apfs_enode_init(n, data, w->bs, APFS_BTNODE_ROOT | APFS_BTNODE_FIXED_KV_SIZE | (level == 0 ? APFS_BTNODE_LEAF : 0), level, 16, 8);
		root = apfs_enode_fits(n, nlv * 24, nlv);
		nup = 0;
		while (i < nlv || (root && nup == 0)) {
			uint8_t *blk;
			uint64_t oid;
			uint32_t from = i;

			apfs_enode_init(n, data, w->bs, (root ? APFS_BTNODE_ROOT : 0) | APFS_BTNODE_FIXED_KV_SIZE | (level == 0 ? APFS_BTNODE_LEAF : 0),
			    level, 16, 8);
			for (; i < nlv && apfs_enode_fits(n, lv[i].ghost ? 16 : 24, 1); i++) {
				if ((err = apfs_enode_insert(n, n->nrec, lv[i].key, 16, lv[i].ghost ? NULL : &lv[i].val, 8)) != 0) {
					goto out;
				}
			}
			if (i == from && nlv != 0) {
				err = fail(w, EIO, "a free queue's record fits in no node");
				goto out;
			}
			if (root) {
				struct apfs_btree_info *bi = (struct apfs_btree_info *)(void *)n->info;

				memset(n->info, 0, sizeof(n->info));
				bi->bt_fixed.bt_flags = APFS_BTREE_EPHEMERAL | APFS_BTREE_ALLOW_GHOSTS;
				bi->bt_fixed.bt_node_size = w->bs;
				bi->bt_fixed.bt_key_size = 16;
				bi->bt_fixed.bt_val_size = 8;
				bi->bt_longest_key = 16;
				bi->bt_longest_val = 8;
				bi->bt_key_count = q->count;
				bi->bt_node_count = nodes + 1;
			}
			if ((blk = apfs_alloc(w->bs)) == NULL) {
				err = ENOMEM;
				goto out;
			}
			if ((err = apfs_enode_store(n, blk)) != 0) {
				apfs_free(blk, w->bs);
				goto out;
			}
			oid = root ? q->tree_oid : apfs_w_next_oid(w);
			apfs_w_obj_init(blk, oid, w->xid, APFS_OBJ_EPHEMERAL | (root ? APFS_OBJECT_TYPE_BTREE : APFS_OBJECT_TYPE_BTREE_NODE),
			    APFS_OBJECT_TYPE_SPACEMAN_FREE_QUEUE);
			if ((err = eph_push(out, (struct eph){ oid, APFS_OBJ_EPHEMERAL | (root ? APFS_OBJECT_TYPE_BTREE : APFS_OBJECT_TYPE_BTREE_NODE),
			    APFS_OBJECT_TYPE_SPACEMAN_FREE_QUEUE, blk, w->bs })) != 0) {
				apfs_free(blk, w->bs);
				goto out;
			}
			nodes++;
			if (!root) {
				memcpy(up[nup].key, lv[from].key, 16);
				up[nup].val = oid;
				up[nup].ghost = false;
			}
			nup++;
		}
		if (root) {
			break;
		}
		/* the next level up: this one's nodes */
		{
			struct fqrec *t = lv;

			lv = up;
			up = t;
			nlv = nup;
			level++;
		}
		if (level > 8) {
			err = fail(w, EIO, "a free queue's tree too tall");
			goto out;
		}
	}
	if (sfq->sfq_tree_node_limit != 0 && nodes > sfq->sfq_tree_node_limit) {
		err = fail(w, ENOSPC, "a free queue past its node limit (a transaction too big: commit sooner)");
		goto out;
	}
	sfq->sfq_count = fq_blocks(q);
	sfq->sfq_oldest_xid = q->count != 0 ? q->ent[0].xid : 0;
out:
	if (lv != NULL) {
		apfs_free(lv, room * sizeof(*lv));
	}
	if (up != NULL) {
		apfs_free(up, room * sizeof(*up));
	}
	if (n != NULL) {
		apfs_free(n, sizeof(*n));
	}
	if (data != NULL) {
		apfs_free(data, w->bs);
	}
	return err;
}

/* Nodes the free queues' trees would take now, and their limits: for a writer to commit before it is too late */
bool
apfs_w_queues_full(struct apfs_w *w)
{
	/* (the records a node of 16-byte keys and 8-byte values holds, a root's, which has the least room) */
	const uint64_t per = (w->bs - 56 - 40) / 28;

	/*
	 * The internal pool's: what of it stays until the commit (what a transaction not yet on the medium gave back), a
	 * block for every chunk bitmap and chunk-info block the commit moves, and a margin for what one more change
	 * moves besides
	 */
	{
		uint64_t pending = 0;

		for (uint32_t i = 0; i < w->fq[APFS_SFQ_IP].count; i++) {
			pending += w->fq[APFS_SFQ_IP].ent[i].xid > w->durable;
		}
		if (pending + w->moves + 16 > ip_queue_room(w)) {
			return true;
		}
	}
	/* the main one's: the old blocks of what is written anew (a margin), its tree kept to half its limit */
	{
		const uint64_t limit = SM(w)->sm_fq[APFS_SFQ_MAIN].sfq_tree_node_limit;

		if (limit != 0 && (w->fq[APFS_SFQ_MAIN].count + 512 + per - 1) / per > (limit + 1) / 2) {
			return true;
		}
	}
	return false;
}

/*
 * Is LIVE still the newest container superblock of the descriptor ring, where this writer left it (struct apfs_wlive)?
 * 0; EBUSY, *WHY why, when another writer has made a checkpoint of its own live since; or a read's error.
 */
static int
live_check(const struct apfs_dev *dev, uint32_t bs, const struct apfs_wlive *live, const char **why)
{
	const uint32_t most = 64;       /* (blocks read at once) */
	uint8_t *buf;
	int err = 0;

	if (live->ring_blocks == 0) {
		return 0;
	}
	if ((buf = apfs_alloc((size_t)most * bs)) == NULL) {
		return ENOMEM;
	}
	for (uint32_t i = 0; i < live->ring_blocks && err == 0; i += most) {
		const uint32_t n = MIN(most, live->ring_blocks - i);

		if ((err = dev->read(dev->ctx, (live->ring_base + i) * bs, buf, (size_t)n * bs)) != 0) {
			break;
		}
		for (uint32_t k = 0; k < n; k++) {
			const uint8_t *blk = buf + (size_t)k * bs;
			const struct apfs_nx_superblock *nx = (const struct apfs_nx_superblock *)(const void *)blk;
			uint64_t sum;

			memcpy(&sum, blk, 8);
			if (live->ring_base + i + k == live->addr && sum != live->sum) {
				*why = "the live container superblock is not the one this writer left: another writer has the container";
				err = EBUSY;
				break;
			}
			if (sum != 0 && nx->nx_magic == APFS_NX_MAGIC && nx->nx_o.o_xid > live->xid &&
			    (nx->nx_o.o_type & APFS_OBJECT_TYPE_MASK) == APFS_OBJECT_TYPE_NX_SUPERBLOCK && apfs_checksum_ok(blk, bs)) {
				*why = "a container superblock newer than this writer's in the descriptor ring: another writer has the container";
				err = EBUSY;
				break;
			}
		}
	}
	apfs_free(buf, (size_t)most * bs);
	return err;
}

static int
dev_write(struct apfs_w *w, uint64_t addr, const uint8_t *data)
{
	if (w->defer) {
		struct apfs_wiolist *l = w->pending;
		uint8_t *copy;

		if (l == NULL) {
			if ((l = apfs_alloc(sizeof(*l))) == NULL) {
				return ENOMEM;
			}
			w->pending = l;
		}
		if (l->n == l->room) {
			uint32_t room = l->room ? l->room * 2 : 64;
			struct apfs_wio *v = apfs_alloc(room * sizeof(*v));

			if (v == NULL) {
				return ENOMEM;
			}
			if (l->v != NULL) {
				memcpy(v, l->v, l->n * sizeof(*v));
				apfs_free(l->v, l->room * sizeof(*v));
			}
			l->v = v;
			l->room = room;
		}
		if ((copy = apfs_alloc(w->bs)) == NULL) {
			return ENOMEM;
		}
		memcpy(copy, data, w->bs);
		l->v[l->n++] = (struct apfs_wio){ addr, copy };
		return 0;
	}
	if (w->dev.write == NULL) {
		return fail(w, EROFS, "a device that is not written");
	}
	return w->dev.write(w->dev.ctx, addr * w->bs, data, w->bs);
}

/* The flush before the container superblock: now, or (deferred) where its writes begin */
static int
dev_flush_before_super(struct apfs_w *w)
{
	if (w->defer) {
		if (w->pending != NULL) {
			w->pending->super_from = w->pending->n;
		}
		return 0;
	}
	return w->dev.flush != NULL ? w->dev.flush(w->dev.ctx) : 0;
}

static int
dev_flush_after_super(struct apfs_w *w)
{
	if (w->defer) {
		return 0;       /* (apfs_w_io_write's, after the superblock) */
	}
	return w->dev.flush != NULL ? w->dev.flush(w->dev.ctx) : 0;
}

static void
io_free(struct apfs_wiolist *l, uint32_t bs)
{
	if (l == NULL) {
		return;
	}
	for (uint32_t i = 0; i < l->n; i++) {
		apfs_free(l->v[i].data, bs);
	}
	if (l->v != NULL) {
		apfs_free(l->v, l->room * sizeof(*l->v));
	}
	apfs_free(l, sizeof(*l));
}

void
apfs_w_set_deferred(struct apfs_w *w, bool on)
{
	w->defer = on;
}

struct apfs_wiolist *
apfs_w_take_io(struct apfs_w *w)
{
	struct apfs_wiolist *l = w->pending;

	w->pending = NULL;
	return l;
}

/* The blocks before the superblock, a flush, the superblock's, a flush: the order that keeps the last checkpoint whole */
int
apfs_w_io_write(const struct apfs_dev *dev, uint32_t bs, const struct apfs_wiolist *l)
{
	const uint32_t most = 64;       /* blocks one write takes, when they lie one after another */
	const char *why = NULL;
	uint8_t *run;
	int err;

	/* (nothing of it over what another writer's checkpoint may hold) */
	if ((err = live_check(dev, bs, &l->was, &why)) != 0) {
		apfs_log("write: %s: transaction %llu not written\n", why != NULL ? why : "the descriptor ring does not read",
		    (unsigned long long)l->xid);
		return err;
	}
	if ((run = apfs_alloc((size_t)most * bs)) == NULL) {
		return ENOMEM;
	}
	for (uint32_t i = 0; i < l->n && err == 0;) {
		uint32_t j = i + 1;

		if (i == l->super_from && dev->flush != NULL && (err = dev->flush(dev->ctx)) != 0) {
			break;
		}
		while (j < l->n && j != l->super_from && j - i < most && l->v[j].addr == l->v[j - 1].addr + 1) {
			j++;
		}
		for (uint32_t k = i; k < j; k++) {
			memcpy(run + (size_t)(k - i) * bs, l->v[k].data, bs);
		}
		err = dev->write(dev->ctx, l->v[i].addr * bs, run, (size_t)(j - i) * bs);
		i = j;
	}
	if (err == 0 && dev->flush != NULL) {
		err = dev->flush(dev->ctx);
	}
	apfs_free(run, (size_t)most * bs);
	return err;
}

int
apfs_w_io_done(struct apfs_w *w, struct apfs_wiolist *l, int err)
{
	const bool newer = l != NULL && err == 0 && l->xid > w->durable;

	if (newer) {
		w->durable = l->xid;
	}
	io_free(l, w->bs);
	/*
	 * The blocks it freed, now. The commit gave back only those of the transactions before it, and with nothing
	 * changed after it there is no other commit to give back its own: a volume emptied stayed full.
	 */
	return newer ? fq_flush(w, APFS_SFQ_MAIN) : 0;
}

int
apfs_w_commit(struct apfs_w *w)
{
	struct apfs_nx_superblock *nx = NXSB(w);
	struct apfs_spaceman_phys *sm = SM(w);
	const struct apfs_wlive was = w->live;
	struct ephs el;
	struct eph *eph;
	uint32_t neph = 0;
	uint8_t *cpmblk = NULL;
	int err;

	memset(&el, 0, sizeof(el));
	/* (written now: not over what another writer's checkpoint may hold -- deferred, apfs_w_io_write asks) */
	if (!w->defer) {
		const char *why = NULL;

		if ((err = live_check(&w->dev, w->bs, &w->live, &why)) != 0) {
			return why != NULL ? fail(w, err, why) : err;
		}
	}

	/* 0. what the pool's queue holds from a transaction on the medium since: free again (the commit's writes may have it) */
	if ((err = fq_flush(w, APFS_SFQ_IP)) != 0) {
		return err;
	}
	/*
	 * 1. the chunk bitmaps changed: each to a new block of the internal pool, the old one to its free queue (one the
	 * transaction has already, where it is: apfs_w_grow's)
	 */
	for (uint64_t c = 0; c < w->chunk_count; c++) {
		struct apfs_wblk *bm = w->chunk_bm[c];
		struct apfs_wcib *cib;
		struct apfs_chunk_info *ci;
		uint64_t to;

		if (bm == NULL || !bm->dirty) {
			continue;
		}
		if ((ci = chunk_info(w, c, &cib)) == NULL) {
			return fail(w, EIO, "a chunk with no chunk-info entry");
		}
		if (bm->fresh) {
			to = bm->addr;
		} else if ((to = ip_alloc(w)) == 0) {
			return fail(w, ENOSPC, "the internal pool is full");
		} else if (bm->addr != 0 && (err = fq_add(&w->fq[APFS_SFQ_IP], w->xid, bm->addr, 1)) != 0) {
			return err;
		}
		bm->addr = to;
		ci->ci_bitmap_addr = (apfs_paddr_t)to;
		cib->dirty = true;
		if ((err = dev_write(w, to, bm->data)) != 0) {
			return err;
		}
		bm->dirty = false;
		bm->fresh = false;
	}
	/* 2. the chunk-info blocks changed: each to a new block of the pool */
	for (uint32_t c = 0; c < w->cib_count; c++) {
		struct apfs_wcib *cib = &w->cib[c];
		uint64_t to;

		if (!cib->dirty) {
			continue;
		}
		if (cib->fresh) {
			to = cib->addr;
		} else if ((to = ip_alloc(w)) == 0) {
			return fail(w, ENOSPC, "the internal pool is full");
		} else if (cib->addr != 0 && (err = fq_add(&w->fq[APFS_SFQ_IP], w->xid, cib->addr, 1)) != 0) {
			return err;
		}
		cib->addr = to;
		*sm64(w, MAIN(w)->sm_addr_offset + 8 * c) = to;
		apfs_w_obj_init(cib->data, to, w->xid, APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_SPACEMAN_CIB, 0);
		seal(cib->data, w->bs);
		if ((err = dev_write(w, to, cib->data)) != 0) {
			return err;
		}
		cib->dirty = false;
		cib->fresh = false;
	}
	w->moves = 0;
	/* 3. the internal pool's bitmap, block by block, into the ring slot after the last (the old slot freed) */
	for (uint32_t i = 0; i < sm->sm_ip_bm_size_in_blocks; i++) {
		uint16_t *slot = sm16(w, sm->sm_ip_bitmap_offset + 2 * i);
		uint64_t *xidp = sm64(w, sm->sm_ip_bm_xid_offset + 8 * i);
		uint16_t *tail_next = sm16(w, sm->sm_ip_bm_free_next_offset + 2 * sm->sm_ip_bm_free_tail);
		uint16_t *head_next = sm16(w, sm->sm_ip_bm_free_next_offset + 2 * sm->sm_ip_bm_free_head);
		uint16_t fresh;

		if (slot == NULL || xidp == NULL || tail_next == NULL || head_next == NULL) {
			return fail(w, EIO, "the internal pool's bitmap ring runs past the space manager");
		}
		/* the old slot to the tail of the free list, the head taken */
		*tail_next = *slot;
		sm->sm_ip_bm_free_tail = *slot;
		{
			uint16_t *old_next = sm16(w, sm->sm_ip_bm_free_next_offset + 2 * *slot);

			if (old_next != NULL) {
				*old_next = APFS_SPACEMAN_IP_BM_INDEX_INVALID;
			}
		}
		fresh = sm->sm_ip_bm_free_head;
		head_next = sm16(w, sm->sm_ip_bm_free_next_offset + 2 * fresh);
		sm->sm_ip_bm_free_head = *head_next;
		*head_next = APFS_SPACEMAN_IP_BM_INDEX_INVALID;
		*slot = fresh;
		*xidp = w->xid;
		if ((err = dev_write(w, (uint64_t)sm->sm_ip_bm_base + fresh, w->ipbm + i * w->bs)) != 0) {
			return err;
		}
	}
	/* 4. every other block the transaction changed (the internal pool's frees above are in the queue now) */
	for (struct apfs_wblk *b = w->blocks; b != NULL; b = b->lru_next) {
		if (!b->dirty) {
			continue;
		}
		seal(b->data, w->bs);
		if ((err = dev_write(w, b->addr, b->data)) != 0) {
			return err;
		}
		b->dirty = false;
	}
	w->ndirty = 0;
	/* 5. the ephemeral objects: the free queues' trees (their counts into the space manager), the reaper, the space manager */
	if ((err = fq_build(w, APFS_SFQ_IP, &el)) != 0 || (err = fq_build(w, APFS_SFQ_MAIN, &el)) != 0) {
		goto out;
	}
	apfs_w_obj_init(w->reaper, w->reaper_oid, w->xid, APFS_OBJ_EPHEMERAL | APFS_OBJECT_TYPE_NX_REAPER, 0);
	apfs_w_obj_init(w->sm, w->sm_oid, w->xid, APFS_OBJ_EPHEMERAL | APFS_OBJECT_TYPE_SPACEMAN, 0);
	if ((err = eph_push(&el, (struct eph){w->reaper_oid, APFS_OBJ_EPHEMERAL | APFS_OBJECT_TYPE_NX_REAPER, 0, w->reaper, w->bs})) != 0 ||
	    (err = eph_push(&el, (struct eph){w->sm_oid, APFS_OBJ_EPHEMERAL | APFS_OBJECT_TYPE_SPACEMAN, 0, w->sm, w->sm_size})) != 0) {
		goto out;
	}
	eph = el.e;
	neph = el.n;
	/* 6. into the data ring after the live checkpoint's, and a checkpoint map of them into the descriptor ring */
	{
		uint64_t data_base = (uint64_t)nx->nx_xp_data_base, desc_base = (uint64_t)nx->nx_xp_desc_base;
		uint32_t data_blocks = nx->nx_xp_data_blocks, desc_blocks = nx->nx_xp_desc_blocks;
		uint32_t at = nx->nx_xp_data_next, first = at, blocks = 0;
		struct apfs_checkpoint_map_phys *cpm;
		uint32_t desc_at = nx->nx_xp_desc_next, desc_first = desc_at, cpm_blocks = 0;
		const uint32_t per_cpm = (w->bs - 40) / (uint32_t)sizeof(struct apfs_checkpoint_mapping);

		if ((cpmblk = apfs_alloc(w->bs)) == NULL) {
			err = ENOMEM;
			goto out;
		}
		cpm = (struct apfs_checkpoint_map_phys *)(void *)cpmblk;
		{
			/* (room in the rings, past what the live checkpoint holds: it must stay whole until the superblock is down) */
			uint32_t need = 0;

			for (uint32_t e = 0; e < neph; e++) {
				need += eph[e].size / w->bs;
			}
			if (need * 2 + nx->nx_xp_data_len > data_blocks) {
				err = fail(w, ENOSPC, "the checkpoint data ring is too small for the commit");
				goto out;
			}
			if ((neph + per_cpm - 1) / per_cpm + 1 + nx->nx_xp_desc_len > desc_blocks) {
				err = fail(w, ENOSPC, "the checkpoint descriptor ring is too small for the commit");
				goto out;
			}
		}
		memset(cpmblk, 0, w->bs);
		for (uint32_t e = 0, m = 0; e < neph; e++, m++) {
			uint32_t nb = eph[e].size / w->bs;

			if (m == per_cpm) {
				/* a full map block: into the descriptor ring, another begun */
				cpm->cpm_flags = 0;
				cpm->cpm_count = m;
				apfs_w_obj_init(cpmblk, desc_base + desc_at, w->xid, APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_CHECKPOINT_MAP, 0);
				seal(cpmblk, w->bs);
				if ((err = dev_write(w, desc_base + desc_at, cpmblk)) != 0) {
					goto out;
				}
				desc_at = (desc_at + 1) % desc_blocks;
				cpm_blocks++;
				memset(cpmblk, 0, w->bs);
				m = 0;
			}

			/* (an object is not split over the ring's end: it starts again at the ring's start) */
			if (at + nb > data_blocks) {
				blocks += data_blocks - at;
				at = 0;
			}
			for (uint32_t k = 0; k < nb; k++) {
				if (k == 0) {
					seal(eph[e].data, eph[e].size);   /* (the checksum covers the whole object) */
				}
				if ((err = dev_write(w, data_base + at + k, eph[e].data + k * w->bs)) != 0) {
					goto out;
				}
			}
			cpm->cpm_map[m].cpm_type = eph[e].type;
			cpm->cpm_map[m].cpm_subtype = eph[e].subtype;
			cpm->cpm_map[m].cpm_size = eph[e].size;
			cpm->cpm_map[m].cpm_fs_oid = 0;
			cpm->cpm_map[m].cpm_oid = eph[e].oid;
			cpm->cpm_map[m].cpm_paddr = (apfs_oid_t)(data_base + at);
			cpm->cpm_count = m + 1;
			at += nb;
			blocks += nb;
		}
		cpm->cpm_flags = APFS_CHECKPOINT_MAP_LAST;
		apfs_w_obj_init(cpmblk, desc_base + desc_at, w->xid, APFS_OBJ_PHYSICAL | APFS_OBJECT_TYPE_CHECKPOINT_MAP, 0);
		seal(cpmblk, w->bs);
		if ((err = dev_write(w, desc_base + desc_at, cpmblk)) != 0) {
			goto out;
		}
		cpm_blocks++;
		nx->nx_xp_data_index = first;
		nx->nx_xp_data_len = blocks;
		nx->nx_xp_data_next = at % data_blocks;
		nx->nx_xp_desc_index = desc_first;
		nx->nx_xp_desc_len = cpm_blocks + 1;
		desc_at = (desc_at + 1) % desc_blocks;
		/* 7. the superblock last: what makes all of it live -- once everything before it is on the medium */
		if ((err = dev_flush_before_super(w)) != 0) {
			goto out;
		}
		nx->nx_o.o_xid = w->xid;
		nx->nx_next_xid = w->xid + 1;
		nx->nx_xp_desc_next = (desc_at + 1) % desc_blocks;
		apfs_w_obj_init(w->nxsb, APFS_OID_NX_SUPERBLOCK, w->xid, APFS_OBJ_EPHEMERAL | APFS_OBJECT_TYPE_NX_SUPERBLOCK, 0);
		seal(w->nxsb, w->bs);
		if ((err = dev_write(w, desc_base + desc_at, w->nxsb)) != 0) {
			goto out;
		}
		w->live.addr = desc_base + desc_at;
		memcpy(&w->live.sum, w->nxsb, 8);
		w->live.xid = w->xid;
		/* ...and its copy in block zero, which only says where the rings are */
		if ((err = dev_write(w, 0, w->nxsb)) != 0) {
			goto out;
		}
		if ((err = dev_flush_after_super(w)) != 0) {
			goto out;
		}
	}
	/* the next transaction */
	if (w->defer) {
		if (w->pending != NULL) {
			w->pending->xid = w->xid;
			w->pending->was = was;
		}
	} else {
		w->durable = w->xid;
	}
	w->xid++;
	for (struct apfs_wblk *b = w->blocks; b != NULL; b = b->lru_next) {
		b->fresh = false;
	}
	w->allocated = w->freed = 0;
	err = 0;
	if (fq_flush(w, APFS_SFQ_IP) != 0 || fq_flush(w, APFS_SFQ_MAIN) != 0) {
		err = EIO;
	}
out:
	for (uint32_t e = 0; e < el.n; e++) {
		if (el.e[e].subtype == APFS_OBJECT_TYPE_SPACEMAN_FREE_QUEUE) {
			apfs_free(el.e[e].data, el.e[e].size);
		}
	}
	if (el.e != NULL) {
		apfs_free(el.e, el.room * sizeof(*el.e));
	}
	if (cpmblk != NULL) {
		apfs_free(cpmblk, w->bs);
	}
	return err;
}
