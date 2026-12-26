/*
 * Reading the Apple File System.  See apfs_lib.h for what this does and does not do, and
 * apfs_format.h for the layout.  Nothing here writes to the device.
 *
 * Everything on disk is little-endian and is read with memcpy through the le* helpers, so
 * none of this depends on the alignment of a field inside a block.
 *
 * Validation is the point of most of the code that is not a struct field being copied: a
 * block that fails its Fletcher-64, an offset that leaves its node, a length that does not
 * fit the record it came from, a tree deeper than APFS_MAX_LEVELS -- each ends the call
 * with EIO rather than being followed.
 *
 * The reader's files, from the device up:
 *
 *   apfs_container.c   blocks and their checksums, B-tree nodes, the object map, the container and its volumes
 *   apfs_lib.c         this: records, inodes, extents and streams, a file's contents
 *   apfs_dir.c         directories and extended attributes
 *   apfs_compressed.c  compressed files (decmpfs)
 *
 * apfs_read.h is what they share.
 */

#include "apfs_read.h"

/* ------------------------------------------------------------------ bytes */

/*
 * Fletcher-64 as APFS uses it: over the block with its own checksum field included, the
 * result is zero; over the block after the field, the result is what the field holds.
 */
uint64_t
apfs_fletcher64(const uint8_t *data, size_t len)
{
	const uint64_t mod = 0xFFFFFFFFULL;
	uint64_t sum1 = 0, sum2 = 0;
	size_t i;

	for (i = 0; i + 4 <= len; i += 4) {
		sum1 = (sum1 + le32(data + i)) % mod;
		sum2 = (sum2 + sum1) % mod;
	}
	{
		uint64_t c1 = mod - ((sum1 + sum2) % mod);
		uint64_t c2 = mod - ((sum1 + c1) % mod);
		return (c2 << 32) | c1;
	}
}

bool
apfs_checksum_ok(const uint8_t *block, uint32_t block_size)
{
	if (block_size < 8 || (block_size % 4) != 0) {
		return false;
	}
	return apfs_fletcher64(block + 8, block_size - 8) == le64(block);
}

/* ------------------------------------------------------------------ records */

/* Below 0: the key sorts before the target; 0 or more: at it or after. */
static int
seek_cmp(const uint8_t *k, uint16_t kl, const struct apfs_seek_target *t)
{
	uint64_t id = jkey_id(k);
	uint8_t type = jkey_type(k);

	if (id != t->obj_id) {
		return id < t->obj_id ? -1 : 1;
	}
	if (type != t->type) {
		return type < t->type ? -1 : 1;
	}
	if (t->with_nlh && kl >= 12 && le32(k + 8) < t->nlh) {
		return -1;
	}
	return 0;
}

int
apfs_seek_to(struct apfs_btree *tree, const struct apfs_seek_target *t, struct apfs_cursor *cur)
{
	const uint8_t *blk;
	struct apfs_tnode n;
	uint64_t addr = tree->root;
	int error;

	memset(cur, 0, sizeof(*cur));
	cur->tree = tree;
	error = apfs_tnode_at(tree, addr, &blk, &n);
	if (error) {
		return error;
	}
	cur->depth = 0;
	for (;;) {
		uint32_t i, pick = 0;

		if (cur->depth >= APFS_MAX_LEVELS) {
			return EIO;
		}
		cur->node[cur->depth] = addr;
		if (n.nkeys == 0) {
			cur->done = true;
			return 0;
		}
		/* the first key at or after the target, by halving: keys sort the way seek_cmp does */
		{
			uint32_t lo = 0, hi = n.nkeys;

			while (lo < hi) {
				uint32_t mid = lo + (hi - lo) / 2;
				const uint8_t *k, *v;
				uint16_t kl, vl;

				error = apfs_tnode_entry(tree, &n, mid, &k, &kl, &v, &vl);
				if (error) {
					return error;
				}
				if (kl < 8) {
					return EIO;
				}
				if (seek_cmp(k, kl, t) < 0) {
					lo = mid + 1;
				} else {
					hi = mid;
				}
			}
			i = lo;
		}
		if (n.leaf) {
			cur->index[cur->depth] = i;
			return 0;
		}
		/*
		 * The last child that starts before what we want.  A child's key is the
		 * smallest key in it, so going left on a tie cannot skip a record: the walk
		 * forward will reach it.
		 */
		pick = (i > 0) ? i - 1 : 0;
		cur->index[cur->depth] = pick;
		{
			uint64_t h8 = 0;

			error = apfs_tnode_child_addr(tree, &n, pick, &addr, &h8);
			if (error) {
				return error;
			}
			if (cur->depth + 1 >= APFS_MAX_LEVELS) {
				return EIO;
			}
			cur->depth++;
			cur->hash8[cur->depth] = h8;
			{
				uint16_t up = n.level;

				error = apfs_tnode_at_h(tree, addr, h8, &blk, &n);
				if (error == 0 && n.level + 1 != up) {
					error = EIO;    /* (a child one level below its parent: no tree that points back up) */
				}
			}
		}
		if (error) {
			return error;
		}
	}
}

