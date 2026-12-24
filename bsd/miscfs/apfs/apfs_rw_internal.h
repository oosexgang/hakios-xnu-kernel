/*
 * apfs, read-write: what the files of the vnode layer share (apfs_rw.c says how it works): a mounted volume
 * (struct apfs_rwmount), a node (struct apfs_rwnode), the limits, and the includes. Its interface to the rest of apfs
 * is apfs_rw.h.
 */
#ifndef _MISCFS_APFS_APFS_RW_INTERNAL_H_
#define _MISCFS_APFS_APFS_RW_INTERNAL_H_

#include <kern/assert.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <mach/vm_param.h>
#include <sys/attr.h>
#include <sys/board/storage.h>
#include <sys/board/vm.h>
#include <sys/buf.h>
#include <sys/content_protection.h>
#include <sys/dirent.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/fsctl.h>
#include <sys/kauth.h>
#include <sys/mount_internal.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <sys/ubc.h>
#include <sys/uio.h>
#include <sys/unistd.h>
#include <sys/vnode_internal.h>
#include <sys/xattr.h>
#include <vfs/vfs_support.h>
#include <miscfs/apfs/apfs_fsw.h>
#include <miscfs/apfs/apfs_rw.h>

#define APFS_RW_HASH            4096u           /* chains of the node table, a power of two */
#define APFS_RW_COMMIT_AGE_MS   1000            /* a transaction with changes is committed once this old */
#define APFS_RW_IDLE_SECS       10              /* the committer's sleep with nothing to commit */
#define APFS_RW_KEEP_BLOCKS     16384           /* metadata blocks kept in memory between transactions (64 MB) */
#define APFS_RW_DIRTY_MAX       4096            /* blocks a transaction may have changed before it is committed */
#define APFS_RW_RESERVE         512             /* blocks an operation must find free (its metadata's worst case) */
#define APFS_RW_REMOVE_MIN      128             /* ... but one that only takes away or renames: see rw_need() */
#define APFS_RW_MAX_XATTR       (16u << 20)
#define APFS_RW_IO_MAX          (1u << 20)      /* one device request */

extern lck_grp_t apfs_rw_grp;

struct apfs_rwnode;

struct apfs_rwmount {
	mount_t              rm_mp;
	vnode_t              rm_devvp;
	uint32_t             rm_devblock;       /* the device's block size: what buffers are counted in */
	uint64_t             rm_base;           /* byte offset of the mounted APFS container on the device */
	bool                 rm_owns_devvp;     /* true when apfs_rw_mount opened devvp; false for root mount */
	/*
	 * The lock: shared by what only reads the trees (a name looked up, an inode's attributes, a directory listed,
	 * where a file's blocks are), exclusive for what changes them. A commit takes it exclusive to close the
	 * transaction and again to say its writes are out, not while they go out.
	 */
	lck_rw_t             rm_lock;
	lck_mtx_t            rm_nlock;          /* the node table (rm_hash), and a node's n_vp, n_vid, n_state */
	lck_mtx_t            rm_cmtx;           /* one commit at a time, its writes included */
	lck_mtx_t            rm_clock;          /* the writer's table of blocks (apfs_w's cache_lock) */
	lck_mtx_t            rm_wake;           /* the committer's sleep */
	lck_spin_t           rm_map_spin;       /* the nodes' n_map */
	struct apfs_dev      rm_dev;
	struct apfs_w        rm_w;
	struct apfs_wvol     rm_v;
	int                  rm_volume;
	bool                 rm_dirty;          /* the transaction has changes */
	uint64_t             rm_dirty_at;       /* since (mach_absolute_time): the first of them */
	bool                 rm_commit_now;     /* it has grown too big to wait for its age */
	bool                 rm_broken;         /* half of an operation is in it: never committed */
	bool                 rm_full_said;      /* "full" logged once */
	uint64_t             rm_promised;       /* blocks write(2) let through that no page-out has allocated yet */
	const char          *rm_broken_why;
	bool                 rm_stopping;
	bool                 rm_committer_on;
	struct apfs_rwnode **rm_hash;
	struct apfs_rwnode  *rm_written;        /* (rm_nlock) the nodes written to or grown since the last commit */
	uint64_t             rm_n_ordered;      /* their pushes ahead of a commit */
	uint32_t             rm_mount_time, rm_last_mtime;
	uint64_t             rm_commits, rm_commit_us, rm_commit_us_max, rm_ops, rm_fsyncs, rm_purged;
	/* where the time goes (microseconds, counts): kern.apfs_rw */
	uint64_t             rm_t_dread, rm_n_dread, rm_t_dwrite, rm_n_dwrite, rm_t_flush, rm_n_flush;
	uint64_t             rm_t_make, rm_n_make, rm_t_vcreate, rm_n_vcreate, rm_t_remove, rm_n_remove;
	uint64_t             rm_t_map, rm_n_map, rm_t_wmeta, rm_n_wmeta, rm_t_cwrite, rm_t_push, rm_n_push, rm_t_purge;
	uint64_t             rm_t_lock, rm_n_lock, rm_t_strategy, rm_n_strategy, rm_t_slock, rm_n_slock;
	/* how long the lock is held, by where it was taken (under the lock) */
#define HOLD_SITES 24
	struct {
		const char *name;
		uint64_t    n, us, max;
	}                    rm_hold[HOLD_SITES];
	const char          *rm_hold_site;
	uint64_t             rm_hold_t0;
	struct apfs_rwmount *rm_next;
};

