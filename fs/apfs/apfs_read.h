/*
 * What the files of the APFS reader share (apfs_lib.h is what it offers the rest of the kernel and the tools): the parts of one file
 * that another uses.
 */
#ifndef APFS_READ_H
#define APFS_READ_H

#include "apfs_lib.h"

/* Everything on disk is little-endian, read with memcpy so that no field's alignment matters; decmpfs' headers are big-endian. */
static inline uint16_t
le16(const uint8_t *p)
{
	uint16_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline uint32_t
le32(const uint8_t *p)
{
	uint32_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline uint64_t
le64(const uint8_t *p)
{
	uint64_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline uint32_t
be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* The container's lock let go of around a read of the device, and taken again (apfs_lib.h: struct apfs_nx's unlock and relock). */
static inline void
nx_unlock(struct apfs_nx *nx)
{
	if (nx->unlock != NULL) {
		nx->unlock(nx->lock_ctx);
	}
}

static inline void
nx_relock(struct apfs_nx *nx)
{
	if (nx->relock != NULL) {
		nx->relock(nx->lock_ctx);
	}
}

/* ---- apfs_compressed.c ---- */

/*
 * A whole piece of a request, planned with the lock and lying in one run on the device:
 * what one thread needs to read it and decompress it into the caller's buffer, with no
 * lock and nothing shared.  Up to APFS_BATCH of them are done together, on as many
 * threads as nx->parallel brings -- one reader's request of many pieces no longer waits
 * on one processor while the others idle.
 */
struct apfs_piece_job {
	uint64_t addr;                  /* the first block the piece lies in */
	uint32_t skew;                  /* where in that block it starts */
	uint32_t plen;                  /* compressed */
	uint8_t *dst;                   /* the caller's, `want` bytes */
	size_t   want;
	bool     ra;                    /* read ahead, not asked for: its failure fails nothing */
	uint32_t type;                  /* the file's decmpfs type: how the piece is decoded */
	int      error;
	const uint8_t *src;             /* its compressed bytes, already read with its neighbours; or NULL */
};

struct apfs_scratch {
	struct apfs_scratch            *next;
	struct libdeflate_decompressor *dec;
	uint8_t                        *piece;  /* APFS_PIECE_CAP */
	uint8_t                        *mine;   /* APFS_DECMPFS_BLOCK_SIZE, made when first wanted */
	/*
	 * The blocks a piece lies in, read in one request (APFS_PIECE_CAP and a block either
	 * side); also the bounce block for the ends of runs.
	 */
	uint8_t                        *raw;
	size_t                          raw_cap;
	struct apfs_piece_job          *jobs;   /* APFS_BATCH, made when first wanted */
	uint8_t                        *group;  /* APFS_GROUP_CAP: neighbouring pieces read together */
};

int apfs_cfile_header(struct apfs_vol *vol, const struct apfs_inode *ino, bool *compressed, uint32_t *type, uint64_t *size,
    bool *in_rsrc);
void apfs_cfile_fini(struct apfs_cfile *cf);
int apfs_cfile_init(struct apfs_vol *vol, const struct apfs_inode *ino, struct apfs_cfile *cf);
int apfs_read_cfile_attr(struct apfs_vol *vol, const struct apfs_inode *ino, struct apfs_cfile *cf, uint64_t off, uint8_t *buf,
    size_t len, size_t *out);
struct apfs_scratch *apfs_scratch_get(struct apfs_nx *nx);
void apfs_scratch_put(struct apfs_nx *nx, struct apfs_scratch *sc);
void apfs_scratch_drain(struct apfs_nx *nx);
int apfs_read_cfile_rsrc(struct apfs_vol *vol, const struct apfs_inode *ino, struct apfs_cfile *cf, uint64_t off, uint8_t *buf,
    size_t len, size_t *out);

/* ---- apfs_lib.c ---- */

/*
 * File contents without the lock.  apfs_read_stream above fetches a file's data a block
 * at a time through the block cache, with the caller's lock held all the while: one
 * request to the device per 4096 bytes, each block copied in and copied out again, and
 * the cache filled with data that pushes the B-tree nodes out of it.  Reading a stream is
 * split in two here instead.  stream_plan(), with the lock, turns the extent records into
 * runs of blocks on the device; stream_fetch(), without it, reads those runs with
 * dev.read_data -- one request a run, whole blocks straight into the destination.
 */
struct apfs_run {
	uint64_t at;                    /* bytes into the request */
	uint64_t addr;                  /* the run's first block on the device */
	uint32_t skew;                  /* bytes into that block where the run starts */
	uint64_t len;                   /* bytes */
};

#define APFS_MAX_RUNS 8

int apfs_xattr_lookup(struct apfs_vol *vol, uint64_t obj_id, const char *name, struct apfs_xattr *xa);
int apfs_xattr_read(struct apfs_vol *vol, uint64_t obj_id, const char *name, void *buf, size_t len, size_t *out);
int apfs_read_stream(struct apfs_vol *vol, uint64_t stream_id, uint64_t stream_size, uint64_t off, void *buf, size_t len, size_t *out);
int apfs_stream_plan(struct apfs_vol *vol, uint64_t stream_id, uint64_t off, uint64_t len, struct apfs_run *runs, uint32_t max,
    uint32_t *nruns, uint64_t *covered);
int apfs_dev_read_data(struct apfs_nx *nx, uint64_t addr, void *buf, size_t len, uint64_t *calls, uint64_t *bytes);
int apfs_stream_fetch(struct apfs_nx *nx, const struct apfs_run *runs, uint32_t nruns, uint64_t covered, uint8_t *dst,
    uint8_t *bounce, uint64_t *calls, uint64_t *bytes);

#endif /* APFS_READ_H */
