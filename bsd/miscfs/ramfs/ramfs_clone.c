/*
 * ramfs: clonefile(2), a file, a symlink or a whole directory tree copied at once, pages and extended attributes with it.
 */

#include "ramfs.h"

/* ------------------------------------------------------------------------ */
/* clonefile(2)                                                             */

/*
 * clonefile(2): a copy of a file, a symlink or a directory tree, made at once. APFS makes it by sharing the blocks
 * until one side writes; here the pages are copied, which reads the same. FileProvider will not take a volume
 * without it (VOL_CAP_INT_CLONE, see rn_gencount), and with it copyfile(3) and NSFileManager clone rather than
 * read and write a copy byte by byte.
 */

/* DST (nobody else's yet) gets a copy of SRC's pages; a hole stays a hole */
static int
ramfs_copy_pages(struct ramfs_node *src, struct ramfs_node *dst)
{
	struct ramfs_mount *rm = src->rn_mount;
	void *spare = NULL;
	uint64_t size, npages;
	int error = 0;

	lck_mtx_lock(&rm->rm_lock);
	size = src->rn_size;
	npages = (size + PAGE_MASK) / PAGE_SIZE;
	if (npages != 0) {
		/* (may drop the lock: SRC's pages are looked at only below, each time after the lock is taken again) */
		error = ramfs_grow_slots(dst, npages - 1, true);
	}
	for (uint64_t i = 0; error == 0 && i < npages; i++) {
		if (i >= src->rn_nslots || src->rn_pages[i] == NULL) {
			continue;
		}
		if (spare == NULL) {
			lck_mtx_unlock(&rm->rm_lock);
			spare = ramfs_page_alloc(true);
			lck_mtx_lock(&rm->rm_lock);
			if (spare == NULL) {
				error = ENOMEM;
				break;
			}
			if (i >= src->rn_nslots || src->rn_pages[i] == NULL) {
				continue;       /* (the file shrank meanwhile) */
			}
		}
		if (rm->rm_pages >= rm->rm_max_pages) {
			error = ENOSPC;
			break;
		}
		memcpy(spare, src->rn_pages[i], PAGE_SIZE);
		dst->rn_pages[i] = spare;
		spare = NULL;
		dst->rn_nalloc++;
		rm->rm_pages++;
		os_atomic_inc(&ramfs_pages_in_use, relaxed);
	}
	if (error == 0) {
		dst->rn_size = size;
		/* past the end reads as zeros, whatever a mapping left in SRC's last page */
		if ((size & PAGE_MASK) != 0 && dst->rn_pages[npages - 1] != NULL) {
			bzero((char *)dst->rn_pages[npages - 1] + (size & PAGE_MASK), PAGE_SIZE - (size & PAGE_MASK));
		}
	}
	lck_mtx_unlock(&rm->rm_lock);
	if (spare != NULL) {
		ramfs_page_free(spare);
	}
	return error;
}

/* The attributes NODE has, taken from it again, and from what it is charged. The mount lock is held. */
static void
ramfs_drop_xattrs(struct ramfs_node *node)
{
	struct ramfs_xattr *xa;

	while ((xa = TAILQ_FIRST(&node->rn_xattrs)) != NULL) {
		TAILQ_REMOVE(&node->rn_xattrs, xa, rx_link);
		ramfs_xattr_free(xa);
	}
	node->rn_mount->rm_pages -= ramfs_xattr_pages(node->rn_xattr_bytes);
	node->rn_xattr_bytes = 0;
}

static struct ramfs_xattr *
ramfs_xattr_at(struct ramfs_node *node, uint32_t index)
{
	struct ramfs_xattr *xa = TAILQ_FIRST(&node->rn_xattrs);

	while (xa != NULL && index-- > 0) {
		xa = TAILQ_NEXT(xa, rx_link);
	}
	return xa;
}

/*
 * DST (nobody else's yet) gets a copy of SRC's extended attributes. Without WITH_ACL the ACL stays behind: VFS gives
 * the clone its own (the source's with CLONE_ACL, or what the target directory hands down). They are charged to the
 * mount as those set one by one are (ramfs_setxattr): what is taken away later is taken off that. After an error DST
 * is left with what it has got, for ramfs_node_free.
 */
