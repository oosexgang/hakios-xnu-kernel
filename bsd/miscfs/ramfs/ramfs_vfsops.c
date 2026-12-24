/*
 * ramfs: the filesystem's operations (struct vfsops): mounting a new, empty tree with its size limit, unmounting it
 * and freeing every node, the root, a node by its number, the filesystem's attributes for statfs and getattrlist.
 */

#include "ramfs.h"

/* ------------------------------------------------------------------------ */
/* Mount operations                                                         */

/* mount(2) with no arguments: an empty filesystem appears. */
static int
ramfs_mount(mount_t mp, __unused vnode_t devvp, __unused user_addr_t data, __unused vfs_context_t ctx)
{
	struct ramfs_mount *rm;
	struct vfsstatfs *sp;

	if (vfs_isupdate(mp)) {
		return 0;
	}
	rm = kalloc_type(struct ramfs_mount, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	rm->rm_names = kalloc_type(struct ramfs_dirent *, RAMFS_NAMES_SIZE, Z_WAITOK | Z_ZERO);
	if (rm->rm_names == NULL) {
		kfree_type(struct ramfs_mount, rm);
		return ENOMEM;
	}
	lck_mtx_init(&rm->rm_lock, &ramfs_lck_grp, LCK_ATTR_NULL);
	rm->rm_mp = mp;
	rm->rm_next_ino = RAMFS_ROOT_INO + 1;
	{
		struct timespec now;

		nanotime(&now);
		rm->rm_mount_time = rm->rm_last_mtime = (uint32_t)now.tv_sec;
	}
	/*
	 * A runaway writer must not be able to take the whole machine: half of memory at most (pages are taken
	 * only as files are written). A quarter was too little once /private/var was kept between boots
	 * (var_store): its 580 MB left some 470 MB of 1 GB free, and Camera.app said "iPhone Storage Full"
	 * and would not capture.
	 */
	rm->rm_max_pages = (max_mem / 2) / PAGE_SIZE;

	rm->rm_hash = kalloc_type(struct ramfs_node *, RAMFS_HASH_SIZE, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	rm->rm_root = ramfs_node_alloc(rm, VDIR, NULL);
	rm->rm_root->rn_ino = RAMFS_ROOT_INO;
	ramfs_hash_insert(rm, rm->rm_root);
	rm->rm_root->rn_nlink = 2;
	rm->rm_root->rn_parent = rm->rm_root;
	rm->rm_nodes = 1;

	vfs_setfsprivate(mp, rm);
	vfs_setlocklocal(mp);
	/* ACLs and owner UUIDs: VFS keeps them in an extended attribute of the file */
	vfs_setextendedsecurity(mp);
	vfs_getnewfsid(mp);

	sp = vfs_statfs(mp);
	sp->f_bsize = PAGE_SIZE;
	sp->f_iosize = PAGE_SIZE;
	sp->f_blocks = rm->rm_max_pages;
	sp->f_bfree = sp->f_bavail = rm->rm_max_pages;
	sp->f_bused = 0;
	/* there is no table of nodes to run out of; report as many as there could be pages */
	sp->f_files = rm->rm_max_pages;
	sp->f_ffree = rm->rm_max_pages - 1;
	strlcpy(sp->f_mntfromname, "ramfs", sizeof(sp->f_mntfromname));
	return 0;
}

/*
 * Free all that is below the directory TOP; every vnode is gone, so nothing else can be looking. By the directories'
 * parents, not by calling itself: directories may lie thousands deep (mkdirat() needs no path), and the kernel's stack
 * is 16 KB.
 */
static void
ramfs_free_tree(struct ramfs_node *top)
{
	struct ramfs_node *dir = top;

	for (;;) {
		struct ramfs_dirent *de = TAILQ_FIRST(&dir->rn_entries);
		struct ramfs_node *node;

		if (de == NULL) {
			if (dir == top) {
				return;
			}
			node = dir;             /* emptied: it goes, and its parent's next */
			dir = node->rn_parent;
			ramfs_node_free(node);
			continue;
		}
		node = de->rd_node;
		TAILQ_REMOVE(&dir->rn_entries, de, rd_link);
		ramfs_dirent_free(de);
		if (node->rn_type == VDIR) {
			dir = node;
		} else if (--node->rn_nlink == 0) {
			ramfs_node_free(node);
		}
	}
}

static int
ramfs_unmount(mount_t mp, int mntflags, __unused vfs_context_t ctx)
{
	struct ramfs_mount *rm = RAMFS_MP(mp);
	int error = vflush(mp, NULLVP, (mntflags & MNT_FORCE) ? FORCECLOSE : 0);

	if (error) {
		return error;
	}
	lck_mtx_lock(&rm->rm_lock);
	ramfs_free_tree(rm->rm_root);
	ramfs_node_free(rm->rm_root);
	lck_mtx_unlock(&rm->rm_lock);

	vfs_setfsprivate(mp, NULL);
	lck_mtx_destroy(&rm->rm_lock, &ramfs_lck_grp);
	kfree_type(struct ramfs_node *, RAMFS_HASH_SIZE, rm->rm_hash);
	kfree_type(struct ramfs_dirent *, RAMFS_NAMES_SIZE, rm->rm_names);
	kfree_type(struct ramfs_mount, rm);
	return 0;
}

static int
ramfs_root(mount_t mp, vnode_t *vpp, __unused vfs_context_t ctx)
{
	struct ramfs_mount *rm = RAMFS_MP(mp);
	int error;

	do {
		lck_mtx_lock(&rm->rm_lock);
		error = ramfs_vget_locked(rm, rm->rm_root, NULLVP, NULL, vpp);
	} while (error == EAGAIN);
	return error;
}

/* A node by its number (fsgetpath, and whoever else asks by file ID): see ramfs_hash_insert(). */
static int
ramfs_vfs_vget(mount_t mp, ino64_t ino, vnode_t *vpp, __unused vfs_context_t ctx)
{
	struct ramfs_mount *rm = RAMFS_MP(mp);
	int error;

	do {
		struct ramfs_node *node;

		lck_mtx_lock(&rm->rm_lock);
		for (node = rm->rm_hash[ino & (RAMFS_HASH_SIZE - 1)]; node != NULL && node->rn_ino != ino;
		    node = node->rn_hnext) {
		}
		if (node == NULL || node->rn_nlink == 0) {
			lck_mtx_unlock(&rm->rm_lock);
			return ENOENT;
		}
		error = ramfs_vget_locked(rm, node, NULLVP, NULL, vpp);
	} while (error == EAGAIN);
	return error;
}

static int
ramfs_vfs_getattr(mount_t mp, struct vfs_attr *fsap, __unused vfs_context_t ctx)
{
	struct ramfs_mount *rm = RAMFS_MP(mp);
	uint64_t used, nodes;

	lck_mtx_lock(&rm->rm_lock);
	used = rm->rm_pages;
	nodes = rm->rm_nodes;
	lck_mtx_unlock(&rm->rm_lock);

	VFSATTR_RETURN(fsap, f_objcount, nodes);
	VFSATTR_RETURN(fsap, f_bsize, PAGE_SIZE);
	VFSATTR_RETURN(fsap, f_iosize, PAGE_SIZE);
	VFSATTR_RETURN(fsap, f_blocks, rm->rm_max_pages);
	VFSATTR_RETURN(fsap, f_bfree, rm->rm_max_pages - MIN(used, rm->rm_max_pages));
	VFSATTR_RETURN(fsap, f_bavail, rm->rm_max_pages - MIN(used, rm->rm_max_pages));
	VFSATTR_RETURN(fsap, f_bused, used);
	VFSATTR_RETURN(fsap, f_files, rm->rm_max_pages);
	VFSATTR_RETURN(fsap, f_ffree, rm->rm_max_pages - MIN(nodes, rm->rm_max_pages));

	if (VFSATTR_IS_ACTIVE(fsap, f_capabilities)) {
		vol_capabilities_attr_t *cap = &fsap->f_capabilities;

		bzero(cap, sizeof(*cap));
		cap->capabilities[VOL_CAPABILITIES_FORMAT] =
		    VOL_CAP_FMT_SYMBOLICLINKS |
		    VOL_CAP_FMT_HARDLINKS |
		    VOL_CAP_FMT_SPARSE_FILES |
		    VOL_CAP_FMT_CASE_SENSITIVE |
		    VOL_CAP_FMT_CASE_PRESERVING |
		    VOL_CAP_FMT_FAST_STATFS |
		    VOL_CAP_FMT_2TB_FILESIZE |
		    /*
		     * A file keeps its number for as long as it exists (the life of the mount, a boot), a node is
		     * found by it (vfs_vget) and a path made from it (fsgetpath): LaunchServices keeps an
		     * application by number, and takes none from a volume that does not say so -- everything a
		     * package installed under the prefix was "Unable to register", with nothing tried on its files.
		     */
		    VOL_CAP_FMT_PERSISTENTOBJECTIDS |
		    VOL_CAP_FMT_PATH_FROM_ID |
		    VOL_CAP_FMT_DOCUMENT_ID |
		    VOL_CAP_FMT_WRITE_GENERATION_COUNT;
		cap->capabilities[VOL_CAPABILITIES_INTERFACES] =
		    VOL_CAP_INT_ADVLOCK |
		    VOL_CAP_INT_FLOCK |
		    VOL_CAP_INT_EXTENDED_SECURITY |
		    VOL_CAP_INT_EXTENDED_ATTR |
		    VOL_CAP_INT_RENAME_SWAP |
		    VOL_CAP_INT_RENAME_EXCL |
		    VOL_CAP_INT_CLONE;
		cap->valid[VOL_CAPABILITIES_FORMAT] =
		    VOL_CAP_FMT_PERSISTENTOBJECTIDS |
		    VOL_CAP_FMT_SYMBOLICLINKS |
		    VOL_CAP_FMT_HARDLINKS |
		    VOL_CAP_FMT_JOURNAL |
		    VOL_CAP_FMT_JOURNAL_ACTIVE |
		    VOL_CAP_FMT_NO_ROOT_TIMES |
		    VOL_CAP_FMT_SPARSE_FILES |
		    VOL_CAP_FMT_ZERO_RUNS |
		    VOL_CAP_FMT_CASE_SENSITIVE |
		    VOL_CAP_FMT_CASE_PRESERVING |
		    VOL_CAP_FMT_FAST_STATFS |
		    VOL_CAP_FMT_2TB_FILESIZE |
		    VOL_CAP_FMT_OPENDENYMODES |
		    VOL_CAP_FMT_HIDDEN_FILES |
		    VOL_CAP_FMT_PATH_FROM_ID |
		    VOL_CAP_FMT_DOCUMENT_ID |
		    VOL_CAP_FMT_WRITE_GENERATION_COUNT;
		cap->valid[VOL_CAPABILITIES_INTERFACES] =
		    VOL_CAP_INT_SEARCHFS |
		    VOL_CAP_INT_ATTRLIST |
		    VOL_CAP_INT_NFSEXPORT |
		    VOL_CAP_INT_READDIRATTR |
		    VOL_CAP_INT_EXCHANGEDATA |
		    VOL_CAP_INT_COPYFILE |
		    VOL_CAP_INT_ALLOCATE |
		    VOL_CAP_INT_VOL_RENAME |
		    VOL_CAP_INT_ADVLOCK |
		    VOL_CAP_INT_FLOCK |
		    VOL_CAP_INT_EXTENDED_SECURITY |
		    VOL_CAP_INT_USERACCESS |
		    VOL_CAP_INT_MANLOCK |
		    VOL_CAP_INT_EXTENDED_ATTR |
		    VOL_CAP_INT_NAMEDSTREAMS |
		    VOL_CAP_INT_RENAME_SWAP |
		    VOL_CAP_INT_RENAME_EXCL |
		    VOL_CAP_INT_CLONE;
		VFSATTR_SET_SUPPORTED(fsap, f_capabilities);
	}
	/*
	 * The rest of what getattrlist(2) may be asked about a volume. Unless the caller also asks
	 * which attributes came back, one that the filesystem leaves out fails the whole call with
	 * EINVAL, and callers take that badly: CacheDelete then hands assetsd a nil volume, which
	 * ends in an uncaught exception.
	 */
	VFSATTR_RETURN(fsap, f_filecount, nodes);
	VFSATTR_RETURN(fsap, f_dircount, 0);
	VFSATTR_RETURN(fsap, f_maxobjcount, rm->rm_max_pages);
	VFSATTR_RETURN(fsap, f_owner, 0);
	VFSATTR_RETURN(fsap, f_fssubtype, 0);
	VFSATTR_RETURN(fsap, f_signature, 0x4244);              /* 'BD', what the VFS layer defaults to */
	VFSATTR_RETURN(fsap, f_carbon_fsid, 0);
	VFSATTR_RETURN(fsap, f_quota, 0);
	VFSATTR_RETURN(fsap, f_reserved, 0);
	if (VFSATTR_IS_ACTIVE(fsap, f_fsid)) {
		fsap->f_fsid = vfs_statfs(mp)->f_fsid;
		VFSATTR_SET_SUPPORTED(fsap, f_fsid);
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_create_time) || VFSATTR_IS_ACTIVE(fsap, f_modify_time) ||
	    VFSATTR_IS_ACTIVE(fsap, f_access_time) || VFSATTR_IS_ACTIVE(fsap, f_backup_time)) {
		struct timeval boot;
		struct timespec since = { .tv_sec = 0, .tv_nsec = 0 };

		/* nothing here is older than this boot */
		boottime_timeval(&boot);
		since.tv_sec = boot.tv_sec;
		VFSATTR_RETURN(fsap, f_create_time, since);
		VFSATTR_RETURN(fsap, f_modify_time, since);
		VFSATTR_RETURN(fsap, f_access_time, since);
		since.tv_sec = 0;
		VFSATTR_RETURN(fsap, f_backup_time, since);
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_uuid)) {
		/* the same at every boot as long as the mounts are made in the same order: programs key caches by it */
		static const uuid_t base = { 'r', 'e', 'd', 'w', 'o', 'o', 0x50, 'd', 0x80, 'R', 0, 0, 0, 0, 0, 0 };
		fsid_t fsid = vfs_statfs(mp)->f_fsid;

		memcpy(fsap->f_uuid, base, sizeof(uuid_t));
		memcpy(&fsap->f_uuid[10], &fsid.val[0], 4);
		fsap->f_uuid[14] = (uint8_t)fsid.val[1];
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
		strlcpy(fsap->f_vol_name, "ramfs", MAXPATHLEN);
		VFSATTR_SET_SUPPORTED(fsap, f_vol_name);
	}
	return 0;
}

