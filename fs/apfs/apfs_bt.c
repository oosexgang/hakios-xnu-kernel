/*
 * Writing APFS: B-trees changed in a transaction. See apfs_bt.h.
 */

#include "apfs_bt.h"
#include "apfs_node.h"

#define MAX_DEPTH 12

static inline uint64_t
rd64(const uint8_t *p)
{
	uint64_t v;

	memcpy(&v, p, 8);
	return v;
}

/* ---- key orders ---- */

int
apfs_cmp_omap(const uint8_t *a, uint32_t al, const uint8_t *b, uint32_t bl)
{
	uint64_t ao = rd64(a), bo = rd64(b), ax = rd64(a + 8), bx = rd64(b + 8);

	(void)al;
	(void)bl;
	if (ao != bo) {
		return ao < bo ? -1 : 1;
	}
	return ax == bx ? 0 : ax < bx ? -1 : 1;
}

/* A file-system tree key's number after the header: its type's (a name's hash, an extent's offset, a sibling's id) */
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

/*
 * Reading a tree without taking its nodes apart: a node's block as the transaction has it (a node changed in it was
 * put back into its block already), its records found through its table of contents where they lie. What only
 * reads -- apfs_bt_get, _floor, _walk, the object map's lookups -- goes this way; a change takes the path apart.
 */
struct rnode {
	const uint8_t *b;
	uint32_t       nrec, toc, keys, end, ksize, vsize;
	uint16_t       flags, level;
	uint64_t       xid;
};

/*
 * What a node reached from its parent must be (NULL for the root): its keys from the parent's separator of it on (LO)
 * and before the next one (HI, NULL: none, the parent's own end); a physical node no newer than its parent (MAX_XID),
 * which was written with it or after.
 */
struct bounds {
	const uint8_t *lo, *hi;
	uint32_t       lolen, hilen;
	uint64_t       max_xid;
};

static int omap_find(struct apfs_wtree *omap, uint64_t oid, uint64_t *addr, uint64_t *xid);

/*
 * Where node ID of tree T is, and the newest transaction it may have been written in: a physical node's parent's (BD),
 * a virtual one's object-map entry's
 */
static int
node_where(struct apfs_wtree *t, uint64_t id, const struct bounds *bd, uint64_t *addr, uint64_t *max_xid)
{
	*max_xid = bd != NULL ? bd->max_xid : t->w->xid;
	if (t->physical) {
		*addr = id;
		return 0;
	}
	return omap_find(t->omap, id, addr, max_xid);
}

/*
 * Is BLK node ID of tree T, at ADDR -- not another object in its place, nor what is left of one? Its header names it
 * and its tree, and it is no newer than what points at it allows (MAX_XID). A node's block written over -- by a file's
 * data, by another tree's node, by a second writer of the container -- is EIO here, before anything is read from it
 * or built on it (and its checksum was found good as it was read: apfs_w_read_obj).
 */
static int
node_check(struct apfs_wtree *t, uint64_t id, uint64_t addr, const uint8_t *blk, uint64_t max_xid)
{
	const struct apfs_obj_phys *o = (const struct apfs_obj_phys *)(const void *)blk;
	const uint32_t type = o->o_type & APFS_OBJECT_TYPE_MASK, storage = o->o_type & APFS_OBJ_STORAGETYPE_MASK;

	if (o->o_oid == (t->physical ? addr : id) && (type == APFS_OBJECT_TYPE_BTREE || type == APFS_OBJECT_TYPE_BTREE_NODE) &&
	    storage == (t->physical ? APFS_OBJ_PHYSICAL : APFS_OBJ_VIRTUAL) && o->o_subtype == t->subtype && o->o_xid <= max_xid) {
		return 0;
	}
	apfs_log("write: node 0x%llx of a tree (0x%x) at block %llu holds something else: oid 0x%llx, xid %llu (at most %llu), "
	    "type 0x%x/0x%x\n", (unsigned long long)id, t->subtype, (unsigned long long)addr, (unsigned long long)o->o_oid,
	    (unsigned long long)o->o_xid, (unsigned long long)max_xid, o->o_type, o->o_subtype);
	t->w->why = "a node of a tree whose block holds something else (written over?)";
	return EIO;
}

/* Are a node's first key K0 and last KN within what its parent says (BD)? */
static int
keys_check(struct apfs_wtree *t, uint64_t id, const struct bounds *bd, const uint8_t *k0, uint32_t k0l, const uint8_t *kn,
    uint32_t knl)
{
	if ((bd->lo == NULL || t->cmp(bd->lo, bd->lolen, k0, k0l) <= 0) && (bd->hi == NULL || t->cmp(kn, knl, bd->hi, bd->hilen) < 0)) {
		return 0;
	}
	apfs_log("write: node 0x%llx of a tree (0x%x): its keys are not those its parent says\n", (unsigned long long)id,
	    t->subtype);
	t->w->why = "a node of a tree whose keys are not those its parent says (written over?)";
	return EIO;
}

static int rnode_rec(const struct rnode *r, uint32_t i, const uint8_t **k, uint32_t *kl, const uint8_t **v, uint32_t *vl);