int
apfs_seek(struct apfs_btree *tree, uint64_t obj_id, uint8_t type,
    struct apfs_cursor *cur)
{
	struct apfs_seek_target t = { .obj_id = obj_id, .type = type };

	return apfs_seek_to(tree, &t, cur);
}

/*
 * The record the cursor is on, then step past it.  The pointers in `rec` point into a
 * cached block and stay good only until the next call that touches this container.
 */
int
apfs_cursor_next(struct apfs_cursor *cur, struct apfs_rec *rec)
{
	struct apfs_btree *tree = cur->tree;
	const uint8_t *blk;
	struct apfs_tnode n;
	int error;

	if (cur->done) {
		return ENOENT;
	}
	for (;;) {
		error = apfs_tnode_at_h(tree, cur->node[cur->depth], cur->hash8[cur->depth], &blk, &n);
		if (error) {
			return error;
		}
		if (!n.leaf) {
			return EIO;
		}
		if (cur->index[cur->depth] < n.nkeys) {
			const uint8_t *k, *v;
			uint16_t kl, vl;

			error = apfs_tnode_entry(tree, &n, cur->index[cur->depth], &k, &kl, &v, &vl);
			if (error) {
				return error;
			}
			if (kl < 8) {
				return EIO;
			}
			cur->index[cur->depth]++;
			rec->key = k;
			rec->key_len = kl;
			rec->val = v;
			rec->val_len = vl;
			rec->obj_id = jkey_id(k);
			rec->type = jkey_type(k);
			return 0;
		}
		/* this leaf is done: step the path to the next one */
		for (;;) {
			if (cur->depth == 0) {
				cur->done = true;
				return ENOENT;
			}
			cur->depth--;
			error = apfs_tnode_at_h(tree, cur->node[cur->depth], cur->hash8[cur->depth], &blk, &n);
			if (error) {
				return error;
			}
			if (n.leaf) {
				return EIO;
			}
			cur->index[cur->depth]++;
			if (cur->index[cur->depth] < n.nkeys) {
				break;
			}
		}
		/* and down the left edge of the subtree we just moved into */
		for (;;) {
			uint64_t child;

			uint64_t h8 = 0;

			error = apfs_tnode_child_addr(tree, &n, cur->index[cur->depth], &child, &h8);
			if (error) {
				return error;
			}
			if (cur->depth + 1 >= APFS_MAX_LEVELS) {
				return EIO;
			}
			cur->depth++;
			cur->node[cur->depth] = child;
			cur->index[cur->depth] = 0;
			cur->hash8[cur->depth] = h8;
			{
				uint16_t up = n.level;

				error = apfs_tnode_at_h(tree, child, h8, &blk, &n);
				if (error == 0 && n.level + 1 != up) {
					error = EIO;
				}
			}
			if (error) {
				return error;
			}
			if (n.leaf) {
				/*
				 * (a corrupted tree whose index entries all name the same leaf -- or a few, round and round -- would
				 * have one walk go on for ever under the mount's lock: the same leaf twice in a row, or more leaves
				 * than the tree says it has nodes, and the walk is over)
				 */
				if (child == cur->last_leaf || ++cur->leaves > 2 * tree->node_count + 16) {
					return EIO;
				}
				cur->last_leaf = child;
				break;
			}
		}
	}
}

/* ------------------------------------------------------------------ inodes */

/*
 * Walk the extended fields at the tail of an inode record.  The blob is a count and a
 * used-byte total, then that many descriptors, then the values, each padded out to a
 * multiple of eight bytes.
 */
