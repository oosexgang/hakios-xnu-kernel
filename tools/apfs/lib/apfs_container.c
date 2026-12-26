/*
 * The container: its blocks read and checked (the Fletcher-64 every object carries, the SHA-256 of a sealed volume's nodes), B-tree
 * nodes picked apart and every offset in them checked, the object map, and the container and its volumes opened from the checkpoint
 * the superblock names.
 */
#include "apfs_read.h"

#ifdef KERNEL
#include <libkern/crypto/sha2.h>
#else
#include <openssl/sha.h>
#endif

/* ------------------------------------------------------------------ blocks */

/*
 * A block of metadata, from the cache or from the device.  The returned pointer stays
 * good while fewer than APFS_CACHE_RECENT further blocks have been fetched -- the clock
 * hand passes over a block used that recently -- which is why a B-tree descent holds
 * block addresses and not pointers.
 */
static inline uint32_t
cache_bucket(uint64_t addr)
{
	return (uint32_t)((addr * 0x9E3779B97F4A7C15ULL) >> 40) & (APFS_CACHE_HASH - 1);
}

/* A cached block's memory leaves the cache; it is freed by apfs_nx_reclaim once nobody can be reading it. */
static void
cache_retire(struct apfs_nx *nx, uint8_t *data)
{
	struct apfs_retired *r = apfs_alloc(sizeof(*r));

	if (r == NULL) {
		return;                 /* never freed then: that is safe, merely a block lost */
	}
	r->data = data;
	r->epoch = nx->epoch++;
	r->next = nx->retired;
	nx->retired = r;
	if (++nx->retired_now > nx->retired_most) {
		nx->retired_most = nx->retired_now;
	}
}

void
apfs_nx_reclaim(struct apfs_nx *nx, uint64_t oldest)
{
	struct apfs_retired **pp = &nx->retired, *r;

	/* newest first: past the first one old enough, all are */
	while (*pp != NULL && (*pp)->epoch >= oldest) {
		pp = &(*pp)->next;
	}
	while ((r = *pp) != NULL) {
		*pp = r->next;
		apfs_free(r->data, nx->block_size);
		apfs_free(r, sizeof(*r));
		nx->retired_now--;
	}
}

#ifndef KERNEL
void
apfs_nx_cache_flush(struct apfs_nx *nx)
{
	uint32_t i;

	for (i = 0; i < APFS_CACHE_BLOCKS; i++) {
		struct apfs_buf *b = &nx->cache[i];

		if (b->data != NULL && nx->unlock != NULL) {
			cache_retire(nx, b->data);
			b->data = NULL;
		}
		b->addr = APFS_BUF_EMPTY;
		b->next = -1;
		b->ref = false;
	}
	for (i = 0; i < APFS_CACHE_HASH; i++) {
		nx->cache_hash[i] = -1;
	}
	if (nx->omap_cache != NULL) {
		memset(nx->omap_cache, 0, APFS_OMAP_CACHE * sizeof(*nx->omap_cache));
	}
}
#endif

/* A free slot, or the first the clock hand finds neither used since it last passed nor recent. */
static struct apfs_buf *
cache_victim(struct apfs_nx *nx)
{
	struct apfs_buf *victim;
	uint32_t steps = 0;
	int32_t *pp;

	for (;;) {
		victim = &nx->cache[nx->hand];
		nx->hand = (nx->hand + 1) % APFS_CACHE_BLOCKS;
		if (victim->data == NULL) {
			victim->data = apfs_alloc(nx->block_size);
			if (victim->data == NULL) {
				return NULL;
			}
			break;
		}
		if (!victim->ref && nx->fetches - victim->used >= APFS_CACHE_RECENT) {
			break;
		}
		victim->ref = false;
		if (++steps >= 2 * APFS_CACHE_BLOCKS) {
			/* every block used that recently: the one used longest ago, then */
			uint32_t k, best = 0;

			for (k = 1; k < APFS_CACHE_BLOCKS; k++) {
				if (nx->fetches - nx->cache[k].used > nx->fetches - nx->cache[best].used) {
					best = k;
				}
			}
			victim = &nx->cache[best];
			break;
		}
	}
	if (nx->unlock != NULL && victim->data != NULL && victim->addr != APFS_BUF_EMPTY) {
		/* somebody may still be reading the block that had it: new memory for the new one */
		uint8_t *fresh = apfs_alloc(nx->block_size);

		if (fresh == NULL) {
			return NULL;
		}
		cache_retire(nx, victim->data);
		victim->data = fresh;
	}
	if (victim->addr != APFS_BUF_EMPTY) {
		/* out of its old chain */
		for (pp = &nx->cache_hash[cache_bucket(victim->addr)]; *pp >= 0;
		    pp = &nx->cache[*pp].next) {
			if (&nx->cache[*pp] == victim) {
				*pp = victim->next;
				break;
			}
		}
		victim->addr = APFS_BUF_EMPTY;
	}
	victim->next = -1;
	return victim;
}

static void
cache_link(struct apfs_nx *nx, struct apfs_buf *b, uint64_t addr)
{
	uint32_t bucket = cache_bucket(addr);

	b->addr = addr;
	b->next = nx->cache_hash[bucket];
	nx->cache_hash[bucket] = (int32_t)(b - nx->cache);
}

