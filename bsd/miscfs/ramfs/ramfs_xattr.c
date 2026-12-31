/*
 * ramfs: a node's extended attributes, kept with it in memory (a list of name and value, rn_xattrs) and charged to the
 * mount's pages, at most RAMFS_MAX_XATTR bytes of them a node.
 */

#include "ramfs.h"

/* ------------------------------------------------------------------------ */
/* Extended attributes                                                      */

static struct ramfs_xattr *
ramfs_xattr_find(struct ramfs_node *node, const char *name)
{
	struct ramfs_xattr *xa;
	size_t len = strlen(name);

	TAILQ_FOREACH(xa, &node->rn_xattrs, rx_link) {
		if (xa->rx_namelen == len && memcmp(xa->rx_name, name, len) == 0) {
			return xa;
		}
	}
	return NULL;
}

int
ramfs_getxattr(struct vnop_getxattr_args *ap)
{
	struct ramfs_node *node = RAMFS_NODE(ap->a_vp);
	struct ramfs_mount *rm = node->rn_mount;
	struct ramfs_xattr *xa;
	void *copy = NULL;
	size_t size = 0, room = 0;
	int error = 0;

	/*
	 * Copied out after the lock is dropped: the attribute may be replaced meanwhile. The copy's memory is asked for
	 * without the lock too, waiting: what does not wait is never given more than KHEAP_MAX_SIZE (32 KB), and an
	 * attribute may be 16 MB. It is looked for again after that, and may have grown.
	 */
	for (;;) {
		lck_mtx_lock(&rm->rm_lock);
		xa = ramfs_xattr_find(node, ap->a_name);
		if (xa == NULL) {
			error = ENOATTR;
			break;
		}
		size = xa->rx_size;
		if (ap->a_uio == NULL || size == 0) {
			break;
		}
		if ((size_t)uio_resid(ap->a_uio) < size) {
			error = ERANGE;
			break;
		}
		if (size <= room) {
			memcpy(copy, xa->rx_data, size);
			break;
		}
		lck_mtx_unlock(&rm->rm_lock);
		if (copy != NULL) {
			kfree_data(copy, room);
		}
		room = size;
		copy = kalloc_data(room, Z_WAITOK);
		if (copy == NULL) {
			return ENOMEM;
		}
	}
	lck_mtx_unlock(&rm->rm_lock);

	if (!error) {
		if (ap->a_uio == NULL) {
			*ap->a_size = size;
		} else if (size != 0) {
			error = uiomove(copy, (int)size, ap->a_uio);
		}
	}
	if (copy != NULL) {
		kfree_data(copy, room);
	}
	return error;
}

