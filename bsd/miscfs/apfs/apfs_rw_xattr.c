/*
 * apfs, read-write: a file's extended attributes, got, set, removed and listed through the volume's tree (apfs_fsw.c
 * keeps them, small ones inline and large ones in a data stream of their own), at most APFS_RW_MAX_XATTR bytes each.
 */

#include "apfs_rw_internal.h"

/* ---- extended attributes ---- */

int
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

int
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
	if ((error = rw_may_change(rm, size / 4096 + 1, true)) == 0) {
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

int
apfs_rw_removexattr(struct vnop_removexattr_args *ap)
{
	struct apfs_rwnode *apfs_tnode = NODE(ap->a_vp);
	struct apfs_rwmount *rm = apfs_tnode->n_mount;
	int error;

	if (strcmp(ap->a_name, APFS_SYMLINK_EA_NAME) == 0) {
		return ENOATTR;
	}
	rw_lock(rm);
	if ((error = rw_may_change(rm, 0, false)) == 0) {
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

int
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
			lx.buf = kalloc_data(lx.room, Z_WAITOK);        /* (never Z_NOFAIL: a panic past 32 KB of names) */
			if (lx.buf == NULL) {
				return ENOMEM;
			}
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
