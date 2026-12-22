/*
 * apfs, read-write: mounting a volume to be written (the container's transaction opened, orphans purged, the committer
 * started), unmounting it with a last commit, the root and vget by number, statfs and sync, and what the layer has
 * done, for sysctl kern.apfs_rw.
 */

#include "apfs_rw_internal.h"
#include <stdarg.h>

/* every mounted volume of this layer, for apfs_rw_owns() and the sysctl */
static LCK_MTX_DECLARE(apfs_rw_list_lock, &apfs_rw_grp);
static struct apfs_rwmount *apfs_rw_mounts;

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
 * DEVVP mounted read-write: locate container CONTAINER (0 up), open VOLUME (-1: first valid unsealed
 * volume in the container), and purge any orphans left by an unclean shutdown. When owns_devvp is true,
 * opens DEVVP R/W and owns its iocount/close; for root mount (owns_devvp false), VFS owns DEVVP.
 */
int
apfs_rw_mount(mount_t mp, vnode_t devvp, const char *path, uint32_t container, int volume,
    bool owns_devvp, vfs_context_t ctx)
{
	struct apfs_rwmount *rm;
	struct vfsstatfs *sp;
	struct timespec now;
	uint32_t devblock = 0;
	uint64_t devblocks = 0, devsize = 0, base = 0;
	uint8_t *sb;
	int error;

	if (owns_devvp) {
		if ((error = VNOP_OPEN(devvp, FREAD | FWRITE, ctx)) != 0) {
			vnode_put(devvp);
			return error;
		}
	}
	if (VNOP_IOCTL(devvp, DKIOCGETBLOCKSIZE, (caddr_t)&devblock, 0, ctx) != 0 || devblock == 0 || devblock > 4096 ||
	    4096 % devblock != 0) {
		if (owns_devvp) {
			(void)VNOP_CLOSE(devvp, FREAD | FWRITE, ctx);
			vnode_put(devvp);
		}
		return ENXIO;
	}
	(void)VNOP_IOCTL(devvp, DKIOCGETBLOCKCOUNT, (caddr_t)&devblocks, 0, ctx);
	devsize = devblocks * (uint64_t)devblock;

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
	rm->rm_owns_devvp = owns_devvp;
	rm->rm_hash = kalloc_type(struct apfs_rwnode *, APFS_RW_HASH, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	rm->rm_dev.ctx = rm;
	rm->rm_dev.read = rw_dev_read;
	rm->rm_dev.read_data = rw_dev_read;
	rm->rm_dev.write = rw_dev_write;
	rm->rm_dev.flush = rw_dev_flush;

	/* Locate container N (sequential back-to-back APFS containers, as on Darwin+Cryptex partitions). */
	sb = kalloc_data(4096, Z_WAITOK);
	error = sb != NULL ? 0 : ENOMEM;
	for (uint32_t i = 0; error == 0; i++) {
		uint32_t bs;
		uint64_t bc = 0, nx_size;

		rm->rm_base = base;
		error = rw_dev_read(rm, 0, sb, 4096);
		if (error == 0 && memcmp(sb + 32, "NXSB", 4) != 0) {
			error = EINVAL;
		}
		if (error != 0) {
			break;
		}
		bs = (uint32_t)sb[36] | ((uint32_t)sb[37] << 8) | ((uint32_t)sb[38] << 16) | ((uint32_t)sb[39] << 24);
		for (int b = 7; b >= 0; b--) {
			bc = (bc << 8) | sb[40 + b];
		}
		nx_size = bc * bs;
		if (bs < 4096 || bc == 0 || bc > UINT64_MAX / bs || (nx_size % devblock) != 0 ||
		    (devsize != 0 && base + nx_size > devsize)) {
			error = EINVAL;
			break;
		}
		if (i == container) {
			break;
		}
		base += nx_size;
	}
	if (sb != NULL) {
		kfree_data(sb, 4096);
	}
	nanotime(&now);
	rm->rm_mount_time = rm->rm_last_mtime = (uint32_t)now.tv_sec;

	rw_lock(rm);
	if (error == 0) {
		error = apfs_w_open(&rm->rm_w, &rm->rm_dev);
		apfs_w_set_deferred(&rm->rm_w, true);
		rm->rm_w.cache_lock = rw_cache_lock;
		rm->rm_w.cache_unlock = rw_cache_unlock;
		rm->rm_w.cache_ctx = &rm->rm_clock;
	}
	if (error == 0) {
		if (volume >= 0) {
			rm->rm_volume = volume;
			error = apfs_wvol_open(&rm->rm_w, (uint32_t)volume, &rm->rm_v);
		} else {
			const struct apfs_nx_superblock *nx = (const struct apfs_nx_superblock *)(const void *)rm->rm_w.nxsb;

			error = ENOENT;
			for (uint32_t i = 0; i < APFS_NX_MAX_FILE_SYSTEMS; i++) {
				if (nx->nx_fs_oid[i] == 0) {
					continue;
				}
				error = apfs_wvol_open(&rm->rm_w, i, &rm->rm_v);
				if (error == 0) {
					rm->rm_volume = (int)i;
					break;
				}
			}
		}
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
		if (owns_devvp) {
			(void)VNOP_CLOSE(devvp, FREAD | FWRITE, ctx);
			vnode_put(devvp);
		}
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
	if (container != 0) {
		snprintf(sp->f_mntfromname, MAXPATHLEN, "%s,c=%u,rw", path, container);
	} else {
		snprintf(sp->f_mntfromname, MAXPATHLEN, "%s,rw", path);
	}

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
	if (rm->rm_owns_devvp) {
		(void)VNOP_CLOSE(rm->rm_devvp, FREAD | FWRITE, ctx);
		vnode_put(rm->rm_devvp);
	}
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
	for (unsigned pass = 0; pass < 64; pass++) {
		struct apfs_rwmount *rm;
		mount_t mp = NULL;

		lck_mtx_lock(&apfs_rw_list_lock);
		for (rm = apfs_rw_mounts; rm != NULL; rm = rm->rm_next) {
			if (!rm->rm_dirty || rm->rm_broken || rm->rm_mp == NULL) {
				continue;
			}
			if (vfs_busy(rm->rm_mp, LK_NOWAIT) == 0) {
				mp = rm->rm_mp;
				break;
			}
		}
		lck_mtx_unlock(&apfs_rw_list_lock);
		if (mp == NULL) {
			return;
		}
		int err = rw_commit(rm, true);
		vfs_unbusy(mp);
		if (err != 0) {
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

static void __printflike(4, 5)
rw_sysctl_appendf(char *buf, size_t cap, size_t *used, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (*used + 1 >= cap) {
		return;
	}
	va_start(ap, fmt);
	n = vsnprintf(buf + *used, cap - *used, fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if ((size_t)n >= cap - *used) {
		*used = cap - 1;
	} else {
		*used += (size_t)n;
	}
}

static int
apfs_rw_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char *buf = kalloc_data(8192, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	size_t used = 0;
	int error;

	lck_mtx_lock(&apfs_rw_list_lock);
	for (struct apfs_rwmount *rm = apfs_rw_mounts; rm != NULL && used < 4000; rm = rm->rm_next) {
		rw_sysctl_appendf(buf, 8192, &used,
		    "%s: xid %llu, %llu free of %llu, %llu commits (%llu ms, longest %llu ms), %llu ops, %llu fsyncs, %llu purged, "
		    "%llu blocks held (%llu dirty)%s%s%s\n", vfs_statfs(rm->rm_mp)->f_mntonname, (unsigned long long)rm->rm_w.xid,
		    (unsigned long long)apfs_w_space(&rm->rm_w), (unsigned long long)rm->rm_w.block_count,
		    (unsigned long long)rm->rm_commits, (unsigned long long)rm->rm_commit_us / 1000,
		    (unsigned long long)rm->rm_commit_us_max / 1000, (unsigned long long)rm->rm_ops,
		    (unsigned long long)rm->rm_fsyncs, (unsigned long long)rm->rm_purged, (unsigned long long)rm->rm_w.nblocks,
		    (unsigned long long)rm->rm_w.ndirty, rm->rm_broken ? ", BROKEN at " : "",
		    rm->rm_broken ? rm->rm_broken_why : "", rm->rm_dirty ? ", changes not committed yet" : "");
		rw_sysctl_appendf(buf, 8192, &used,
		    "  us/count: device reads %llu/%llu, writes %llu/%llu, flushes %llu/%llu; make %llu/%llu, vnode_create %llu/%llu, "
		    "remove %llu/%llu, purge %llu, blockmap %llu/%llu, a write's metadata %llu/%llu, cluster_write %llu, "
		    "push at close %llu/%llu, the lock waited %llu/%llu (shared %llu/%llu), strategy %llu/%llu\n",
		    rm->rm_t_dread, rm->rm_n_dread, rm->rm_t_dwrite, rm->rm_n_dwrite, rm->rm_t_flush, rm->rm_n_flush, rm->rm_t_make,
		    rm->rm_n_make, rm->rm_t_vcreate, rm->rm_n_vcreate, rm->rm_t_remove, rm->rm_n_remove, rm->rm_t_purge, rm->rm_t_map,
		    rm->rm_n_map, rm->rm_t_wmeta, rm->rm_n_wmeta, rm->rm_t_cwrite, rm->rm_t_push, rm->rm_n_push, rm->rm_t_lock,
		    rm->rm_n_lock, rm->rm_t_slock, rm->rm_n_slock, rm->rm_t_strategy, rm->rm_n_strategy);
		rw_sysctl_appendf(buf, 8192, &used, "  the lock held (us: count, all, longest):");
		for (int i = 0; i < HOLD_SITES && rm->rm_hold[i].name != NULL && used < 7800; i++) {
			rw_sysctl_appendf(buf, 8192, &used, " %s %llu/%llu/%llu;", rm->rm_hold[i].name,
			    rm->rm_hold[i].n, rm->rm_hold[i].us, rm->rm_hold[i].max);
		}
		rw_sysctl_appendf(buf, 8192, &used, "\n");
	}
	lck_mtx_unlock(&apfs_rw_list_lock);
	error = SYSCTL_OUT(req, buf, used + 1);
	kfree_data(buf, 8192);
	return error;
}

SYSCTL_PROC(_kern, OID_AUTO, apfs_rw, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, apfs_rw_sysctl, "A",
    "the read-write APFS volumes: transactions, commits, space");
