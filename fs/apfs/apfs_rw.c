/*
 * apfs, read-write: a volume written in place of the memory filesystem that held the data volume of iOS.
 *
 * The format is apfs_fsw.c's (a volume's files) over apfs_bt.c (its trees) over apfs_w.c (the container's
 * transaction); this file is the vnode layer over them, its shape the memory filesystem's (bsd/miscfs/ramfs), whose
 * operations iOS has been living on: names, links, renames and swaps, clones, extended attributes, document IDs and
 * write generations, protection classes, sockets, mappings.
 *
 * Metadata. One transaction at a time, in memory (apfs_w): every operation changes the trees there, under the
 * mount's one lock (rm_lock), and reads go through the same trees, so what has been done is what is seen. A commit
 * writes the transaction and makes it live with one block (the container superblock); a crash, a panic or the
 * power going takes the volume back to the last commit, whole. Commits come from a thread of the mount's once
 * the transaction has had changes for APFS_RW_COMMIT_AGE_MS, from fsync(2), F_FULLFSYNC and F_BARRIERFSYNC
 * (sqlite's and cfprefsd's way of saying "keep this", after every change they make), from sync(2), from the end of
 * a run (loader_return, apfs_rw_sync_all) and at unmount; and sooner when the transaction grows past what the free
 * queues or memory should hold. The flash's write cache is flushed before the superblock is written and after.
 *
 * The age is apfs.kext's (iOS 27.2, apfs_transaction_flusher): for a container on media that can go at any moment
 * (its IOMedia Removable or Ejectable) it wakes every second and flushes a transaction open longer than one; on an
 * iPhone's own flash it waits up to ten seconds for a reason. A run here can end as suddenly as a card pulled out
 * (a panic, the watchdog): the first rule, so that what was done a second ago is on the flash.
 *
 * File contents. Through the page cache: read(2) and write(2) are cluster_read and cluster_write, page-ins and
 * page-outs cluster_pagein and cluster_pageout, and all of them ask VNOP_BLOCKMAP where a file's bytes are. Blocks
 * are allocated there, for a write, as they are first written (a file grown by ftruncate is a hole until then);
 * VNOP_STRATEGY sends the I/O to the device. Data is written where it lies (it is not copied on write); the extents
 * that say where it lies are metadata, and committed as such.
 *
 * Names gone while open. A file whose last name goes while it has a vnode is an orphan (apfs_fsw.h): its data stays
 * until the vnode goes (vnop_inactive with nothing open, or vnop_reclaim), and then it is purged. A crash leaves the
 * orphans in the private directory; the next mount purges them.
 *
 * What goes wrong in the middle of an operation -- the device failing, memory or space running out where the
 * operation could not have known -- may leave the transaction half changed. Nothing of such a transaction is ever
 * committed: the mount says so in the log and refuses every change from then on (rm_broken); the volume stays as
 * the last commit had it. Errors an operation finds before it changes anything (no such name, not empty, exists)
 * are only returned.
 *
 * Locking: rm_lock is never held while user memory is touched (a fault there can come back to this filesystem as a
 * page-in) -- data moves through bounce buffers -- nor across a call into the page cache or the vnode layer that can
 * call back into it. The page-out path (VNOP_PAGEOUT, VNOP_BLOCKMAP under it) takes it; the pageout daemon only
 * tries, and leaves the pages dirty for another round when it is held, as ramfs does.
 */

#include <kern/assert.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include <os/atomic_private.h>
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
#define APFS_RW_MAX_XATTR       (16u << 20)
#define APFS_RW_IO_MAX          (1u << 20)      /* one device request */

static LCK_GRP_DECLARE(apfs_rw_grp, "apfs-rw");

struct apfs_rwnode;

struct apfs_rwmount {
	mount_t              rm_mp;
	vnode_t              rm_devvp;
	uint32_t             rm_devblock;       /* the device's block size: what buffers are counted in */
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
	const char          *rm_broken_why;
	bool                 rm_stopping;
	bool                 rm_committer_on;
	struct apfs_rwnode **rm_hash;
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

int(**apfs_rw_vnodeop_p)(void *);

static LCK_MTX_DECLARE(apfs_rw_list_lock, &apfs_rw_grp);
static struct apfs_rwmount *apfs_rw_mounts;

static uint64_t
rw_us(uint64_t t0)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	return ns / 1000;
}

/* ---- the device ---- */

static int
rw_dev_io(struct apfs_rwmount *rm, bool write, uint64_t off, void *buf, size_t len)
{
	uint8_t *p = buf;

	if (off % rm->rm_devblock != 0 || len % rm->rm_devblock != 0) {
		return EINVAL;
	}
	while (len > 0) {
		size_t n = len < APFS_RW_IO_MAX ? len : APFS_RW_IO_MAX;
		buf_t bp = buf_alloc(rm->rm_devvp);
		int error;

		if (bp == NULL) {
			return ENOMEM;
		}
		buf_reset(bp, write ? B_WRITE : B_READ);
		buf_setblkno(bp, (daddr64_t)(off / rm->rm_devblock));
		buf_setlblkno(bp, (daddr64_t)(off / rm->rm_devblock));
		buf_setcount(bp, (uint32_t)n);
		buf_setdataptr(bp, (uintptr_t)p);
		if (write) {
			vnode_startwrite(rm->rm_devvp);     /* (what buf_biodone's vnode_writedone takes off) */
		}
		error = VNOP_STRATEGY(bp);
		if (error == 0) {
			error = (int)buf_biowait(bp);
		}
		if (error == 0 && (buf_resid(bp) != 0 || buf_count(bp) != n)) {
			error = EIO;
		}
		buf_free(bp);
		if (error) {
			printf("apfs-rw: the device %s %llu bytes at %llu: %d\n", write ? "wrote" : "read", (unsigned long long)n,
			    (unsigned long long)off, error);
			return error;
		}
		p += n;
		off += n;
		len -= n;
	}
	return 0;
}

static int
rw_dev_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	struct apfs_rwmount *rm = ctx;
	uint64_t t0 = mach_absolute_time();
	int error = rw_dev_io(ctx, false, off, buf, len);

	rm->rm_t_dread += rw_us(t0);
	rm->rm_n_dread++;
	return error;
}

static int
rw_dev_write(void *ctx, uint64_t off, const void *buf, size_t len)
{
	struct apfs_rwmount *rm = ctx;
	uint64_t t0 = mach_absolute_time();
	int error = rw_dev_io(ctx, true, off, __DECONST(void *, buf), len);

	rm->rm_t_dwrite += rw_us(t0);
	rm->rm_n_dwrite++;
	return error;
}

static int
rw_dev_flush(void *ctx)
{
	struct apfs_rwmount *rm = ctx;
	uint64_t t0 = mach_absolute_time();
	int error = VNOP_IOCTL(rm->rm_devvp, DKIOCSYNCHRONIZE, NULL, FWRITE, vfs_context_kernel());

	rm->rm_t_flush += rw_us(t0);
	rm->rm_n_flush++;
	return error;
}

/* ---- the lock, and the transaction ---- */

/* The lock taken: where, and since when (for kern.apfs_rw's table of holders) */
static void
rw_hold_begin(struct apfs_rwmount *rm, const char *site)
{
	rm->rm_hold_site = site;
	rm->rm_hold_t0 = mach_absolute_time();
}

/* ...and about to be let go of: the time it was held, to its taker's line */
static void
rw_hold_end(struct apfs_rwmount *rm)
{
	uint64_t us = rw_us(rm->rm_hold_t0);
	int i;

	for (i = 0; i < HOLD_SITES && rm->rm_hold[i].name != NULL && rm->rm_hold[i].name != rm->rm_hold_site; i++) {
	}
	if (i < HOLD_SITES) {
		rm->rm_hold[i].name = rm->rm_hold_site;
		rm->rm_hold[i].n++;
		rm->rm_hold[i].us += us;
		if (us > rm->rm_hold[i].max) {
			rm->rm_hold[i].max = us;
		}
	}
}

static void
rw_lock_at(struct apfs_rwmount *rm, const char *site)
{
	uint64_t t0 = mach_absolute_time();

	lck_rw_lock_exclusive(&rm->rm_lock);
	rm->rm_t_lock += rw_us(t0);
	rm->rm_n_lock++;
	rw_hold_begin(rm, site);
}
#define rw_lock(rm) rw_lock_at((rm), __func__)

static void
rw_unlock(struct apfs_rwmount *rm)
{
	rw_hold_end(rm);
	lck_rw_unlock_exclusive(&rm->rm_lock);
}

/* (what only reads; several at once; none while the trees change) */
static void
rw_lock_shared(struct apfs_rwmount *rm)
{
	uint64_t t0 = mach_absolute_time();

	lck_rw_lock_shared(&rm->rm_lock);
	os_atomic_add(&rm->rm_t_slock, rw_us(t0), relaxed);
	os_atomic_inc(&rm->rm_n_slock, relaxed);
}

static void
rw_unlock_shared(struct apfs_rwmount *rm)
{
	lck_rw_unlock_shared(&rm->rm_lock);
}

static void
rw_cache_lock(void *ctx)
{
	lck_mtx_lock((lck_mtx_t *)ctx);
}

static void
rw_cache_unlock(void *ctx)
{
	lck_mtx_unlock((lck_mtx_t *)ctx);
}