static struct apfs_buf *
cache_find(struct apfs_nx *nx, uint64_t addr)
{
	int32_t i;

	for (i = nx->cache_hash[cache_bucket(addr)]; i >= 0; i = nx->cache[i].next) {
		if (nx->cache[i].addr == addr) {
			return &nx->cache[i];
		}
	}
	return NULL;
}

static inline void nx_unlock(struct apfs_nx *nx);
static inline void nx_relock(struct apfs_nx *nx);

/*
 * A block of metadata not in the cache, read without the lock: the block and its aligned
 * neighbours into memory of this call's own, the lock taken back, and put in -- unless
 * somebody put the block in meanwhile, whose copy is used then (and only the neighbours not
 * there yet go in). Cache slots that get a block get new memory (cache_victim), so nothing
 * anyone still reads is overwritten.
 */
static int
nx_block_unlocked(struct apfs_nx *nx, uint64_t addr, const uint8_t **out, bool verify)
{
	uint32_t bs = nx->block_size;
	uint32_t k = nx->meta_cluster != 0 ?
	    (nx->meta_cluster > APFS_META_CLUSTER ? APFS_META_CLUSTER : nx->meta_cluster) : APFS_META_CLUSTER_DEFAULT;
	uint64_t first = addr - addr % k, count = nx->block_count - first < k ? nx->block_count - first : k, i, t0, dt;
	struct apfs_buf *b;
	uint8_t *mine = apfs_alloc((size_t)count * bs);
	int error;

	if (mine == NULL) {
		return ENOMEM;
	}
	nx->unlocked_fills++;
	nx_unlock(nx);
	t0 = apfs_ticks();
	error = nx->dev.read_data(nx->dev.ctx, first * (uint64_t)bs, mine, (size_t)count * bs);
	dt = apfs_ticks() - t0;
	nx_relock(nx);
	nx->dev_ticks += dt;
	nx->dev_calls++;
	nx->dev_bytes += count * bs;
	if (error) {
		apfs_free(mine, (size_t)count * bs);
		return error;
	}
	nx->fetches++;
	b = cache_find(nx, addr);
	if (b != NULL) {
		nx->fill_races++;               /* in already, by somebody else's read */
		if (verify && !b->checked) {
			if (!apfs_checksum_ok(b->data, bs)) {
				apfs_log("block %llu: bad checksum\n", (unsigned long long)addr);
				apfs_free(mine, (size_t)count * bs);
				return EIO;
			}
			b->checked = true;
		}
	} else {
		b = cache_victim(nx);
		if (b == NULL) {
			apfs_free(mine, (size_t)count * bs);
			return ENOMEM;
		}
		memcpy(b->data, mine + (addr - first) * bs, bs);
		nx->reads++;
		if (verify && !apfs_checksum_ok(b->data, bs)) {
			apfs_log("block %llu: bad checksum\n", (unsigned long long)addr);
			apfs_free(mine, (size_t)count * bs);
			return EIO;             /* (the slot stays empty: cache_victim took it out of its chain) */
		}
		b->checked = verify;
		b->hashed = false;
		cache_link(nx, b, addr);
	}
	b->ref = true;
	b->used = nx->fetches;
	/* the neighbours not there yet: kept as if long unused, checked when asked for */
	for (i = first; i < first + count; i++) {
		struct apfs_buf *nb;

		if (i == addr || i == 0 || cache_find(nx, i) != NULL) {
			continue;
		}
		nb = cache_victim(nx);
		if (nb == NULL) {
			break;
		}
		memcpy(nb->data, mine + (i - first) * bs, bs);
		nb->checked = false;
		nb->hashed = false;
		nb->ref = false;
		nb->used = nx->fetches - APFS_CACHE_RECENT;
		cache_link(nx, nb, i);
		nx->prefetched++;
	}
	apfs_free(mine, (size_t)count * bs);
	*out = b->data;
	return 0;
}

