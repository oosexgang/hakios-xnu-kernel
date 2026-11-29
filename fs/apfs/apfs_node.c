/*
 * B-tree nodes taken apart and put together again: see apfs_node.h.
 */

#include "apfs_node.h"
#include "apfs_format.h"

#define NODE_HDR        56              /* the object header (32) and the node header (24) */
#define INFO_SIZE       40              /* a root's struct apfs_btree_info */

static inline uint16_t
rd16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static inline uint32_t
rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline void
wr16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static inline void
wr32(uint8_t *p, uint32_t v)
{
	wr16(p, v);
	wr16(p + 2, v >> 16);
}

static bool
is_fixed(const struct apfs_enode *n)
{
	return (n->flags & APFS_BTNODE_FIXED_KV_SIZE) != 0;
}

static bool
is_leaf(const struct apfs_enode *n)
{
	return (n->flags & APFS_BTNODE_LEAF) != 0;
}

/* A fixed-size node's value length: its leaves', or a child's identifier in an index node */
static uint32_t
fixed_vlen(const struct apfs_enode *n)
{
	return is_leaf(n) ? n->val_size : 8;
}

/* The table of contents' length for COUNT records */
static uint32_t
toc_len(const struct apfs_enode *n, uint32_t count)
{
	if (is_fixed(n)) {
		/* as long as the most records a block holds (the footer of a root not taken off: apfsck's rule) */
		return (n->block_size - NODE_HDR) / (n->key_size + fixed_vlen(n) + 4) * 4;
	}
	count = count == 0 ? 1 : count;
	return (count + APFS_TOC_STEP - 1) / APFS_TOC_STEP * APFS_TOC_STEP * 8;
}

static uint32_t
area_end(const struct apfs_enode *n)
{
	return n->block_size - ((n->flags & APFS_BTNODE_ROOT) ? INFO_SIZE : 0);
}

void
apfs_enode_init(struct apfs_enode *n, uint8_t *data, uint32_t block_size, uint16_t flags, uint16_t level,
    uint32_t key_size, uint32_t val_size)
{
	n->block_size = block_size;
	n->flags = flags;
	n->level = level;
	n->key_size = key_size;
	n->val_size = val_size;
	n->nrec = 0;
	n->data = data;
	n->room = block_size;
	n->used = 0;
	memset(n->info, 0, sizeof(n->info));
}

int
apfs_enode_load(struct apfs_enode *n, uint8_t *data, const uint8_t *blk, uint32_t block_size,
    uint32_t key_size, uint32_t val_size)
{
	uint16_t flags = rd16(blk + 32), level = rd16(blk + 34);
	uint32_t nkeys = rd32(blk + 36), ts_off = rd16(blk + 40), ts_len = rd16(blk + 42);
	uint32_t toc, keys, end;

	apfs_enode_init(n, data, block_size, flags, level, (flags & APFS_BTNODE_FIXED_KV_SIZE) ? key_size : 0,
	    (flags & APFS_BTNODE_FIXED_KV_SIZE) ? val_size : 0);
	if (nkeys > APFS_ENODE_MAX || (is_fixed(n) && key_size == 0)) {
		return EIO;
	}
	toc = NODE_HDR + ts_off;
	keys = toc + ts_len;
	end = area_end(n);
	if (toc > block_size || keys > end || nkeys * (is_fixed(n) ? 4u : 8u) > ts_len) {
		return EIO;
	}
	if (flags & APFS_BTNODE_ROOT) {
		memcpy(n->info, blk + block_size - INFO_SIZE, INFO_SIZE);
	}
	for (uint32_t i = 0; i < nkeys; i++) {
		uint32_t ko, kl, vo, vl;
		bool ghost;

		if (is_fixed(n)) {
			ko = rd16(blk + toc + 4 * i);
			vo = rd16(blk + toc + 4 * i + 2);
			kl = n->key_size;
			vl = fixed_vlen(n);
		} else {
			ko = rd16(blk + toc + 8 * i);
			kl = rd16(blk + toc + 8 * i + 2);
			vo = rd16(blk + toc + 8 * i + 4);
			vl = rd16(blk + toc + 8 * i + 6);
		}
		ghost = vo == 0xffff;
		if (ghost) {
			vl = 0;
		}
		if (keys + ko + kl > end || (!ghost && (vo > end || vo < vl || end - vo < keys))) {
			return EIO;
		}
		if (n->used + kl + vl > n->room) {
			return EIO;
		}
		n->rec[i].koff = n->used;
		n->rec[i].klen = kl;
		memcpy(data + n->used, blk + keys + ko, kl);
		n->used += kl;
		n->rec[i].voff = n->used;
		n->rec[i].vlen = vl;
		n->rec[i].ghost = ghost;
		if (vl != 0) {
			memcpy(data + n->used, blk + end - vo, vl);
			n->used += vl;
		}
	}
	n->nrec = nkeys;
	return 0;
}

uint32_t
apfs_enode_bytes(const struct apfs_enode *n)
{
	uint32_t bytes = toc_len(n, n->nrec);

	for (uint32_t i = 0; i < n->nrec; i++) {
		bytes += n->rec[i].klen + n->rec[i].vlen;
	}
	return bytes;
}

bool
apfs_enode_fits(const struct apfs_enode *n, uint32_t add, uint32_t extra)
{
	uint32_t room = area_end(n) - NODE_HDR, need;

	if (n->nrec + extra > APFS_ENODE_MAX) {
		return false;
	}
	if (is_fixed(n) && n->nrec + extra > toc_len(n, 0) / 4) {
		return false;
	}
	need = toc_len(n, n->nrec + extra) + add;
	for (uint32_t i = 0; i < n->nrec; i++) {
		need += n->rec[i].klen + n->rec[i].vlen;
	}
	return need <= room;
}

