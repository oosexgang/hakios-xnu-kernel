/*
 * ramfs's structures, shared by its files (bsd/miscfs/ramfs/ramfs.c says how the filesystem works): a node and a mount,
 * a directory's entries and a node's extended attributes, and the limits on them.
 */
#ifndef _MISCFS_RAMFS_RAMFS_H
#define _MISCFS_RAMFS_RAMFS_H

#include <kern/assert.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <sys/attr.h>
#include <sys/board/vm.h>
#include <sys/content_protection.h>
#include <sys/dirent.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/fsctl.h>
#include <sys/kauth.h>
#include <sys/mount_internal.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <sys/ubc.h>
#include <sys/uio.h>
#include <sys/unistd.h>
#include <sys/vnode_internal.h>
#include <sys/xattr.h>
#include <uuid/uuid.h>
#include <vfs/vfs_support.h>
#include <miscfs/fifofs/fifo.h>          /* (after sys/vnode_internal.h: it needs vfs_context_t) */
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#define RAMFS_MAX_NAME          255
#define RAMFS_MAX_XATTR         (16u * 1024 * 1024)  /* of a node's extended attributes together, names and values */
#define RAMFS_ROOT_INO          2
#define RAMFS_MAX_FILE          (1ull << 40)    /* 1 TB: a table of its pages is 2 GB, past any room there is */

struct ramfs_mount;
struct ramfs_node;

struct ramfs_dirent {
	TAILQ_ENTRY(ramfs_dirent) rd_link;
	struct ramfs_node *rd_node;
	char              *rd_name;             /* rd_namelen bytes and a terminator */
	uint32_t           rd_namelen;
	uint64_t           rd_cookie;           /* where readdir finds it: the directory's count of entries made */
	struct ramfs_node *rd_dir;              /* the directory it is in, */
	uint32_t           rd_hash;             /* the hash of that and the name, */
	struct ramfs_dirent *rd_hnext;          /* and the next entry in rm_names' chain of it */
};

/* An extended attribute: Darwin keeps container metadata, ACLs and much else in them. */
struct ramfs_xattr {
	TAILQ_ENTRY(ramfs_xattr) rx_link;
	char   *rx_name;                        /* rx_namelen bytes and a terminator */
	size_t  rx_namelen;
	void   *rx_data;
	size_t  rx_size;
};

struct ramfs_node {
	struct ramfs_mount *rn_mount;
	uint64_t            rn_ino;
	enum vtype          rn_type;
	uint32_t            rn_mode;            /* permission bits only */
	uid_t               rn_uid;
	gid_t               rn_gid;
	uint32_t            rn_bsdflags;
	uint32_t            rn_dpclass;         /* data protection class: a label only, nothing is encrypted */
	uint32_t            rn_nlink;
	uint32_t            rn_state;
	vnode_t             rn_vp;
	uint32_t            rn_vid;
	struct timespec     rn_atime, rn_mtime, rn_ctime, rn_btime;
	uint64_t            rn_size;            /* file: bytes; symlink: target length */
	/*
	 * What APFS has and FileProvider will not do without: its volume check (-[FPFSVolume setupForPath:error:])
	 * wants VOL_CAP_FMT_DOCUMENT_ID, VOL_CAP_FMT_WRITE_GENERATION_COUNT and VOL_CAP_INT_CLONE of the volume, and
	 * fails with ENODEV otherwise -- fileindexerd stopped at every start on it ("failed to subscribe to events ...
	 * POSIX 19"). The write generation moves with every change of a file's contents or a directory's entries
	 * (ATTR_CMN_GEN_COUNT; never 0, which says "not supported"); the document ID is a number given to a file for good
	 * once it is tracked (UF_TRACKED), and handed on to the new copy that replaces it by a rename (a safe save), as
	 * HFS and APFS do.
	 */
	uint32_t            rn_gencount;
	uint32_t            rn_docid;
	uint32_t            rn_xgen;            /* moves with every change of the extended attributes (a clone's copy) */

	/*
	 * Held across a write() and a change of size, which drop the mount lock while they copy and allocate:
	 * without it two appenders could both take the same end of the file, and a truncate could land in the
	 * middle of a write. Page-in and page-out never take it (a write's own copy from user memory can fault
	 * on a mapping of this very file); it is taken before the mount lock, never under it.
	 */
	lck_rw_t            rn_io_lock;

	/* directory */
	struct ramfs_node  *rn_parent;          /* NULL once the directory has been removed */
	struct ramfs_dirent *rn_entry;          /* its own entry there (a directory has one name); NULL: the root */
	TAILQ_HEAD(, ramfs_dirent) rn_entries;  /* in the order they were made: their cookies rising */
	uint32_t            rn_nentries;
	uint64_t            rn_cookies;         /* entries ever made in it; the next one's cookie is this and 2 */

	/* regular file */
	void              **rn_pages;           /* rn_nslots slots; NULL is a hole that reads as zeros */
	uint64_t            rn_nslots;
	uint64_t            rn_nalloc;          /* pages actually allocated */
	bool                rn_mapped_write;    /* has been mapped writable: the page cache may be ahead of us */

	/* symlink */
	char               *rn_target;