int
apfs_nx_block(struct apfs_nx *nx, uint64_t addr, const uint8_t **out, bool verify)
{
	struct apfs_buf *victim, *b;
	uint64_t first = 0, count = 0, i;
	int error;

	if (addr == 0 || addr >= nx->block_count) {
		return EIO;
	}
	if (addr > nx->max_addr) {
		nx->max_addr = addr;
	}
	b = cache_find(nx, addr);
	if (b != NULL) {
		if (verify && !b->checked) {
			/* brought in as a neighbour, asked for now */
			if (!apfs_checksum_ok(b->data, nx->block_size)) {
				apfs_log("block %llu: bad checksum\n", (unsigned long long)addr);
				return EIO;
			}
			b->checked = true;
		}
		if (!b->ref && nx->fetches - b->used >= APFS_CACHE_RECENT) {
			nx->prefetch_used++;    /* (or one used long ago; near enough) */
		}
		b->ref = true;
		b->used = nx->fetches;
		nx->hits++;
		*out = b->data;
		return 0;
	}
	if (nx->unlock != NULL && nx->dev.read_data != NULL && !nx->cheap_requests) {
		return nx_block_unlocked(nx, addr, out, verify);
	}
	victim = cache_victim(nx);
	if (victim == NULL) {
		return ENOMEM;
	}
	nx->fetches++;
	if (nx->cluster == NULL && nx->dev.read_data != NULL) {
		nx->cluster = apfs_alloc((size_t)APFS_META_CLUSTER * nx->block_size);
	}
	{
		uint64_t t0 = apfs_ticks();

		uint32_t k = nx->meta_cluster != 0 ?
		    (nx->meta_cluster > APFS_META_CLUSTER ? APFS_META_CLUSTER : nx->meta_cluster) :
		    nx->cheap_requests ? 1 : APFS_META_CLUSTER_DEFAULT;

		if (nx->cluster != NULL && k > 1) {
			/* the block and its aligned neighbours, in one request */
			first = addr - addr % k;
			count = nx->block_count - first < k ? nx->block_count - first : k;
			error = nx->dev.read_data(nx->dev.ctx, first * (uint64_t)nx->block_size,
			    nx->cluster, (size_t)count * nx->block_size);
			if (error == 0) {
				memcpy(victim->data, nx->cluster + (addr - first) * nx->block_size,
				    nx->block_size);
			}
			nx->dev_bytes += count * nx->block_size;
		} else {
			error = nx->dev.read(nx->dev.ctx, addr * (uint64_t)nx->block_size,
			    victim->data, nx->block_size);
			nx->dev_bytes += nx->block_size;
		}
		nx->dev_ticks += apfs_ticks() - t0;
		nx->dev_calls++;
	}
	if (error) {
		return error;
	}
	nx->reads++;
	if (verify && !apfs_checksum_ok(victim->data, nx->block_size)) {
		apfs_log("block %llu: bad checksum\n", (unsigned long long)addr);
		return EIO;
	}
	victim->checked = verify;
	victim->hashed = false;
	victim->ref = true;
	victim->used = nx->fetches;
	cache_link(nx, victim, addr);
	/*
	 * The neighbours: kept as if long unused, so that they are the first to go if nobody
	 * asks for them, and checked when somebody does.
	 */
	for (i = first; i < first + count; i++) {
		struct apfs_buf *nb;

		if (i == addr || i == 0 || cache_find(nx, i) != NULL) {
			continue;
		}
		nb = cache_victim(nx);
		if (nb == NULL) {
			break;
		}
		memcpy(nb->data, nx->cluster + (i - first) * nx->block_size, nx->block_size);
		nb->checked = false;
		nb->hashed = false;
		nb->ref = false;
		nb->used = nx->fetches - APFS_CACHE_RECENT;
		cache_link(nx, nb, i);
		nx->prefetched++;
	}
	*out = victim->data;
	return 0;
}

static uint32_t
obj_type(const uint8_t *blk)
{
	return le32(blk + 24) & APFS_OBJECT_TYPE_MASK;
}

static apfs_xid_t
obj_xid(const uint8_t *blk)
{
	return le64(blk + 16);
}

/* ------------------------------------------------------------------ b-tree nodes */

/*
 * Pick a node block apart and check that every area it describes is inside the block.
 * A node is: the object header, the table of contents, then keys growing forward from the
 * end of the table and values growing backwards from the end of the block -- short of the
 * btree_info that a root node keeps in its last bytes.
 */
static int
node_parse(struct apfs_btree *tree, const uint8_t *blk, struct apfs_tnode *n)
{
	uint32_t bs = tree->nx->block_size;
	uint32_t ts_off, ts_len, ent, need;

	n->blk = blk;
	n->flags = le16(blk + 32);
	n->level = le16(blk + 34);
	n->nkeys = le32(blk + 36);
	ts_off = le16(blk + 40);
	ts_len = le16(blk + 42);
	n->fixed = (n->flags & APFS_BTNODE_FIXED_KV_SIZE) != 0;
	n->leaf = (n->flags & APFS_BTNODE_LEAF) != 0;

	if (n->level >= APFS_MAX_LEVELS || n->leaf != (n->level == 0)) {
		return EIO;             /* (a leaf is level 0, and only a leaf is) */
	}
	n->toc_off = 56 + ts_off;
	n->toc_len = ts_len;
	if (n->toc_off < 56 || n->toc_off > bs || n->toc_len > bs - n->toc_off) {
		return EIO;
	}
	n->key_base = n->toc_off + n->toc_len;
	n->val_end = bs;
	if (n->flags & APFS_BTNODE_ROOT) {
		if (bs < 56 + sizeof(struct apfs_btree_info)) {
			return EIO;
		}
		n->val_end = bs - (uint32_t)sizeof(struct apfs_btree_info);
	}
	if (n->key_base > n->val_end) {
		return EIO;
	}
	/* the table of contents must hold the entries the header claims */
	ent = n->fixed ? 4u : 8u;
	if (n->nkeys > (bs / ent)) {
		return EIO;
	}
	need = n->nkeys * ent;
	if (need > n->toc_len) {
		return EIO;
	}
	if (n->fixed && n->leaf && tree->key_size == 0) {
		return EIO;         /* fixed layout with no size to use */
	}
	return 0;
}

/*
 * Entry i of a node.  A value offset of 0xffff marks a key with no value ("a ghost"),
 * which comes back as a zero length rather than an error.
 */