static int
xfields_find(const uint8_t *buf, uint16_t len, uint8_t want, const uint8_t **out,
    uint16_t *out_len)
{
	uint16_t num, i, off;

	*out = NULL;
	*out_len = 0;
	if (len < 4) {
		return ENOENT;
	}
	num = le16(buf);
	if ((uint32_t)4 + 4 * (uint32_t)num > len) {
		return EIO;
	}
	off = (uint16_t)(4 + 4 * num);
	for (i = 0; i < num; i++) {
		uint8_t xtype = buf[4 + 4 * i];
		uint16_t xsize = le16(buf + 4 + 4 * i + 2);
		uint32_t pad = ((uint32_t)xsize + 7u) & ~7u;

		if ((uint32_t)off + xsize > len) {
			return EIO;
		}
		if (xtype == want) {
			*out = buf + off;
			*out_len = xsize;
			return 0;
		}
		if ((uint32_t)off + pad > len) {
			return ENOENT;  /* the last field, padding cut short */
		}
		off = (uint16_t)(off + pad);
	}
	return ENOENT;
}

int
apfs_inode_get(struct apfs_vol *vol, uint64_t obj_id, struct apfs_inode *ino)
{
	struct apfs_cursor cur;
	struct apfs_rec rec;
	const uint8_t *xf;
	uint16_t xf_len;
	int error;

	memset(ino, 0, sizeof(*ino));
	error = apfs_seek(&vol->tree, obj_id, APFS_TYPE_INODE, &cur);
	if (error) {
		return error;
	}
	error = apfs_cursor_next(&cur, &rec);
	if (error) {
		return error;
	}
	if (rec.obj_id != obj_id || rec.type != APFS_TYPE_INODE) {
		return ENOENT;
	}
	if (rec.val == NULL || rec.val_len < 92) {
		return EIO;
	}
	ino->obj_id = obj_id;
	ino->parent_id = le64(rec.val);
	ino->private_id = le64(rec.val + 8);
	ino->create_time = le64(rec.val + 16);
	ino->mod_time = le64(rec.val + 24);
	ino->change_time = le64(rec.val + 32);
	ino->access_time = le64(rec.val + 40);
	ino->internal_flags = le64(rec.val + 48);
	ino->nchildren = (int32_t)le32(rec.val + 56);
	ino->bsd_flags = le32(rec.val + 68);
	ino->owner = le32(rec.val + 72);
	ino->group = le32(rec.val + 76);
	ino->mode = le16(rec.val + 80);
	ino->is_sparse = (ino->internal_flags & APFS_INODE_IS_SPARSE) != 0;

	/* the size of the contents is in an extended field, not in the fixed part */
	xf = rec.val + 92;
	xf_len = (uint16_t)(rec.val_len - 92);
	if (xfields_find(xf, xf_len, APFS_INO_EXT_TYPE_DSTREAM, &xf, &xf_len) == 0 &&
	    xf_len >= 16) {
		ino->size = le64(xf);
		ino->alloced_size = le64(xf + 8);
		ino->has_dstream = true;
	}
	xf = rec.val + 92;
	xf_len = (uint16_t)(rec.val_len - 92);
	if (xfields_find(xf, xf_len, APFS_INO_EXT_TYPE_RDEV, &xf, &xf_len) == 0 &&
	    xf_len >= 4) {
		ino->rdev = le32(xf);
	}
	return 0;
}

int
apfs_inode_size(struct apfs_vol *vol, const struct apfs_inode *ino, uint64_t *size)
{
	bool compressed = false, in_rsrc = false;
	uint32_t type = 0;
	uint64_t csize = 0;
	int error;

	if ((ino->mode & APFS_S_IFMT) == APFS_S_IFLNK) {
		char target[1024];
		size_t n = 0;

		error = apfs_readlink(vol, ino->obj_id, target, sizeof(target), &n);
		if (error) {
			return error;
		}
		*size = n;
		return 0;
	}
	/* only the decmpfs header is needed here, not the table of pieces */
	error = apfs_cfile_header(vol, ino, &compressed, &type, &csize, &in_rsrc);
	if (error) {
		return error;
	}
	*size = compressed ? csize : ino->size;
	return 0;
}

/* ------------------------------------------------------------------ contents */

