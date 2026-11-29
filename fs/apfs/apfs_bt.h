/*
 * Writing APFS: B-trees changed in a transaction (apfs_w.h).
 *
 * A tree is physical (its nodes named by their block addresses: the object maps) or virtual (named by identifiers an
 * object map resolves: a volume's file-system and extent-reference trees). A node changed is written anew, never in
 * place unless it is already a block of this transaction: a physical node then has a new address, which its parent
 * must say, so the whole path to the root is written anew and the tree's owner told the root's new address
 * (apfs_wtree.root, read back after a change); a virtual node keeps its identifier, and only the object map learns
 * where it is now. A node that overflows splits in two by bytes, its parent given the new one; a root that overflows
 * keeps its identity and gets two children, the tree one level taller. A node a removal empties goes from its
 * parent. A child's first key is its separator in the parent, exactly (apfsck wants it so).
 *
 * The root keeps the tree's counts in its btree_info: records (bt_key_count), nodes (bt_node_count), the longest key
 * and value -- kept up to date here.
 */
#ifndef _MISCFS_APFS_APFS_BT_H_
#define _MISCFS_APFS_APFS_BT_H_

#include "apfs_w.h"

typedef int (*apfs_keycmp_t)(const uint8_t *a, uint32_t al, const uint8_t *b, uint32_t bl);

struct apfs_wtree {
	struct apfs_w     *w;
	uint32_t           subtype;     /* APFS_OBJECT_TYPE_OMAP, _FSTREE, _BLOCKREFTREE, _SNAPMETATREE */
	bool               physical;
	struct apfs_wtree *omap;        /* a virtual tree's object map (a physical tree) */
	uint64_t           root;        /* physical: the root's address; virtual: its identifier */
	uint32_t           key_size, val_size;      /* a fixed-size tree's; 0 otherwise */
	apfs_keycmp_t      cmp;
	int                depth_changed;           /* (for the tests: splits seen) */
};

/* Key orders */
int apfs_cmp_omap(const uint8_t *a, uint32_t al, const uint8_t *b, uint32_t bl);
int apfs_cmp_fs(const uint8_t *a, uint32_t al, const uint8_t *b, uint32_t bl);

/* The value under KEY (exactly) into VAL (room VROOM bytes), *VLEN its length; ENOENT if there is none */
int apfs_bt_get(struct apfs_wtree *t, const void *key, uint32_t klen, void *val, uint32_t vroom, uint32_t *vlen);

/* The record with the greatest key not after KEY: its key into KOUT (room KROOM), its value into VAL; ENOENT if none */
int apfs_bt_floor(struct apfs_wtree *t, const void *key, uint32_t klen, void *kout, uint32_t kroom, uint32_t *koutlen,
    void *val, uint32_t vroom, uint32_t *vlen);

/* KEY -> VAL put in (replacing the value of an equal key) */
int apfs_bt_put(struct apfs_wtree *t, const void *key, uint32_t klen, const void *val, uint32_t vlen);

/* The record of KEY removed; ENOENT if there is none */
int apfs_bt_del(struct apfs_wtree *t, const void *key, uint32_t klen);

/*
 * Every record whose key K has LO <= K < HI (by the tree's order; HI NULL: no end), in order, to CB; CB returning
 * nonzero stops the walk with that value.
 */
typedef int (*apfs_bt_cb)(void *ctx, const uint8_t *key, uint32_t klen, const uint8_t *val, uint32_t vlen);
int apfs_bt_walk(struct apfs_wtree *t, const void *lo, uint32_t lolen, const void *hi, uint32_t hilen, apfs_bt_cb cb, void *ctx);

/* An empty tree: its root made (a leaf), *ROOT its address or identifier */
int apfs_bt_create(struct apfs_wtree *t, uint32_t bt_flags);

/*
 * The object map's part: where virtual object OID is as of this transaction (the newest entry not after it), and
 * OID's newest entry made this transaction's at ADDR (the older ones removed, their blocks freed when FREE_OLD).
 */
int apfs_omap_lookup(struct apfs_wtree *omap, uint64_t oid, uint64_t *addr);
int apfs_omap_set(struct apfs_wtree *omap, uint64_t oid, uint64_t addr, bool free_old);
int apfs_omap_remove(struct apfs_wtree *omap, uint64_t oid);

#endif /* _MISCFS_APFS_APFS_BT_H_ */