int
apfs_tnode_entry(struct apfs_btree *tree, const struct apfs_tnode *n, uint32_t i,
    const uint8_t **kp, uint16_t *klen, const uint8_t **vp, uint16_t *vlen)
{
	uint32_t koff, voff, kl, vl;

	if (i >= n->nkeys) {
		return EIO;
	}
	if (n->fixed) {
		koff = le16(n->blk + n->toc_off + 4 * i);
		voff = le16(n->blk + n->toc_off + 4 * i + 2);
		kl = tree->key_size;
		vl = n->leaf ? tree->val_size : 8;
	} else {
		koff = le16(n->blk + n->toc_off + 8 * i);
		kl = le16(n->blk + n->toc_off + 8 * i + 2);
		voff = le16(n->blk + n->toc_off + 8 * i + 4);
		vl = le16(n->blk + n->toc_off + 8 * i + 6);
	}
	/* a key lives at key_base + offset and must end before the value area */
	if (koff > n->val_end - n->key_base || kl > n->val_end - n->key_base - koff) {
		return EIO;
	}
	*kp = n->blk + n->key_base + koff;
	*klen = (uint16_t)kl;

	if (voff == APFS_BTOFF_INVALID && !n->fixed) {
		*vp = NULL;
		*vlen = 0;
		return 0;
	}
	/* a value is measured backwards from the end of the value area */
	if (voff > n->val_end || vl > voff || n->val_end - voff < n->key_base) {
		return EIO;
	}
	*vp = n->blk + n->val_end - voff;
	*vlen = (uint16_t)vl;
	return 0;
}

/* The identifier of child i of a non-leaf node. */
static int
node_child(struct apfs_btree *tree, const struct apfs_tnode *n, uint32_t i, uint64_t *oid)
{
	const uint8_t *k, *v;
	uint16_t kl, vl;
	int error = apfs_tnode_entry(tree, n, i, &k, &kl, &v, &vl);

	if (error) {
		return error;
	}
	if (v == NULL || vl < 8) {
		return EIO;
	}
	*oid = le64(v);
	return 0;
}

/* Where a node identifier actually is: a block address, directly or through a map. */
static int
tree_node_addr(struct apfs_btree *tree, uint64_t oid, uint64_t *addr);

/*
 * Read a node that is already known by block address.
 *
 * Everything that walks a tree keeps block addresses, never object identifiers: the root
 * is only ever an address, so a cursor that mixed the two would resolve the root's
 * address through the object map as though it were an identifier.  That lookup fails with
 * ENOENT, which a caller scanning for records reads as "there are no more" -- the records
 * of the object quietly go missing instead of the read failing.
 */
/*
 * A sealed volume (the Darwin cryptexes) keeps its file-system tree in nodes without an object
 * header -- no Fletcher checksum -- and each parent keeps the SHA-256 of each child's whole
 * block instead.  Checked once per block the cache brings in (b->hashed, with the first 8 bytes
 * of the hash that was right); `len` is 32 on the way down, 8 when a cursor comes back
 * to a node it had left (apfs_cursor.hash8).  The root has no parent: Apple checks it against
 * the volume's root hash, which is kept outside the image (the IPSW's .root_hash), and
 * nothing here has that.
 */
static void
apfs_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
#ifdef KERNEL
	SHA256_CTX c;

	SHA256_Init(&c);
	SHA256_Update(&c, data, len);
	SHA256_Final(out, &c);
#else
	SHA256(data, len, out);
#endif
}

static int
node_hash_check(struct apfs_nx *nx, uint64_t addr, const uint8_t *blk, const uint8_t *hash, size_t len)
{
	struct apfs_buf *b = cache_find(nx, addr);
	uint8_t d[32];

	/*
	 * (a hash found right before, kept apart from the Fletcher checksum's flag and with what it began with: a block read
	 * first as checksummed metadata is not taken for a node whose hash was checked, nor one parent's hash for another's)
	 */
	if (b != NULL && b->hashed && memcmp(b->hash8, hash, len < 8 ? len : 8) == 0) {
		return 0;
	}
	apfs_sha256(blk, nx->block_size, d);
	if (memcmp(d, hash, len) != 0) {
		apfs_log("block %llu: not the node its parent names (SHA-256)\n", (unsigned long long)addr);
		return EIO;
	}
	if (b != NULL) {
		memcpy(b->hash8, d, sizeof(b->hash8));
		b->hashed = true;
	}
	return 0;
}

/* hash8: for a sealed tree's node, the first 8 bytes of its SHA-256 (0 for the root: none) */
int
apfs_tnode_at_h(struct apfs_btree *tree, uint64_t addr, uint64_t hash8, const uint8_t **blk, struct apfs_tnode *n)
{
	bool noheader = (tree->flags & APFS_BTREE_NOHEADER) != 0;
	int error = apfs_nx_block(tree->nx, addr, blk, !noheader);

	if (error) {
		return error;
	}
	if (noheader) {
		uint8_t h[8];

		if ((le16(*blk + 32) & APFS_BTNODE_NOHEADER) == 0) {
			return EIO;
		}
		if (addr != tree->root) {
			if (hash8 == 0) {
				return EIO;     /* (a node below the root always comes with its parent's hash) */
			}
			memcpy(h, &hash8, 8);
			error = node_hash_check(tree->nx, addr, *blk, h, 8);
			if (error) {
				return error;
			}
		}
	} else if (obj_type(*blk) != APFS_OBJECT_TYPE_BTREE &&
	    obj_type(*blk) != APFS_OBJECT_TYPE_BTREE_NODE) {
		return EIO;
	}
	return node_parse(tree, *blk, n);
}