/* Node ID read where it lies, for reading only; BD: what its parent says of it (NULL: the root) */
static int
rnode_read(struct apfs_wtree *t, uint64_t id, struct rnode *r, const struct bounds *bd)
{
	uint32_t bs = t->w->bs, ts_off, ts_len;
	uint64_t addr, max_xid;
	uint8_t *blk;
	bool fixed;
	int err;

	if ((err = node_where(t, id, bd, &addr, &max_xid)) != 0 || (err = apfs_w_read_obj(t->w, addr, &blk)) != 0 ||
	    (err = node_check(t, id, addr, blk, max_xid)) != 0) {
		return err;
	}
	r->b = blk;
	r->xid = rd64(blk + 16);
	r->flags = rd16(blk + 32);
	r->level = rd16(blk + 34);
	r->nrec = rd32(blk + 36);
	ts_off = rd16(blk + 40);
	ts_len = rd16(blk + 42);
	fixed = (r->flags & APFS_BTNODE_FIXED_KV_SIZE) != 0;
	r->toc = 56 + ts_off;
	r->keys = r->toc + ts_len;
	r->end = bs - ((r->flags & APFS_BTNODE_ROOT) ? 40 : 0);
	r->ksize = fixed ? t->key_size : 0;
	r->vsize = fixed ? (r->level == 0 ? t->val_size : 8) : 0;
	if (r->toc > bs || r->keys > r->end || r->nrec * (fixed ? 4u : 8u) > ts_len || (fixed && r->ksize == 0)) {
		t->w->why = "a node of a tree that does not hold together";
		return EIO;
	}
	if (bd != NULL) {
		const uint8_t *k0, *kn, *v;
		uint32_t k0l, knl, vl;

		/* (a node a removal empties goes from its parent: an empty one under it is not one) */
		if (r->nrec == 0 || rnode_rec(r, 0, &k0, &k0l, &v, &vl) != 0 || rnode_rec(r, r->nrec - 1, &kn, &knl, &v, &vl) != 0) {
			t->w->why = "a node of a tree that does not hold together";
			return EIO;
		}
		return keys_check(t, id, bd, k0, k0l, kn, knl);
	}
	return 0;
}

/* What node R says of its child I, under what R's own parent says of R (BD: NULL for the root) */
static int
rnode_child_bounds(const struct rnode *r, uint32_t i, const struct bounds *bd, struct bounds *out)
{
	const uint8_t *v;
	uint32_t vl;

	out->max_xid = r->xid;
	if (rnode_rec(r, i, &out->lo, &out->lolen, &v, &vl) != 0) {
		return EIO;
	}
	if (i + 1 < r->nrec) {
		return rnode_rec(r, i + 1, &out->hi, &out->hilen, &v, &vl);
	}
	out->hi = bd != NULL ? bd->hi : NULL;
	out->hilen = bd != NULL ? bd->hilen : 0;
	return 0;
}

static int
rnode_rec(const struct rnode *r, uint32_t i, const uint8_t **k, uint32_t *kl, const uint8_t **v, uint32_t *vl)
{
	uint32_t ko, vo;

	if (r->ksize != 0) {
		ko = rd16(r->b + r->toc + 4 * i);
		vo = rd16(r->b + r->toc + 4 * i + 2);
		*kl = r->ksize;
		*vl = r->vsize;
	} else {
		ko = rd16(r->b + r->toc + 8 * i);
		*kl = rd16(r->b + r->toc + 8 * i + 2);
		vo = rd16(r->b + r->toc + 8 * i + 4);
		*vl = rd16(r->b + r->toc + 8 * i + 6);
	}
	if (r->keys + ko + *kl > r->end) {
		return EIO;
	}
	*k = r->b + r->keys + ko;
	if (vo == 0xffff) {
		*v = NULL;
		*vl = 0;
		return 0;
	}
	if (vo > r->end || vo < *vl || r->end - vo < r->keys) {
		return EIO;
	}
	*v = r->b + r->end - vo;
	return 0;
}