	struct ramfs_node  *rn_hnext;           /* the next node in rm_hash's chain */
	bool                rn_hashed;

	TAILQ_HEAD(, ramfs_xattr) rn_xattrs;
	size_t              rn_xattr_bytes;     /* their names and values: charged to the mount's pages */
};
#define RAMFS_N_CREATING        0x1         /* a thread is in vnode_create() for this node */
#define RAMFS_N_WANTED          0x2         /* somebody sleeps on the node */

struct ramfs_mount {
	mount_t             rm_mp;
	lck_mtx_t           rm_lock;
	struct ramfs_node  *rm_root;
	uint64_t            rm_next_ino;
	uint64_t            rm_nodes;
	uint64_t            rm_pages;           /* file pages in use, extended attributes' bytes in pages, rm_slot_bytes in pages */
	uint64_t            rm_slot_bytes;      /* the files' tables of their pages, together */
	uint64_t            rm_max_pages;
	uint64_t            rm_alloc_failures;
	uint32_t            rm_next_docid;      /* the next document ID given (RAMFSIOC_SET_DOCID keeps it past any set) */
	uint32_t            rm_mount_time;      /* when this was mounted, seconds: SPOTLIGHT_IOC_GET_MOUNT_TIME */
	uint32_t            rm_last_mtime;      /* when anything here last changed, seconds: SPOTLIGHT_IOC_GET_LAST_MTIME */
	struct ramfs_node **rm_hash;            /* every node by its number, for vfs_vget */
	struct ramfs_dirent **rm_names;         /* every entry of every directory by its name, for a lookup */
};

#define RAMFS_HASH_SIZE         4096u       /* chains, a power of two */
#define RAMFS_NAMES_SIZE        16384u      /* chains, a power of two: 128 KB of pointers a mount */

#define RAMFS_MP(mp)    ((struct ramfs_mount *)vfs_fsprivate(mp))
#define RAMFS_NODE(vp)  ((struct ramfs_node *)vnode_fsnode(vp))

extern int(**ramfs_vnodeop_p)(void *);
extern int(**ramfs_fifoop_p)(void *);

/* ---- ramfs.c: nodes and file contents ---- */

extern lck_grp_t ramfs_lck_grp;
void ramfs_hash_insert(struct ramfs_mount *rm, struct ramfs_node *node);
void ramfs_dirent_free(struct ramfs_dirent *de);
uint64_t ramfs_xattr_pages(size_t bytes);
void ramfs_xattr_free(struct ramfs_xattr *xa);
void ramfs_touch(struct ramfs_node *node, bool modified);

extern _Atomic uint64_t ramfs_pages_in_use;     /* file pages on all the mounts together */

struct ramfs_node *ramfs_node_alloc(struct ramfs_mount *rm, enum vtype type, struct vnode_attr *vap);
void *ramfs_page_alloc(bool wait);
void ramfs_page_free(void *page);
void ramfs_node_free(struct ramfs_node *node);
struct ramfs_dirent *ramfs_dir_find(struct ramfs_node *dir, const char *name, size_t len);
int ramfs_vget_locked(struct ramfs_mount *rm, struct ramfs_node *node, vnode_t dvp, struct componentname *cnp, vnode_t *vpp);
int ramfs_grow_slots(struct ramfs_node *node, uint64_t index, bool can_wait);
void ramfs_sync_mapping(vnode_t vp, struct ramfs_node *node);
int ramfs_make(vnode_t dvp, vnode_t *vpp, struct componentname *cnp, struct vnode_attr *vap, enum vtype type, const char *target);
int ramfs_insert(vnode_t dvp, struct ramfs_node *node, struct componentname *cnp, vnode_t *vpp);
void ramfs_reserve_slots(struct ramfs_mount *rm, struct ramfs_node *node, uint64_t index);
void ramfs_track(struct ramfs_node *node);
struct ramfs_dirent *ramfs_dirent_alloc(const char *name, size_t len);
void ramfs_dirent_name(struct ramfs_dirent *de, struct ramfs_node *node);
void ramfs_dir_add(struct ramfs_node *dir, struct ramfs_dirent *de, struct ramfs_node *node);
void ramfs_dir_remove(struct ramfs_node *dir, struct ramfs_dirent *de);
void ramfs_shrink_slots(struct ramfs_node *node);
int ramfs_store(struct ramfs_node *node, uint64_t off, const void *src, size_t len, void **spare, bool can_wait);
void ramfs_fetch(struct ramfs_node *node, uint64_t off, void *dst, size_t len);
void ramfs_resize(struct ramfs_node *node, uint64_t size);
void ramfs_refresh_cache(vnode_t vp, struct ramfs_node *node, uint64_t start, uint64_t end);

/* ---- ramfs_xattr.c: extended attributes ---- */

int ramfs_getxattr(struct vnop_getxattr_args *ap);
int ramfs_setxattr(struct vnop_setxattr_args *ap);
int ramfs_removexattr(struct vnop_removexattr_args *ap);
int ramfs_listxattr(struct vnop_listxattr_args *ap);

/* ---- ramfs_clone.c: clonefile(2) ---- */

int ramfs_clonefile(struct vnop_clonefile_args *ap);

#endif /* _MISCFS_RAMFS_RAMFS_H */