int
apfs_tnode_at(struct apfs_btree *tree, uint64_t addr, const uint8_t **blk, struct apfs_tnode *n)
{
	return apfs_tnode_at_h(tree, addr, 0, blk, n);
}

/*
 * The block address of child i of a non-leaf node.  In a sealed (hashed) tree the value also
 * holds the child's SHA-256, and the id in it is an offset from the root's id -- apfsck says
 * so as well; Apple's reference does not.  The child's block is checked against the hash
 * here, and the first 8 bytes of it given back for a cursor to keep (hash8, may be NULL).
 */
int
apfs_tnode_child_addr(struct apfs_btree *tree, const struct apfs_tnode *n, uint32_t i, uint64_t *addr,
    uint64_t *hash8)
{
	const uint8_t *k, *v, *blk;
	uint16_t kl, vl;
	uint8_t hash[32];
	uint64_t oid;
	int error;

	if ((tree->flags & APFS_BTREE_HASHED) == 0) {
		error = node_child(tree, n, i, &oid);
		if (error) {
			return error;
		}
		if (hash8 != NULL) {
			*hash8 = 0;
		}
		return tree_node_addr(tree, oid, addr);
	}
	error = apfs_tnode_entry(tree, n, i, &k, &kl, &v, &vl);
	if (error) {
		return error;
	}
	if (v == NULL || vl != 8 + sizeof(hash)) {
		apfs_log("a sealed tree's node with a %u-byte child entry (only SHA-256 is known here)\n", vl);
		return ENOTSUP;
	}
	oid = le64(v) + tree->root_oid;
	memcpy(hash, v + 8, sizeof(hash));
	error = tree_node_addr(tree, oid, addr);
	if (error) {
		return error;
	}
	error = apfs_nx_block(tree->nx, *addr, &blk, (tree->flags & APFS_BTREE_NOHEADER) == 0);
	if (error) {
		return error;
	}
	if (tree->flags & APFS_BTREE_NOHEADER) {
		error = node_hash_check(tree->nx, *addr, blk, hash, sizeof(hash));
	}
	if (error == 0 && hash8 != NULL) {
		memcpy(hash8, hash, 8);
	}
	return error;
}

/* ------------------------------------------------------------------ object maps */

static int omap_find(struct apfs_omap *omap, uint64_t oid, apfs_xid_t want_xid,
    uint64_t *addr);

static int
tree_node_addr(struct apfs_btree *tree, uint64_t oid, uint64_t *addr)
{
	if (tree->omap == NULL || (tree->flags & APFS_BTREE_PHYSICAL)) {
		*addr = oid;
		return 0;
	}
	return omap_find(tree->omap, oid, tree->nx->xid, addr);
}

/* Read a tree's root and remember what its btree_info says about the whole tree. */
static int
btree_open(struct apfs_nx *nx, struct apfs_omap *omap, uint64_t root_oid,
    struct apfs_btree *tree)
{
	const uint8_t *blk;
	uint64_t addr;
	uint32_t bs = nx->block_size;
	const uint8_t *info;
	int error;

	memset(tree, 0, sizeof(*tree));
	tree->nx = nx;
	tree->omap = omap;
	/* the root is found the same way as any node, but its flags are not known yet */
	if (omap == NULL) {
		addr = root_oid;
	} else {
		error = omap_find(omap, root_oid, nx->xid, &addr);
		if (error) {
			return error;
		}
	}
	if (bs < 56 + sizeof(struct apfs_btree_info)) {
		return EIO;
	}
	error = apfs_nx_block(nx, addr, &blk, false);
	if (error) {
		return error;
	}
	info = blk + bs - sizeof(struct apfs_btree_info);
	if (le64(blk) == 0 && le64(blk + 8) == 0 && le32(blk + 24) == 0 &&
	    (le16(blk + 32) & APFS_BTNODE_NOHEADER) && (le32(info) & APFS_BTREE_NOHEADER)) {
		/* a sealed tree's root: no header, no checksum (see node_hash_check) */
	} else {
		error = apfs_nx_block(nx, addr, &blk, true);
		if (error) {
			return error;
		}
		if (obj_type(blk) != APFS_OBJECT_TYPE_BTREE) {
			apfs_log("block %llu is not a b-tree root\n", (unsigned long long)addr);
			return EIO;
		}
	}
	tree->root = addr;
	tree->root_oid = root_oid;
	tree->flags = le32(info);
	tree->key_size = le32(info + 8);
	tree->val_size = le32(info + 12);
	tree->key_count = le64(info + 24);
	tree->node_count = le64(info + 32);
	return 0;
}