/*
 * "On My iPhone" in Files: fileproviderd keeps its library only on a volume it takes for APFS -- local, writable and
 * of the type name "apfs" (-[FPDVolume isEligibleForFPFS:]); on any other it says "Non-eligible device ... non-apfs",
 * skips it, and the local domain is never made, so Files shows no "On My iPhone" at all. /private/var is this memory
 * filesystem, local and writable but named "ramfs". So to fileproviderd, and to nobody else, it is named "apfs":
 * statfs(2), getfsstat(2) and getattrlist(2) take the name from here (bsd/vfs/vfs_subr.c,
 * vfs_getfstypenameref_locked), while the kernel's own checks read f_fstypename and still see "ramfs" -- the APFS
 * driver never takes this volume for one of its own -- and every other program sees "ramfs" too, so none of the
 * daemons that do something else on APFS (cloning, snapshots, purgeable space) is sent down that way. What APFS alone
 * does, fileproviderd is refused cleanly (ramfs_ioctl() above, VNOP_CLONEFILE not implemented: ENOTSUP).
 * After the OnePlus Nord 2 port of iOS (frxncyyy/ios-denniz, the idea of its piece 0734), which found the check and
 * named its root volume "apfs" to every program once fileproviderd had started.
 *
 * Boot-arg var_apfs=0: /private/var is "ramfs" to fileproviderd as well, and Files has no "On My iPhone".
 */