/* An operation begins: the clock for the times it writes (the lock is held) */
static void
rw_begin(struct apfs_rwmount *rm)
{
	struct timespec now;

	nanotime(&now);
	rm->rm_v.now = (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
	rm->rm_last_mtime = (uint32_t)now.tv_sec;
}

/* Whether an error says the operation stopped before it changed anything */
static bool
rw_clean_error(int error)
{
	switch (error) {
	case 0:
	case ENOENT:
	case EEXIST:
	case ENOTEMPTY:
	case ENOTDIR:
	case EISDIR:
	case ENAMETOOLONG:
	case EINVAL:
	case ENOATTR:
	case EPERM:
	case ERANGE:
	case EROFS:
		return true;
	default:
		return false;
	}
}

/* A changing operation's end (the lock held): the transaction has changes, or is broken */
/* The transaction has changes (the lock held): the committer told when it is the first, to count the age from it */
static void
rw_mark_dirty(struct apfs_rwmount *rm)
{
	if (!rm->rm_dirty) {
		lck_mtx_lock(&rm->rm_wake);
		rm->rm_dirty_at = mach_absolute_time();
		rm->rm_dirty = true;
		wakeup(&rm->rm_dirty);
		lck_mtx_unlock(&rm->rm_wake);
	}
}

static int
rw_changed(struct apfs_rwmount *rm, int error, const char *what)
{
	if (error == 0) {
		rw_mark_dirty(rm);
		rm->rm_ops++;
	} else if (!rw_clean_error(error) && !rm->rm_broken) {
		rm->rm_broken = true;
		rm->rm_broken_why = what;
		printf("apfs-rw: %s failed half-way (%d, %s): nothing more is written to this volume; it stays as the last "
		    "commit left it\n", what, error, rm->rm_w.why != NULL ? rm->rm_w.why : "");
	}
	if (error == 0 && (rm->rm_w.ndirty > APFS_RW_DIRTY_MAX || apfs_w_queues_full(&rm->rm_w))) {
		rm->rm_commit_now = true;
		wakeup(&rm->rm_dirty);          /* (the committer: now, whatever the age) */
	}
	return error;
}

static int rw_commit(struct apfs_rwmount *rm, bool push);
static int rw_push_cb(vnode_t vp, void *arg);

/*
 * May an operation change the volume now, with BLOCKS of data besides? Called with the lock held exclusive, returns
 * with it so; when the transaction must be committed first (to give back what it freed, or because it has grown),
 * the lock is let go of meanwhile.
 */
static int
rw_may_change(struct apfs_rwmount *rm, uint64_t blocks)
{
	if (rm->rm_broken) {
		return EROFS;
	}
	if (apfs_w_space(&rm->rm_w) < APFS_RW_RESERVE + blocks || apfs_w_queues_full(&rm->rm_w) ||
	    rm->rm_w.ndirty > 2 * APFS_RW_DIRTY_MAX) {
		const char *site = rm->rm_hold_site;
		int error;

		rw_unlock(rm);
		error = rw_commit(rm, false);
		rw_lock_at(rm, site);
		if (error != 0) {
			return error;
		}
		if (rm->rm_broken) {
			return EROFS;
		}
		if (apfs_w_space(&rm->rm_w) < APFS_RW_RESERVE + blocks) {
			return ENOSPC;
		}
	}
	return 0;
}

/*
 * The transaction committed and made live, no lock held. In two steps: under the lock (exclusive) the transaction is
 * closed and its writes gathered (apfs_w deferred), and the next one begins; then, the lock let go of, the writes go
 * out -- the flash's cache flushed, the superblock, flushed again -- so that what iOS does meanwhile waits for none of
 * it; and the lock taken again to say they are out. One commit at a time, its writes included (rm_cmtx); the blocks a
 * transaction freed are used again only after its writes are out (apfs_w's DURABLE). PUSH: every file's dirty pages
 * to the device first, for the extents committed to say what is there.
 */
static int
rw_commit(struct apfs_rwmount *rm, bool push)
{
	struct apfs_wiolist *l;
	uint64_t t0, ns;
	int error;

	if (push) {
		(void)vnode_iterate(rm->rm_mp, 0, rw_push_cb, NULL);
	}
	lck_mtx_lock(&rm->rm_cmtx);
	rw_lock(rm);
	if (rm->rm_broken || !rm->rm_dirty) {
		error = rm->rm_broken ? EIO : 0;
		rw_unlock(rm);
		lck_mtx_unlock(&rm->rm_cmtx);
		return error;
	}
	t0 = mach_absolute_time();
	rw_begin(rm);
	error = apfs_wvol_flush(&rm->rm_v);
	if (error == 0) {
		error = apfs_w_commit(&rm->rm_w);
	}
	if (error == 0) {
		rm->rm_dirty = false;
		apfs_wvol_close(&rm->rm_v);
		if ((error = apfs_wvol_open(&rm->rm_w, (uint32_t)rm->rm_volume, &rm->rm_v)) != 0) {
			printf("apfs-rw: the volume does not open after a commit (%d)\n", error);
		}
	} else {
		printf("apfs-rw: the commit failed (%d, %s): nothing more is written to this volume\n", error,
		    rm->rm_w.why != NULL ? rm->rm_w.why : "");
	}
	if (error != 0) {
		rm->rm_broken = true;
		rm->rm_broken_why = "a commit";
		rw_unlock(rm);
		lck_mtx_unlock(&rm->rm_cmtx);
		return error;
	}
	l = apfs_w_take_io(&rm->rm_w);
	rw_unlock(rm);
	/* the writes, without the lock */
	error = l != NULL ? apfs_w_io_write(&rm->rm_dev, rm->rm_w.bs, l) : 0;
	rw_lock_at(rm, "rw_commit (after the writes)");
	apfs_w_io_done(&rm->rm_w, l, error);
	if (error != 0) {
		rm->rm_broken = true;
		rm->rm_broken_why = "a commit's writes";
		printf("apfs-rw: a commit's writes failed (%d): nothing more is written to this volume; it stays as the last "
		    "commit whose writes went out\n", error);
	} else {
		apfs_w_trim(&rm->rm_w, APFS_RW_KEEP_BLOCKS);
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		rm->rm_commits++;
		rm->rm_commit_us += ns / 1000;
		if (ns / 1000 > rm->rm_commit_us_max) {
			rm->rm_commit_us_max = ns / 1000;
		}
	}
	rw_unlock(rm);
	lck_mtx_unlock(&rm->rm_cmtx);
	return error;
}

/* Every file's dirty pages to the device: what the extents committed next say is there, is (no lock held) */
static int
rw_push_cb(vnode_t vp, __unused void *arg)
{
	if (vnode_isreg(vp) && ubc_getsize(vp) != 0) {
		(void)ubc_msync(vp, 0, ubc_getsize(vp), NULL, UBC_PUSHDIRTY | UBC_SYNC);
	}
	return VNODE_RETURNED;
}

static void
rw_committer(void *arg, __unused wait_result_t wr)
{
	struct apfs_rwmount *rm = arg;

	lck_mtx_lock(&rm->rm_wake);
	while (!rm->rm_stopping) {
		struct timespec ts = { APFS_RW_IDLE_SECS, 0 };

		if (rm->rm_dirty && !rm->rm_broken) {
			uint64_t age_ns, left_ns;

			absolutetime_to_nanoseconds(mach_absolute_time() - rm->rm_dirty_at, &age_ns);
			if (rm->rm_commit_now || age_ns >= APFS_RW_COMMIT_AGE_MS * NSEC_PER_MSEC) {
				rm->rm_commit_now = false;
				lck_mtx_unlock(&rm->rm_wake);
				(void)rw_commit(rm, true);
				lck_mtx_lock(&rm->rm_wake);
				continue;
			}
			left_ns = APFS_RW_COMMIT_AGE_MS * NSEC_PER_MSEC - age_ns;
			ts.tv_sec = (long)(left_ns / NSEC_PER_SEC);
			ts.tv_nsec = (long)(left_ns % NSEC_PER_SEC);     /* (never 0 and 0: that would be no time limit) */
		}
		(void)msleep(&rm->rm_dirty, &rm->rm_wake, PRIBIO, "apfs-rw-commit", &ts);
	}
	rm->rm_committer_on = false;
	wakeup(&rm->rm_committer_on);
	lck_mtx_unlock(&rm->rm_wake);
}

/* ---- nodes ---- */

static struct apfs_rwnode *
node_find(struct apfs_rwmount *rm, uint64_t id)
{
	struct apfs_rwnode *n = rm->rm_hash[id & (APFS_RW_HASH - 1)];

	while (n != NULL && n->n_id != id) {
		n = n->n_next;
	}
	return n;
}

static void
node_unhash(struct apfs_rwmount *rm, struct apfs_rwnode *apfs_tnode)
{
	struct apfs_rwnode **link = &rm->rm_hash[apfs_tnode->n_id & (APFS_RW_HASH - 1)];

	while (*link != NULL && *link != apfs_tnode) {
		link = &(*link)->n_next;
	}
	if (*link == apfs_tnode) {
		*link = apfs_tnode->n_next;
	}
}

/* NODE's run holding LBLK, from its cache: 1 and *PBLK (0: a hole), *LEFT blocks from LBLK on; 0 if not known */
static int
map_find(struct apfs_rwmount *rm, struct apfs_rwnode *apfs_tnode, uint64_t lblk, uint64_t *pblk, uint64_t *left)
{
	int found = 0;

	lck_spin_lock(&rm->rm_map_spin);
	for (uint32_t i = 0; i < apfs_tnode->n_nmap; i++) {
		if (lblk >= apfs_tnode->n_map[i].lblk && lblk < apfs_tnode->n_map[i].lblk + apfs_tnode->n_map[i].len) {
			*pblk = apfs_tnode->n_map[i].pblk == 0 ? 0 : apfs_tnode->n_map[i].pblk + (lblk - apfs_tnode->n_map[i].lblk);
			*left = apfs_tnode->n_map[i].lblk + apfs_tnode->n_map[i].len - lblk;
			found = 1;
			break;
		}
	}
	lck_spin_unlock(&rm->rm_map_spin);
	return found;
}

static void
map_put(struct apfs_rwmount *rm, struct apfs_rwnode *apfs_tnode, uint64_t lblk, uint64_t pblk, uint64_t len)
{
	lck_spin_lock(&rm->rm_map_spin);
	/* (a run that overlaps one known goes: a hole filled is a hole no longer) */
	for (uint32_t i = 0; i < apfs_tnode->n_nmap;) {
		if (lblk < apfs_tnode->n_map[i].lblk + apfs_tnode->n_map[i].len && apfs_tnode->n_map[i].lblk < lblk + len) {
			apfs_tnode->n_map[i] = apfs_tnode->n_map[--apfs_tnode->n_nmap];
		} else {
			i++;
		}
	}
	if (apfs_tnode->n_nmap < N_MAPS) {
		apfs_tnode->n_map[apfs_tnode->n_nmap++] = (typeof(apfs_tnode->n_map[0])){ lblk, pblk, len };
	} else {
		apfs_tnode->n_map[apfs_tnode->n_map_next++ % N_MAPS] = (typeof(apfs_tnode->n_map[0])){ lblk, pblk, len };
	}
	lck_spin_unlock(&rm->rm_map_spin);
}

static void
map_drop(struct apfs_rwmount *rm, struct apfs_rwnode *apfs_tnode)
{
	lck_spin_lock(&rm->rm_map_spin);
	apfs_tnode->n_nmap = 0;
	lck_spin_unlock(&rm->rm_map_spin);
}

static enum vtype
vtype_of(uint16_t mode)
{
	return IFTOVT((mode_t)mode);
}

/*
 * The vnode of inode ID: the one it has, or a new one (ENOENT: no such inode). No lock held: the node table has its
 * own (rm_nlock), and the inode is looked at under the lock, shared.
 */
static int
rw_vget(struct apfs_rwmount *rm, uint64_t id, vnode_t dvp, struct componentname *cnp, vnode_t *vpp)
{
	struct vnode_fsparam param;
	struct apfs_fs_inode st;
	struct apfs_rwnode *apfs_tnode, *fresh = NULL;
	vnode_t vp;
	int error;

	for (;;) {
		lck_mtx_lock(&rm->rm_nlock);
		apfs_tnode = node_find(rm, id);
		if (apfs_tnode != NULL && (apfs_tnode->n_state & N_CREATING)) {
			apfs_tnode->n_state |= N_WANTED;
			msleep(apfs_tnode, &rm->rm_nlock, PINOD | PDROP, "apfs-rw-vget", NULL);
			continue;
		}
		if (apfs_tnode != NULL && apfs_tnode->n_vp != NULLVP) {
			uint32_t vid = apfs_tnode->n_vid;

			vp = apfs_tnode->n_vp;
			lck_mtx_unlock(&rm->rm_nlock);
			if (vnode_getwithvid(vp, vid) == 0) {
				if (fresh != NULL) {
					kfree_type(struct apfs_rwnode, fresh);
				}
				*vpp = vp;
				return 0;
			}
			tsleep(rm, PINOD, "apfs-rw-reclaim", 1);        /* (on its way out: a moment) */
			continue;
		}
		lck_mtx_unlock(&rm->rm_nlock);
		/* a vnode to make: what the inode is (and the node, allocated with no lock held) */
		rw_lock_shared(rm);
		error = apfs_fs_stat(&rm->rm_v, id, &st);
		rw_unlock_shared(rm);
		if (error != 0) {
			if (fresh != NULL) {
				kfree_type(struct apfs_rwnode, fresh);
			}
			return error;
		}
		if (fresh == NULL) {
			fresh = kalloc_type(struct apfs_rwnode, Z_WAITOK | Z_ZERO | Z_NOFAIL);
		}
		lck_mtx_lock(&rm->rm_nlock);
		if (node_find(rm, id) != NULL) {
			lck_mtx_unlock(&rm->rm_nlock);  /* (another thread got there first) */
			continue;
		}
		apfs_tnode = fresh;
		fresh = NULL;
		apfs_tnode->n_mount = rm;
		apfs_tnode->n_id = id;
		apfs_tnode->n_type = vtype_of(st.mode);
		apfs_tnode->n_state = N_CREATING;
		apfs_tnode->n_next = rm->rm_hash[id & (APFS_RW_HASH - 1)];
		rm->rm_hash[id & (APFS_RW_HASH - 1)] = apfs_tnode;
		lck_mtx_unlock(&rm->rm_nlock);
		break;
	}

	bzero(&param, sizeof(param));
	param.vnfs_mp = rm->rm_mp;
	param.vnfs_vtype = apfs_tnode->n_type;
	param.vnfs_str = "apfs";
	param.vnfs_dvp = dvp;
	param.vnfs_fsnode = apfs_tnode;
	param.vnfs_vops = apfs_rw_vnodeop_p;
	param.vnfs_markroot = (id == APFS_ROOT_DIR_INO_NUM);
	param.vnfs_filesize = apfs_tnode->n_type == VREG ? (off_t)st.size : 0;
	param.vnfs_cnp = cnp;
	param.vnfs_flags = VNFS_NOCACHE | VNFS_CANTCACHE;
	{
		uint64_t t0 = mach_absolute_time();

		error = vnode_create(VNCREATE_FLAVOR, VCREATESIZE, &param, &vp);
		rm->rm_t_vcreate += rw_us(t0);
		rm->rm_n_vcreate++;
	}

	lck_mtx_lock(&rm->rm_nlock);
	if (!error) {
		apfs_tnode->n_vp = vp;
		apfs_tnode->n_vid = vnode_vid(vp);
	}
	if (apfs_tnode->n_state & N_WANTED) {
		wakeup(apfs_tnode);
	}
	apfs_tnode->n_state &= ~(uint32_t)(N_CREATING | N_WANTED);
	if (error) {
		node_unhash(rm, apfs_tnode);
	}
	lck_mtx_unlock(&rm->rm_nlock);
	if (error) {
		kfree_type(struct apfs_rwnode, apfs_tnode);
	} else {
		*vpp = vp;
	}
	return error;
}

/* ---- name lookup ---- */

static int
apfs_rw_lookup(struct vnop_lookup_args *ap)
{
	vnode_t dvp = ap->a_dvp;
	struct componentname *cnp = ap->a_cnp;
	struct apfs_rwnode *dir = NODE(dvp);
	struct apfs_rwmount *rm = dir->n_mount;
	uint64_t id;
	uint8_t dtype;
	int error;

	*ap->a_vpp = NULLVP;
	if (dir->n_type != VDIR) {
		return ENOTDIR;
	}
	if (cnp->cn_namelen == 1 && cnp->cn_nameptr[0] == '.') {
		error = vnode_get(dvp);
		if (!error) {
			*ap->a_vpp = dvp;
		}
		return error;
	}
	if (cnp->cn_flags & ISDOTDOT) {
		struct apfs_fs_inode st;

		rw_lock_shared(rm);
		error = dir->n_gone ? ENOENT : apfs_fs_stat(&rm->rm_v, dir->n_id, &st);
		rw_unlock_shared(rm);
		if (error) {
			return error;
		}
		id = dir->n_id == APFS_ROOT_DIR_INO_NUM ? APFS_ROOT_DIR_INO_NUM : st.parent;
		return rw_vget(rm, id, NULLVP, NULL, ap->a_vpp);
	}
	rw_lock_shared(rm);
	error = dir->n_gone ? ENOENT : apfs_fs_lookup(&rm->rm_v, dir->n_id, cnp->cn_nameptr, (size_t)cnp->cn_namelen,
	    &id, &dtype);
	rw_unlock_shared(rm);
	if (error == ENOENT) {
		if (!dir->n_gone && (cnp->cn_flags & ISLASTCN) && (cnp->cn_nameiop == CREATE || cnp->cn_nameiop == RENAME)) {
			return EJUSTRETURN;
		}
		return ENOENT;
	}
	if (error) {
		return error;
	}
	return rw_vget(rm, id, dvp, cnp, ap->a_vpp);
}

/* ---- making ---- */

/* What VAP asks of a new inode, into A and the mask (the parent's class when it asks for none) */
static uint32_t
rw_attr_from(struct vnode_attr *vap, enum vtype type, uint32_t dir_pclass, struct apfs_fs_attr *a)
{
	uint32_t mask = APFS_SET_PCLASS;

	bzero(a, sizeof(*a));
	a->mode = (uint16_t)(VTTOIF(type) | (type == VDIR || type == VLNK ? 0755 : 0644));
	a->pclass = dir_pclass != 0 ? dir_pclass : PROTECTION_CLASS_C;
	if (vap == NULL) {
		return mask;
	}
	if (VATTR_IS_ACTIVE(vap, va_mode)) {
		a->mode = (uint16_t)(VTTOIF(type) | (vap->va_mode & ALLPERMS));
		VATTR_SET_SUPPORTED(vap, va_mode);
	}
	if (VATTR_IS_ACTIVE(vap, va_uid)) {
		a->owner = vap->va_uid;
		mask |= APFS_SET_OWNER;
		VATTR_SET_SUPPORTED(vap, va_uid);
	}
	if (VATTR_IS_ACTIVE(vap, va_gid)) {
		a->group = vap->va_gid;
		mask |= APFS_SET_GROUP;
		VATTR_SET_SUPPORTED(vap, va_gid);
	}
	if (VATTR_IS_ACTIVE(vap, va_flags)) {
		a->bsd_flags = vap->va_flags & ~(uint32_t)UF_COMPRESSED;
		mask |= APFS_SET_FLAGS;
		VATTR_SET_SUPPORTED(vap, va_flags);
	}
	if (VATTR_IS_ACTIVE(vap, va_create_time)) {
		a->btime = (uint64_t)vap->va_create_time.tv_sec * 1000000000ull + (uint64_t)vap->va_create_time.tv_nsec;
		mask |= APFS_SET_BTIME;
		VATTR_SET_SUPPORTED(vap, va_create_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_modify_time)) {
		a->mtime = (uint64_t)vap->va_modify_time.tv_sec * 1000000000ull + (uint64_t)vap->va_modify_time.tv_nsec;
		mask |= APFS_SET_MTIME;
		VATTR_SET_SUPPORTED(vap, va_modify_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_access_time)) {
		a->atime = (uint64_t)vap->va_access_time.tv_sec * 1000000000ull + (uint64_t)vap->va_access_time.tv_nsec;
		mask |= APFS_SET_ATIME;
		VATTR_SET_SUPPORTED(vap, va_access_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_change_time)) {
		a->ctime = (uint64_t)vap->va_change_time.tv_sec * 1000000000ull + (uint64_t)vap->va_change_time.tv_nsec;
		mask |= APFS_SET_CTIME;
		VATTR_SET_SUPPORTED(vap, va_change_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_dataprotect_class)) {
		if (vap->va_dataprotect_class != 0) {
			a->pclass = vap->va_dataprotect_class;
		}
		VATTR_SET_SUPPORTED(vap, va_dataprotect_class);
	}
	VATTR_SET_SUPPORTED(vap, va_type);
	return mask;
}

static uint32_t
rw_new_docid(struct apfs_rwmount *rm)
{
	struct apfs_superblock *vsb = VSBW(rm);

	if (vsb->apfs_next_doc_id < 3) {
		vsb->apfs_next_doc_id = 3;
	}
	return vsb->apfs_next_doc_id++;
}

static int
rw_make(vnode_t dvp, vnode_t *vpp, struct componentname *cnp, struct vnode_attr *vap, enum vtype type, const char *target)
{
	struct apfs_rwnode *dir = NODE(dvp);
	struct apfs_rwmount *rm = dir->n_mount;
	struct apfs_fs_inode pst;
	struct apfs_fs_attr a;
	uint32_t mask;
	uint64_t id = 0;
	int error;

	if (cnp->cn_namelen > 255) {
		return ENAMETOOLONG;
	}
	rw_lock(rm);
	if ((error = rw_may_change(rm, 0)) != 0 || (error = (dir->n_gone ? ENOENT : 0)) != 0 ||
	    (error = apfs_fs_stat(&rm->rm_v, dir->n_id, &pst)) != 0) {
		rw_unlock(rm);
		return error;
	}
	rw_begin(rm);
	mask = rw_attr_from(vap, type, pst.pclass, &a);
	if ((mask & APFS_SET_FLAGS) && (a.bsd_flags & UF_TRACKED)) {
		a.docid = rw_new_docid(rm);
		mask |= APFS_SET_DOCID;
	}
	{
		uint64_t t0 = mach_absolute_time();

		error = apfs_fs_make(&rm->rm_v, dir->n_id, cnp->cn_nameptr, (size_t)cnp->cn_namelen, mask, &a, target, 0, &id);
		rm->rm_t_make += rw_us(t0);
		rm->rm_n_make++;
	}
	error = rw_changed(rm, error, "making a file");
	rw_unlock(rm);
	if (error) {
		return error;
	}
	return rw_vget(rm, id, dvp, cnp, vpp);
}

static int
apfs_rw_create(struct vnop_create_args *ap)
{
	return rw_make(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, VREG, NULL);
}

static int
apfs_rw_mkdir(struct vnop_mkdir_args *ap)
{
	return rw_make(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, VDIR, NULL);
}

static int
apfs_rw_symlink(struct vnop_symlink_args *ap)
{
	if (strlen(ap->a_target) >= MAXPATHLEN) {
		return ENAMETOOLONG;
	}
	return rw_make(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, VLNK, ap->a_target);
}

/* Only a socket's name (bind): devices live in devfs, and a FIFO would want fifofs's operations */
static int
apfs_rw_mknod(struct vnop_mknod_args *ap)
{
	if (ap->a_vap->va_type != VSOCK) {
		return ENOTSUP;
	}
	return rw_make(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, ap->a_vap->va_type, NULL);
}

/* ---- removing, linking, renaming ---- */

static int
apfs_rw_remove(struct vnop_remove_args *ap)
{
	struct apfs_rwnode *dir = NODE(ap->a_dvp), *apfs_tnode = NODE(ap->a_vp);
	struct apfs_rwmount *rm = dir->n_mount;
	bool orphaned = false;
	int error;

	if (apfs_tnode->n_type == VDIR) {
		return EPERM;
	}
	if ((ap->a_flags & VNODE_REMOVE_NODELETEBUSY) && vnode_isinuse(ap->a_vp, 0)) {
		return EBUSY;
	}
	rw_lock(rm);
	if ((error = rw_may_change(rm, 0)) == 0) {
		rw_begin(rm);
		/* (the last name of a file: an orphan while its vnode lives -- see apfs_rw_inactive) */
		uint64_t t0 = mach_absolute_time();

		error = apfs_fs_remove(&rm->rm_v, dir->n_id, ap->a_cnp->cn_nameptr, (size_t)ap->a_cnp->cn_namelen, true,
		    &orphaned);
		rm->rm_t_remove += rw_us(t0);
		rm->rm_n_remove++;
		error = rw_changed(rm, error, "removing a name");
		if (error == 0 && orphaned) {
			apfs_tnode->n_orphan = true;
		}
	}
	rw_unlock(rm);
	return error;
}

static int
apfs_rw_rmdir(struct vnop_rmdir_args *ap)
{
	struct apfs_rwnode *dir = NODE(ap->a_dvp), *apfs_tnode = NODE(ap->a_vp);
	struct apfs_rwmount *rm = dir->n_mount;
	bool orphaned = false;
	int error;

	if (apfs_tnode->n_type != VDIR) {
		return ENOTDIR;
	}
	rw_lock(rm);
	if ((error = rw_may_change(rm, 0)) == 0) {
		rw_begin(rm);
		error = apfs_fs_remove(&rm->rm_v, dir->n_id, ap->a_cnp->cn_nameptr, (size_t)ap->a_cnp->cn_namelen, false,
		    &orphaned);
		error = rw_changed(rm, error, "removing a directory");
		if (error == 0) {
			apfs_tnode->n_gone = true;
		}
	}
	rw_unlock(rm);
	return error;
}

static int
apfs_rw_link(struct vnop_link_args *ap)
{
	struct apfs_rwnode *apfs_tnode = NODE(ap->a_vp), *dir = NODE(ap->a_tdvp);
	struct apfs_rwmount *rm = dir->n_mount;
	int error;

	if (apfs_tnode->n_type == VDIR) {
		return EPERM;
	}
	if (ap->a_cnp->cn_namelen > 255) {
		return ENAMETOOLONG;
	}
	rw_lock(rm);
	if ((error = rw_may_change(rm, 0)) == 0) {
		rw_begin(rm);
		error = (apfs_tnode->n_orphan || apfs_tnode->n_gone || dir->n_gone) ? ENOENT :
		    apfs_fs_link(&rm->rm_v, apfs_tnode->n_id, dir->n_id, ap->a_cnp->cn_nameptr, (size_t)ap->a_cnp->cn_namelen);
		error = rw_changed(rm, error, "linking");
	}
	rw_unlock(rm);
	return error;
}

static int
rw_rename(vnode_t fdvp, vnode_t fvp, struct componentname *fcnp, vnode_t tdvp, vnode_t tvp, struct componentname *tcnp,
    uint32_t flags)
{
	struct apfs_rwnode *fdir = NODE(fdvp), *tdir = NODE(tdvp), *apfs_tnode = NODE(fvp);
	struct apfs_rwmount *rm = apfs_tnode->n_mount;
	uint64_t orphan = 0;
	int error;

	if (tcnp->cn_namelen > 255) {
		return ENAMETOOLONG;
	}
	rw_lock(rm);
	if ((error = rw_may_change(rm, 0)) == 0) {
		rw_begin(rm);
		error = (fdir->n_gone || tdir->n_gone) ? ENOENT :
		    apfs_fs_rename(&rm->rm_v, fdir->n_id, fcnp->cn_nameptr, (size_t)fcnp->cn_namelen, tdir->n_id, tcnp->cn_nameptr,
		    (size_t)tcnp->cn_namelen, flags, tvp != NULLVP, &orphan);
		error = rw_changed(rm, error, "renaming");
		if (error == 0 && tvp != NULLVP && !(flags & APFS_RENAME_SWAP) && NODE(tvp) != apfs_tnode) {
			struct apfs_rwnode *t = NODE(tvp);

			if (orphan != 0 && orphan == t->n_id) {
				t->n_orphan = true;
			} else if (t->n_type == VDIR) {
				t->n_gone = true;
			}
		}
	}
	rw_unlock(rm);
	if (!error) {
		vnode_update_identity(fvp, tdvp, tcnp->cn_nameptr, tcnp->cn_namelen, tcnp->cn_hash,
		    VNODE_UPDATE_PARENT | VNODE_UPDATE_NAME);
		if ((flags & APFS_RENAME_SWAP) && tvp != NULLVP) {
			vnode_update_identity(tvp, fdvp, fcnp->cn_nameptr, fcnp->cn_namelen, fcnp->cn_hash,
			    VNODE_UPDATE_PARENT | VNODE_UPDATE_NAME);
		}
	}
	return error;
}

static int
apfs_rw_rename(struct vnop_rename_args *ap)
{
	return rw_rename(ap->a_fdvp, ap->a_fvp, ap->a_fcnp, ap->a_tdvp, ap->a_tvp, ap->a_tcnp, 0);
}

/*
 * renamex_np(2): RENAME_SWAP exchanges two names (iOS saves files "atomically" so -- usermanagerd's sessions among
 * them), RENAME_EXCL refuses an existing target.
 */
static int
apfs_rw_renamex(struct vnop_renamex_args *ap)
{
	if (ap->a_flags & ~(VFS_RENAME_SWAP | VFS_RENAME_EXCL)) {
		return ENOTSUP;
	}
	if (ap->a_flags == VFS_RENAME_EXCL) {
		if (ap->a_tvp != NULLVP) {
			return EEXIST;
		}
		return rw_rename(ap->a_fdvp, ap->a_fvp, ap->a_fcnp, ap->a_tdvp, NULLVP, ap->a_tcnp, 0);
	}
	if (ap->a_flags != VFS_RENAME_SWAP) {
		return EINVAL;
	}
	if (ap->a_tvp == NULLVP) {
		return ENOENT;
	}
	if (NODE(ap->a_fvp) == NODE(ap->a_tvp)) {
		return 0;
	}
	return rw_rename(ap->a_fdvp, ap->a_fvp, ap->a_fcnp, ap->a_tdvp, ap->a_tvp, ap->a_tcnp, APFS_RENAME_SWAP);
}

/* ---- clonefile(2): a copy of a file, a link or a tree, at once (blocks of its own here, not shared) ---- */

static int rw_clone_tree(struct apfs_rwmount *rm, vnode_t svp, vnode_t dvp, uint32_t flags, uid_t uid, gid_t gid);

static int
rw_clone_node(vnode_t svp, vnode_t dvp, struct componentname *cnp, struct vnode_attr *vap, uint32_t flags, bool with_acl,
    vnode_t *vpp)
{
	struct apfs_rwnode *src = NODE(svp), *dir = NODE(dvp);
	struct apfs_rwmount *rm = src->n_mount;
	struct apfs_fs_inode st;
	struct apfs_fs_attr a;
	char *target = NULL;
	uint32_t mask, tlen = 0;
	uint64_t id = 0;
	int error;

	if (cnp->cn_namelen > 255) {
		return ENAMETOOLONG;
	}
	if (src->n_type == VREG && ubc_getsize(svp) != 0) {
		/* what is in the page cache, onto the device first: the copy is made from there */
		(void)ubc_msync(svp, 0, ubc_getsize(svp), NULL, UBC_PUSHDIRTY | UBC_SYNC);
	}
	if (src->n_type == VLNK) {
		target = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	}
	rw_lock(rm);
	if ((error = rw_may_change(rm, 0)) != 0 || (error = apfs_fs_stat(&rm->rm_v, src->n_id, &st)) != 0) {
		goto out;
	}
	if (src->n_type == VREG && (error = rw_may_change(rm, (st.alloced - st.sparse) / 4096)) != 0) {
		goto out;
	}
	if (target != NULL && (error = apfs_fs_readlink(&rm->rm_v, src->n_id, target, MAXPATHLEN - 1, &tlen)) != 0) {
		goto out;
	}
	if (target != NULL) {
		target[tlen] = 0;
	}
	rw_begin(rm);
	mask = rw_attr_from(vap, src->n_type, st.pclass, &a);
	/* the source's class and times; a clone is a new document: no document ID, not tracked */
	a.pclass = st.pclass;
	a.btime = st.btime;
	a.mtime = st.mtime;
	a.atime = st.atime;
	mask |= APFS_SET_PCLASS | APFS_SET_BTIME | APFS_SET_MTIME | APFS_SET_ATIME;
	a.bsd_flags &= ~(uint32_t)UF_TRACKED;
	if ((flags & VNODE_CLONEFILE_NOOWNERCOPY) && src->n_type == VREG) {
		a.mode &= (uint16_t)~(S_ISUID | S_ISGID);
	}
	error = apfs_fs_make(&rm->rm_v, dir->n_id, cnp->cn_nameptr, (size_t)cnp->cn_namelen, mask, &a, target, 0, &id);
	if (error == 0 && src->n_type == VREG) {
		error = apfs_fs_copy_data(&rm->rm_v, src->n_id, id);
	}
	if (error == 0) {
		error = apfs_fs_copy_xattrs(&rm->rm_v, src->n_id, id, with_acl);
	}
	error = rw_changed(rm, error, "cloning");
	if (error == 0) {
		rw_unlock(rm);
		if (target != NULL) {
			kfree_data(target, MAXPATHLEN);
		}
		return rw_vget(rm, id, dvp, cnp, vpp);
	}
out:
	rw_unlock(rm);
	if (target != NULL) {
		kfree_data(target, MAXPATHLEN);
	}
	return error;
}

struct clone_names {
	char   *buf;
	size_t  used, room;
	bool    more;
};

static int
clone_names_cb(void *ctx, const char *name, size_t len, __unused uint64_t id, __unused uint8_t dtype, __unused uint64_t next)
{
	struct clone_names *cn = ctx;

	if (cn->used + len + 1 > cn->room) {
		cn->more = true;
		return 1;
	}
	memcpy(cn->buf + cn->used, name, len);
	cn->buf[cn->used + len] = 0;
	cn->used += len + 1;
	return 0;
}

struct clone_dir {
	struct clone_dir *next;
	vnode_t           src, dst;     /* a directory and its clone, an iocount on each */
};

/* What is in SVP cloned into its new clone DVP, and so on down, a directory at a time (no recursion) */
static int
rw_clone_tree(struct apfs_rwmount *rm, vnode_t svp, vnode_t dvp, uint32_t flags, uid_t uid, gid_t gid)
{
	struct clone_dir *list, *work;
	int error = 0;

	list = kalloc_type(struct clone_dir, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	list->src = svp;
	list->dst = dvp;
	vnode_get(svp);
	vnode_get(dvp);
	while ((work = list) != NULL) {
		struct clone_names cn = { .room = 1u << 20 };

		list = work->next;
		cn.buf = kalloc_data(cn.room, Z_WAITOK | Z_NOFAIL);
		if (error == 0) {
			rw_lock_shared(rm);
			error = apfs_fs_readdir(&rm->rm_v, NODE(work->src)->n_id, APFS_COOKIE_FIRST, clone_names_cb, &cn);
			rw_unlock_shared(rm);
			if (error == 1) {
				error = cn.more ? E2BIG : 0;
			}
		}
		for (size_t at = 0; error == 0 && at < cn.used; at += strlen(cn.buf + at) + 1) {
			char *name = cn.buf + at;
			struct componentname c;
			struct vnode_attr va;
			struct apfs_fs_inode st;
			vnode_t cvp = NULLVP, nvp = NULLVP;
			uint64_t cid;
			uint8_t dtype;

			bzero(&c, sizeof(c));
			c.cn_nameiop = CREATE;
			c.cn_flags = ISLASTCN;
			c.cn_pnbuf = name;
			c.cn_pnlen = (int)strlen(name) + 1;
			c.cn_nameptr = name;
			c.cn_namelen = (int)strlen(name);
			rw_lock_shared(rm);
			error = apfs_fs_lookup(&rm->rm_v, NODE(work->src)->n_id, name, strlen(name), &cid, &dtype);
			if (error == 0) {
				error = apfs_fs_stat(&rm->rm_v, cid, &st);
			}
			rw_unlock_shared(rm);
			if (error) {
				if (error == ENOENT) {
					error = 0;      /* gone meanwhile */
					continue;
				}
				break;
			}
			error = rw_vget(rm, cid, work->src, &c, &cvp);
			if (error) {
				break;
			}
			VATTR_INIT(&va);
			VATTR_SET(&va, va_mode, st.mode & ALLPERMS);
			VATTR_SET(&va, va_flags, st.bsd_flags & ~(uint32_t)(UF_DATAVAULT | SF_RESTRICTED));
			VATTR_SET(&va, va_uid, (flags & VNODE_CLONEFILE_NOOWNERCOPY) ? uid : st.owner);
			VATTR_SET(&va, va_gid, (flags & VNODE_CLONEFILE_NOOWNERCOPY) ? gid : st.group);
			if (vnode_vtype(cvp) == VREG || vnode_vtype(cvp) == VLNK || vnode_vtype(cvp) == VDIR) {
				error = rw_clone_node(cvp, work->dst, &c, &va, flags, true, &nvp);
			} else {
				error = rw_make(work->dst, &nvp, &c, &va, vnode_vtype(cvp), NULL);
			}
			if (error == 0 && vnode_vtype(cvp) == VDIR) {
				struct clone_dir *sub = kalloc_type(struct clone_dir, Z_WAITOK | Z_ZERO | Z_NOFAIL);

				sub->src = cvp;
				sub->dst = nvp;
				sub->next = list;
				list = sub;
			} else {
				vnode_put(cvp);
				if (nvp != NULLVP) {
					vnode_put(nvp);
				}
			}
		}
		kfree_data(cn.buf, cn.room);
		vnode_put(work->src);
		vnode_put(work->dst);
		kfree_type(struct clone_dir, work);
	}
	return error;
}

static int
apfs_rw_clonefile(struct vnop_clonefile_args *ap)
{
	vnode_t fvp = ap->a_fvp, dvp = ap->a_dvp;
	struct apfs_rwnode *src = NODE(fvp);
	struct apfs_rwmount *rm = src->n_mount;
	int error;

	if (ap->a_flags & ~VNODE_CLONEFILE_NOOWNERCOPY) {
		return ENOTSUP;
	}
	if (src->n_type != VREG && src->n_type != VLNK && src->n_type != VDIR) {
		return ENOTSUP;
	}
	if (src->n_type == VDIR) {
		/* not into itself or below itself */
		uint64_t up = NODE(dvp)->n_id;

		rw_lock_shared(rm);
		for (int guard = 0; guard < 1024 && up != APFS_ROOT_DIR_INO_NUM; guard++) {
			struct apfs_fs_inode st;

			if (up == src->n_id) {
				rw_unlock_shared(rm);
				return EINVAL;
			}
			if (apfs_fs_stat(&rm->rm_v, up, &st) != 0) {
				break;
			}
			up = st.parent;
		}
		rw_unlock_shared(rm);
	}
	error = rw_clone_node(fvp, dvp, ap->a_cnp, ap->a_vap, ap->a_flags, false, ap->a_vpp);
	if (error || src->n_type != VDIR) {
		return error;
	}
	{
		struct apfs_fs_inode st;

		rw_lock_shared(rm);
		error = apfs_fs_stat(&rm->rm_v, NODE(*ap->a_vpp)->n_id, &st);
		rw_unlock_shared(rm);
		if (error == 0) {
			error = rw_clone_tree(rm, fvp, *ap->a_vpp, ap->a_flags, st.owner, st.group);
		}
	}
	if (error) {
		vnode_put(*ap->a_vpp);
		*ap->a_vpp = NULLVP;
	}
	return error;
}

/* ---- attributes ---- */

static int
apfs_rw_open(__unused struct vnop_open_args *ap)
{
	return 0;
}

static int
apfs_rw_close(struct vnop_close_args *ap)
{
	/* (a writer closing: its pages on their way, as other file systems start them at close) */
	if (vnode_isreg(ap->a_vp) && (ap->a_fflag & FWRITE)) {
		struct apfs_rwmount *rm = NODE(ap->a_vp)->n_mount;
		uint64_t t0 = mach_absolute_time();

		(void)cluster_push(ap->a_vp, 0);
		rm->rm_t_push += rw_us(t0);
		rm->rm_n_push++;
	}
	return 0;
}

static struct timespec
ts_of(uint64_t ns)
{
	struct timespec ts = { (time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull) };

	return ts;
}

static int
apfs_rw_getattr(struct vnop_getattr_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct vnode_attr *vap = ap->a_vap;
	struct apfs_rwnode *apfs_tnode = NODE(vp);
	struct apfs_rwmount *rm = apfs_tnode->n_mount;
	struct apfs_fs_inode st;
	uint64_t size, alloc;
	int error;

	rw_lock_shared(rm);
	error = apfs_tnode->n_gone ? ENOENT : apfs_fs_stat(&rm->rm_v, apfs_tnode->n_id, &st);
	rw_unlock_shared(rm);
	if (error) {
		return error;
	}
	if (apfs_tnode->n_type == VDIR) {
		size = (uint64_t)(st.nlink + 2) * 32;
		alloc = 4096;
	} else if (apfs_tnode->n_type == VREG) {
		/* (the page cache's size: ahead of the inode's for the length of a write) */
		size = MAX(st.size, (uint64_t)ubc_getsize(vp));
		alloc = st.alloced - st.sparse;
	} else {
		size = st.size;
		alloc = st.alloced;
	}
	if (apfs_tnode->n_type == VLNK) {
		char *t = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
		uint32_t len = 0;

		rw_lock_shared(rm);
		if (apfs_fs_readlink(&rm->rm_v, apfs_tnode->n_id, t, MAXPATHLEN, &len) == 0) {
			size = len;
		}
		rw_unlock_shared(rm);
		kfree_data(t, MAXPATHLEN);
	}
	VATTR_RETURN(vap, va_rdev, st.rdev);
	VATTR_RETURN(vap, va_nlink, apfs_tnode->n_type == VDIR ? (uint64_t)st.nlink + 2 : (uint64_t)st.nlink);
	VATTR_RETURN(vap, va_total_size, size);
	VATTR_RETURN(vap, va_total_alloc, alloc);
	VATTR_RETURN(vap, va_data_size, size);
	VATTR_RETURN(vap, va_data_alloc, alloc);
	VATTR_RETURN(vap, va_iosize, 131072);
	VATTR_RETURN(vap, va_uid, st.owner);
	VATTR_RETURN(vap, va_gid, st.group);
	VATTR_RETURN(vap, va_mode, st.mode & ALLPERMS);
	VATTR_RETURN(vap, va_flags, st.bsd_flags);
	VATTR_RETURN(vap, va_create_time, ts_of(st.btime));
	VATTR_RETURN(vap, va_access_time, ts_of(st.atime));
	VATTR_RETURN(vap, va_modify_time, ts_of(st.mtime));
	VATTR_RETURN(vap, va_change_time, ts_of(st.ctime));
	VATTR_RETURN(vap, va_fileid, apfs_tnode->n_id);
	VATTR_RETURN(vap, va_linkid, apfs_tnode->n_id);
	VATTR_RETURN(vap, va_fsid, vfs_statfs(vnode_mount(vp))->f_fsid.val[0]);
	VATTR_RETURN(vap, va_filerev, 0);
	VATTR_RETURN(vap, va_gen, 0);
	VATTR_RETURN(vap, va_dataprotect_class, st.pclass);
	VATTR_RETURN(vap, va_document_id, st.docid);
	VATTR_RETURN(vap, va_write_gencount, st.gencount != 0 ? st.gencount : 1);
	VATTR_RETURN(vap, va_parentid, apfs_tnode->n_id == APFS_ROOT_DIR_INO_NUM ? APFS_ROOT_DIR_INO_NUM : st.parent);
	if (VATTR_IS_ACTIVE(vap, va_name) && vap->va_name != NULL && apfs_tnode->n_id != APFS_ROOT_DIR_INO_NUM && st.name[0] != 0) {
		/* (the primary link's: what fsgetpath() of a vnode vfs_vget made needs) */
		strlcpy(vap->va_name, st.name, MAXPATHLEN);
		VATTR_SET_SUPPORTED(vap, va_name);
	}
	return 0;
}

static uint64_t
ns_of(struct timespec ts)
{
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int
apfs_rw_setattr(struct vnop_setattr_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct vnode_attr *vap = ap->a_vap;
	struct apfs_rwnode *apfs_tnode = NODE(vp);
	struct apfs_rwmount *rm = apfs_tnode->n_mount;
	struct apfs_fs_attr a;
	uint32_t mask = 0;
	int error = 0;

	bzero(&a, sizeof(a));
	if (VATTR_IS_ACTIVE(vap, va_data_size)) {
		uint64_t size = (uint64_t)vap->va_data_size, old;

		if (apfs_tnode->n_type == VDIR) {
			return EISDIR;
		}
		if (apfs_tnode->n_type != VREG) {
			return EINVAL;
		}
		old = (uint64_t)ubc_getsize(vp);
		if (size < old) {
			/* the pages past the new end go first (their blocks are given back below) */
			(void)ubc_setsize(vp, (off_t)size);
		}
		rw_lock(rm);
		if ((error = rw_may_change(rm, 0)) == 0) {
			rw_begin(rm);
			error = rw_changed(rm, apfs_fs_truncate(&rm->rm_v, apfs_tnode->n_id, size), "truncating");
			map_drop(rm, apfs_tnode);
		}
		rw_unlock(rm);
		if (error) {
			return error;
		}
		if (size > old) {
			(void)ubc_setsize(vp, (off_t)size);
		}
		VATTR_SET_SUPPORTED(vap, va_data_size);
	}
	if (VATTR_IS_ACTIVE(vap, va_mode)) {
		a.mode = (uint16_t)(vap->va_mode & ALLPERMS);
		mask |= APFS_SET_MODE;
		VATTR_SET_SUPPORTED(vap, va_mode);
	}
	if (VATTR_IS_ACTIVE(vap, va_uid)) {
		a.owner = vap->va_uid;
		mask |= APFS_SET_OWNER;
		VATTR_SET_SUPPORTED(vap, va_uid);
	}
	if (VATTR_IS_ACTIVE(vap, va_gid)) {
		a.group = vap->va_gid;
		mask |= APFS_SET_GROUP;
		VATTR_SET_SUPPORTED(vap, va_gid);
	}
	if (VATTR_IS_ACTIVE(vap, va_flags)) {
		/* (UF_COMPRESSED is not kept: a file here is never compressed, and the flag would make it read as empty) */
		a.bsd_flags = vap->va_flags & ~(uint32_t)UF_COMPRESSED;
		mask |= APFS_SET_FLAGS;
		VATTR_SET_SUPPORTED(vap, va_flags);
	}
	if (VATTR_IS_ACTIVE(vap, va_dataprotect_class)) {
		a.pclass = vap->va_dataprotect_class;
		mask |= APFS_SET_PCLASS;
		VATTR_SET_SUPPORTED(vap, va_dataprotect_class);
	}
	if (VATTR_IS_ACTIVE(vap, va_create_time)) {
		a.btime = ns_of(vap->va_create_time);
		mask |= APFS_SET_BTIME;
		VATTR_SET_SUPPORTED(vap, va_create_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_access_time)) {
		a.atime = ns_of(vap->va_access_time);
		mask |= APFS_SET_ATIME;
		VATTR_SET_SUPPORTED(vap, va_access_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_modify_time)) {
		a.mtime = ns_of(vap->va_modify_time);
		mask |= APFS_SET_MTIME;
		VATTR_SET_SUPPORTED(vap, va_modify_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_change_time)) {
		a.ctime = ns_of(vap->va_change_time);
		mask |= APFS_SET_CTIME;
		VATTR_SET_SUPPORTED(vap, va_change_time);
	}
	if (mask == 0) {
		return 0;
	}
	rw_lock(rm);
	if ((error = rw_may_change(rm, 0)) == 0 && (error = (apfs_tnode->n_gone ? ENOENT : 0)) == 0) {
		rw_begin(rm);
		if ((mask & APFS_SET_FLAGS) && (a.bsd_flags & UF_TRACKED)) {
			struct apfs_fs_inode st;

			/* tracked: a document ID for good, if it has none yet */
			if (apfs_fs_stat(&rm->rm_v, apfs_tnode->n_id, &st) == 0 && st.docid == 0) {
				a.docid = rw_new_docid(rm);
				mask |= APFS_SET_DOCID;
			}
		}
		error = rw_changed(rm, apfs_fs_setattr(&rm->rm_v, apfs_tnode->n_id, mask, &a), "changing attributes");
	}
	rw_unlock(rm);
	return error;
}

/* ---- contents ---- */

static int
apfs_rw_read(struct vnop_read_args *ap)
{
	vnode_t vp = ap->a_vp;

	if (vnode_isdir(vp)) {
		return EISDIR;
	}
	if (!vnode_isreg(vp) || uio_offset(ap->a_uio) < 0) {
		return EINVAL;
	}
	return cluster_read(vp, ap->a_uio, ubc_getsize(vp), ap->a_ioflag);
}

static int
apfs_rw_write(struct vnop_write_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	struct apfs_rwnode *apfs_tnode = NODE(vp);
	struct apfs_rwmount *rm = apfs_tnode->n_mount;
	off_t size, off, end;
	int lflag, error;

	if (vnode_isdir(vp)) {
		return EISDIR;
	}
	if (!vnode_isreg(vp) || uio_offset(uio) < 0) {
		return EINVAL;
	}
	if (uio_resid(uio) == 0) {
		return 0;
	}
	rw_lock(rm);
	error = rm->rm_broken ? EROFS : (apfs_tnode->n_gone ? ENOENT : 0);
	if (error == 0 && apfs_w_space(&rm->rm_w) < APFS_RW_RESERVE + (uint64_t)uio_resid(uio) / 4096 + 1) {
		error = rw_may_change(rm, (uint64_t)uio_resid(uio) / 4096 + 1);
	}
	rw_unlock(rm);
	if (error) {
		return error;
	}
	size = ubc_getsize(vp);
	if (ap->a_ioflag & IO_APPEND) {
		uio_setoffset(uio, size);
	}
	off = uio_offset(uio);
	end = off + uio_resid(uio);
	lflag = ap->a_ioflag & ~(IO_TAILZEROFILL | IO_HEADZEROFILL | IO_NOZEROVALID | IO_NOZERODIRTY);
	if (off > size) {
		lflag |= IO_HEADZEROFILL;       /* (from the old end to where the write begins: zeroes) */
	}
	{
		uint64_t t0 = mach_absolute_time();

		error = cluster_write(vp, uio, size, MAX(size, end), size, (off_t)0, lflag);
		rm->rm_t_cwrite += rw_us(t0);
	}
	end = uio_offset(uio);
	if (end > size) {
		(void)ubc_setsize(vp, end);
	}
	if (uio_offset(uio) > off) {
		int e;

		uint64_t t0;

		rw_lock(rm);
		t0 = mach_absolute_time();
		rw_begin(rm);
		e = rw_changed(rm, apfs_fs_written(&rm->rm_v, apfs_tnode->n_id, (uint64_t)MAX(size, end)), "a write's length and time");
		rm->rm_t_wmeta += rw_us(t0);
		rm->rm_n_wmeta++;
		rw_unlock(rm);
		if (error == 0) {
			error = e;
		}
	}
	if (error == 0 && (ap->a_ioflag & IO_SYNC)) {
		error = cluster_push(vp, IO_SYNC);
	}
	return error;
}

/*
 * Where the bytes at A_FOFFSET are: from the node's cache when it knows (no lock), else from the tree, under the
 * mount's lock -- a write's blocks allocated there, as they are first written.
 */
static int
rw_map(struct apfs_rwmount *rm, struct apfs_rwnode *apfs_tnode, uint64_t lblk, uint64_t want, bool write, uint64_t *p,
    uint64_t *run)
{
	uint64_t t0;
	int error;

	if (map_find(rm, apfs_tnode, lblk, p, run) && (*p != 0 || !write)) {
		*run = MIN(*run, want);
		return 0;
	}
	if (write) {
		rw_lock(rm);
		t0 = mach_absolute_time();
		error = rm->rm_broken ? EROFS : 0;
		if (error == 0) {
			rw_begin(rm);
			error = rw_changed(rm, apfs_fs_map(&rm->rm_v, apfs_tnode->n_id, lblk, want, true, p, run), "allocating blocks");
		}
	} else {
		rw_lock_shared(rm);
		t0 = mach_absolute_time();
		error = apfs_fs_map(&rm->rm_v, apfs_tnode->n_id, lblk, want, false, p, run);
	}
	if (error == 0) {
		map_put(rm, apfs_tnode, lblk, *p, *run);
	}
	os_atomic_add(&rm->rm_t_map, rw_us(t0), relaxed);
	os_atomic_inc(&rm->rm_n_map, relaxed);
	if (write) {
		rw_unlock(rm);
	} else {
		rw_unlock_shared(rm);
	}
	return error;
}

static int
apfs_rw_blockmap(struct vnop_blockmap_args *ap)
{
	struct apfs_rwnode *apfs_tnode = NODE(ap->a_vp);
	struct apfs_rwmount *rm = apfs_tnode->n_mount;
	const uint32_t bs = 4096;
	uint64_t lblk = (uint64_t)ap->a_foffset / bs, in = (uint64_t)ap->a_foffset % bs, want, p = 0, run = 0;
	int error;

	if (ap->a_poff != NULL) {
		*(int *)ap->a_poff = 0;
	}
	if (ap->a_foffset < 0) {
		return EINVAL;
	}
	want = (in + ap->a_size + bs - 1) / bs;
	if (want == 0) {
		want = 1;
	}
	if ((error = rw_map(rm, apfs_tnode, lblk, want, (ap->a_flags & VNODE_WRITE) != 0, &p, &run)) != 0) {
		return error;
	}
	*ap->a_bpn = p == 0 ? (daddr64_t)-1 : (daddr64_t)(p * (bs / rm->rm_devblock) + in / rm->rm_devblock);
	if (ap->a_run != NULL) {
		*ap->a_run = (size_t)MIN((uint64_t)ap->a_size, run * bs - in);
	}
	return 0;
}

static int
apfs_rw_strategy(struct vnop_strategy_args *ap)
{
	struct apfs_rwnode *apfs_tnode = NODE(buf_vnode(ap->a_bp));

	/* (buf_strategy takes the arguments, not the buffer: it maps the logical block with VNOP_BLOCKMAP if need be) */
	uint64_t t0 = mach_absolute_time();
	int error = buf_strategy(apfs_tnode->n_mount->rm_devvp, ap);

	apfs_tnode->n_mount->rm_t_strategy += rw_us(t0);
	apfs_tnode->n_mount->rm_n_strategy++;
	return error;
}

static int
apfs_rw_pagein(struct vnop_pagein_args *ap)
{
	vnode_t vp = ap->a_vp;

	if (!vnode_isreg(vp)) {
		if (!(ap->a_flags & UPL_NOCOMMIT) && ap->a_pl != NULL) {
			ubc_upl_abort_range(ap->a_pl, ap->a_pl_offset, (upl_size_t)ap->a_size, UPL_ABORT_ERROR | UPL_ABORT_FREE_ON_EMPTY);
		}
		return EINVAL;
	}
	return cluster_pagein(vp, ap->a_pl, ap->a_pl_offset, ap->a_f_offset, (int)ap->a_size, ubc_getsize(vp), ap->a_flags);
}

static int
apfs_rw_pageout(struct vnop_pageout_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct apfs_rwnode *apfs_tnode = NODE(vp);
	struct apfs_rwmount *rm = apfs_tnode->n_mount;
	off_t filesize = ubc_getsize(vp);

	if (!vnode_isreg(vp) || ap->a_pl == NULL) {
		if (!(ap->a_flags & UPL_NOCOMMIT) && ap->a_pl != NULL) {
			ubc_upl_abort_range(ap->a_pl, ap->a_pl_offset, (upl_size_t)ap->a_size, UPL_ABORT_FREE_ON_EMPTY);
		}
		return EINVAL;
	}
	/*
	 * The pageout daemon does not wait for the mount's lock: its holder may be waiting for memory. It takes it if it
	 * is free, gives the pages their blocks (into the node's cache, where VNOP_BLOCKMAP under cluster_pageout finds
	 * them), and lets it go before the I/O; if the lock is held the pages stay dirty for another round. Anybody
	 * else just goes on: VNOP_BLOCKMAP takes the lock as it needs it -- never across the I/O.
	 */
	if (darwin_vm_privileged()) {
		const uint64_t bs = 4096;
		uint64_t first = (uint64_t)ap->a_f_offset / bs, end;
		int error = 0;

		end = (uint64_t)MIN((off_t)(ap->a_f_offset + ap->a_size), filesize);
		end = (end + bs - 1) / bs;
		if (!lck_rw_try_lock(&rm->rm_lock, LCK_RW_TYPE_EXCLUSIVE)) {
			if (!(ap->a_flags & UPL_NOCOMMIT)) {
				ubc_upl_abort_range(ap->a_pl, ap->a_pl_offset, (upl_size_t)ap->a_size, UPL_ABORT_FREE_ON_EMPTY);
			}
			return EAGAIN;
		}
		rw_hold_begin(rm, "apfs_rw_pageout");
		for (uint64_t b = first; b < end && error == 0;) {
			uint64_t p, run;

			rw_begin(rm);
			error = rm->rm_broken ? EROFS :
			    rw_changed(rm, apfs_fs_map(&rm->rm_v, apfs_tnode->n_id, b, end - b, true, &p, &run), "allocating blocks");
			if (error == 0) {
				map_put(rm, apfs_tnode, b, p, run);
				b += run;
			}
		}
		rw_unlock(rm);
		if (error != 0) {
			if (!(ap->a_flags & UPL_NOCOMMIT)) {
				ubc_upl_abort_range(ap->a_pl, ap->a_pl_offset, (upl_size_t)ap->a_size, UPL_ABORT_FREE_ON_EMPTY);
			}
			return error;
		}
	}
	return cluster_pageout(vp, ap->a_pl, ap->a_pl_offset, ap->a_f_offset, (int)ap->a_size, filesize, ap->a_flags);
}

static int
apfs_rw_fsync(struct vnop_fsync_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct apfs_rwmount *rm = NODE(vp)->n_mount;

	if (vnode_isreg(vp)) {
		(void)cluster_push(vp, IO_SYNC);
	}
	/*
	 * fsync(2): the transaction committed. Not when the vnode is on its way out -- vclean asks every vnode it
	 * recycles, and a commit for each was a commit for every file removed: its pages are on the device now, its
	 * metadata goes with the next commit.
	 */
	if (ap->a_waitfor == MNT_WAIT && !vnode_isrecycled(vp) && !NODE(vp)->n_gone) {
		rm->rm_fsyncs++;
		return rw_commit(rm, false);
	}
	return 0;
}

static int
apfs_rw_mmap(__unused struct vnop_mmap_args *ap)
{
	return 0;
}

static int
apfs_rw_mnomap(__unused struct vnop_mnomap_args *ap)
{
	return 0;
}

/* ---- directories, links ---- */

struct rd_out {
	char    *buf;
	size_t   used, room;
	uint64_t next;          /* the cookie after the last entry given */
	int      count;
	bool     full;
};

#define RW_DIRSIZ(namlen)    ((sizeof(struct dirent) - (MAXNAMLEN + 1)) + (((namlen) + 1 + 3) & ~3))

static int
rd_put(struct rd_out *ro, uint64_t ino, uint8_t type, const char *name, size_t len)
{
	struct dirent d;

	bzero(&d, sizeof(d));
	d.d_fileno = (ino_t)ino;
	d.d_type = type;
	d.d_namlen = (uint8_t)len;
	d.d_reclen = (uint16_t)RW_DIRSIZ(len);
	if (ro->used + d.d_reclen > ro->room) {
		ro->full = true;
		return 1;
	}
	memcpy(d.d_name, name, len);
	memcpy(ro->buf + ro->used, &d, d.d_reclen);
	ro->used += d.d_reclen;
	ro->count++;
	return 0;
}

static int
rd_entry(void *ctx, const char *name, size_t len, uint64_t id, uint8_t dtype, uint64_t next)
{
	struct rd_out *ro = ctx;

	if (len > MAXNAMLEN || rd_put(ro, id, dtype, name, len) != 0) {
		return 1;
	}
	ro->next = next;
	return 0;
}

/* Classic directory entries; the offset is a cookie: 0 ".", 1 "..", then where in the tree the next entry is */
static int
apfs_rw_readdir(struct vnop_readdir_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	struct apfs_rwnode *dir = NODE(vp);
	struct apfs_rwmount *rm = dir->n_mount;
	struct rd_out ro = { .room = (size_t)MIN((user_ssize_t)PAGE_SIZE, uio_resid(uio)) };
	uint64_t cookie = (uint64_t)uio_offset(uio);
	struct apfs_fs_inode st;
	bool eof = false;
	int error = 0;

	if (ap->a_flags & (VNODE_READDIR_EXTENDED | VNODE_READDIR_REQSEEKOFF)) {
		return EINVAL;
	}
	if (dir->n_type != VDIR) {
		return ENOTDIR;
	}
	if (uio_offset(uio) < 0) {
		return EINVAL;
	}
	ro.buf = kalloc_data(PAGE_SIZE, Z_WAITOK | Z_NOFAIL);
	rw_lock_shared(rm);
	error = dir->n_gone ? ENOENT : apfs_fs_stat(&rm->rm_v, dir->n_id, &st);
	if (error == 0 && cookie == 0) {
		if (rd_put(&ro, dir->n_id, DT_DIR, ".", 1) == 0) {
			cookie = 1;
		}
	}
	if (error == 0 && cookie == 1 && !ro.full) {
		if (rd_put(&ro, dir->n_id == APFS_ROOT_DIR_INO_NUM ? dir->n_id : st.parent, DT_DIR, "..", 2) == 0) {
			cookie = APFS_COOKIE_FIRST;
		}
	}
	ro.next = cookie;
	if (error == 0 && !ro.full) {
		error = apfs_fs_readdir(&rm->rm_v, dir->n_id, cookie, rd_entry, &ro);
		if (error == 1) {
			error = 0;
		} else if (error == 0) {
			eof = true;
			ro.next = APFS_COOKIE_END;
		}
	}
	rw_unlock_shared(rm);
	if (error == 0 && ro.used) {
		error = uiomove(ro.buf, (int)ro.used, uio);
	}
	kfree_data(ro.buf, PAGE_SIZE);
	if (!error) {
		uio_setoffset(uio, (off_t)ro.next);
		if (ap->a_eofflag) {
			*ap->a_eofflag = eof;
		}
		if (ap->a_numdirent) {
			*ap->a_numdirent = ro.count;
		}
	}
	return error;
}

static int
apfs_rw_readlink(struct vnop_readlink_args *ap)
{
	struct apfs_rwnode *apfs_tnode = NODE(ap->a_vp);
	struct apfs_rwmount *rm = apfs_tnode->n_mount;
	char *t;
	uint32_t len = 0;
	int error;

	if (apfs_tnode->n_type != VLNK) {
		return EINVAL;
	}
	t = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	rw_lock_shared(rm);
	error = apfs_fs_readlink(&rm->rm_v, apfs_tnode->n_id, t, MAXPATHLEN, &len);
	rw_unlock_shared(rm);
	if (error == 0) {
		error = uiomove(t, (int)len, ap->a_uio);
	}
	kfree_data(t, MAXPATHLEN);
	return error;
}

/* ---- ioctls ---- */

/*
 * APFS's "mark purgeable" (PosterBoard asks it of its whole store and fails without it): taken, nothing done.
 * SPOTLIGHT_IOC_GET_MOUNT_TIME / _GET_LAST_MTIME: fseventsd's. RAMFSIOC_GET/SET_DOCID and _GENCOUNT: a file's
 * document ID and write generation, read and put back by var_store (the memory filesystem's numbers, kept: what
 * moves the data volume from its archive into this volume uses them). F_FULLFSYNC and F_BARRIERFSYNC: a commit.
 */
#define RW_APFSIOC_MARK_PURGEABLE       _IOWR('J', 68, uint64_t)
#define RAMFSIOC_GET_DOCID              _IOR('r', 1, uint32_t)
#define RAMFSIOC_SET_DOCID              _IOW('r', 2, uint32_t)
#define RAMFSIOC_GET_GENCOUNT           _IOR('r', 3, uint32_t)
#define RAMFSIOC_SET_GENCOUNT           _IOW('r', 4, uint32_t)

static int
apfs_rw_ioctl(struct vnop_ioctl_args *ap)
{
	struct apfs_rwnode *apfs_tnode = NODE(ap->a_vp);
	struct apfs_rwmount *rm = apfs_tnode->n_mount;
	uint32_t *value = (uint32_t *)(void *)ap->a_data;
	struct apfs_fs_inode st;
	struct apfs_fs_attr a;
	int error;

	switch (ap->a_command) {
	case RW_APFSIOC_MARK_PURGEABLE:
		return 0;
	case SPOTLIGHT_IOC_GET_MOUNT_TIME:
		*value = rm->rm_mount_time;
		return 0;
	case SPOTLIGHT_IOC_GET_LAST_MTIME:
		*value = rm->rm_last_mtime;
		return 0;
	case F_FULLFSYNC:
	case F_BARRIERFSYNC:
		if (vnode_isreg(ap->a_vp)) {
			(void)cluster_push(ap->a_vp, IO_SYNC);
		}
		rm->rm_fsyncs++;
		return rw_commit(rm, false);
	case RAMFSIOC_GET_DOCID:
	case RAMFSIOC_GET_GENCOUNT:
		rw_lock_shared(rm);
		error = apfs_fs_stat(&rm->rm_v, apfs_tnode->n_id, &st);
		rw_unlock_shared(rm);
		if (error == 0) {
			*value = ap->a_command == RAMFSIOC_GET_DOCID ? st.docid : st.gencount;
		}
		return error;
	case RAMFSIOC_SET_DOCID:
	case RAMFSIOC_SET_GENCOUNT:
		if (!vfs_context_issuser(ap->a_context)) {
			return EPERM;
		}
		if (ap->a_command == RAMFSIOC_SET_GENCOUNT && *value == 0) {
			return EINVAL;
		}
		bzero(&a, sizeof(a));
		a.docid = *value;
		a.gencount = *value;
		rw_lock(rm);
		if ((error = rw_may_change(rm, 0)) == 0) {
			rw_begin(rm);
			error = rw_changed(rm, apfs_fs_setattr(&rm->rm_v, apfs_tnode->n_id,
			    ap->a_command == RAMFSIOC_SET_DOCID ? APFS_SET_DOCID : APFS_SET_GENCOUNT, &a), "setting a number");
		}
		rw_unlock(rm);
		return error;
	}
	return ENOTTY;
}

/* ---- the end of a vnode ---- */

/* An orphan purged: its pages gone first (the lock not held) */
static void
rw_purge(vnode_t vp, struct apfs_rwnode *apfs_tnode)
{
	struct apfs_rwmount *rm = apfs_tnode->n_mount;

	if (vnode_isreg(vp)) {
		(void)ubc_setsize(vp, 0);
	}
	rw_lock(rm);
	if (apfs_tnode->n_orphan && !rm->rm_broken) {
		uint64_t t0 = mach_absolute_time();

		rw_begin(rm);
		if (rw_changed(rm, apfs_fs_purge(&rm->rm_v, apfs_tnode->n_id), "purging an orphan") == 0) {
			rm->rm_purged++;
		}
		rm->rm_t_purge += rw_us(t0);
	}
	apfs_tnode->n_orphan = false;
	apfs_tnode->n_gone = true;
	map_drop(rm, apfs_tnode);
	rw_unlock(rm);
}

static int
apfs_rw_inactive(struct vnop_inactive_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct apfs_rwnode *apfs_tnode = NODE(vp);

	if (apfs_tnode->n_orphan && !vnode_isinuse(vp, 0)) {
		rw_purge(vp, apfs_tnode);
	}
	if (apfs_tnode->n_gone) {
		vnode_recycle(vp);
	}
	return 0;
}

static int
apfs_rw_reclaim(struct vnop_reclaim_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct apfs_rwnode *apfs_tnode = NODE(vp);
	struct apfs_rwmount *rm = apfs_tnode->n_mount;

	if (apfs_tnode->n_orphan) {
		rw_purge(vp, apfs_tnode);
	}
	lck_mtx_lock(&rm->rm_nlock);
	apfs_tnode->n_vp = NULLVP;
	apfs_tnode->n_vid = 0;
	node_unhash(rm, apfs_tnode);
	lck_mtx_unlock(&rm->rm_nlock);
	kfree_type(struct apfs_rwnode, apfs_tnode);
	vnode_clearfsnode(vp);
	return 0;
}

static int
apfs_rw_pathconf(struct vnop_pathconf_args *ap)
{
	struct apfs_rwmount *rm = NODE(ap->a_vp)->n_mount;

	switch (ap->a_name) {
	case _PC_LINK_MAX:
		*ap->a_retval = 65535;
		return 0;
	case _PC_NAME_MAX:
		*ap->a_retval = 255;
		return 0;
	case _PC_PATH_MAX:
		*ap->a_retval = MAXPATHLEN;
		return 0;
	case _PC_PIPE_BUF:
		*ap->a_retval = PIPE_BUF;
		return 0;
	case _PC_CHOWN_RESTRICTED:
	case _PC_NO_TRUNC:
		*ap->a_retval = 200112;
		return 0;
	case _PC_CASE_SENSITIVE:
		*ap->a_retval = rm->rm_v.case_fold ? 0 : 1;
		return 0;
	case _PC_CASE_PRESERVING:
		*ap->a_retval = 1;
		return 0;
	case _PC_FILESIZEBITS:
		*ap->a_retval = 64;
		return 0;
	case _PC_XATTR_SIZE_BITS:
		*ap->a_retval = 25;
		return 0;
	default:
		return EINVAL;
	}
}

/* ---- extended attributes ---- */

static int
apfs_rw_getxattr(struct vnop_getxattr_args *ap)
{
	struct apfs_rwnode *apfs_tnode = NODE(ap->a_vp);
	struct apfs_rwmount *rm = apfs_tnode->n_mount;
	uint32_t len = 0, room;
	void *copy = NULL;
	int error;

	if (strcmp(ap->a_name, APFS_SYMLINK_EA_NAME) == 0) {
		return ENOATTR;
	}
	rw_lock_shared(rm);
	error = apfs_fs_getxattr(&rm->rm_v, apfs_tnode->n_id, ap->a_name, NULL, 0, &len);
	rw_unlock_shared(rm);
	if (error || ap->a_uio == NULL) {
		if (error == 0) {
			*ap->a_size = len;
		}
		return error;
	}
	if ((size_t)uio_resid(ap->a_uio) < len) {
		return ERANGE;
	}
	if (len == 0) {
		return 0;
	}
	room = len;
	if (len > APFS_RW_MAX_XATTR || (copy = kalloc_data(room, Z_WAITOK)) == NULL) {
		return ENOMEM;
	}
	rw_lock_shared(rm);
	error = apfs_fs_getxattr(&rm->rm_v, apfs_tnode->n_id, ap->a_name, copy, room, &len);
	rw_unlock_shared(rm);
	if (error == 0) {
		error = uiomove(copy, (int)MIN(len, room), ap->a_uio);
	}
	kfree_data(copy, room);
	return error;
}

static int
apfs_rw_setxattr(struct vnop_setxattr_args *ap)
{
	struct apfs_rwnode *apfs_tnode = NODE(ap->a_vp);
	struct apfs_rwmount *rm = apfs_tnode->n_mount;
	size_t size = (size_t)uio_resid(ap->a_uio);
	void *data = NULL;
	int error, xflags = 0;

	if (size > APFS_RW_MAX_XATTR || strlen(ap->a_name) > XATTR_MAXNAMELEN) {
		return E2BIG;
	}
	if (strcmp(ap->a_name, APFS_SYMLINK_EA_NAME) == 0) {
		return EPERM;
	}
	if (size != 0) {
		if ((data = kalloc_data(size, Z_WAITOK)) == NULL) {
			return ENOMEM;
		}
		if ((error = uiomove(data, (int)size, ap->a_uio)) != 0) {
			kfree_data(data, size);
			return error;
		}
	}
	if (ap->a_options & XATTR_CREATE) {
		xflags |= APFS_XATTR_CREATE;
	}
	if (ap->a_options & XATTR_REPLACE) {
		xflags |= APFS_XATTR_REPLACE;
	}
	rw_lock(rm);
	if ((error = rw_may_change(rm, size / 4096 + 1)) == 0) {
		rw_begin(rm);
		error = rw_changed(rm, apfs_fs_setxattr(&rm->rm_v, apfs_tnode->n_id, ap->a_name, data, (uint32_t)size, xflags),
		    "setting an attribute");
	}
	rw_unlock(rm);
	if (data != NULL) {
		kfree_data(data, size);
	}
	return error;
}

static int
apfs_rw_removexattr(struct vnop_removexattr_args *ap)
{
	struct apfs_rwnode *apfs_tnode = NODE(ap->a_vp);
	struct apfs_rwmount *rm = apfs_tnode->n_mount;
	int error;

	if (strcmp(ap->a_name, APFS_SYMLINK_EA_NAME) == 0) {
		return ENOATTR;
	}
	rw_lock(rm);
	if ((error = rw_may_change(rm, 0)) == 0) {
		rw_begin(rm);
		error = rw_changed(rm, apfs_fs_removexattr(&rm->rm_v, apfs_tnode->n_id, ap->a_name), "removing an attribute");
	}
	rw_unlock(rm);
	return error;
}

struct lx_ctx {
	char   *buf;
	size_t  used, room;
};

static int
lx_cb(void *ctx, const char *name, size_t len)
{
	struct lx_ctx *lx = ctx;

	if (lx->buf != NULL && lx->used + len + 1 <= lx->room) {
		memcpy(lx->buf + lx->used, name, len);
		lx->buf[lx->used + len] = 0;
	}
	lx->used += len + 1;
	return 0;
}

static int
apfs_rw_listxattr(struct vnop_listxattr_args *ap)
{
	struct apfs_rwnode *apfs_tnode = NODE(ap->a_vp);
	struct apfs_rwmount *rm = apfs_tnode->n_mount;
	struct lx_ctx lx = { NULL, 0, 0 };
	bool told = false;              /* the names are in the buffer, or there are none, or only their length was asked */
	int error = 0;

	/* (the list may grow between the pass that measures it and the one that writes it) */
	for (int tries = 0; tries < 4 && !told; tries++) {
		lx.used = 0;
		rw_lock_shared(rm);
		error = apfs_fs_listxattr(&rm->rm_v, apfs_tnode->n_id, lx_cb, &lx);
		rw_unlock_shared(rm);
		if (error) {
			break;
		}
		told = ap->a_uio == NULL || lx.used == 0 || (lx.buf != NULL && lx.used <= lx.room);
		if (!told) {
			if (lx.buf != NULL) {
				kfree_data(lx.buf, lx.room);
			}
			lx.room = lx.used + 256;
			lx.buf = kalloc_data(lx.room, Z_WAITOK | Z_NOFAIL);
		}
	}
	if (error == 0 && !told) {
		error = EAGAIN;         /* (it grew every time: the buffer holds nothing of it) */
	}
	if (error == 0) {
		if (ap->a_uio == NULL) {
			*ap->a_size = lx.used;
		} else if (lx.used != 0) {
			error = (size_t)uio_resid(ap->a_uio) < lx.used ? ERANGE : uiomove(lx.buf, (int)lx.used, ap->a_uio);
		}
	}
	if (lx.buf != NULL) {
		kfree_data(lx.buf, lx.room);
	}
	return error;
}

static int
apfs_rw_blktooff(struct vnop_blktooff_args *ap)
{
	*ap->a_offset = (off_t)ap->a_lblkno * 4096;
	return 0;
}

static int
apfs_rw_offtoblk(struct vnop_offtoblk_args *ap)
{
	*ap->a_lblkno = (daddr64_t)(ap->a_offset / 4096);
	return 0;
}

#define VOPFUNC int (*)(void *)

static const struct vnodeopv_entry_desc apfs_rw_vnodeop_entries[] = {
	{ .opve_op = &vnop_default_desc, .opve_impl = (VOPFUNC)vn_default_error },
	{ .opve_op = &vnop_lookup_desc, .opve_impl = (VOPFUNC)apfs_rw_lookup },
	{ .opve_op = &vnop_create_desc, .opve_impl = (VOPFUNC)apfs_rw_create },
	{ .opve_op = &vnop_mknod_desc, .opve_impl = (VOPFUNC)apfs_rw_mknod },
	{ .opve_op = &vnop_open_desc, .opve_impl = (VOPFUNC)apfs_rw_open },
	{ .opve_op = &vnop_close_desc, .opve_impl = (VOPFUNC)apfs_rw_close },
	{ .opve_op = &vnop_getattr_desc, .opve_impl = (VOPFUNC)apfs_rw_getattr },
	{ .opve_op = &vnop_setattr_desc, .opve_impl = (VOPFUNC)apfs_rw_setattr },
	{ .opve_op = &vnop_read_desc, .opve_impl = (VOPFUNC)apfs_rw_read },
	{ .opve_op = &vnop_write_desc, .opve_impl = (VOPFUNC)apfs_rw_write },
	{ .opve_op = &vnop_ioctl_desc, .opve_impl = (VOPFUNC)apfs_rw_ioctl },
	{ .opve_op = &vnop_fsync_desc, .opve_impl = (VOPFUNC)apfs_rw_fsync },
	{ .opve_op = &vnop_remove_desc, .opve_impl = (VOPFUNC)apfs_rw_remove },
	{ .opve_op = &vnop_link_desc, .opve_impl = (VOPFUNC)apfs_rw_link },
	{ .opve_op = &vnop_rename_desc, .opve_impl = (VOPFUNC)apfs_rw_rename },
	{ .opve_op = &vnop_renamex_desc, .opve_impl = (VOPFUNC)apfs_rw_renamex },
	{ .opve_op = &vnop_clonefile_desc, .opve_impl = (VOPFUNC)apfs_rw_clonefile },
	{ .opve_op = &vnop_mkdir_desc, .opve_impl = (VOPFUNC)apfs_rw_mkdir },
	{ .opve_op = &vnop_rmdir_desc, .opve_impl = (VOPFUNC)apfs_rw_rmdir },
	{ .opve_op = &vnop_symlink_desc, .opve_impl = (VOPFUNC)apfs_rw_symlink },
	{ .opve_op = &vnop_readdir_desc, .opve_impl = (VOPFUNC)apfs_rw_readdir },
	{ .opve_op = &vnop_readlink_desc, .opve_impl = (VOPFUNC)apfs_rw_readlink },
	{ .opve_op = &vnop_inactive_desc, .opve_impl = (VOPFUNC)apfs_rw_inactive },
	{ .opve_op = &vnop_reclaim_desc, .opve_impl = (VOPFUNC)apfs_rw_reclaim },
	{ .opve_op = &vnop_pathconf_desc, .opve_impl = (VOPFUNC)apfs_rw_pathconf },
	{ .opve_op = &vnop_mmap_desc, .opve_impl = (VOPFUNC)apfs_rw_mmap },
	{ .opve_op = &vnop_mnomap_desc, .opve_impl = (VOPFUNC)apfs_rw_mnomap },
	{ .opve_op = &vnop_pagein_desc, .opve_impl = (VOPFUNC)apfs_rw_pagein },
	{ .opve_op = &vnop_pageout_desc, .opve_impl = (VOPFUNC)apfs_rw_pageout },
	{ .opve_op = &vnop_blockmap_desc, .opve_impl = (VOPFUNC)apfs_rw_blockmap },
	{ .opve_op = &vnop_strategy_desc, .opve_impl = (VOPFUNC)apfs_rw_strategy },
	{ .opve_op = &vnop_getxattr_desc, .opve_impl = (VOPFUNC)apfs_rw_getxattr },
	{ .opve_op = &vnop_setxattr_desc, .opve_impl = (VOPFUNC)apfs_rw_setxattr },
	{ .opve_op = &vnop_removexattr_desc, .opve_impl = (VOPFUNC)apfs_rw_removexattr },
	{ .opve_op = &vnop_listxattr_desc, .opve_impl = (VOPFUNC)apfs_rw_listxattr },
	{ .opve_op = &vnop_blktooff_desc, .opve_impl = (VOPFUNC)apfs_rw_blktooff },
	{ .opve_op = &vnop_offtoblk_desc, .opve_impl = (VOPFUNC)apfs_rw_offtoblk },
	{ .opve_op = (struct vnodeop_desc *)NULL, .opve_impl = (VOPFUNC)NULL }
};

const struct vnodeopv_desc apfs_rw_vnodeop_opv_desc = {
	.opv_desc_vector_p = &apfs_rw_vnodeop_p,
	.opv_desc_ops = apfs_rw_vnodeop_entries
};

/* ---- the mount ---- */

bool
apfs_rw_owns(mount_t mp)
{
	bool owns = false;

	lck_mtx_lock(&apfs_rw_list_lock);
	for (struct apfs_rwmount *rm = apfs_rw_mounts; rm != NULL; rm = rm->rm_next) {
		if (rm->rm_mp == mp) {
			owns = true;
			break;
		}
	}
	lck_mtx_unlock(&apfs_rw_list_lock);
	return owns;
}

static int
rw_purge_cb(void *ctx, uint64_t id)
{
	struct apfs_rwmount *rm = ctx;
	int error = apfs_fs_purge(&rm->rm_v, id);

	if (error == 0) {
		rw_mark_dirty(rm);
		rm->rm_purged++;
	}
	return error;
}

static void
rw_free(struct apfs_rwmount *rm)
{
	apfs_wvol_close(&rm->rm_v);
	apfs_w_close(&rm->rm_w);
	if (rm->rm_hash != NULL) {
		kfree_type(struct apfs_rwnode *, APFS_RW_HASH, rm->rm_hash);
	}
	lck_rw_destroy(&rm->rm_lock, &apfs_rw_grp);
	lck_mtx_destroy(&rm->rm_nlock, &apfs_rw_grp);
	lck_mtx_destroy(&rm->rm_cmtx, &apfs_rw_grp);
	lck_mtx_destroy(&rm->rm_clock, &apfs_rw_grp);
	lck_mtx_destroy(&rm->rm_wake, &apfs_rw_grp);
	lck_spin_destroy(&rm->rm_map_spin, &apfs_rw_grp);
	kfree_type(struct apfs_rwmount, rm);
}

/*
 * DEVVP (opened here, its iocount ours from now on: dropped at unmount, or on a failure) mounted read-write: the
 * container's live checkpoint read, VOLUME (the first if -1) opened, the orphans a crash left purged.
 */
int
apfs_rw_mount(mount_t mp, vnode_t devvp, const char *path, int volume, vfs_context_t ctx)
{
	struct apfs_rwmount *rm;
	struct vfsstatfs *sp;
	struct timespec now;
	uint32_t devblock = 0;
	int error;

	if ((error = VNOP_OPEN(devvp, FREAD | FWRITE, ctx)) != 0) {
		vnode_put(devvp);
		return error;
	}
	if (VNOP_IOCTL(devvp, DKIOCGETBLOCKSIZE, (caddr_t)&devblock, 0, ctx) != 0 || devblock == 0 || devblock > 4096 ||
	    4096 % devblock != 0) {
		(void)VNOP_CLOSE(devvp, FREAD | FWRITE, ctx);
		vnode_put(devvp);
		return ENXIO;
	}
	rm = kalloc_type(struct apfs_rwmount, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	lck_rw_init(&rm->rm_lock, &apfs_rw_grp, LCK_ATTR_NULL);
	lck_mtx_init(&rm->rm_nlock, &apfs_rw_grp, LCK_ATTR_NULL);
	lck_mtx_init(&rm->rm_cmtx, &apfs_rw_grp, LCK_ATTR_NULL);
	lck_mtx_init(&rm->rm_clock, &apfs_rw_grp, LCK_ATTR_NULL);
	lck_mtx_init(&rm->rm_wake, &apfs_rw_grp, LCK_ATTR_NULL);
	lck_spin_init(&rm->rm_map_spin, &apfs_rw_grp, LCK_ATTR_NULL);
	rm->rm_mp = mp;
	rm->rm_devvp = devvp;
	rm->rm_devblock = devblock;
	rm->rm_volume = volume < 0 ? 0 : volume;
	rm->rm_hash = kalloc_type(struct apfs_rwnode *, APFS_RW_HASH, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	rm->rm_dev.ctx = rm;
	rm->rm_dev.read = rw_dev_read;
	rm->rm_dev.read_data = rw_dev_read;
	rm->rm_dev.write = rw_dev_write;
	rm->rm_dev.flush = rw_dev_flush;
	nanotime(&now);
	rm->rm_mount_time = rm->rm_last_mtime = (uint32_t)now.tv_sec;

	rw_lock(rm);
	error = apfs_w_open(&rm->rm_w, &rm->rm_dev);
	apfs_w_set_deferred(&rm->rm_w, true);
	rm->rm_w.cache_lock = rw_cache_lock;
	rm->rm_w.cache_unlock = rw_cache_unlock;
	rm->rm_w.cache_ctx = &rm->rm_clock;
	if (error == 0) {
		error = apfs_wvol_open(&rm->rm_w, (uint32_t)rm->rm_volume, &rm->rm_v);
	}
	if (error == 0) {
		rw_begin(rm);
		error = apfs_fs_orphans(&rm->rm_v, rw_purge_cb, rm);
	}
	rw_unlock(rm);
	if (error == 0) {
		error = rw_commit(rm, false);
	}
	if (error != 0) {
		printf("apfs-rw: %s: not mounted read-write (%d, %s)\n", path, error, rm->rm_w.why != NULL ? rm->rm_w.why : "");
		rw_free(rm);
		(void)VNOP_CLOSE(devvp, FREAD | FWRITE, ctx);
		vnode_put(devvp);
		return error;
	}

	vfs_setfsprivate(mp, rm);
	vfs_setlocklocal(mp);
	vfs_setextendedsecurity(mp);
	vfs_getnewfsid(mp);
	sp = vfs_statfs(mp);
	sp->f_bsize = 4096;
	sp->f_iosize = 131072;
	sp->f_blocks = rm->rm_w.block_count;
	sp->f_bfree = sp->f_bavail = apfs_w_space(&rm->rm_w);
	sp->f_bused = sp->f_blocks - sp->f_bfree;
	sp->f_files = sp->f_blocks;
	sp->f_ffree = sp->f_bfree;
	snprintf(sp->f_mntfromname, MAXPATHLEN, "%s,rw", path);

	lck_mtx_lock(&apfs_rw_list_lock);
	rm->rm_next = apfs_rw_mounts;
	apfs_rw_mounts = rm;
	lck_mtx_unlock(&apfs_rw_list_lock);
	{
		thread_t th;

		rm->rm_committer_on = true;
		if (kernel_thread_start(rw_committer, rm, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
		} else {
			rm->rm_committer_on = false;
		}
	}
	printf("apfs-rw: %s mounted read-write: volume %d \"%s\", %llu blocks, %llu free, transaction %llu; %llu orphans "
	    "purged\n", path, rm->rm_volume, apfs_wvol_name(&rm->rm_v), (unsigned long long)rm->rm_w.block_count,
	    (unsigned long long)apfs_w_space(&rm->rm_w), (unsigned long long)rm->rm_w.xid, (unsigned long long)rm->rm_purged);
	return 0;
}

int
apfs_rw_unmount(mount_t mp, int mntflags, vfs_context_t ctx)
{
	struct apfs_rwmount *rm = RM(mp);
	int error = vflush(mp, NULLVP, (mntflags & MNT_FORCE) ? FORCECLOSE : 0);

	if (error) {
		return error;
	}
	lck_mtx_lock(&rm->rm_wake);
	rm->rm_stopping = true;
	wakeup(&rm->rm_dirty);
	while (rm->rm_committer_on) {
		msleep(&rm->rm_committer_on, &rm->rm_wake, PRIBIO, "apfs-rw-stop", NULL);
	}
	lck_mtx_unlock(&rm->rm_wake);
	error = rw_commit(rm, false);
	printf("apfs-rw: unmounted: %llu commits (%llu ms in them, the longest %llu ms), %llu operations, %llu fsyncs%s\n",
	    (unsigned long long)rm->rm_commits, (unsigned long long)rm->rm_commit_us / 1000,
	    (unsigned long long)rm->rm_commit_us_max / 1000, (unsigned long long)rm->rm_ops, (unsigned long long)rm->rm_fsyncs,
	    rm->rm_broken ? "; BROKEN, the last changes not written" : "");
	lck_mtx_lock(&apfs_rw_list_lock);
	for (struct apfs_rwmount **pp = &apfs_rw_mounts; *pp != NULL; pp = &(*pp)->rm_next) {
		if (*pp == rm) {
			*pp = rm->rm_next;
			break;
		}
	}
	lck_mtx_unlock(&apfs_rw_list_lock);
	(void)VNOP_CLOSE(rm->rm_devvp, FREAD | FWRITE, ctx);
	vnode_put(rm->rm_devvp);
	vfs_setfsprivate(mp, NULL);
	rw_free(rm);
	return error;
}

int
apfs_rw_root(mount_t mp, vnode_t *vpp, __unused vfs_context_t ctx)
{
	return rw_vget(RM(mp), APFS_ROOT_DIR_INO_NUM, NULLVP, NULL, vpp);
}

int
apfs_rw_vget(mount_t mp, ino64_t ino, vnode_t *vpp, __unused vfs_context_t ctx)
{
	if (ino < APFS_ROOT_DIR_INO_NUM || ino == APFS_PRIV_DIR_INO_NUM) {
		return ENOENT;
	}
	return rw_vget(RM(mp), (uint64_t)ino, NULLVP, NULL, vpp);
}

int
apfs_rw_sync(mount_t mp, __unused int waitfor, __unused vfs_context_t ctx)
{
	return rw_commit(RM(mp), true);
}

void
apfs_rw_sync_all(void)
{
	for (;;) {
		struct apfs_rwmount *rm;
		bool any = false;

		lck_mtx_lock(&apfs_rw_list_lock);
		for (rm = apfs_rw_mounts; rm != NULL; rm = rm->rm_next) {
			if (rm->rm_dirty && !rm->rm_broken) {
				any = true;
				break;
			}
		}
		lck_mtx_unlock(&apfs_rw_list_lock);
		if (!any) {
			return;
		}
		if (rw_commit(rm, true) != 0) {
			return;
		}
	}
}

int
apfs_rw_vfs_getattr(mount_t mp, struct vfs_attr *fsap, __unused vfs_context_t ctx)
{
	struct apfs_rwmount *rm = RM(mp);
	struct apfs_superblock *vsb;
	uint64_t free, files, dirs;
	uuid_t uuid;
	char name[256];

	rw_lock_shared(rm);
	vsb = VSBW(rm);
	free = apfs_w_space(&rm->rm_w);
	files = vsb->apfs_num_files + vsb->apfs_num_symlinks + vsb->apfs_num_other_fsobjects;
	dirs = vsb->apfs_num_directories;
	memcpy(uuid, vsb->apfs_vol_uuid, sizeof(uuid));
	strlcpy(name, apfs_wvol_name(&rm->rm_v), sizeof(name));
	rw_unlock_shared(rm);

	VFSATTR_RETURN(fsap, f_objcount, files + dirs);
	VFSATTR_RETURN(fsap, f_filecount, files);
	VFSATTR_RETURN(fsap, f_dircount, dirs);
	VFSATTR_RETURN(fsap, f_maxobjcount, rm->rm_w.block_count);
	VFSATTR_RETURN(fsap, f_bsize, 4096);
	VFSATTR_RETURN(fsap, f_iosize, 131072);
	VFSATTR_RETURN(fsap, f_blocks, rm->rm_w.block_count);
	VFSATTR_RETURN(fsap, f_bfree, free);
	VFSATTR_RETURN(fsap, f_bavail, free);
	VFSATTR_RETURN(fsap, f_bused, rm->rm_w.block_count - MIN(free, rm->rm_w.block_count));
	VFSATTR_RETURN(fsap, f_files, rm->rm_w.block_count);
	VFSATTR_RETURN(fsap, f_ffree, free);
	if (VFSATTR_IS_ACTIVE(fsap, f_capabilities)) {
		vol_capabilities_attr_t *cap = &fsap->f_capabilities;

		bzero(cap, sizeof(*cap));
		cap->capabilities[VOL_CAPABILITIES_FORMAT] =
		    VOL_CAP_FMT_PERSISTENTOBJECTIDS | VOL_CAP_FMT_SYMBOLICLINKS | VOL_CAP_FMT_HARDLINKS | VOL_CAP_FMT_JOURNAL |
		    VOL_CAP_FMT_JOURNAL_ACTIVE | VOL_CAP_FMT_SPARSE_FILES | VOL_CAP_FMT_ZERO_RUNS |
		    (rm->rm_v.case_fold ? 0 : VOL_CAP_FMT_CASE_SENSITIVE) | VOL_CAP_FMT_CASE_PRESERVING | VOL_CAP_FMT_FAST_STATFS |
		    VOL_CAP_FMT_2TB_FILESIZE | VOL_CAP_FMT_HIDDEN_FILES | VOL_CAP_FMT_PATH_FROM_ID | VOL_CAP_FMT_DOCUMENT_ID |
		    VOL_CAP_FMT_WRITE_GENERATION_COUNT;
		cap->capabilities[VOL_CAPABILITIES_INTERFACES] =
		    VOL_CAP_INT_ATTRLIST | VOL_CAP_INT_ADVLOCK | VOL_CAP_INT_FLOCK | VOL_CAP_INT_EXTENDED_SECURITY |
		    VOL_CAP_INT_EXTENDED_ATTR | VOL_CAP_INT_RENAME_SWAP | VOL_CAP_INT_RENAME_EXCL | VOL_CAP_INT_CLONE;
		cap->valid[VOL_CAPABILITIES_FORMAT] =
		    VOL_CAP_FMT_PERSISTENTOBJECTIDS | VOL_CAP_FMT_SYMBOLICLINKS | VOL_CAP_FMT_HARDLINKS | VOL_CAP_FMT_JOURNAL |
		    VOL_CAP_FMT_JOURNAL_ACTIVE | VOL_CAP_FMT_NO_ROOT_TIMES | VOL_CAP_FMT_SPARSE_FILES | VOL_CAP_FMT_ZERO_RUNS |
		    VOL_CAP_FMT_CASE_SENSITIVE | VOL_CAP_FMT_CASE_PRESERVING | VOL_CAP_FMT_FAST_STATFS | VOL_CAP_FMT_2TB_FILESIZE |
		    VOL_CAP_FMT_OPENDENYMODES | VOL_CAP_FMT_HIDDEN_FILES | VOL_CAP_FMT_PATH_FROM_ID | VOL_CAP_FMT_DOCUMENT_ID |
		    VOL_CAP_FMT_WRITE_GENERATION_COUNT;
		cap->valid[VOL_CAPABILITIES_INTERFACES] =
		    VOL_CAP_INT_SEARCHFS | VOL_CAP_INT_ATTRLIST | VOL_CAP_INT_NFSEXPORT | VOL_CAP_INT_READDIRATTR |
		    VOL_CAP_INT_EXCHANGEDATA | VOL_CAP_INT_COPYFILE | VOL_CAP_INT_ALLOCATE | VOL_CAP_INT_VOL_RENAME |
		    VOL_CAP_INT_ADVLOCK | VOL_CAP_INT_FLOCK | VOL_CAP_INT_EXTENDED_SECURITY | VOL_CAP_INT_USERACCESS |
		    VOL_CAP_INT_MANLOCK | VOL_CAP_INT_EXTENDED_ATTR | VOL_CAP_INT_NAMEDSTREAMS | VOL_CAP_INT_RENAME_SWAP |
		    VOL_CAP_INT_RENAME_EXCL | VOL_CAP_INT_CLONE;
		VFSATTR_SET_SUPPORTED(fsap, f_capabilities);
	}
	VFSATTR_RETURN(fsap, f_owner, 0);
	VFSATTR_RETURN(fsap, f_fssubtype, 0);
	VFSATTR_RETURN(fsap, f_signature, 0x4244);
	VFSATTR_RETURN(fsap, f_carbon_fsid, 0);
	VFSATTR_RETURN(fsap, f_quota, 0);
	VFSATTR_RETURN(fsap, f_reserved, 0);
	if (VFSATTR_IS_ACTIVE(fsap, f_fsid)) {
		fsap->f_fsid = vfs_statfs(mp)->f_fsid;
		VFSATTR_SET_SUPPORTED(fsap, f_fsid);
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_create_time) || VFSATTR_IS_ACTIVE(fsap, f_modify_time) ||
	    VFSATTR_IS_ACTIVE(fsap, f_access_time) || VFSATTR_IS_ACTIVE(fsap, f_backup_time)) {
		struct timespec t = { (time_t)rm->rm_mount_time, 0 }, z = { 0, 0 };

		VFSATTR_RETURN(fsap, f_create_time, t);
		VFSATTR_RETURN(fsap, f_modify_time, t);
		VFSATTR_RETURN(fsap, f_access_time, t);
		VFSATTR_RETURN(fsap, f_backup_time, z);
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_uuid)) {
		memcpy(fsap->f_uuid, uuid, sizeof(uuid_t));
		VFSATTR_SET_SUPPORTED(fsap, f_uuid);
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_attributes)) {
		vol_attributes_attr_t *attr = &fsap->f_attributes;

		attr->validattr.commonattr = ATTR_CMN_VALIDMASK;
		attr->validattr.volattr = ATTR_VOL_VALIDMASK;
		attr->validattr.dirattr = ATTR_DIR_VALIDMASK;
		attr->validattr.fileattr = ATTR_FILE_VALIDMASK;
		attr->validattr.forkattr = 0;
		attr->nativeattr = attr->validattr;
		VFSATTR_SET_SUPPORTED(fsap, f_attributes);
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_vol_name)) {
		strlcpy(fsap->f_vol_name, name, MAXPATHLEN);
		VFSATTR_SET_SUPPORTED(fsap, f_vol_name);
	}
	return 0;
}

/* ---- what it has done: sysctl kern.apfs_rw ---- */

static int
apfs_rw_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char *buf = kalloc_data(8192, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	size_t used = 0;
	int error;

	lck_mtx_lock(&apfs_rw_list_lock);
	for (struct apfs_rwmount *rm = apfs_rw_mounts; rm != NULL && used < 4000; rm = rm->rm_next) {
		used += (size_t)snprintf(buf + used, 8192 - used,
		    "%s: xid %llu, %llu free of %llu, %llu commits (%llu ms, longest %llu ms), %llu ops, %llu fsyncs, %llu purged, "
		    "%llu blocks held (%llu dirty)%s%s%s\n", vfs_statfs(rm->rm_mp)->f_mntonname, (unsigned long long)rm->rm_w.xid,
		    (unsigned long long)apfs_w_space(&rm->rm_w), (unsigned long long)rm->rm_w.block_count,
		    (unsigned long long)rm->rm_commits, (unsigned long long)rm->rm_commit_us / 1000,
		    (unsigned long long)rm->rm_commit_us_max / 1000, (unsigned long long)rm->rm_ops,
		    (unsigned long long)rm->rm_fsyncs, (unsigned long long)rm->rm_purged, (unsigned long long)rm->rm_w.nblocks,
		    (unsigned long long)rm->rm_w.ndirty, rm->rm_broken ? ", BROKEN at " : "",
		    rm->rm_broken ? rm->rm_broken_why : "", rm->rm_dirty ? ", changes not committed yet" : "");
		used += (size_t)snprintf(buf + used, 8192 - used,
		    "  us/count: device reads %llu/%llu, writes %llu/%llu, flushes %llu/%llu; make %llu/%llu, vnode_create %llu/%llu, "
		    "remove %llu/%llu, purge %llu, blockmap %llu/%llu, a write's metadata %llu/%llu, cluster_write %llu, "
		    "push at close %llu/%llu, the lock waited %llu/%llu (shared %llu/%llu), strategy %llu/%llu\n",
		    rm->rm_t_dread, rm->rm_n_dread, rm->rm_t_dwrite, rm->rm_n_dwrite, rm->rm_t_flush, rm->rm_n_flush, rm->rm_t_make,
		    rm->rm_n_make, rm->rm_t_vcreate, rm->rm_n_vcreate, rm->rm_t_remove, rm->rm_n_remove, rm->rm_t_purge, rm->rm_t_map,
		    rm->rm_n_map, rm->rm_t_wmeta, rm->rm_n_wmeta, rm->rm_t_cwrite, rm->rm_t_push, rm->rm_n_push, rm->rm_t_lock,
		    rm->rm_n_lock, rm->rm_t_slock, rm->rm_n_slock, rm->rm_t_strategy, rm->rm_n_strategy);
		used += (size_t)snprintf(buf + used, 8192 - used, "  the lock held (us: count, all, longest):");
		for (int i = 0; i < HOLD_SITES && rm->rm_hold[i].name != NULL && used < 7800; i++) {
			used += (size_t)snprintf(buf + used, 8192 - used, " %s %llu/%llu/%llu;", rm->rm_hold[i].name,
			    rm->rm_hold[i].n, rm->rm_hold[i].us, rm->rm_hold[i].max);
		}
		used += (size_t)snprintf(buf + used, 8192 - used, "\n");
	}
	lck_mtx_unlock(&apfs_rw_list_lock);
	error = SYSCTL_OUT(req, buf, used + 1);
	kfree_data(buf, 8192);
	return error;
}

SYSCTL_PROC(_kern, OID_AUTO, apfs_rw, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, apfs_rw_sysctl, "A",
    "the read-write APFS volumes: transactions, commits, space");