static int
omap_open(struct apfs_nx *nx, uint64_t omap_addr, struct apfs_omap *omap)
{
	const uint8_t *blk;
	uint64_t tree_oid;
	int error;

	memset(omap, 0, sizeof(*omap));
	error = apfs_nx_block(nx, omap_addr, &blk, true);
	if (error) {
		return error;
	}
	if (obj_type(blk) != APFS_OBJECT_TYPE_OMAP) {
		apfs_log("block %llu is not an object map\n", (unsigned long long)omap_addr);
		return EIO;
	}
	tree_oid = le64(blk + 48);          /* om_tree_oid, a physical tree */
	error = btree_open(nx, NULL, tree_oid, &omap->tree);
	if (error) {
		return error;
	}
	omap->ready = true;
	return 0;
}

/*
 * Where an object lives.  The map is keyed by (identifier, transaction) in that order, so
 * the versions of one object are a run; we want the newest that is not past want_xid.
 */
static int
omap_find(struct apfs_omap *omap, uint64_t oid, apfs_xid_t want_xid, uint64_t *addr)
{
	struct apfs_btree *tree = &omap->tree;
	uint64_t node_oid = tree->root;
	struct apfs_tnode n;
	const uint8_t *blk;
	int level, error;

	struct apfs_omap_hit *hit = NULL;

	if (!omap->ready) {
		return EIO;
	}
	if (tree->nx->omap_cache != NULL) {
		uint64_t h = (oid ^ (tree->root * 0xff51afd7ed558ccdULL)) * 0x9E3779B97F4A7C15ULL;

		hit = &tree->nx->omap_cache[h >> 53 & (APFS_OMAP_CACHE - 1)];
		if (hit->oid == oid && oid != 0 && hit->xid == want_xid &&
		    hit->map == tree->root) {
			tree->nx->omap_hits++;
			*addr = hit->addr;
			return 0;
		}
		tree->nx->omap_misses++;
	}
	error = apfs_nx_block(tree->nx, node_oid, &blk, true);
	if (error) {
		return error;
	}
	error = node_parse(tree, blk, &n);
	if (error) {
		return error;
	}
	for (level = 0; level < APFS_MAX_LEVELS; level++) {
		uint32_t lo = 0, hi, best;

		if (n.nkeys == 0) {
			return ENOENT;
		}
		/* the last entry whose key is at or before what we are looking for: halving */
		hi = n.nkeys;
		while (lo < hi) {
			uint32_t mid = lo + (hi - lo) / 2;
			const uint8_t *k, *v;
			uint16_t kl, vl;
			uint64_t o, x;

			error = apfs_tnode_entry(tree, &n, mid, &k, &kl, &v, &vl);
			if (error) {
				return error;
			}
			if (kl < 16) {
				return EIO;
			}
			o = le64(k);
			x = le64(k + 8);
			if (o < oid || (o == oid && x <= want_xid)) {
				lo = mid + 1;
			} else {
				hi = mid;
			}
		}
		if (lo == 0) {
			return ENOENT;
		}
		best = lo - 1;
		if (n.leaf) {
			const uint8_t *k, *v;
			uint16_t kl, vl;

			error = apfs_tnode_entry(tree, &n, best, &k, &kl, &v, &vl);
			if (error) {
				return error;
			}
			if (kl < 16 || le64(k) != oid) {
				return ENOENT;
			}
			if (v == NULL || vl < 16) {
				return EIO;
			}
			/* omap_val: flags, size, then the block address */
			*addr = le64(v + 8);
			if (*addr == 0 || *addr >= tree->nx->block_count) {
				return EIO;
			}
			if (hit != NULL) {
				hit->map = tree->root;
				hit->oid = oid;
				hit->xid = want_xid;
				hit->addr = *addr;
			}
			return 0;
		}
		error = node_child(tree, &n, best, &node_oid);
		if (error) {
			return error;
		}
		error = apfs_nx_block(tree->nx, node_oid, &blk, true);
		if (error) {
			return error;
		}
		error = node_parse(tree, blk, &n);
		if (error) {
			return error;
		}
	}
	return EIO;             /* deeper than any real tree: treat as damage */
}

/* ------------------------------------------------------------------ container */