static TUNABLE(uint32_t, ramfs_var_apfs, "var_apfs", 1);
static char ramfs_apfs_name[] = "apfs";
static bool ramfs_apfs_said;            /* (under the mount's lock, as the one mount it is said of) */
extern struct vfsops ramfs_vfsops;

/* (called by vfs_getfstypenameref_locked() with the mount's spin lock held: nothing here waits) */
char *ramfs_fstypename_shown(mount_t mp, char *name);

char *
ramfs_fstypename_shown(mount_t mp, char *name)
{
	proc_t p = current_proc();

	if (!ramfs_var_apfs || mp->mnt_op != &ramfs_vfsops || p == PROC_NULL ||
	    strcmp(mp->mnt_vfsstat.f_mntonname, "/private/var") != 0 || strcmp(proc_best_name(p), "fileproviderd") != 0) {
		return name;
	}
	if (!ramfs_apfs_said) {
		ramfs_apfs_said = true;
		printf("ramfs: /private/var named \"apfs\" to %s[%d], for \"On My iPhone\" (var_apfs=0: not)\n",
		    proc_best_name(p), proc_getpid(p));
	}
	return ramfs_apfs_name;
}

static int
ramfs_sync(__unused mount_t mp, __unused int waitfor, __unused vfs_context_t ctx)
{
	return 0;
}

static int
ramfs_init(__unused struct vfsconf *vfsc)
{
	return 0;
}

struct vfsops ramfs_vfsops = {
	.vfs_mount = ramfs_mount,
	.vfs_unmount = ramfs_unmount,
	.vfs_root = ramfs_root,
	.vfs_vget = ramfs_vfs_vget,
	.vfs_getattr = ramfs_vfs_getattr,
	.vfs_sync = ramfs_sync,
	.vfs_init = ramfs_init,
};