/* In node R, the last record whose key is not after KEY (-1: none), by halving */
static int
rnode_floor(struct apfs_wtree *t, const struct rnode *r, const void *key, uint32_t klen, int *at)
{
	uint32_t lo = 0, hi = r->nrec;

	while (lo < hi) {
		uint32_t mid = (lo + hi) / 2, kl, vl;
		const uint8_t *k, *v;

		if (rnode_rec(r, mid, &k, &kl, &v, &vl) != 0) {
			t->w->why = "a record of a node that does not hold together";
			return EIO;
		}
		if (t->cmp(k, kl, key, klen) <= 0) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	*at = (int)lo - 1;
	return 0;
}

/* The leaf KEY would be in (its records' pointers good until the commit) */
static int
rleaf_find(struct apfs_wtree *t, const void *key, uint32_t klen, struct rnode *r)
{
	uint64_t id = t->root;
	struct bounds bd[2];
	int err;

	for (int d = 0; d < 12; d++) {
		const uint8_t *k, *v;
		uint32_t kl, vl;
		int at;

		/* (what the parent said of this node, in bd[(d - 1) & 1]: good as long as the parent's block, until the commit) */
		if ((err = rnode_read(t, id, r, d == 0 ? NULL : &bd[(d - 1) & 1])) != 0) {
			return err;
		}
		if (r->level == 0 || (d == 0 && r->nrec == 0)) {
			return 0;               /* (a root with nothing under it: root_emptied()) */
		}
		if (r->nrec == 0) {
			return EIO;
		}
		if ((err = rnode_floor(t, r, key, klen, &at)) != 0) {
			return err;
		}
		if ((err = rnode_rec(r, at < 0 ? 0 : (uint32_t)at, &k, &kl, &v, &vl)) != 0 || v == NULL || vl < 8 ||
		    rnode_child_bounds(r, at < 0 ? 0 : (uint32_t)at, d == 0 ? NULL : &bd[(d - 1) & 1], &bd[d & 1]) != 0) {
			return EIO;
		}
		id = rd64(v);
	}
	return EIO;
}

static uint64_t
fs_number(const uint8_t *k, uint32_t kl, uint8_t type)
{
	switch (type) {
	case APFS_TYPE_DIR_REC:
		return kl >= 12 ? (uint64_t)(rd64(k + 8) & 0xffffffffu & ~0x3ffu) : 0;
	case APFS_TYPE_FILE_EXTENT:
	case APFS_TYPE_SIBLING_LINK:
		return kl >= 16 ? rd64(k + 8) : 0;
	default:
		return 0;
	}
}

/* A key's name, if its type has one: a directory record's (after its 4-byte length-and-hash), an xattr's (after 2) */
static const char *
fs_name(const uint8_t *k, uint32_t kl, uint8_t type, uint32_t *len)
{
	if (type == APFS_TYPE_DIR_REC && kl > 12) {
		*len = kl - 12;
		return (const char *)k + 12;
	}
	if (type == APFS_TYPE_XATTR && kl > 10) {
		*len = kl - 10;
		return (const char *)k + 10;
	}
	*len = 0;
	return NULL;
}

int
apfs_cmp_fs(const uint8_t *a, uint32_t al, const uint8_t *b, uint32_t bl)
{
	uint64_t ah = rd64(a), bh = rd64(b);
	uint64_t aid = ah & APFS_OBJ_ID_MASK, bid = bh & APFS_OBJ_ID_MASK;
	uint8_t at = (uint8_t)(ah >> APFS_OBJ_TYPE_SHIFT), bt = (uint8_t)(bh >> APFS_OBJ_TYPE_SHIFT);
	uint64_t an, bn;
	const char *aname, *bname;
	uint32_t alen, blen;
	int c;

	if (aid != bid) {
		return aid < bid ? -1 : 1;
	}
	if (at != bt) {
		return at < bt ? -1 : 1;
	}
	an = fs_number(a, al, at);
	bn = fs_number(b, bl, bt);
	if (an != bn) {
		return an < bn ? -1 : 1;
	}
	aname = fs_name(a, al, at, &alen);
	bname = fs_name(b, bl, bt, &blen);
	if (aname == NULL || bname == NULL) {
		return 0;
	}
	/* (the names are NUL-terminated in their keys: strcmp's order) */
	c = memcmp(aname, bname, alen < blen ? alen : blen);
	if (c != 0) {
		return c < 0 ? -1 : 1;
	}
	return alen == blen ? 0 : alen < blen ? -1 : 1;
}

/* ---- nodes of the tree ---- */

struct tnode {
	uint64_t          id;           /* the node's identifier (physical: its address) */
	uint64_t          addr;
	uint64_t          xid;          /* as read */
	struct apfs_enode *n;
	uint8_t          *data;
};

static void
tnode_free(struct apfs_wtree *t, struct tnode *tn)
{
	if (tn->n != NULL) {
		apfs_free(tn->n, sizeof(*tn->n));
	}
	if (tn->data != NULL) {
		apfs_free(tn->data, 2 * t->w->bs);
	}
	tn->n = NULL;
	tn->data = NULL;
}

static int
tnode_new(struct apfs_wtree *t, struct tnode *tn)
{
	tn->n = apfs_alloc(sizeof(*tn->n));
	tn->data = apfs_alloc(2 * t->w->bs);
	if (tn->n == NULL || tn->data == NULL) {
		tnode_free(t, tn);
		return ENOMEM;
	}
	return 0;
}

/* Node ID read: where it is, its records; BD what its parent says of it (NULL: the root) */
static int
tnode_read(struct apfs_wtree *t, uint64_t id, struct tnode *tn, const struct bounds *bd)
{
	uint64_t max_xid;
	uint8_t *blk;
	int err;

	tn->id = id;
	if ((err = node_where(t, id, bd, &tn->addr, &max_xid)) != 0) {
		return err;
	}
	if ((err = tnode_new(t, tn)) != 0) {
		return err;
	}
	if ((err = apfs_w_read_obj(t->w, tn->addr, &blk)) != 0 || (err = node_check(t, id, tn->addr, blk, max_xid)) != 0) {
		tnode_free(t, tn);
		return err;
	}
	tn->xid = rd64(blk + 16);
	if (apfs_enode_load(tn->n, tn->data, blk, t->w->bs, t->key_size, t->val_size) != 0) {
		tnode_free(t, tn);
		t->w->why = "a node of a tree being changed does not read";
		return EIO;
	}
	tn->n->room = 2 * t->w->bs;
	if (bd != NULL) {
		const struct apfs_enode *n = tn->n;

		if (n->nrec == 0) {
			tnode_free(t, tn);
			t->w->why = "a node of a tree being changed does not read";
			return EIO;
		}
		if ((err = keys_check(t, id, bd, apfs_enode_key(n, 0), n->rec[0].klen, apfs_enode_key(n, n->nrec - 1),
		    n->rec[n->nrec - 1].klen)) != 0) {
			tnode_free(t, tn);
			return err;
		}
	}
	return 0;
}

/*
 * Node TN written: where it is when that block is this transaction's, else into a new block (a physical node's
 * identifier is then that block; a virtual one's object map says so). TN->id is the node's identifier after.
 */
static int
tnode_write(struct apfs_wtree *t, struct tnode *tn, bool is_new)
{
	struct apfs_w *w = t->w;
	bool root = (tn->n->flags & APFS_BTNODE_ROOT) != 0;
	uint64_t addr = tn->addr;
	uint8_t *blk;
	int err;

	if (is_new || !apfs_w_fresh(w, addr)) {
		uint64_t old = addr;

		if ((err = apfs_w_alloc(w, &addr, &blk)) != 0) {
			return err;
		}
		if (!is_new) {
			if (t->physical) {
				if ((err = apfs_w_free(w, old, 1)) != 0) {
					return err;
				}
			}
		}
		if (t->physical) {
			tn->id = addr;
		} else if ((err = apfs_omap_set(t->omap, tn->id, addr, !is_new)) != 0) {
			return err;
		}
		tn->addr = addr;
	} else if ((err = apfs_w_read(w, addr, &blk)) != 0) {
		return err;
	}
	if ((err = apfs_enode_store(tn->n, blk)) != 0) {
		w->why = "a node did not fit where it was to go";
		return err;
	}
	apfs_w_obj_init(blk, t->physical ? addr : tn->id, w->xid,
	    (root ? APFS_OBJECT_TYPE_BTREE : APFS_OBJECT_TYPE_BTREE_NODE) | (t->physical ? APFS_OBJ_PHYSICAL : APFS_OBJ_VIRTUAL),
	    t->subtype);
	apfs_w_dirty(w, addr);
	return 0;
}

/* Index of the child of index node N to look in for KEY: the last whose separator is not after it (0 if none) */
static uint32_t
child_index(struct apfs_wtree *t, const struct apfs_enode *n, const void *key, uint32_t klen)
{
	uint32_t pick = 0;

	for (uint32_t i = 0; i < n->nrec; i++) {
		if (t->cmp(apfs_enode_key(n, i), n->rec[i].klen, key, klen) <= 0) {
			pick = i;
		} else {
			break;
		}
	}
	return pick;
}

/* The first record of N not before KEY, and whether it is KEY */
static uint32_t
leaf_index(struct apfs_wtree *t, const struct apfs_enode *n, const void *key, uint32_t klen, bool *equal)
{
	for (uint32_t i = 0; i < n->nrec; i++) {
		int c = t->cmp(apfs_enode_key(n, i), n->rec[i].klen, key, klen);

		if (c >= 0) {
			*equal = c == 0;
			return i;
		}
	}
	*equal = false;
	return n->nrec;
}

/* The path from the root down to KEY's leaf */
struct path {
	struct tnode node[MAX_DEPTH];
	uint32_t     idx[MAX_DEPTH];    /* in node[d], the child taken to node[d + 1] */
	int          depth;             /* node[depth] is the leaf */
};

static void
path_free(struct apfs_wtree *t, struct path *p)
{
	for (int d = 0; d <= p->depth && d < MAX_DEPTH; d++) {
		tnode_free(t, &p->node[d]);
	}
}

/*
 * A root with nothing under it is a leaf with nothing in it, whatever height the tree had before its last record went:
 * left at that height it leads nowhere, and there is no leaf for the next record.
 */
static void
root_emptied(struct apfs_enode *root)
{
	root->level = 0;
	root->flags |= APFS_BTNODE_LEAF;
}

static int
path_find(struct apfs_wtree *t, const void *key, uint32_t klen, struct path *p)
{
	uint64_t id = t->root;
	struct bounds bd[2];
	int err;

	memset(p, 0, sizeof(*p));
	for (int d = 0;; d++) {
		struct apfs_enode *n;
		struct bounds *up = d == 0 ? NULL : &bd[(d - 1) & 1], *down = &bd[d & 1];
		uint32_t i;

		if (d >= MAX_DEPTH) {
			p->depth = d - 1;
			return EIO;
		}
		p->depth = d;
		if ((err = tnode_read(t, id, &p->node[d], up)) != 0) {
			p->depth = d - 1;
			return err;
		}
		n = p->node[d].n;
		if (d == 0 && n->nrec == 0) {
			root_emptied(n);        /* (a volume written before removals did it has such roots) */
		}
		if (n->level == 0) {
			return 0;
		}
		if (n->nrec == 0) {
			return EIO;
		}
		i = p->idx[d] = child_index(t, n, key, klen);
		id = rd64(apfs_enode_val(n, i));
		/* (what this node says of the child: its keys good as long as the path) */
		down->max_xid = p->node[d].xid;
		down->lo = apfs_enode_key(n, i);
		down->lolen = n->rec[i].klen;
		down->hi = i + 1 < n->nrec ? apfs_enode_key(n, i + 1) : up != NULL ? up->hi : NULL;
		down->hilen = i + 1 < n->nrec ? n->rec[i + 1].klen : up != NULL ? up->hilen : 0;
	}
}

static struct apfs_btree_info *
info_of(struct path *p)
{
	return (struct apfs_btree_info *)(void *)p->node[0].n->info;
}

/* Where node N splits: the first record of the upper part, by bytes */
static uint32_t
split_point(const struct apfs_enode *n)
{
	uint32_t total = 0, half, at = 0;

	for (uint32_t i = 0; i < n->nrec; i++) {
		total += n->rec[i].klen + n->rec[i].vlen + 8;
	}
	half = total / 2;
	total = 0;
	for (uint32_t i = 0; i < n->nrec; i++) {
		total += n->rec[i].klen + n->rec[i].vlen + 8;
		if (total >= half) {
			at = i + 1;
			break;
		}
	}
	if (at == 0) {
		at = 1;
	}
	if (at >= n->nrec) {
		at = n->nrec - 1;
	}
	return at;
}

/*
 * Where node N is cut so that every part fits a node of its own (not a root): CUT[0] = 0 < CUT[1] < ... < CUT[*PARTS] =
 * N's records. Two parts by bytes when both halves fit -- the usual case; else as few as fit, filled from the left (a
 * record of nearly a block among small ones can take a node to itself, and the parts either side of it theirs).
 */
#define SPLIT_MAX 8

static int
split_plan(struct apfs_wtree *t, const struct apfs_enode *n, uint32_t *cut, int *parts)
{
	struct tnode trial;
	uint32_t at = split_point(n);
	int err;

	memset(&trial, 0, sizeof(trial));
	if ((err = tnode_new(t, &trial)) != 0) {
		return err;
	}
#define TRIAL_INIT() do { \
		apfs_enode_init(trial.n, trial.data, t->w->bs, n->flags & ~APFS_BTNODE_ROOT, n->level, n->key_size, n->val_size); \
		trial.n->room = 2 * t->w->bs; \
	} while (0)
#define TRIAL_ADD(i) apfs_enode_insert(trial.n, trial.n->nrec, apfs_enode_key(n, (i)), n->rec[(i)].klen, \
	    n->rec[(i)].ghost ? NULL : apfs_enode_val(n, (i)), n->rec[(i)].vlen)
	{
		bool ok = true;

		TRIAL_INIT();
		for (uint32_t i = 0; i < at && ok; i++) {
			ok = TRIAL_ADD(i) == 0;
		}
		ok = ok && apfs_enode_fits(trial.n, 0, 0);
		if (ok) {
			TRIAL_INIT();
			for (uint32_t i = at; i < n->nrec && ok; i++) {
				ok = TRIAL_ADD(i) == 0;
			}
			ok = ok && apfs_enode_fits(trial.n, 0, 0);
		}
		if (ok) {
			cut[0] = 0;
			cut[1] = at;
			cut[2] = n->nrec;
			*parts = 2;
			tnode_free(t, &trial);
			return 0;
		}
	}
	/* from the left, each part as full as it goes */
	*parts = 0;
	cut[0] = 0;
	TRIAL_INIT();
	for (uint32_t i = 0; i < n->nrec; i++) {
		if (TRIAL_ADD(i) != 0 || !apfs_enode_fits(trial.n, 0, 0)) {
			if (trial.n->nrec <= 1 && i == cut[*parts]) {
				tnode_free(t, &trial);
				t->w->why = "a record too big for a node of its own";
				return ENOSPC;
			}
			if (*parts + 2 > SPLIT_MAX) {
				tnode_free(t, &trial);
				t->w->why = "a node that would split in too many";
				return ENOSPC;
			}
			cut[++*parts] = i;
			TRIAL_INIT();
			if (TRIAL_ADD(i) != 0 || !apfs_enode_fits(trial.n, 0, 0)) {
				tnode_free(t, &trial);
				t->w->why = "a record too big for a node of its own";
				return ENOSPC;
			}
		}
	}
	cut[++*parts] = n->nrec;
