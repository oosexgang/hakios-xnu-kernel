/*
 * Writing APFS: a volume's files, in a container's transaction (apfs_w.h, apfs_bt.h).
 *
 * The volume superblock is a virtual object of the container's object map; it is written anew once a transaction,
 * at apfs_wvol_flush, with its object map's new place and its counts. Its object map (a physical tree, under a
 * physical omap_phys object), its file-system tree (virtual) and its extent-reference tree (physical) change as the
 * operations below go. apfs_wvol_flush must come before apfs_w_commit, for every volume changed: it is what makes the
 * container's object map, and through it the container superblock, name the volume's new state.
 *
 * Reading goes through the same trees (apfs_fs_stat, _lookup, _readdir, _getxattr, _map ...): what the transaction
 * has changed is what they see, before any commit.
 *
 * A file's contents are a data stream: file-extent records one after another from logical byte 0, every one either
 * blocks of the container (with an extent-reference record of its own) or a hole (physical block 0, counted in the
 * inode's sparse-bytes field and flag) -- apfsck wants the run unbroken and as long as the stream's allocated size.
 * The stream's blocks are allocated as they are first written (apfs_fs_map with ALLOC), not before: a file grown by
 * truncate is a hole up to its end.
 *
 * Hard links: every name of an inode with two or more is a sibling -- its directory record says its sibling id, a
 * sibling-link record (the inode's) says its parent and name, a sibling-map record maps the id back -- and the
 * inode's own parent and name are those of the sibling with the lowest id.
 *
 * A file whose last name goes while it is open is an orphan: its name is moved into the private directory as
 * "0x<inode>-dead" (Apple's and the Linux driver's convention, which apfsck knows), the inode keeps the parent and
 * name it had, and apfs_fs_purge removes it when it is closed for good -- or at the next mount, after a crash.
 */
#ifndef _MISCFS_APFS_APFS_FSW_H_
#define _MISCFS_APFS_APFS_FSW_H_

#include "apfs_bt.h"

struct apfs_wvol {
	struct apfs_w     *w;
	uint32_t           index;               /* in the container's nx_fs_oid */
	uint64_t           vsb_oid;
	uint8_t           *vsb;                 /* struct apfs_superblock, as it will be written */
	uint64_t           vsb_addr;
	uint8_t           *omap_phys;           /* the volume's struct apfs_omap_phys */
	uint64_t           omap_addr;
	struct apfs_wtree  omap;                /* its tree */
	struct apfs_wtree  fs;                  /* the file-system tree */
	struct apfs_wtree  extref;              /* the extent-reference tree */
	struct apfs_wtree  nx_omap;             /* the container's object map's tree */
	uint8_t           *nx_omap_phys;
	uint64_t           nx_omap_addr;
	bool               case_fold;           /* names compared case-insensitively (and so hashed) */
	uint64_t           now;                 /* nanoseconds since 1970, for the times written */
	/* (the blocks an operation allocates and frees, counted to the volume: apfs_fsw.c's op_begin/op_end) */
	int                depth;
	int64_t            delta;
};

int apfs_wvol_open(struct apfs_w *w, uint32_t index, struct apfs_wvol *v);
void apfs_wvol_close(struct apfs_wvol *v);

/* The volume's new superblock and object maps put into the transaction (before apfs_w_commit) */
int apfs_wvol_flush(struct apfs_wvol *v);

/* The volume's name, and how many blocks its files take (the superblock's counts) */
const char *apfs_wvol_name(struct apfs_wvol *v);

/* ---- attributes ---- */

#define APFS_SET_MODE     0x001
#define APFS_SET_OWNER    0x002
#define APFS_SET_GROUP    0x004
#define APFS_SET_MTIME    0x008
#define APFS_SET_ATIME    0x010
#define APFS_SET_CTIME    0x020
#define APFS_SET_BTIME    0x040
#define APFS_SET_FLAGS    0x080
#define APFS_SET_PCLASS   0x100
#define APFS_SET_GENCOUNT 0x200
#define APFS_SET_DOCID    0x400