int
apfs_nx_open(struct apfs_nx *nx, const struct apfs_dev *dev)
{
	uint8_t *block0;
	const uint8_t *blk;
	uint32_t bs, i, desc_blocks;
	uint64_t desc_base;
	apfs_xid_t best_xid = 0;
	uint64_t best_addr = 0;
	int error;

	memset(nx, 0, sizeof(*nx));
	nx->dev = *dev;
	nx->cache = apfs_alloc(APFS_CACHE_BLOCKS * sizeof(*nx->cache));
	nx->cache_hash = apfs_alloc(APFS_CACHE_HASH * sizeof(*nx->cache_hash));
	if (nx->cache == NULL || nx->cache_hash == NULL) {
		apfs_nx_close(nx);              /* (what there is given back: a failed open leaves nothing to close) */
		return ENOMEM;
	}
	for (i = 0; i < APFS_CACHE_BLOCKS; i++) {
		nx->cache[i].addr = APFS_BUF_EMPTY;
		nx->cache[i].next = -1;
	}
	for (i = 0; i < APFS_CACHE_HASH; i++) {
		nx->cache_hash[i] = -1;
	}
	/* zeroed, so every slot is empty; without it the object maps are simply walked */
	nx->omap_cache = apfs_alloc(APFS_OMAP_CACHE * sizeof(*nx->omap_cache));

	/*
	 * Block zero holds a container superblock, but it can be behind: the live one is
	 * whichever copy in the checkpoint descriptor area has the largest transaction
	 * identifier.  Block zero is read only to find that area.
	 */
	block0 = apfs_alloc(APFS_NX_MINIMUM_BLOCK_SIZE);
	if (block0 == NULL) {
		apfs_nx_close(nx);
		return ENOMEM;
	}
	error = nx->dev.read(nx->dev.ctx, 0, block0, APFS_NX_MINIMUM_BLOCK_SIZE);
	if (error) {
		goto out;
	}
	error = EINVAL;
	if (le32(block0 + 32) != APFS_NX_MAGIC) {
		goto out;           /* not an APFS container; let the caller try something else */
	}
	bs = le32(block0 + 36);
	if (bs < APFS_NX_MINIMUM_BLOCK_SIZE || bs > APFS_NX_MAXIMUM_BLOCK_SIZE ||
	    (bs & (bs - 1)) != 0) {
		apfs_log("block size %u makes no sense\n", bs);
		goto out;
	}
	nx->block_size = bs;
	nx->block_count = le64(block0 + 40);
	if (nx->block_count < 16 || nx->block_count > UINT64_MAX / bs) {
		goto out;
	}
	if (nx->dev.size != 0 && nx->block_count * (uint64_t)bs > nx->dev.size) {
		apfs_log("container claims %llu blocks, the device holds %llu bytes\n",
		    (unsigned long long)nx->block_count, (unsigned long long)nx->dev.size);
		goto out;
	}
	desc_blocks = le32(block0 + 104);
	desc_base = le64(block0 + 112);
	error = EIO;
	if (desc_base == 0 || desc_blocks == 0 || desc_blocks > nx->block_count ||
	    desc_base >= nx->block_count ||
	    desc_base + desc_blocks > nx->block_count) {
		apfs_log("the checkpoint descriptor area is not inside the container\n");
		goto out;
	}

	for (i = 0; i < desc_blocks; i++) {
		/*
		 * Most of the descriptor area is free or holds older checkpoints, so a block
		 * that fails its checksum here is ordinary and is passed over without a word.
		 */
		if (apfs_nx_block(nx, desc_base + i, &blk, false) != 0) {
			continue;
		}
		if (!apfs_checksum_ok(blk, nx->block_size)) {
			continue;
		}
		if (obj_type(blk) != APFS_OBJECT_TYPE_NX_SUPERBLOCK ||
		    le32(blk + 32) != APFS_NX_MAGIC || le64(blk + 8) != APFS_OID_NX_SUPERBLOCK) {
			continue;
		}
		if (obj_xid(blk) > best_xid) {
			best_xid = obj_xid(blk);
			best_addr = desc_base + i;
		}
	}
	if (best_addr == 0) {
		apfs_log("no usable container superblock in the checkpoint area\n");
		goto out;
	}
	error = apfs_nx_block(nx, best_addr, &blk, true);
	if (error) {
		goto out;
	}
	nx->xid = obj_xid(blk);
	nx->block_count = le64(blk + 40);
	/*
	 * (the live superblock's count is the one every address is checked against: held to what block 0 was, so that an
	 * address past the container -- into the next one on the device, or wrapped round to its start -- is none)
	 */
	if (le32(blk + 36) != bs || nx->block_count < 16 || nx->block_count > UINT64_MAX / bs ||
	    (nx->dev.size != 0 && nx->block_count * (uint64_t)bs > nx->dev.size)) {
		apfs_log("the live superblock claims %llu blocks of %u: not this container's\n",
		    (unsigned long long)nx->block_count, le32(blk + 36));
		error = EINVAL;
		goto out;
	}
	memcpy(nx->uuid, blk + 72, sizeof(nx->uuid));
	nx->xp_desc_blocks = le32(blk + 104);
	nx->xp_data_blocks = le32(blk + 108);
	nx->xp_desc_base = le64(blk + 112);
	nx->xp_data_base = le64(blk + 120);
	nx->omap_addr = le64(blk + 160);
	{
		uint32_t maxfs = le32(blk + 180);

		if (maxfs > APFS_NX_MAX_FILE_SYSTEMS) {
			maxfs = APFS_NX_MAX_FILE_SYSTEMS;
		}
		nx->fs_count = 0;
		for (i = 0; i < maxfs; i++) {
			uint64_t oid = le64(blk + 184 + 8 * i);

			nx->fs_oid[i] = oid;
			if (oid != 0) {
				nx->fs_count = i + 1;
			}
		}
	}
	error = omap_open(nx, nx->omap_addr, &nx->omap);
	if (error) {
		goto out;
	}
	error = 0;
out:
	apfs_free(block0, APFS_NX_MINIMUM_BLOCK_SIZE);
	if (error) {
		apfs_nx_close(nx);
	}
	return error;
}