#undef TRIAL_INIT
#undef TRIAL_ADD
	tnode_free(t, &trial);
	return 0;
}

/*
 * The path written from the leaf up, after the leaf's records changed: each node that no longer fits split, each
 * node written anew and its parent told its identifier, its first key, and a new sibling when it split.
 */
static int
path_write(struct apfs_wtree *t, struct path *p)
{
	struct apfs_w *w = t->w;
	struct tnode right[SPLIT_MAX];
	int nright = 0;
	int err = 0;

	memset(right, 0, sizeof(right));
	for (int d = p->depth; d >= 0; d--) {
		struct tnode *tn = &p->node[d];
		struct apfs_enode *n = tn->n;
		uint64_t old_id = tn->id;

		/* what the level below left: new siblings to its right, in order */
		for (int r = 0; r < nright; r++) {
			uint8_t idv[8];

			memcpy(idv, &right[r].id, 8);
			if ((err = apfs_enode_insert(n, p->idx[d] + 1 + (uint32_t)r, apfs_enode_key(right[r].n, 0),
			    right[r].n->rec[0].klen, idv, 8)) != 0) {
				goto out;
			}
		}
		for (int r = 0; r < nright; r++) {
			tnode_free(t, &right[r]);
		}
		nright = 0;
		if (!apfs_enode_fits(n, 0, 0)) {
			uint32_t cut[SPLIT_MAX + 1];
			int parts;

			if ((err = split_plan(t, n, cut, &parts)) != 0) {
				goto out;
			}
			if (d == 0) {
				/* the root keeps its identity: a child for every part under it, the tree a level taller */
				struct tnode kids[SPLIT_MAX];

				memset(kids, 0, sizeof(kids));
				for (int k = 0; k < parts && err == 0; k++) {
					if ((err = tnode_new(t, &kids[k])) == 0) {
						apfs_enode_init(kids[k].n, kids[k].data, w->bs, n->flags & ~APFS_BTNODE_ROOT, n->level, n->key_size,
						    n->val_size);
						kids[k].n->room = 2 * w->bs;
					}
				}
				for (int k = parts - 1; k >= 0 && err == 0; k--) {
					err = apfs_enode_move_tail(n, cut[k], kids[k].n);
				}
				for (int k = 0; k < parts && err == 0; k++) {
					kids[k].id = t->physical ? 0 : apfs_w_next_oid(w);
					err = tnode_write(t, &kids[k], true);
				}
				if (err == 0) {
					n->flags = (uint16_t)(n->flags & ~APFS_BTNODE_LEAF);
					n->level = (uint16_t)(n->level + 1);
					n->nrec = 0;
					n->used = 0;
					for (int k = 0; k < parts && err == 0; k++) {
						uint8_t kv[8];

						memcpy(kv, &kids[k].id, 8);
						err = apfs_enode_insert(n, (uint32_t)k, apfs_enode_key(kids[k].n, 0), kids[k].n->rec[0].klen, kv, 8);
					}
					info_of(p)->bt_node_count += (uint64_t)parts;
					t->depth_changed++;
				}
				for (int k = 0; k < parts; k++) {
					tnode_free(t, &kids[k]);
				}
				if (err != 0) {
					goto out;
				}
			} else {
				/* this node keeps the first part; the others, new nodes to its right */
				for (int k = parts - 1; k >= 1 && err == 0; k--) {
					struct tnode *rn = &right[k - 1];

					if ((err = tnode_new(t, rn)) != 0) {
						break;
					}
					apfs_enode_init(rn->n, rn->data, w->bs, n->flags, n->level, n->key_size, n->val_size);
					rn->n->room = 2 * w->bs;
					if ((err = apfs_enode_move_tail(n, cut[k], rn->n)) != 0) {
						break;
					}
					rn->id = t->physical ? 0 : apfs_w_next_oid(w);
					err = tnode_write(t, rn, true);
				}
				nright = parts - 1;
				if (err != 0) {
					goto out;
				}
				info_of(p)->bt_node_count += (uint64_t)(parts - 1);
			}
		}
		if (d == 0) {
			/* (the root's counts are in it: written last) */
			if ((err = tnode_write(t, tn, false)) != 0) {
				goto out;
			}
			if (t->physical) {
				t->root = tn->id;
			}
			break;
		}
		if ((err = tnode_write(t, tn, false)) != 0) {
			goto out;
		}
		/* the parent: this node's identifier (a physical node's moved), its first key */
		{
			struct apfs_enode *pn = p->node[d - 1].n;
			uint32_t i = p->idx[d - 1];

			if (tn->id != old_id || t->physical) {
				uint8_t idv[8];

				memcpy(idv, &tn->id, 8);
				if ((err = apfs_enode_set_val(pn, i, idv, 8)) != 0) {
					goto out;
				}
			}
			/* (exactly its first key: apfsck wants every separator present in its child) */
			if (n->nrec != 0 && (pn->rec[i].klen != n->rec[0].klen ||
			    memcmp(apfs_enode_key(pn, i), apfs_enode_key(n, 0), n->rec[0].klen) != 0)) {
				uint8_t v[8];

				memcpy(v, apfs_enode_val(pn, i), 8);
				apfs_enode_remove(pn, i);
				if ((err = apfs_enode_insert(pn, i, apfs_enode_key(n, 0), n->rec[0].klen, v, 8)) != 0) {
					goto out;
				}
			}
		}
	}
out:
	for (int r = 0; r < SPLIT_MAX; r++) {
		if (right[r].n != NULL || right[r].data != NULL) {
			tnode_free(t, &right[r]);
		}
	}
	return err;
}