/*
 * The extents of one stream, in order: the file-system tree's records of it, or on a sealed
 * volume its entries in the extent tree (key: stream id and logical offset; value: length
 * with flags, and the first block).  ext_begin(..., off, ...) starts at the extent that may
 * reach `off`, or earlier.
 */
struct ext_iter {
	struct apfs_cursor cur;
	uint64_t           id;
	bool               fext;
};

static int
fext_seek(struct apfs_btree *tree, uint64_t id, uint64_t off, struct apfs_cursor *cur)
{
	const uint8_t *blk;
	struct apfs_tnode n;
	uint64_t addr = tree->root;
	int error;

	memset(cur, 0, sizeof(*cur));
	cur->tree = tree;
	error = apfs_tnode_at(tree, addr, &blk, &n);
	if (error) {
		return error;
	}
	for (;;) {
		uint32_t lo = 0, hi = n.nkeys, pick;

		if (cur->depth >= APFS_MAX_LEVELS) {
			return EIO;
		}
		cur->node[cur->depth] = addr;
		if (n.nkeys == 0) {
			cur->done = true;
			return 0;
		}
		/* the last entry at or before (id, off), by halving */
		while (lo < hi) {
			uint32_t mid = lo + (hi - lo) / 2;
			const uint8_t *k, *v;
			uint16_t kl, vl;

			error = apfs_tnode_entry(tree, &n, mid, &k, &kl, &v, &vl);
			if (error) {
				return error;
			}
			if (kl < 16) {
				return EIO;
			}
			if (le64(k) < id || (le64(k) == id && le64(k + 8) <= off)) {
				lo = mid + 1;
			} else {
				hi = mid;
			}
		}
		pick = lo > 0 ? lo - 1 : 0;
		cur->index[cur->depth] = pick;
		if (n.leaf) {
			return 0;
		}
		error = apfs_tnode_child_addr(tree, &n, pick, &addr, NULL);
		if (error) {
			return error;
		}
		if (cur->depth + 1 >= APFS_MAX_LEVELS) {
			return EIO;
		}
		cur->depth++;
		{
			uint16_t up = n.level;

			error = apfs_tnode_at(tree, addr, &blk, &n);
			if (error == 0 && n.level + 1 != up) {
				error = EIO;
			}
		}
		if (error) {
			return error;
		}
	}
}

static int
ext_begin(struct apfs_vol *vol, uint64_t id, uint64_t off, struct ext_iter *it)
{
	it->id = id;
	it->fext = vol->has_fext;
	if (it->fext) {
		return fext_seek(&vol->fext, id, off, &it->cur);
	}
	return apfs_seek(&vol->tree, id, APFS_TYPE_FILE_EXTENT, &it->cur);
}

/* The next extent; ENOENT after the last. */
static int
ext_next(struct ext_iter *it, uint64_t *logical, uint64_t *length, uint64_t *phys)
{
	struct apfs_rec rec;
	int error;

	for (;;) {
		error = apfs_cursor_next(&it->cur, &rec);
		if (error) {
			return error;
		}
		if (it->fext) {
			uint64_t id;

			if (rec.key_len < 16 || rec.val == NULL || rec.val_len < 16) {
				return EIO;
			}
			id = le64(rec.key);
			if (id < it->id) {
				continue;       /* (the seek may land on the stream before) */
			}
			if (id > it->id) {
				return ENOENT;
			}
		} else {
			if (rec.obj_id != it->id || rec.type != APFS_TYPE_FILE_EXTENT) {
				return ENOENT;
			}
			if (rec.key_len < 16 || rec.val == NULL || rec.val_len < 24) {
				return EIO;
			}
		}
		*logical = le64(rec.key + 8);
		*length = le64(rec.val) & APFS_J_FILE_EXTENT_LEN_MASK;
		*phys = le64(rec.val + 8);
		return 0;
	}
}

int
apfs_extent_at(struct apfs_vol *vol, uint64_t stream_id, uint64_t off,
    struct apfs_extent *ext)
{
	struct ext_iter it;
	uint64_t logical, length, phys;
	int error;