struct apfs_rwnode {
	struct apfs_rwnode  *n_next;            /* the hash chain */
	struct apfs_rwmount *n_mount;
	uint64_t             n_id;
	enum vtype           n_type;
	vnode_t              n_vp;
	uint32_t             n_vid;
	uint32_t             n_state;
	bool                 n_orphan;          /* its last name gone while it had this vnode: purged when that goes */
	bool                 n_gone;            /* no inode any more */
	bool                 n_written;         /* (rm_nlock) on rm_written, by n_wnext: see rw_push_written() */
	struct apfs_rwnode  *n_wnext;
	/*
	 * Where its blocks are, the last few runs VNOP_BLOCKMAP found (pblk 0: a hole), under rm_map_spin: the page
	 * cache's I/O finds them without the mount's lock. Dropped whenever the extents change other than by a
	 * blockmap's own allocation (truncation, purging).
	 */
#define N_MAPS 8
	struct {
		uint64_t lblk, pblk, len;
	}                    n_map[N_MAPS];
	uint32_t             n_nmap, n_map_next;
};
#define N_CREATING      0x1
#define N_WANTED        0x2

#define RM(mp)  ((struct apfs_rwmount *)vfs_fsprivate(mp))
#define NODE(vp) ((struct apfs_rwnode *)vnode_fsnode(vp))
#define VSBW(rm) ((struct apfs_superblock *)(void *)(rm)->rm_v.vsb)

extern int(**apfs_rw_vnodeop_p)(void *);

/* ---- apfs_rw.c: the lock, the transaction, nodes and the vnode operations ---- */

/* the mount's lock (rm_lock), taken in its caller's name: how often and how long each caller holds it is counted (rm_hold) */
#define rw_lock(rm) rw_lock_at((rm), __func__)
void rw_lock_at(struct apfs_rwmount *rm, const char *site);
void rw_unlock(struct apfs_rwmount *rm);
void rw_lock_shared(struct apfs_rwmount *rm);
void rw_unlock_shared(struct apfs_rwmount *rm);
void rw_begin(struct apfs_rwmount *rm);
int rw_changed(struct apfs_rwmount *rm, int error, const char *what);
int rw_may_change(struct apfs_rwmount *rm, uint64_t blocks, bool grows);
uint64_t rw_keep(struct apfs_rwmount *rm);              /* blocks kept free from all but the superuser's writes */
uint64_t rw_free_said(struct apfs_rwmount *rm, bool su); /* what statfs says free: to anybody, or to the superuser */
int rw_vget(struct apfs_rwmount *rm, uint64_t id, vnode_t dvp, struct componentname *cnp, vnode_t *vpp);
uint32_t rw_attr_from(struct vnode_attr *vap, enum vtype type, uint32_t dir_pclass, struct apfs_fs_attr *a);
int rw_make(vnode_t dvp, vnode_t *vpp, struct componentname *cnp, struct vnode_attr *vap, enum vtype type, const char *target);
int rw_dev_read(void *ctx, uint64_t off, void *buf, size_t len);
int rw_dev_write(void *ctx, uint64_t off, const void *buf, size_t len);
int rw_dev_flush(void *ctx);
void rw_cache_lock(void *ctx);
void rw_cache_unlock(void *ctx);
void rw_mark_dirty(struct apfs_rwmount *rm);
int rw_commit(struct apfs_rwmount *rm, bool push);
void rw_committer(void *arg, wait_result_t wr);       /* the mount's thread that commits an old enough transaction */

/* ---- apfs_rw_xattr.c: extended attributes ---- */

int apfs_rw_getxattr(struct vnop_getxattr_args *ap);
int apfs_rw_setxattr(struct vnop_setxattr_args *ap);
int apfs_rw_removexattr(struct vnop_removexattr_args *ap);
int apfs_rw_listxattr(struct vnop_listxattr_args *ap);

/* ---- apfs_rw_clone.c: clonefile(2) ---- */

int apfs_rw_clonefile(struct vnop_clonefile_args *ap);

#endif /* _MISCFS_APFS_APFS_RW_INTERNAL_H_ */