static int
ramfs_copy_xattrs(struct ramfs_node *src, struct ramfs_node *dst, bool with_acl)
{
	struct ramfs_mount *rm = src->rn_mount;
	struct ramfs_xattr *xa, *fresh;
	uint32_t index = 0, tries = 0, gen;
	size_t namelen, size;

	for (;;) {
		lck_mtx_lock(&rm->rm_lock);
		gen = src->rn_xgen;
		xa = ramfs_xattr_at(src, index);
		if (xa == NULL) {
			lck_mtx_unlock(&rm->rm_lock);
			return 0;
		}
		namelen = xa->rx_namelen;
		size = xa->rx_size;
		lck_mtx_unlock(&rm->rm_lock);

		/* allocated without the lock (what waits for memory must not hold up the pager) */
		fresh = kalloc_type(struct ramfs_xattr, Z_WAITOK | Z_ZERO | Z_NOFAIL);
		fresh->rx_name = kalloc_data(namelen + 1, Z_WAITOK | Z_NOFAIL);
		fresh->rx_namelen = namelen;
		fresh->rx_size = size;
		if (size != 0 && (fresh->rx_data = kalloc_data(size, Z_WAITOK)) == NULL) {
			ramfs_xattr_free(fresh);
			return ENOMEM;
		}

		lck_mtx_lock(&rm->rm_lock);
		if (src->rn_xgen != gen) {
			/* changed meanwhile: from the start again */
			ramfs_drop_xattrs(dst);
			lck_mtx_unlock(&rm->rm_lock);
			ramfs_xattr_free(fresh);
			index = 0;
			if (++tries > 64) {
				return EAGAIN;
			}
			continue;
		}
		xa = ramfs_xattr_at(src, index);
		memcpy(fresh->rx_name, xa->rx_name, namelen + 1);
		if (size != 0) {
			memcpy(fresh->rx_data, xa->rx_data, size);
		}
		index++;
		if (with_acl || strcmp(fresh->rx_name, KAUTH_FILESEC_XATTR) != 0) {
			const uint64_t had = ramfs_xattr_pages(dst->rn_xattr_bytes);
			const uint64_t need = ramfs_xattr_pages(dst->rn_xattr_bytes + namelen + size);

			if (need > had && rm->rm_pages + (need - had) > rm->rm_max_pages) {
				lck_mtx_unlock(&rm->rm_lock);
				ramfs_xattr_free(fresh);
				return ENOSPC;
			}
			TAILQ_INSERT_TAIL(&dst->rn_xattrs, fresh, rx_link);
			dst->rn_xattr_bytes += namelen + size;
			rm->rm_pages += need - had;
			fresh = NULL;
		}
		lck_mtx_unlock(&rm->rm_lock);
		if (fresh != NULL) {
			ramfs_xattr_free(fresh);
		}
	}
}

/*
 * A clone of SVP named CNP in DVP: a new node with the source's contents (its pages, a symlink's target), extended
 * attributes, times and class, and the owner, mode and flags VAP gives it. A clone is a new document: no document ID,
 * not tracked. Without the owner copied (VNODE_CLONEFILE_NOOWNERCOPY) a file loses its set-ID bits, as clonefile(2)
 * has it.
 */
static int
ramfs_clone_node(vnode_t svp, vnode_t dvp, struct componentname *cnp, struct vnode_attr *vap, uint32_t flags,
    bool with_acl, vnode_t *vpp)
{
	struct ramfs_node *src = RAMFS_NODE(svp);
	struct ramfs_mount *rm = src->rn_mount;
	struct ramfs_node *node;
	int error = 0;

	if (cnp->cn_namelen > RAMFS_MAX_NAME) {
		return ENAMETOOLONG;
	}
	if (src->rn_type == VREG) {
		ramfs_sync_mapping(svp, src);
	}
	node = ramfs_node_alloc(rm, src->rn_type, vap);
	if (src->rn_type == VLNK) {
		/* a symlink's target never changes, and the vnode keeps the node */
		node->rn_size = src->rn_size;
		node->rn_target = kalloc_data(node->rn_size + 1, Z_WAITOK | Z_NOFAIL);
		memcpy(node->rn_target, src->rn_target, node->rn_size + 1);
	}

	lck_mtx_lock(&rm->rm_lock);
	node->rn_dpclass = src->rn_dpclass;
	node->rn_btime = src->rn_btime;
	node->rn_mtime = src->rn_mtime;
	node->rn_atime = src->rn_atime;
	lck_mtx_unlock(&rm->rm_lock);
	node->rn_bsdflags &= ~UF_TRACKED;
	if ((flags & VNODE_CLONEFILE_NOOWNERCOPY) && node->rn_type == VREG) {
		node->rn_mode &= ~(S_ISUID | S_ISGID);
	}

	if (src->rn_type == VREG) {
		error = ramfs_copy_pages(src, node);
	}
	if (error == 0) {
		error = ramfs_copy_xattrs(src, node, with_acl);
	}
	if (error) {
		lck_mtx_lock(&rm->rm_lock);
		rm->rm_nodes++;         /* (what ramfs_node_free takes off) */
		ramfs_node_free(node);
		lck_mtx_unlock(&rm->rm_lock);
		return error;
	}
	return ramfs_insert(dvp, node, cnp, vpp);
}

