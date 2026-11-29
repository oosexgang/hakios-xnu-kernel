/*
 * B-tree nodes taken apart into their records and put together again: the write path's way of changing a node.
 *
 * A node on disk keeps its keys growing forward from the end of the table of contents and its values growing back
 * from the end of the block (short of a root's btree_info), with lists of the holes that removals leave in each
 * area. Rather than keep those holes, a node being changed is read into an array of records (apfs_enode_load),
 * changed there, and written out whole and packed (apfs_enode_store): no holes, so both free lists are empty and all
 * the free space is the one gap between the areas. A fixed-size tree's table of contents is as long as the most
 * records the block could hold, as Apple's driver lays it out and apfsck wants; a variable-size tree's is as long as
 * its records need, in steps of APFS_TOC_STEP entries.
 *
 * The records point into a buffer of the node's own (struct apfs_enode.data), so a node can be loaded from a block
 * that is then let go, and built up from nothing. Plain C, no kernel: the host tool tests it (tools/apfs).
 */
#ifndef _MISCFS_APFS_APFS_NODE_H_
#define _MISCFS_APFS_APFS_NODE_H_

#include "apfs_lib.h"

#define APFS_TOC_STEP      8            /* a variable-size node's table grows by this many entries */
#define APFS_ENODE_MAX     512          /* records a node can hold at most (4 KB / 8 bytes of table each) */

struct apfs_erec {
	uint32_t koff, klen;            /* in data[] */
	uint32_t voff, vlen;            /* in data[]; vlen 0 and ghost: a key with no value */
	bool     ghost;
};

struct apfs_enode {
	uint32_t        block_size;
	uint16_t        flags;          /* APFS_BTNODE_* */
	uint16_t        level;
	uint32_t        key_size, val_size;     /* a fixed-size tree's (0, 0 otherwise) */
	uint32_t        nrec;
	struct apfs_erec rec[APFS_ENODE_MAX];
	uint8_t         *data;          /* the records' bytes (room of them: block_size, or more for a node to split) */
	uint32_t        room;
	uint32_t        used;           /* bytes of data[] taken */
	uint8_t         info[40];       /* a root's btree_info, kept as it was (apfs_enode_store writes it back) */
};

/* An empty node of the given kind; DATA is the caller's block_size bytes (n->room may be raised after, for more) */
void apfs_enode_init(struct apfs_enode *n, uint8_t *data, uint32_t block_size, uint16_t flags, uint16_t level,
    uint32_t key_size, uint32_t val_size);

/* The records of node block BLK into N (its data[] the caller's, block_size bytes); EIO if it does not hold together */
int apfs_enode_load(struct apfs_enode *n, uint8_t *data, const uint8_t *blk, uint32_t block_size,
    uint32_t key_size, uint32_t val_size);

/*
 * N as a node into BLK (block_size bytes): the object header's fields after the checksum are left to the caller
 * (oid, xid, type, subtype; the checksum last of all), everything from the node header on is written. ENOSPC if
 * the records do not fit.
 */
int apfs_enode_store(const struct apfs_enode *n, uint8_t *blk);

/* Would N, with ADD more bytes of keys and values and EXTRA more records, still fit in a block? */
bool apfs_enode_fits(const struct apfs_enode *n, uint32_t add, uint32_t extra);

/* The bytes a node's records take now, table included: for splitting and merging */
uint32_t apfs_enode_bytes(const struct apfs_enode *n);

/* Record I made KEY/VAL (a ghost when VAL is NULL), the others moved up; ENOSPC when there is no room in data[] */
int apfs_enode_insert(struct apfs_enode *n, uint32_t i, const void *key, uint32_t klen, const void *val, uint32_t vlen);

/* Record I's value replaced */
int apfs_enode_set_val(struct apfs_enode *n, uint32_t i, const void *val, uint32_t vlen);

/* Record I removed */
void apfs_enode_remove(struct apfs_enode *n, uint32_t i);

/* Records FROM.. of N moved to the end of EMPTY-or-not node TO (same kind), N keeping 0..FROM-1 */
int apfs_enode_move_tail(struct apfs_enode *n, uint32_t from, struct apfs_enode *to);

/* data[] repacked: the bytes of removed and replaced records given back */
void apfs_enode_pack(struct apfs_enode *n);

static inline const uint8_t *
apfs_enode_key(const struct apfs_enode *n, uint32_t i)
{
	return n->data + n->rec[i].koff;
}

static inline const uint8_t *
apfs_enode_val(const struct apfs_enode *n, uint32_t i)
{
	return n->data + n->rec[i].voff;
}

#endif /* _MISCFS_APFS_APFS_NODE_H_ */