int
apfs_bt_put(struct apfs_wtree *t, const void *key, uint32_t klen, const void *val, uint32_t vlen)
{
	struct path *p = apfs_alloc(sizeof(*p));
	struct apfs_enode *leaf;
	struct apfs_btree_info *bi;
	bool equal;
	uint32_t i;
	int err;

	if (p == NULL) {
		return ENOMEM;
	}
	if ((err = path_find(t, key, klen, p)) != 0) {
		goto out;
	}
	leaf = p->node[p->depth].n;
	i = leaf_index(t, leaf, key, klen, &equal);
	bi = info_of(p);
	if (equal) {
		err = apfs_enode_set_val(leaf, i, val, vlen);
	} else {
		err = apfs_enode_insert(leaf, i, key, klen, val, vlen);
		bi->bt_key_count++;
	}
	if (err != 0) {
		goto out;
	}
	if (klen > bi->bt_longest_key) {
		bi->bt_longest_key = klen;
	}
	if (vlen > bi->bt_longest_val) {
		bi->bt_longest_val = vlen;
	}
	err = path_write(t, p);
out:
	path_free(t, p);
	apfs_free(p, sizeof(*p));
	return err;
}

int
apfs_bt_get(struct apfs_wtree *t, const void *key, uint32_t klen, void *val, uint32_t vroom, uint32_t *vlen)
{
	struct rnode r;
	const uint8_t *k, *v;
	uint32_t kl, vl;
	int err, at;

	if ((err = rleaf_find(t, key, klen, &r)) != 0 || (err = rnode_floor(t, &r, key, klen, &at)) != 0) {
		return err;
	}
	if (at < 0) {
		return ENOENT;
	}
	if ((err = rnode_rec(&r, (uint32_t)at, &k, &kl, &v, &vl)) != 0) {
		return err;
	}
	if (t->cmp(k, kl, key, klen) != 0) {
		return ENOENT;
	}
	*vlen = vl;
	if (v != NULL) {
		memcpy(val, v, vl < vroom ? vl : vroom);
	}
	return 0;
}