struct apfs_fs_attr {
	uint16_t mode;          /* making: the whole mode (S_IFMT and the permissions); changing: the permission bits */
	uint32_t owner, group, bsd_flags, pclass, gencount, docid;
	uint64_t mtime, atime, ctime, btime;    /* nanoseconds since 1970 */
};

/* What an inode says */
struct apfs_fs_inode {
	uint64_t id, parent, stream;
	uint16_t mode;
	uint32_t owner, group, bsd_flags, pclass, gencount, docid, rdev;
	int32_t  nlink;         /* a directory: its children */
	uint64_t btime, mtime, ctime, atime, internal_flags;
	uint64_t size, alloced, sparse;
	char     name[256];     /* the primary link's */
};

int apfs_fs_stat(struct apfs_wvol *v, uint64_t id, struct apfs_fs_inode *out);
int apfs_fs_setattr(struct apfs_wvol *v, uint64_t id, uint32_t mask, const struct apfs_fs_attr *a);

/* ---- names ---- */

/* NAME (LEN bytes) in directory PARENT: its inode and its d_type; ENOENT */
int apfs_fs_lookup(struct apfs_wvol *v, uint64_t parent, const char *name, size_t len, uint64_t *id, uint8_t *dtype);

/*
 * The entries of DIR from COOKIE on (APFS_COOKIE_FIRST: from the start), in the tree's order, to CB with each one's
 * cookie after it; CB returning nonzero stops the walk (and that is returned). Cookies stay good while entries come
 * and go: one is the entry's hash and how many entries of that hash came before it.
 */
#define APFS_COOKIE_FIRST 2ULL
#define APFS_COOKIE_END   (1ULL << 62)
typedef int (*apfs_fs_dirent_cb)(void *ctx, const char *name, size_t len, uint64_t id, uint8_t dtype, uint64_t next);
int apfs_fs_readdir(struct apfs_wvol *v, uint64_t dir, uint64_t cookie, apfs_fs_dirent_cb cb, void *ctx);

/*
 * A new inode NAME (LEN bytes) in PARENT: A's mode says what (a directory, a regular file, a symbolic link to TARGET,
 * a socket, a FIFO, a device of RDEV); its owner, group, flags and protection class too, the times of MASK's bits
 * (now for the others). *ID its number.
 */
int apfs_fs_make(struct apfs_wvol *v, uint64_t parent, const char *name, size_t len, uint32_t mask,
    const struct apfs_fs_attr *a, const char *target, uint32_t rdev, uint64_t *id);
int apfs_fs_mkdir(struct apfs_wvol *v, uint64_t parent, const char *name, uint16_t mode, uint64_t *id);
int apfs_fs_create(struct apfs_wvol *v, uint64_t parent, const char *name, uint16_t mode, uint64_t *id);
int apfs_fs_symlink(struct apfs_wvol *v, uint64_t parent, const char *name, const char *target, uint64_t *id);

/* Another name for inode ID (not a directory): NAME in PARENT */
int apfs_fs_link(struct apfs_wvol *v, uint64_t id, uint64_t parent, const char *name, size_t len);

/*
 * NAME in PARENT removed: an empty directory, or a name of a file. The last name of a file goes with the file
 * (its data, its attributes), unless KEEP: then the file is made an orphan (*ORPHANED), to be purged later.
 */
int apfs_fs_remove(struct apfs_wvol *v, uint64_t parent, const char *name, size_t len, bool keep, bool *orphaned);
int apfs_fs_unlink(struct apfs_wvol *v, uint64_t parent, const char *name);

/* An orphan removed for good (its data and attributes); and the orphans a crash left, to CB */
int apfs_fs_purge(struct apfs_wvol *v, uint64_t id);
int apfs_fs_orphans(struct apfs_wvol *v, int (*cb)(void *ctx, uint64_t id), void *ctx);