int
ramfs_setxattr(struct vnop_setxattr_args *ap)
{
	struct ramfs_node *node = RAMFS_NODE(ap->a_vp);
	struct ramfs_mount *rm = node->rn_mount;
	struct ramfs_xattr *xa, *fresh, *old = NULL;
	size_t size = (size_t)uio_resid(ap->a_uio);
	size_t namelen = strlen(ap->a_name);
	void *data = NULL;
	int error = 0;

	if (size > RAMFS_MAX_XATTR || namelen > XATTR_MAXNAMELEN) {
		return E2BIG;
	}
	if (size != 0) {
		data = kalloc_data(size, Z_WAITOK);
		if (data == NULL) {
			return ENOMEM;
		}
		error = uiomove(data, (int)size, ap->a_uio);
		if (error) {
			kfree_data(data, size);
			return error;
		}
	}
	fresh = kalloc_type(struct ramfs_xattr, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	fresh->rx_name = kalloc_data(namelen + 1, Z_WAITOK | Z_NOFAIL);
	memcpy(fresh->rx_name, ap->a_name, namelen + 1);
	fresh->rx_namelen = namelen;
	fresh->rx_data = data;
	fresh->rx_size = size;

	lck_mtx_lock(&rm->rm_lock);
	xa = ramfs_xattr_find(node, ap->a_name);
	if (xa != NULL && (ap->a_options & XATTR_CREATE)) {
		error = EEXIST;
	} else if (xa == NULL && (ap->a_options & XATTR_REPLACE)) {
		error = ENOATTR;
	} else {
		/* what the node's attributes come to with this one in place of the one it replaces */
		size_t bytes = node->rn_xattr_bytes - (xa != NULL ? xa->rx_namelen + xa->rx_size : 0) + namelen + size;
		uint64_t had = ramfs_xattr_pages(node->rn_xattr_bytes), need = ramfs_xattr_pages(bytes);

		/* a cap on each node as well as the mount's room: one file may not hold any number of large attributes */
		if (bytes > RAMFS_MAX_XATTR) {
			error = E2BIG;
		} else if (need > had && rm->rm_pages + (need - had) > rm->rm_max_pages) {
			error = ENOSPC;
		} else {
			if (xa != NULL) {
				TAILQ_REMOVE(&node->rn_xattrs, xa, rx_link);
				old = xa;
			}
			TAILQ_INSERT_TAIL(&node->rn_xattrs, fresh, rx_link);
			fresh = NULL;
			node->rn_xattr_bytes = bytes;
			rm->rm_pages = rm->rm_pages - had + need;
			node->rn_xgen++;
			ramfs_touch(node, false);
		}
	}
	lck_mtx_unlock(&rm->rm_lock);

	if (fresh != NULL) {
		ramfs_xattr_free(fresh);
	}
	if (old != NULL) {
		ramfs_xattr_free(old);
	}
	return error;
}

int
ramfs_removexattr(struct vnop_removexattr_args *ap)
{
	struct ramfs_node *node = RAMFS_NODE(ap->a_vp);
	struct ramfs_mount *rm = node->rn_mount;
	struct ramfs_xattr *xa;

	lck_mtx_lock(&rm->rm_lock);
	xa = ramfs_xattr_find(node, ap->a_name);
	if (xa != NULL) {
		uint64_t had = ramfs_xattr_pages(node->rn_xattr_bytes);

		TAILQ_REMOVE(&node->rn_xattrs, xa, rx_link);
		node->rn_xattr_bytes -= xa->rx_namelen + xa->rx_size;
		rm->rm_pages -= had - ramfs_xattr_pages(node->rn_xattr_bytes);
		node->rn_xgen++;
		ramfs_touch(node, false);
	}
	lck_mtx_unlock(&rm->rm_lock);

	if (xa == NULL) {
		return ENOATTR;
	}
	ramfs_xattr_free(xa);
	return 0;
}

/* The names, each with its terminator, one after another (their copy made as a value's is, above). */
int
ramfs_listxattr(struct vnop_listxattr_args *ap)
{
	struct ramfs_node *node = RAMFS_NODE(ap->a_vp);
	struct ramfs_mount *rm = node->rn_mount;
	struct ramfs_xattr *xa;
	char *copy = NULL;
	size_t needed, room = 0;
	int error = 0;

	for (;;) {
		lck_mtx_lock(&rm->rm_lock);
		needed = 0;
		TAILQ_FOREACH(xa, &node->rn_xattrs, rx_link) {
			needed += xa->rx_namelen + 1;
		}
		if (ap->a_uio == NULL || needed == 0) {
			break;
		}
		if ((size_t)uio_resid(ap->a_uio) < needed) {
			error = ERANGE;
			break;
		}
		if (needed <= room) {
			size_t at = 0;

			TAILQ_FOREACH(xa, &node->rn_xattrs, rx_link) {
				memcpy(copy + at, xa->rx_name, xa->rx_namelen + 1);
				at += xa->rx_namelen + 1;
			}
			break;
		}
		lck_mtx_unlock(&rm->rm_lock);
		if (copy != NULL) {
			kfree_data(copy, room);
		}
		room = needed;
		copy = kalloc_data(room, Z_WAITOK);
		if (copy == NULL) {
			return ENOMEM;
		}
	}
	lck_mtx_unlock(&rm->rm_lock);

	if (!error) {
		if (ap->a_uio == NULL) {
			*ap->a_size = needed;
		} else if (needed != 0) {
			error = uiomove(copy, (int)needed, ap->a_uio);
		}
	}
	if (copy != NULL) {
		kfree_data(copy, room);
	}
	return error;
}