/*
 * The names in DIR, each with its terminator, one after another: *COUNTP of them in *SIZEP bytes at *NAMESP (NULL for
 * none). A directory has as many as it has: past KHEAP_MAX_SIZE (32 KB, some 1500 names) memory asked for with Z_NOFAIL
 * is a panic, so there may be none, and that is ENOMEM.
 */
static int
ramfs_dir_names(struct ramfs_node *dir, char **namesp, uint32_t *countp, size_t *sizep)
{
	struct ramfs_mount *rm = dir->rn_mount;
	struct ramfs_dirent *de;
	size_t want, have = 0;
	char *buf = NULL;

	for (;;) {
		lck_mtx_lock(&rm->rm_lock);
		want = 0;
		TAILQ_FOREACH(de, &dir->rn_entries, rd_link) {
			want += de->rd_namelen + 1;
		}
		if (buf != NULL && want <= have) {
			char *at = buf;
			uint32_t count = 0;

			TAILQ_FOREACH(de, &dir->rn_entries, rd_link) {
				memcpy(at, de->rd_name, de->rd_namelen + 1);
				at += de->rd_namelen + 1;
				count++;
			}
			lck_mtx_unlock(&rm->rm_lock);
			*namesp = buf;
			*countp = count;
			*sizep = have;
			return 0;
		}
		lck_mtx_unlock(&rm->rm_lock);
		if (buf != NULL) {
			kfree_data(buf, have);
			buf = NULL;
		}
		if (want == 0) {
			*namesp = NULL;
			*countp = 0;
			*sizep = 0;
			return 0;
		}
		have = want + 256;      /* (room for a few more made meanwhile) */
		buf = kalloc_data(have, Z_WAITOK);
		if (buf == NULL) {
			return ENOMEM;
		}
	}
}

struct ramfs_clone_dir {
	struct ramfs_clone_dir *next;
	vnode_t src, dst;               /* a directory and its clone, an iocount on each */
};

/*
 * What is in the directory SVP, cloned into its new clone DVP, and so on down, a directory at a time from a list (no
 * recursion: the kernel stack is small and a tree can be deep). Each item is cloned as it is, its ACL with it.
 * Ownership as for the top (TOP): the source's, or with VNODE_CLONEFILE_NOOWNERCOPY the top clone's.
 */