void
apfs_nx_close(struct apfs_nx *nx)
{
	uint32_t i;

	apfs_scratch_drain(nx);
	if (nx->omap_cache != NULL) {
		apfs_free(nx->omap_cache, APFS_OMAP_CACHE * sizeof(*nx->omap_cache));
		nx->omap_cache = NULL;
	}

	if (nx->cache != NULL) {
		for (i = 0; i < APFS_CACHE_BLOCKS; i++) {
			if (nx->cache[i].data != NULL) {
				apfs_free(nx->cache[i].data, nx->block_size);
			}
		}
		apfs_free(nx->cache, APFS_CACHE_BLOCKS * sizeof(*nx->cache));
		nx->cache = NULL;
	}
	if (nx->cache_hash != NULL) {
		apfs_free(nx->cache_hash, APFS_CACHE_HASH * sizeof(*nx->cache_hash));
		nx->cache_hash = NULL;
	}
	if (nx->cluster != NULL) {
		apfs_free(nx->cluster, (size_t)APFS_META_CLUSTER * nx->block_size);
		nx->cluster = NULL;
	}
	apfs_nx_reclaim(nx, ~0ULL);
}

int
apfs_vol_open(struct apfs_nx *nx, uint32_t index, struct apfs_vol *vol)
{
	const uint8_t *blk;
	uint64_t addr, omap_oid, root_oid, fext_oid, er_oid;
	uint32_t fext_type, er_type;
	int error;

	if (index >= APFS_NX_MAX_FILE_SYSTEMS || nx->fs_oid[index] == 0) {
		return ENOENT;
	}
	memset(vol, 0, sizeof(*vol));
	vol->nx = nx;
	vol->index = index;
	vol->oid = nx->fs_oid[index];
	error = omap_find(&nx->omap, vol->oid, nx->xid, &addr);
	if (error) {
		return error;
	}
	error = apfs_nx_block(nx, addr, &blk, true);
	if (error) {
		return error;
	}
	if (obj_type(blk) != APFS_OBJECT_TYPE_FS || le32(blk + 32) != APFS_MAGIC_VOL) {
		apfs_log("volume %u: block %llu is not a volume superblock\n", index,
		    (unsigned long long)addr);
		return EIO;
	}
	vol->incompat = le64(blk + 56);
	vol->alloc_count = le64(blk + 88);
	er_type = le32(blk + 120);
	omap_oid = le64(blk + 128);
	root_oid = le64(blk + 136);
	er_oid = le64(blk + 144);
	vol->num_files = le64(blk + 184);
	vol->num_dirs = le64(blk + 192);
	vol->num_symlinks = le64(blk + 200);
	vol->num_snapshots = le64(blk + 216);
	vol->integrity_meta_oid = le64(blk + 1024);
	vol->fs_flags = le64(blk + 264);
	memcpy(vol->name, blk + 704, APFS_VOLNAME_LEN);
	vol->name[APFS_VOLNAME_LEN - 1] = '\0';
	vol->role = le16(blk + 964);
	fext_oid = le64(blk + 0x408);           /* apfs_fext_tree_oid, apfs_fext_tree_type */
	fext_type = le32(blk + 0x410);
	vol->hashed_names = (vol->incompat & (APFS_INCOMPAT_CASE_INSENSITIVE |
	    APFS_INCOMPAT_NORMALIZATION_INSENSITIVE)) != 0;

	if (vol->incompat & ~(uint64_t)(APFS_INCOMPAT_CASE_INSENSITIVE |
	    APFS_INCOMPAT_NORMALIZATION_INSENSITIVE | APFS_INCOMPAT_SEALED_VOLUME |
	    APFS_INCOMPAT_DATALESS_SNAPS)) {
		apfs_log("volume %u: incompatible features 0x%llx are not understood\n",
		    index, (unsigned long long)vol->incompat);
		return ENOTSUP;
	}
	if ((vol->fs_flags & APFS_FS_UNENCRYPTED) == 0) {
		apfs_log("volume %u (%s) is encrypted\n", index, vol->name);
		return ENOTSUP;
	}
	/* the volume's own map resolves the nodes of its file-system tree */
	error = omap_open(nx, omap_oid, &vol->omap);
	if (error) {
		return error;
	}
	error = btree_open(nx, &vol->omap, root_oid, &vol->tree);
	if (error) {
		return error;
	}
	if (fext_oid != 0) {
		if ((fext_type & APFS_OBJ_STORAGETYPE_MASK) != APFS_OBJ_PHYSICAL) {
			apfs_log("volume %u (%s): an extent tree that is not physical (0x%x)\n", index, vol->name,
			    fext_type);
			return ENOTSUP;
		}
		error = btree_open(nx, NULL, fext_oid, &vol->fext);
		if (error) {
			return error;
		}
		vol->has_fext = true;
	}
	/*
	 * The extent-reference tree is of no use to a reader, so it is not opened here: only
	 * noted, and only when it is the physical tree it should be.  A volume that mounts
	 * today goes on mounting whatever is wrong with it; not having it means no more than
	 * that apfs_write.c will refuse to write anything here.
	 */
	if (er_oid != 0 && (er_type & APFS_OBJ_STORAGETYPE_MASK) == APFS_OBJ_PHYSICAL) {
		vol->extentref_oid = er_oid;
	}
	return 0;
}

int
apfs_extentref_open(struct apfs_vol *vol, struct apfs_btree *tree)
{
	if (vol->extentref_oid == 0) {
		return ENOENT;
	}
	return btree_open(vol->nx, NULL, vol->extentref_oid, tree);
}