	error = ext_begin(vol, stream_id, off, &it);
	if (error) {
		return error;
	}
	/*
	 * The seek lands at or before the extent wanted (a tree keyed by offset cannot be
	 * asked for "the one containing"), so step forward until one covers `off`.
	 */
	for (;;) {
		error = ext_next(&it, &logical, &length, &phys);
		if (error) {
			return error;
		}
		if (length == 0 || (length % vol->nx->block_size) != 0 ||
		    (logical % vol->nx->block_size) != 0) {
			return EIO;     /* an extent of APFS begins and ends on a block */
		}
		if (off < logical) {
			return ENOENT;          /* a gap in the records: not a hole, damage */
		}
		if (off < logical + length) {
			ext->logical = logical;
			ext->length = length;
			ext->phys = phys;
			return 0;
		}
	}
}

int
apfs_file_in_place(struct apfs_vol *vol, const struct apfs_inode *ino, uint64_t *addr)
{
	bool compressed = false, in_rsrc = false;
	uint32_t type = 0;
	uint64_t csize = 0, logical = 0, length = 0, phys = 0;
	struct ext_iter it;
	int error;

	if ((ino->mode & APFS_S_IFMT) != APFS_S_IFREG || !ino->has_dstream || ino->size == 0) {
		return ENOENT;
	}
	error = apfs_cfile_header(vol, ino, &compressed, &type, &csize, &in_rsrc);
	if (error) {
		return error;
	}
	if (compressed) {
		return ENOENT;
	}
	error = ext_begin(vol, ino->private_id, 0, &it);
	if (error == 0) {
		error = ext_next(&it, &logical, &length, &phys);
	}
	if (error) {
		return error == ENOENT ? ENOENT : error;
	}
	if (logical != 0 || length < ino->size || phys == 0 || phys >= vol->nx->block_count ||
	    (length / vol->nx->block_size) > vol->nx->block_count - phys) {
		return ENOENT;
	}
	*addr = phys;
	return 0;
}

int
apfs_read_stream(struct apfs_vol *vol, uint64_t stream_id, uint64_t stream_size,
    uint64_t off, void *buf, size_t len, size_t *out)
{
	struct ext_iter it;
	uint8_t *dst = buf;
	uint32_t bs = vol->nx->block_size;
	uint64_t end;
	int error;

	*out = 0;
	if (off >= stream_size) {
		return 0;
	}
	if (len > stream_size - off) {
		len = (size_t)(stream_size - off);
	}
	end = off + len;
	/* holes read as zeros, so start from zeros and fill in what the extents cover */
	memset(dst, 0, len);

	error = ext_begin(vol, stream_id, off, &it);
	if (error) {
		return error;
	}
	for (;;) {
		uint64_t logical, length, phys;

		error = ext_next(&it, &logical, &length, &phys);
		if (error == ENOENT) {
			break;
		}
		if (error) {
			return error;
		}
		if (length == 0 || (length % bs) != 0) {
			return EIO;
		}
		if (logical >= end) {
			break;                  /* extents are in order: past what we need */
		}
		if (logical + length <= off || phys == 0) {
			continue;               /* before what we need, or a hole */
		}
		if (phys >= vol->nx->block_count ||
		    length / bs > vol->nx->block_count - phys) {
			return EIO;
		}
		if (phys + length / bs - 1 > vol->nx->max_data_addr) {
			vol->nx->max_data_addr = phys + length / bs - 1;
		}
		/* the overlap of [logical, logical+length) with [off, end) */
		{
			uint64_t from = logical > off ? logical : off;
			uint64_t to = (logical + length) < end ? (logical + length) : end;
			uint64_t inner = from - logical;
			uint64_t nbytes = to - from;
			uint64_t addr = phys + inner / bs;
			uint64_t skew = inner % bs;

			while (nbytes > 0) {
				const uint8_t *blk;
				uint64_t n = bs - skew;

				if (n > nbytes) {
					n = nbytes;
				}
				/* file data has no object header and so no checksum */
				error = apfs_nx_block(vol->nx, addr, &blk, false);
				if (error) {
					return error;
				}
				memcpy(dst + (from - off), blk + skew, (size_t)n);
				from += n;
				nbytes -= n;
				addr++;
				skew = 0;
			}
		}
	}
	*out = len;
	return 0;
}

/*
 * Where [off, off + len) of a stream lies, as at most `max` runs in order (len already cut
 * to the stream's size).  What the runs leave out of [0, *covered) is holes, read as
 * zeros.  *covered is less than len when there were more than `max` runs: the caller plans
 * again from there.  With the lock held.
 */