static int
ramfs_clone_tree(vnode_t svp, vnode_t dvp, struct ramfs_node *top, uint32_t flags)
{
	struct ramfs_mount *rm = top->rn_mount;
	struct ramfs_clone_dir *list, *work;
	int error = 0;

	list = kalloc_type(struct ramfs_clone_dir, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	list->src = svp;
	list->dst = dvp;
	vnode_get(svp);
	vnode_get(dvp);

	while ((work = list) != NULL) {
		struct ramfs_node *sdir = RAMFS_NODE(work->src);
		uint32_t count = 0;
		size_t size = 0;
		char *names = NULL, *name;

		if (error == 0) {
			error = ramfs_dir_names(sdir, &names, &count, &size);
		}
		name = names;
		list = work->next;
		for (uint32_t i = 0; i < count && error == 0; i++, name += strlen(name) + 1) {
			struct componentname cn;
			struct vnode_attr va;
			struct ramfs_node *child;
			vnode_t cvp = NULLVP, nvp = NULLVP;

			bzero(&cn, sizeof(cn));
			cn.cn_nameiop = CREATE;
			cn.cn_flags = ISLASTCN;
			cn.cn_pnbuf = name;
			cn.cn_pnlen = (int)strlen(name) + 1;
			cn.cn_nameptr = name;
			cn.cn_namelen = (int)strlen(name);

			do {
				struct ramfs_dirent *de;

				lck_mtx_lock(&rm->rm_lock);
				de = ramfs_dir_find(sdir, name, (size_t)cn.cn_namelen);
				if (de == NULL) {
					lck_mtx_unlock(&rm->rm_lock);
					error = ENOENT;
					break;
				}
				error = ramfs_vget_locked(rm, de->rd_node, work->src, &cn, &cvp);
			} while (error == EAGAIN);
			if (error == ENOENT) {
				error = 0;      /* gone meanwhile */
				continue;
			}
			if (error) {
				break;
			}

			child = RAMFS_NODE(cvp);
			VATTR_INIT(&va);
			lck_mtx_lock(&rm->rm_lock);
			VATTR_SET(&va, va_mode, (mode_t)child->rn_mode);
			VATTR_SET(&va, va_flags, child->rn_bsdflags & ~(UF_DATAVAULT | SF_RESTRICTED));
			if (flags & VNODE_CLONEFILE_NOOWNERCOPY) {
				VATTR_SET(&va, va_uid, top->rn_uid);
				VATTR_SET(&va, va_gid, top->rn_gid);
			} else {
				VATTR_SET(&va, va_uid, child->rn_uid);
				VATTR_SET(&va, va_gid, child->rn_gid);
			}
			lck_mtx_unlock(&rm->rm_lock);

			if (child->rn_type == VREG || child->rn_type == VLNK || child->rn_type == VDIR) {
				error = ramfs_clone_node(cvp, work->dst, &cn, &va, flags, true, &nvp);
			} else {
				/* a device node, a FIFO, a socket: nothing in it to copy */
				error = ramfs_make(work->dst, &nvp, &cn, &va, child->rn_type, NULL);
			}
			if (error == 0 && child->rn_type == VDIR) {
				struct ramfs_clone_dir *sub = kalloc_type(struct ramfs_clone_dir, Z_WAITOK | Z_ZERO | Z_NOFAIL);

				sub->src = cvp;         /* (the iocounts go with it) */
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
		if (names != NULL) {
			kfree_data(names, size);
		}
		vnode_put(work->src);
		vnode_put(work->dst);
		kfree_type(struct ramfs_clone_dir, work);
	}
	return error;
}

int
ramfs_clonefile(struct vnop_clonefile_args *ap)
{
	vnode_t fvp = ap->a_fvp, dvp = ap->a_dvp;
	struct ramfs_node *src = RAMFS_NODE(fvp);
	struct ramfs_node *dir = RAMFS_NODE(dvp);
	struct ramfs_mount *rm = src->rn_mount;
	int error = 0;

	if (ap->a_flags & ~VNODE_CLONEFILE_NOOWNERCOPY) {
		return ENOTSUP;
	}
	if (src->rn_type != VREG && src->rn_type != VLNK && src->rn_type != VDIR) {
		return ENOTSUP;
	}
	if (src->rn_type == VDIR) {
		/* not into itself or below itself: the clone would go on cloning itself */
		lck_mtx_lock(&rm->rm_lock);
		for (struct ramfs_node *up = dir; up != NULL; up = (up == rm->rm_root) ? NULL : up->rn_parent) {
			if (up == src) {
				error = EINVAL;
				break;
			}
		}
		lck_mtx_unlock(&rm->rm_lock);
		if (error) {
			return error;
		}
	}
	error = ramfs_clone_node(fvp, dvp, ap->a_cnp, ap->a_vap, ap->a_flags, false, ap->a_vpp);
	if (error || src->rn_type != VDIR) {
		return error;
	}
	/*
	 * The tree under it. Its clone is there to see while it is made, and what was cloned before a failure (out of
	 * space) stays, as after a cp -R that ran out: the error is told all the same.
	 */
	error = ramfs_clone_tree(fvp, *ap->a_vpp, RAMFS_NODE(*ap->a_vpp), ap->a_flags);
	if (error) {
		vnode_put(*ap->a_vpp);
		*ap->a_vpp = NULLVP;
	}
	return error;
}