/*
 * NAME in SPARENT renamed DNAME in DPARENT. A target there is removed first (an empty directory for a directory, a
 * file's name for anything else) -- unless KEEP_TARGET says it is open: then, if it was its file's last name, the
 * file is made an orphan (*ORPHANED its number). SWAP: the two names exchange what they name.
 */
#define APFS_RENAME_SWAP 1
int apfs_fs_rename(struct apfs_wvol *v, uint64_t sparent, const char *sname, size_t slen, uint64_t dparent,
    const char *dname, size_t dlen, uint32_t flags, bool keep_target, uint64_t *orphaned);

/* ---- contents ---- */

/*
 * Where block LBLK of regular file ID's contents is: *PBLK its block in the container (0: a hole, or past the
 * allocated end), *RUN how many blocks from there on lie one after another, at most WANT. With ALLOC, a hole or
 * what is past the end gets blocks (at most WANT, as many as lie together): for a write that follows. Not below the
 * container's data floor (apfs_w's DATA_FLOOR): with only that free, EDQUOT, and nothing changed.
 */
int apfs_fs_map(struct apfs_wvol *v, uint64_t id, uint64_t lblk, uint64_t want, bool alloc, uint64_t *pblk,
    uint64_t *run);

/*
 * The length made SIZE: blocks past it given back, a hole after the old end (and the last block's tail zeroed). For
 * this and apfs_fs_written(), DROP_SETID: who does it is not the superuser, and the file is no longer run as its owner
 * or its group.
 */
int apfs_fs_truncate(struct apfs_wvol *v, uint64_t id, uint64_t size, bool drop_setid);

/* The length made SIZE when it is more, nothing else */
int apfs_fs_grow(struct apfs_wvol *v, uint64_t id, uint64_t size);

/* After a write through the page cache: the length made SIZE if that is more, the times and write generation moved */
int apfs_fs_written(struct apfs_wvol *v, uint64_t id, uint64_t size, bool drop_setid);

/* LEN bytes at OFF written (the file grown as needed), or read (zeroes for holes and past the end; *GOT the bytes) */
int apfs_fs_write(struct apfs_wvol *v, uint64_t id, uint64_t off, const void *buf, uint64_t len);
int apfs_fs_read(struct apfs_wvol *v, uint64_t id, uint64_t off, void *buf, uint64_t len, uint64_t *got);

/* DST (a new regular file) given a copy of SRC's contents: blocks of its own, holes where SRC has them */
int apfs_fs_copy_data(struct apfs_wvol *v, uint64_t src, uint64_t dst);

/* ---- extended attributes ---- */

#define APFS_XATTR_CREATE  1
#define APFS_XATTR_REPLACE 2
/* (values up to 3804 bytes are kept in the record, longer ones in a data stream of their own) */
int apfs_fs_setxattr(struct apfs_wvol *v, uint64_t id, const char *name, const void *val, uint32_t len, int xflags);
int apfs_fs_removexattr(struct apfs_wvol *v, uint64_t id, const char *name);
/* NAME's value into BUF (room ROOM; BUF NULL: only its length); *LEN its length; ENOATTR, ERANGE */
int apfs_fs_getxattr(struct apfs_wvol *v, uint64_t id, const char *name, void *buf, uint32_t room, uint32_t *len);
/* Every attribute's name to CB, the file system's own (a link's target) left out */
int apfs_fs_listxattr(struct apfs_wvol *v, uint64_t id, int (*cb)(void *ctx, const char *name, size_t len), void *ctx);
/* DST given copies of SRC's attributes (its ACL too with WITH_ACL) */
int apfs_fs_copy_xattrs(struct apfs_wvol *v, uint64_t src, uint64_t dst, bool with_acl);

/* A symbolic link's target into BUF (room ROOM), *LEN its length without the terminating zero */
int apfs_fs_readlink(struct apfs_wvol *v, uint64_t id, char *buf, uint32_t room, uint32_t *len);

#endif /* _MISCFS_APFS_APFS_FSW_H_ */
