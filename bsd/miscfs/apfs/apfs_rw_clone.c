/*
 * apfs, read-write: clonefile(2), a file, a symlink or a whole directory tree copied at once. The copy gets blocks of its
 * own (APFS can share them until one side writes; this layer does not), its extended attributes and its owner as asked.
 */

#include "apfs_rw_internal.h"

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
	if ((error = rw_may_change(rm, 0, true)) != 0 || (error = apfs_fs_stat(&rm->rm_v, src->n_id, &st)) != 0) {
		goto out;
	}
	if (src->n_type == VREG && (error = rw_may_change(rm, (st.alloced - st.sparse) / 4096, true)) != 0) {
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

/*
 * The names in the directory ID, into CN->buf (CN->room bytes of it, the caller's to give back whether or not this
 * fails). Memory for them is asked for as what may not be there: with Z_NOFAIL anything over KHEAP_MAX_SIZE (32 KB) is
 * a panic, and a directory's names have no limit. It is made larger until they all fit.
 */
static int
clone_names_read(struct apfs_rwmount *rm, uint64_t id, struct clone_names *cn)
{
	size_t room = 32u << 10;

	for (;;) {
		int error;

		*cn = (struct clone_names){ .buf = kalloc_data(room, Z_WAITOK), .room = room };
		if (cn->buf == NULL) {
			return ENOMEM;
		}
		rw_lock_shared(rm);
		error = apfs_fs_readdir(&rm->rm_v, id, APFS_COOKIE_FIRST, clone_names_cb, cn);
		rw_unlock_shared(rm);
		if (error != 1 || !cn->more) {
			return error == 1 ? 0 : error;
		}
		kfree_data(cn->buf, cn->room);
		cn->buf = NULL;
		room *= 2;
	}
}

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
		struct clone_names cn = { .buf = NULL };

		list = work->next;
		if (error == 0) {
			error = clone_names_read(rm, NODE(work->src)->n_id, &cn);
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
		if (cn.buf != NULL) {
			kfree_data(cn.buf, cn.room);
		}
		vnode_put(work->src);
		vnode_put(work->dst);
		kfree_type(struct clone_dir, work);
	}
	return error;
}

int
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