int
apfs_bt_floor(struct apfs_wtree *t, const void *key, uint32_t klen, void *kout, uint32_t kroom, uint32_t *koutlen,
    void *val, uint32_t vroom, uint32_t *vlen)
{
	struct rnode r;
	const uint8_t *k, *v;
	uint32_t kl, vl;
	int err, at;

	/* (the leaf a key is looked for in begins with a key not after it -- its separator -- unless it is the first) */
	if ((err = rleaf_find(t, key, klen, &r)) != 0 || (err = rnode_floor(t, &r, key, klen, &at)) != 0) {
		return err;
	}
	if (at < 0) {
		return ENOENT;
	}
	if ((err = rnode_rec(&r, (uint32_t)at, &k, &kl, &v, &vl)) != 0) {
		return err;
	}
	*koutlen = kl;
	memcpy(kout, k, kl < kroom ? kl : kroom);
	*vlen = vl;
	if (v != NULL) {
		memcpy(val, v, vl < vroom ? vl : vroom);
	}
	return 0;
}

int
apfs_bt_del(struct apfs_wtree *t, const void *key, uint32_t klen)
{
	struct path *p = apfs_alloc(sizeof(*p));
	struct apfs_enode *leaf;
	bool equal;
	uint32_t i;
	int err, d;

	if (p == NULL) {
		return ENOMEM;
	}
	if ((err = path_find(t, key, klen, p)) != 0) {
		goto out;
	}
	leaf = p->node[p->depth].n;
	i = leaf_index(t, leaf, key, klen, &equal);
	if (!equal) {
		err = ENOENT;
		goto out;
	}
	apfs_enode_remove(leaf, i);
	info_of(p)->bt_key_count--;
	/* nodes a removal empties go from their parents, upwards; the rest of the path is written as after a put */
	for (d = p->depth; d > 0 && p->node[d].n->nrec == 0; d--) {
		struct tnode *tn = &p->node[d];

		if (t->physical) {
			err = apfs_w_free(t->w, tn->addr, 1);
		} else if ((err = apfs_w_free(t->w, tn->addr, 1)) == 0) {
			err = apfs_omap_remove(t->omap, tn->id);
		}
		if (err != 0) {
			goto out;
		}
		info_of(p)->bt_node_count--;
		apfs_enode_remove(p->node[d - 1].n, p->idx[d - 1]);
		tnode_free(t, tn);
	}
	if (d == 0 && p->node[0].n->nrec == 0) {
		root_emptied(p->node[0].n);
	}
	{
		int depth = p->depth;

		p->depth = d;
		err = path_write(t, p);
		p->depth = depth;
	}
out:
	path_free(t, p);
	apfs_free(p, sizeof(*p));
	return err;
}