int
apfs_stream_plan(struct apfs_vol *vol, uint64_t stream_id, uint64_t off, uint64_t len,
    struct apfs_run *runs, uint32_t max, uint32_t *nruns, uint64_t *covered)
{
	struct ext_iter it;
	uint32_t bs = vol->nx->block_size;
	uint64_t end = off + len;
	int error;

	*nruns = 0;
	*covered = len;
	error = ext_begin(vol, stream_id, off, &it);
	if (error) {
		return error;
	}
	for (;;) {
		uint64_t logical, length, phys, from, to, inner;

		error = ext_next(&it, &logical, &length, &phys);
		if (error == ENOENT) {
			break;
		}
		if (error) {
			return error;
		}
		if (length == 0 || (length % bs) != 0) {
			return EIO;
		}
		if (logical >= end) {
			break;                  /* extents are in order: past what we need */
		}
		if (logical + length <= off || phys == 0) {
			continue;               /* before what we need, or a hole */
		}
		if (phys >= vol->nx->block_count ||
		    length / bs > vol->nx->block_count - phys) {
			return EIO;
		}
		if (phys + length / bs - 1 > vol->nx->max_data_addr) {
			vol->nx->max_data_addr = phys + length / bs - 1;
		}
		/* the overlap of [logical, logical+length) with [off, end) */
		from = logical > off ? logical : off;
		to = (logical + length) < end ? (logical + length) : end;
		inner = from - logical;
		if (*nruns == max) {
			*covered = from - off;
			break;
		}
		runs[*nruns].at = from - off;
		runs[*nruns].addr = phys + inner / bs;
		runs[*nruns].skew = (uint32_t)(inner % bs);
		runs[*nruns].len = to - from;
		(*nruns)++;
	}
	return 0;
}

/* One read of file contents; without the lock. */
int
apfs_dev_read_data(struct apfs_nx *nx, uint64_t addr, void *buf, size_t len, uint64_t *calls,
    uint64_t *bytes)
{
	int error = (nx->dev.read_data != NULL)
	    ? nx->dev.read_data(nx->dev.ctx, addr * (uint64_t)nx->block_size, buf, len)
	    : nx->dev.read(nx->dev.ctx, addr * (uint64_t)nx->block_size, buf, len);

	(*calls)++;
	*bytes += len;
	return error;
}

/*
 * Read what stream_plan found into dst, without the lock: whole blocks straight in, the
 * ends of a run that do not fill a block through `bounce` (one block), zeros for holes.
 */
int
apfs_stream_fetch(struct apfs_nx *nx, const struct apfs_run *runs, uint32_t nruns,
    uint64_t covered, uint8_t *dst, uint8_t *bounce, uint64_t *calls, uint64_t *bytes)
{
	uint32_t bs = nx->block_size;
	uint64_t done = 0;
	uint32_t r;
	int error;

	for (r = 0; r < nruns; r++) {
		uint64_t at = runs[r].at, addr = runs[r].addr, left = runs[r].len;
		uint32_t skew = runs[r].skew;

		if (at > done) {
			memset(dst + done, 0, (size_t)(at - done));
		}
		if (skew != 0 || left < bs) {   /* starts inside a block, or is less than one */
			uint64_t n = bs - skew < left ? bs - skew : left;

			error = apfs_dev_read_data(nx, addr, bounce, bs, calls, bytes);
			if (error) {
				return error;
			}
			memcpy(dst + at, bounce + skew, (size_t)n);
			at += n;
			left -= n;
			addr++;
		}
		if (left >= bs) {
			uint64_t n = left - left % bs;

			error = apfs_dev_read_data(nx, addr, dst + at, (size_t)n, calls, bytes);
			if (error) {
				return error;
			}
			at += n;
			left -= n;
			addr += n / bs;
		}
		if (left > 0) {                 /* the start of one more block */
			error = apfs_dev_read_data(nx, addr, bounce, bs, calls, bytes);
			if (error) {
				return error;
			}
			memcpy(dst + at, bounce, (size_t)left);
			at += left;
		}
		done = at;
	}
	if (covered > done) {
		memset(dst + done, 0, (size_t)(covered - done));
	}
	return 0;
}