int
apfs_enode_store(const struct apfs_enode *n, uint8_t *blk)
{
	uint32_t bs = n->block_size, end = area_end(n), tl = toc_len(n, n->nrec);
	uint32_t keys = NODE_HDR + tl, kat = 0, vat = 0;

	if (!apfs_enode_fits(n, 0, 0)) {
		return ENOSPC;
	}
	memset(blk + 32, 0, bs - 32);
	wr16(blk + 32, n->flags);
	wr16(blk + 34, n->level);
	wr32(blk + 36, n->nrec);
	wr16(blk + 40, 0);
	wr16(blk + 42, tl);
	for (uint32_t i = 0; i < n->nrec; i++) {
		const struct apfs_erec *r = &n->rec[i];

		memcpy(blk + keys + kat, n->data + r->koff, r->klen);
		if (!r->ghost) {
			vat += r->vlen;
			memcpy(blk + end - vat, n->data + r->voff, r->vlen);
		}
		if (is_fixed(n)) {
			wr16(blk + NODE_HDR + 4 * i, kat);
			wr16(blk + NODE_HDR + 4 * i + 2, r->ghost ? 0xffff : vat);
		} else {
			wr16(blk + NODE_HDR + 8 * i, kat);
			wr16(blk + NODE_HDR + 8 * i + 2, r->klen);
			wr16(blk + NODE_HDR + 8 * i + 4, r->ghost ? 0xffff : vat);
			wr16(blk + NODE_HDR + 8 * i + 6, r->ghost ? 0 : r->vlen);
		}
		kat += r->klen;
	}
	/* the one gap: from the end of the keys to the start of the values; no holes, so both free lists empty */
	wr16(blk + 44, kat);
	wr16(blk + 46, end - vat - (keys + kat));
	wr16(blk + 48, 0xffff);
	wr16(blk + 50, 0);
	wr16(blk + 52, 0xffff);
	wr16(blk + 54, 0);
	if (n->flags & APFS_BTNODE_ROOT) {
		memcpy(blk + bs - INFO_SIZE, n->info, INFO_SIZE);
	}
	return 0;
}

void
apfs_enode_pack(struct apfs_enode *n)
{
	/* (into the space past what is used, then back: data[] holds block_size bytes and a node's records fit in one) */
	uint32_t at = 0;
	uint8_t *tmp;

	if (n->used == 0) {
		return;
	}
	tmp = apfs_alloc(n->room);
	if (tmp == NULL) {
		return;                 /* (not packed: still correct, only fuller) */
	}
	for (uint32_t i = 0; i < n->nrec; i++) {
		struct apfs_erec *r = &n->rec[i];

		memcpy(tmp + at, n->data + r->koff, r->klen);
		r->koff = at;
		at += r->klen;
		memcpy(tmp + at, n->data + r->voff, r->vlen);
		r->voff = at;
		at += r->vlen;
	}
	memcpy(n->data, tmp, at);
	n->used = at;
	apfs_free(tmp, n->room);
}

/* Room in data[] for LEN more bytes, packing first if need be */
static bool
data_room(struct apfs_enode *n, uint32_t len)
{
	if (n->used + len <= n->room) {
		return true;
	}
	apfs_enode_pack(n);
	return n->used + len <= n->room;
}

int
apfs_enode_insert(struct apfs_enode *n, uint32_t i, const void *key, uint32_t klen, const void *val, uint32_t vlen)
{
	if (i > n->nrec || n->nrec >= APFS_ENODE_MAX || !data_room(n, klen + vlen)) {
		return ENOSPC;
	}
	memmove(&n->rec[i + 1], &n->rec[i], (n->nrec - i) * sizeof(n->rec[0]));
	n->rec[i].koff = n->used;
	n->rec[i].klen = klen;
	memcpy(n->data + n->used, key, klen);
	n->used += klen;
	n->rec[i].voff = n->used;
	n->rec[i].ghost = val == NULL;
	n->rec[i].vlen = val == NULL ? 0 : vlen;
	if (val != NULL && vlen != 0) {
		memcpy(n->data + n->used, val, vlen);
		n->used += vlen;
	}
	n->nrec++;
	return 0;
}

int
apfs_enode_set_val(struct apfs_enode *n, uint32_t i, const void *val, uint32_t vlen)
{
	if (i >= n->nrec) {
		return EINVAL;
	}
	if (vlen <= n->rec[i].vlen && !n->rec[i].ghost) {
		memcpy(n->data + n->rec[i].voff, val, vlen);
		n->rec[i].vlen = vlen;
		return 0;
	}
	if (!data_room(n, vlen)) {
		return ENOSPC;
	}
	n->rec[i].voff = n->used;
	n->rec[i].vlen = vlen;
	n->rec[i].ghost = false;
	memcpy(n->data + n->used, val, vlen);
	n->used += vlen;
	return 0;
}

void
apfs_enode_remove(struct apfs_enode *n, uint32_t i)
{
	if (i >= n->nrec) {
		return;
	}
	memmove(&n->rec[i], &n->rec[i + 1], (n->nrec - i - 1) * sizeof(n->rec[0]));
	n->nrec--;
}

int
apfs_enode_move_tail(struct apfs_enode *n, uint32_t from, struct apfs_enode *to)
{
	for (uint32_t i = from; i < n->nrec; i++) {
		const struct apfs_erec *r = &n->rec[i];
		int err = apfs_enode_insert(to, to->nrec, n->data + r->koff, r->klen, r->ghost ? NULL : n->data + r->voff,
		    r->vlen);

		if (err != 0) {
			return err;
		}
	}
	n->nrec = from < n->nrec ? from : n->nrec;
	return 0;
}