static int
walk_node(struct apfs_wtree *t, uint64_t id, const struct bounds *bd, const void *lo, uint32_t lolen, const void *hi,
    uint32_t hilen, apfs_bt_cb cb, void *ctx, int depth)
{
	struct rnode r;
	uint32_t from = 0;
	int err;

	if (depth >= MAX_DEPTH) {
		return EIO;
	}
	if ((err = rnode_read(t, id, &r, bd)) != 0) {
		return err;
	}
	if (lo != NULL) {
		/*
		 * the children before the one LO may be in passed over: those whose next one's separator is before LO (not
		 * "not after": LO may be a prefix -- an inode's number and a type, no name -- that compares equal to a whole
		 * run of keys, and the run may begin in a child and go on in the next)
		 */
		uint32_t a = 0, b = r.nrec;

		while (a < b) {
			uint32_t mid = (a + b) / 2, kl, vl;
			const uint8_t *k, *v;

			if (rnode_rec(&r, mid, &k, &kl, &v, &vl) != 0) {
				return EIO;
			}
			if (t->cmp(k, kl, lo, lolen) < 0) {
				a = mid + 1;
			} else {
				b = mid;
			}
		}
		/* (a leaf: from the first record not before LO; an index: the last child whose separator is before LO, where
		 * LO's run may begin) */
		from = r.level == 0 ? a : (a > 0 ? a - 1 : 0);
	}
	for (uint32_t i = from; i < r.nrec && err == 0; i++) {
		const uint8_t *k, *v;
		uint32_t kl, vl;

		if ((err = rnode_rec(&r, i, &k, &kl, &v, &vl)) != 0) {
			break;
		}
		if (hi != NULL && t->cmp(k, kl, hi, hilen) >= 0) {
			err = -1;               /* (past the end: stop, said below) */
			break;
		}
		if (r.level > 0) {
			struct bounds child;

			if (v == NULL || vl < 8 || rnode_child_bounds(&r, i, bd, &child) != 0) {
				err = EIO;
				break;
			}
			err = walk_node(t, rd64(v), &child, lo, lolen, hi, hilen, cb, ctx, depth + 1);
		} else if (lo == NULL || t->cmp(k, kl, lo, lolen) >= 0) {
			err = cb(ctx, k, kl, v, vl);
		}
	}
	return err;
}