int
apfs_readlink(struct apfs_vol *vol, uint64_t obj_id, char *buf, size_t len, size_t *out)
{
	size_t n = 0;
	int error = apfs_xattr_read(vol, obj_id, APFS_SYMLINK_EA_NAME, buf, len, &n);

	if (error) {
		return error;
	}
	/* the stored target ends with a zero byte that is not part of the name */
	while (n > 0 && buf[n - 1] == '\0') {
		n--;
	}
	*out = n;
	return 0;
}

/* ------------------------------------------------------------------ a file's contents */

/*
 * An uncompressed file's contents: planned with the lock, read without it, whole blocks
 * straight into the caller's buffer.
 */
static int
read_plain(struct apfs_vol *vol, uint64_t stream_id, uint64_t stream_size, uint64_t off,
    uint8_t *buf, size_t len, size_t *out)
{
	struct apfs_run runs[APFS_MAX_RUNS];
	struct apfs_scratch *sc;
	size_t done = 0;
	int error = 0;

	*out = 0;
	if (off >= stream_size) {
		return 0;
	}
	if (len > stream_size - off) {
		len = (size_t)(stream_size - off);
	}
	sc = apfs_scratch_get(vol->nx);
	if (sc == NULL) {
		return ENOMEM;
	}
	while (done < len) {
		uint32_t nruns = 0;
		uint64_t covered = 0, calls = 0, bytes = 0, t0;

		error = apfs_stream_plan(vol, stream_id, off + done, len - done, runs, APFS_MAX_RUNS,
		    &nruns, &covered);
		if (error) {
			break;
		}
		if (covered == 0) {
			error = EIO;            /* cannot happen: a plan covers at least its first run */
			break;
		}
		t0 = apfs_ticks();
		nx_unlock(vol->nx);
		error = apfs_stream_fetch(vol->nx, runs, nruns, covered, buf + done, sc->raw, &calls,
		    &bytes);
		nx_relock(vol->nx);
		vol->nx->data_calls += calls;
		vol->nx->data_bytes += bytes;
		vol->nx->data_ticks += apfs_ticks() - t0;
		if (error) {
			break;
		}
		done += (size_t)covered;
	}
	apfs_scratch_put(vol->nx, sc);
	if (error == 0) {
		*out = done;
	}
	return error;
}

int
apfs_read_file(struct apfs_vol *vol, const struct apfs_inode *ino,
    struct apfs_cfile *cf, uint64_t off, void *buf, size_t len, size_t *out)
{
	struct apfs_cfile own;
	bool borrowed = false;
	int error;

	*out = 0;
	if ((ino->mode & APFS_S_IFMT) == APFS_S_IFLNK) {
		/*
		 * The whole target, then the part asked for.  Reading only `len` bytes of it and
		 * then counting from `off` gave the wrong bytes to anyone reading a link in
		 * pieces smaller than its target (the host tool, reading a byte at a time).
		 */
		size_t n = 0;
		char *target = apfs_alloc(APFS_LINK_MAX);

		if (target == NULL) {
			return ENOMEM;
		}
		error = apfs_readlink(vol, ino->obj_id, target, APFS_LINK_MAX, &n);
		if (error == 0 && off < n) {
			*out = n - (size_t)off < len ? n - (size_t)off : len;
			memcpy(buf, target + off, *out);
		}
		apfs_free(target, APFS_LINK_MAX);
		return error;
	}
	/*
	 * Without a context from the caller, one is made for this call alone -- correct, and
	 * the slow way: the table and the piece are then found again on the next call.
	 */
	if (cf == NULL) {
		memset(&own, 0, sizeof(own));
		own.held = APFS_NO_PIECE;
		cf = &own;
		borrowed = true;
	}
	error = apfs_cfile_init(vol, ino, cf);
	if (error == 0) {
		if (!cf->compressed) {
			error = ino->has_dstream
			    ? read_plain(vol, ino->private_id, ino->size, off, buf, len, out)
			    : 0;
		} else if (cf->in_rsrc) {
			error = apfs_read_cfile_rsrc(vol, ino, cf, off, buf, len, out);
		} else {
			error = apfs_read_cfile_attr(vol, ino, cf, off, buf, len, out);
		}
	}
	if (borrowed) {
		apfs_cfile_fini(cf);
	}
	return error;
}