int
apfs_bt_walk(struct apfs_wtree *t, const void *lo, uint32_t lolen, const void *hi, uint32_t hilen, apfs_bt_cb cb, void *ctx)
{
	int err = walk_node(t, t->root, NULL, lo, lolen, hi, hilen, cb, ctx, 0);

	return err == -1 ? 0 : err;
}

/* ---- the object map ---- */

struct omap_find {
	uint64_t oid;
	uint64_t best_xid, best_addr;
	bool     found;
	uint64_t xids[16];
	uint32_t nxids;
};

static int
omap_cb(void *ctx, const uint8_t *key, uint32_t klen, const uint8_t *val, uint32_t vlen)
{
	struct omap_find *f = ctx;

	(void)klen;
	(void)vlen;
	if (rd64(key) != f->oid) {
		return -1;
	}
	f->found = true;
	f->best_xid = rd64(key + 8);
	f->best_addr = rd64(val + 8);
	if (f->nxids < 16) {
		f->xids[f->nxids++] = f->best_xid;
	}
	return 0;
}

static int
omap_entries(struct apfs_wtree *omap, uint64_t oid, struct omap_find *f)
{
	uint8_t lo[16], hi[16];
	uint64_t z = 0, nxt = oid + 1;
	int err;

	memset(f, 0, sizeof(*f));
	f->oid = oid;
	memcpy(lo, &oid, 8);
	memcpy(lo + 8, &z, 8);
	memcpy(hi, &nxt, 8);
	memcpy(hi + 8, &z, 8);
	err = apfs_bt_walk(omap, lo, 16, hi, 16, omap_cb, f);
	return err == -1 ? 0 : err;
}

int
apfs_omap_lookup(struct apfs_wtree *omap, uint64_t oid, uint64_t *addr)
{
	uint64_t xid;

	return omap_find(omap, oid, addr, &xid);
}

/* ...and the transaction of that entry: the object's own, which it may not be newer than */
static int
omap_find(struct apfs_wtree *omap, uint64_t oid, uint64_t *addr, uint64_t *xid)
{
	uint8_t key[16], kout[16], val[16];
	uint32_t kl, vl;
	int err;

	/* the newest entry of OID not after this transaction */
	memcpy(key, &oid, 8);
	memcpy(key + 8, &omap->w->xid, 8);
	err = apfs_bt_floor(omap, key, 16, kout, sizeof(kout), &kl, val, sizeof(val), &vl);
	if (err == 0 && (kl != 16 || vl != 16 || rd64(kout) != oid)) {
		err = ENOENT;
	}
	if (err == ENOENT) {
		omap->w->why = "an object the object map does not have";
		return ENOENT;
	}
	if (err != 0) {
		return err;
	}
	*addr = rd64(val + 8);
	*xid = rd64(kout + 8);
	return 0;
}

int
apfs_omap_set(struct apfs_wtree *omap, uint64_t oid, uint64_t addr, bool free_old)
{
	struct apfs_w *w = omap->w;
	struct omap_find f;
	uint8_t key[16], val[16];
	uint32_t flags = 0, size = w->bs;
	int err;

	if ((err = omap_entries(omap, oid, &f)) != 0) {
		return err;
	}
	memcpy(key, &oid, 8);
	memcpy(key + 8, &w->xid, 8);
	memcpy(val, &flags, 4);
	memcpy(val + 4, &size, 4);
	memcpy(val + 8, &addr, 8);
	if ((err = apfs_bt_put(omap, key, 16, val, 16)) != 0) {
		return err;
	}
	/* the older entries of it go (no snapshots), their blocks too */
	for (uint32_t i = 0; i < f.nxids; i++) {
		uint8_t old[16];
		uint64_t oaddr = 0;

		if (f.xids[i] == w->xid) {
			continue;
		}
		memcpy(old, &oid, 8);
		memcpy(old + 8, &f.xids[i], 8);
		if (free_old) {
			uint8_t v[16];
			uint32_t vl;

			if (apfs_bt_get(omap, old, 16, v, 16, &vl) == 0) {
				oaddr = rd64(v + 8);
			}
		}
		if ((err = apfs_bt_del(omap, old, 16)) != 0) {
			return err;
		}
		if (free_old && oaddr != 0 && (err = apfs_w_free(w, oaddr, 1)) != 0) {
			return err;
		}
	}
	return 0;
}

int
apfs_omap_remove(struct apfs_wtree *omap, uint64_t oid)
{
	struct omap_find f;
	int err;

	if ((err = omap_entries(omap, oid, &f)) != 0) {
		return err;
	}
	for (uint32_t i = 0; i < f.nxids; i++) {
		uint8_t key[16];

		memcpy(key, &oid, 8);
		memcpy(key + 8, &f.xids[i], 8);
		if ((err = apfs_bt_del(omap, key, 16)) != 0) {
			return err;
		}
	}
	return 0;
}
