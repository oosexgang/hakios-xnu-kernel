/*
 * As much of the kernel's file system layer (sys/vnode.h, sys/mount.h, sys/ubc.h and what goes with them) as
 * bsd/miscfs/ramfs and APFS (bsd/miscfs/apfs, read only and to be written) need to run as host programs, beside fakekernel.h: the vnodes,
 * the page cache, the cluster I/O under it, the disk and the memory are vfs.c's here, and hold their users to the
 * kernel's rules --
 *
 *   - memory is given back with the size it was asked for with; what is over KHEAP_MAX_SIZE is never given to
 *     somebody who does not wait, and asking for it with Z_NOFAIL is a panic, as kalloc_large() has it;
 *   - an allocation that waits while a lock the pageout daemon takes is held is a panic (fake_no_waiting);
 *   - a vnode is reclaimed once nobody holds it and it was recycled, or at the unmount;
 *   - a lock taken again by the thread that has it is a panic;
 *   - what was written to the disk is safe only once it was flushed: after a crash (fake_disk_crash) any of the rest
 *     may be there or not.
 *
 * The headers of this directory each include this one. They come before fakekernel's (tests/run.sh).
 */
#ifndef FAKEVFS_H
#define FAKEVFS_H

#include "../fakekernel/fakekernel.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/queue.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#undef assert
#define assert(cond) do { if (!(cond)) { panic("assertion failed: %s", #cond); } } while (0)
#define panic(...) do { fprintf(stderr, "panic: "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); abort(); } while (0)

/* ---- memory (kern/kalloc.h) ---- */

#undef Z_WAITOK
#undef Z_ZERO
#undef kalloc_data
#undef kfree_data
#undef kalloc_type
#undef kfree_type
#define Z_WAITOK        0x0
#define Z_NOWAIT        0x1
#define Z_ZERO          0x2
#define Z_NOFAIL        0x4
#define KHEAP_MAX_SIZE  (32u * 1024)            /* (arm64's) */
void *fake_kalloc(size_t size, int flags, bool array);
void fake_kfree(void *memory, size_t size);
extern size_t fake_memory;                      /* bytes given and not given back */
extern unsigned fake_refuse_waiting;            /* this many allocations from now one that waits is refused; 0: none */
#define kalloc_data(size, flags)        fake_kalloc((size), (flags), false)
#define kfree_data(memory, size)        fake_kfree((memory), (size))
#define FAKE_4TH(a, b, c, d, ...)       d
#define kalloc_type_2(type, flags)      ((type *)fake_kalloc(sizeof(type), (flags), false))
#define kalloc_type_3(type, n, flags)   ((type *)fake_kalloc((n) * sizeof(type), (flags), true))
#define kalloc_type(...)                FAKE_4TH(__VA_ARGS__, kalloc_type_3, kalloc_type_2)(__VA_ARGS__)
#define kfree_type_2(type, memory)      fake_kfree((memory), sizeof(type))
#define kfree_type_3(type, n, memory)   fake_kfree((memory), (n) * sizeof(type))
#define kfree_type(...)                 FAKE_4TH(__VA_ARGS__, kfree_type_3, kfree_type_2)(__VA_ARGS__)
#define KMA_NONE                0
#define KMA_PAGEABLE            0x10
#define KMA_DATA_SHARED         0x20
#define KMA_NOPAGEWAIT          0x40
#define VM_KERN_MEMORY_FILE     3
/* (a count of 32 or 64 bits, declared _Atomic or not) */
#define FAKE_COUNTER(pointer)           ((volatile __typeof__(+*(pointer)) *)(pointer))
#undef os_atomic_sub
#undef os_atomic_dec
#define os_atomic_sub(pointer, value, order)    __atomic_sub_fetch(FAKE_COUNTER(pointer), (value), __ATOMIC_RELAXED)
#define os_atomic_dec(pointer, order)           __atomic_sub_fetch(FAKE_COUNTER(pointer), 1, __ATOMIC_RELAXED)
#undef os_atomic_add
#undef os_atomic_inc
#define os_atomic_add(pointer, value, order)    __atomic_add_fetch(FAKE_COUNTER(pointer), (value), __ATOMIC_RELAXED)
#define os_atomic_inc(pointer, order)           __atomic_add_fetch(FAKE_COUNTER(pointer), 1, __ATOMIC_RELAXED)
#define os_atomic_inc_orig(pointer, order)      __atomic_fetch_add((pointer), 1, __ATOMIC_RELAXED)
#define trunc_page_64(x)        ((uint64_t)(x) & ~(uint64_t)PAGE_MASK)
extern uint64_t max_mem;
#define TUNABLE(type, name, argument, value) type name __attribute__((unused)) = (value)

/* ---- locks (kern/locks.h) ---- */

typedef int lck_grp_t;
typedef struct {
	pthread_mutex_t mutex;
	pthread_cond_t changed;
	pthread_t owner;
	int shared;
	bool exclusive;
} lck_rw_t;
#define LCK_ATTR_NULL                   NULL
#define lck_mtx_init(l, group, attr)    fake_mtx_init(l)
#define lck_mtx_destroy(l, group)       pthread_mutex_destroy(&(l)->mutex)
#undef lck_mtx_lock
#undef lck_mtx_unlock
#define lck_mtx_lock(l)                 fake_mtx_lock(l)
#define lck_mtx_unlock(l)               fake_mtx_unlock(l)
void fake_mtx_init(struct fake_lock *lock);
int fake_mtx_lock(struct fake_lock *lock);      /* (a panic when this thread has it; one LCK_MTX_DECLARE made waits for ever) */
int fake_mtx_unlock(struct fake_lock *lock);
#define lck_rw_init(l, group, attr)     (memset((l), 0, sizeof(lck_rw_t)), pthread_mutex_init(&(l)->mutex, NULL), pthread_cond_init(&(l)->changed, NULL))
#define lck_rw_destroy(l, group)        fake_rw_destroyed(l)
#define LCK_RW_TYPE_EXCLUSIVE           2
void fake_rw_destroyed(lck_rw_t *lock);         /* (a panic when it is held) */
void lck_rw_lock_exclusive(lck_rw_t *lock);
void lck_rw_unlock_exclusive(lck_rw_t *lock);
void lck_rw_lock_shared(lck_rw_t *lock);
void lck_rw_unlock_shared(lck_rw_t *lock);
bool lck_rw_try_lock(lck_rw_t *lock, int type);
typedef struct fake_lock lck_spin_t;
#define lck_spin_init(l, group, attr)   pthread_mutex_init(&(l)->mutex, NULL)
#define lck_spin_destroy(l, group)      pthread_mutex_destroy(&(l)->mutex)
/* (a mount's thread is not started: a test does its work when it wants it done, and the same every time) */
#define kernel_thread_start(function, argument, thread) ((void)(function), (void)(argument), *(thread) = NULL, KERN_FAILURE)
#undef thread_deallocate
#define thread_deallocate(thread)       ((void)(thread))
#define PINOD                           8
#define PDROP                           0x400
#define msleep(channel, lock, priority, why, time) \
	((void)(channel), lck_mtx_unlock(lock), (void)usleep(100), ((priority) & PDROP) ? 0 : lck_mtx_lock(lock), (void)(time), 0)
#undef wakeup
#undef wakeup_one
#define wakeup(channel)                 ((void)(channel))       /* (no thread of a mount's sleeps: kernel_thread_start above) */
#define wakeup_one(channel)             ((void)(channel))
#define tsleep(channel, priority, why, ticks)   ((void)(channel), (void)usleep(100))
#define nanotime(when)                  ((void)clock_gettime(CLOCK_REALTIME, (when)))
/* the locks (up to 4) under which nothing may wait for memory: the pageout daemon takes them too */
extern struct fake_lock *fake_no_waiting[4];

/* ---- vnodes and mounts ---- */

enum vtype { VNON, VREG, VDIR, VBLK, VCHR, VLNK, VSOCK, VFIFO };
typedef struct fake_vnode *vnode_t;
typedef struct fake_mount *mount_t;
typedef struct fake_vfs_context { uid_t uid; } *vfs_context_t;
#define NULLVP                          ((vnode_t)NULL)
extern struct fake_vfs_context fake_kernel_context, fake_current;       /* (whom kauth_cred_get() names: root, unless changed) */
#define vfs_context_kernel()            (&fake_kernel_context)
#define vfs_context_current()           (&fake_current)
#define NOCRED                          ((kauth_cred_t)NULL)
#define kauth_cred_get()                ((kauth_cred_t)(void *)&fake_current)
#define vfs_context_ucred(context)      ((kauth_cred_t)(void *)(context))
#define kauth_cred_issuser(cred)        (((vfs_context_t)(void *)(cred))->uid == 0)
#define vfs_context_issuser(context)    ((context)->uid == 0)
#define VTTOIF(type)    ((type) == VREG ? S_IFREG : (type) == VDIR ? S_IFDIR : (type) == VLNK ? S_IFLNK : (type) == VSOCK ? S_IFSOCK : \
	(type) == VFIFO ? S_IFIFO : 0)
#undef IFTOVT
#define IFTOVT(mode)    (S_ISREG(mode) ? VREG : S_ISDIR(mode) ? VDIR : S_ISLNK(mode) ? VLNK : S_ISSOCK(mode) ? VSOCK : S_ISFIFO(mode) ? VFIFO : VNON)
#undef IFTODT
#define IFTODT(mode)    (((mode) & S_IFMT) >> 12)
#undef DT_DIR
#define DT_DIR          4
#undef ALLPERMS
#define ALLPERMS        07777
#undef MAXPATHLEN
#define MAXPATHLEN      1024
#undef MAXNAMLEN
#define MAXNAMLEN       255
#undef ENOATTR
#define ENOATTR         93
#define EJUSTRETURN     (-2)
#define ERECYCLE        (-8)
#ifndef UF_TRACKED
#define UF_TRACKED      0x40
#endif
#ifndef UF_DATAVAULT
#define UF_DATAVAULT    0x80
#endif
#ifndef SF_RESTRICTED
#define SF_RESTRICTED   0x80000
#endif
#define PROTECTION_CLASS_C 3

/* a directory's entry as the kernel's classic readdir gives it: 32 bits of file number */
#define dirent          fake_dirent
struct fake_dirent {
	uint32_t        d_fileno;
	uint16_t        d_reclen;
	uint8_t         d_type, d_namlen;
	char            d_name[MAXNAMLEN + 1];
};

struct componentname {
	uint32_t        cn_nameiop, cn_flags;
	char           *cn_pnbuf;
	int             cn_pnlen;
	char           *cn_nameptr;
	int             cn_namelen;
	uint32_t        cn_hash;
};
enum { LOOKUP, CREATE, DELETE, RENAME };
#define ISDOTDOT        0x2000
#define ISLASTCN        0x8000
#define MAKEENTRY       0x4000                  /* the name may go into the name cache */

/* a vnode's attributes: which are asked for or set, and which the file system gave (sys/vnode.h) */
#define FAKE_ATTRIBUTES(each) each(va_rdev) each(va_nlink) each(va_total_size) each(va_total_alloc) each(va_data_size) each(va_data_alloc) \
	each(va_iosize) each(va_uid) each(va_gid) each(va_mode) each(va_flags) each(va_create_time) each(va_access_time) \
	each(va_modify_time) each(va_change_time) each(va_fileid) each(va_linkid) each(va_fsid) each(va_filerev) each(va_gen) \
	each(va_dataprotect_class) each(va_document_id) each(va_write_gencount) each(va_parentid) each(va_name) each(va_type) \
	each(va_extflags) each(va_clone_id) each(va_clone_refcnt) each(va_private_size)
#define FAKE_BIT(name)  FAKE_BIT_##name,
enum { FAKE_ATTRIBUTES(FAKE_BIT) FAKE_BITS };
struct vnode_attr {
	uint64_t        va_active, va_supported;
	uint64_t        va_rdev, va_nlink, va_total_size, va_total_alloc, va_data_size, va_data_alloc, va_iosize, va_fileid, va_linkid,
	    va_filerev, va_gen, va_parentid, va_extflags, va_clone_id, va_clone_refcnt, va_private_size;
	uint32_t        va_uid, va_gid, va_mode, va_flags, va_fsid, va_dataprotect_class, va_document_id, va_write_gencount;
	struct timespec va_create_time, va_access_time, va_modify_time, va_change_time;
	char           *va_name;
	enum vtype      va_type;
};
#define VATTR_INIT(v)                   memset((v), 0, sizeof(*(v)))
#define VATTR_WANTED(v, a)              ((v)->va_active |= 1ull << FAKE_BIT_##a)
#define VATTR_SET(v, a, x)              ((v)->a = (x), VATTR_WANTED(v, a))
#define VATTR_IS_ACTIVE(v, a)           (((v)->va_active & 1ull << FAKE_BIT_##a) != 0)
#define VATTR_IS_SUPPORTED(v, a)        (((v)->va_supported & 1ull << FAKE_BIT_##a) != 0)
#define VATTR_SET_SUPPORTED(v, a)       ((v)->va_supported |= 1ull << FAKE_BIT_##a)
#define VATTR_RETURN(v, a, x)           ((v)->a = (x), VATTR_SET_SUPPORTED(v, a))

struct vnode_fsparam {
	mount_t         vnfs_mp;
	enum vtype      vnfs_vtype;
	const char     *vnfs_str;
	vnode_t         vnfs_dvp;
	void           *vnfs_fsnode;
	int           (**vnfs_vops)(void *);
	int             vnfs_markroot, vnfs_marksystem;
	dev_t           vnfs_rdev;
	off_t           vnfs_filesize;
	struct componentname *vnfs_cnp;
	uint32_t        vnfs_flags;
};
#define VNFS_NOCACHE            1
#define VNFS_CANTCACHE          2
#define VNCREATE_FLAVOR         0
#define VCREATESIZE             sizeof(struct vnode_fsparam)
int vnode_create(int flavor, size_t size, void *parameters, vnode_t *vpp);
int vnode_get(vnode_t vp);
int vnode_getwithvid(vnode_t vp, uint32_t vid);
int vnode_put(vnode_t vp);
uint32_t vnode_vid(vnode_t vp);
void *vnode_fsnode(vnode_t vp);
void vnode_clearfsnode(vnode_t vp);
enum vtype vnode_vtype(vnode_t vp);
mount_t vnode_mount(vnode_t vp);
#define vnode_isreg(vp)                 (vnode_vtype(vp) == VREG)
#define vnode_isdir(vp)                 (vnode_vtype(vp) == VDIR)
#define vnode_islnk(vp)                 (vnode_vtype(vp) == VLNK)
#define vnode_isblk(vp)                 (vnode_vtype(vp) == VBLK)
#define VT_OTHER                        0
#define vnode_settag(vp, tag)           ((void)(vp))
extern vnode_t rootvnode;                       /* (none, unless a test says which) */
/* a path looked up from the system's root: the test says what is there (NULL: nothing) */
extern int (*fake_path)(const char *path, vnode_t *vpp);
int vnode_lookup(const char *path, int flags, vnode_t *vpp, vfs_context_t context);
/*
 * The name cache (bsd/vfs/vfs_cache.c), of every name entered: -1, the vnode with an iocount; ENOENT, known not to be
 * there; 0, not known. vnode_create() enters a new vnode's name, and a vnode's names go with it.
 */
int cache_lookup(vnode_t dvp, vnode_t *vpp, struct componentname *cnp);
void cache_enter(vnode_t dvp, vnode_t vp, struct componentname *cnp);
void cache_purge(vnode_t vp);
void cache_purge_negatives(vnode_t vp);
int vnode_isrecycled(vnode_t vp);
#define VNODE_RETURNED                  0
int vnode_iterate(mount_t mp, int flags, int (*call)(vnode_t vp, void *argument), void *argument);
#define vn_getpath(vp, path, length)    ((void)(vp), (void)(path), (void)(length), ENOENT)
void vnode_recycle(vnode_t vp);
int vnode_isinuse(vnode_t vp, int count);
#define VNODE_UPDATE_PARENT     1
#define VNODE_UPDATE_NAME       2
#define vnode_update_identity(vp, dvp, name, length, hash, flags) ((void)(vp))
#define VNODE_REMOVE_NODELETEBUSY       1
#define VNODE_READDIR_EXTENDED          1
#define VNODE_READDIR_REQSEEKOFF        2
#define VNODE_CLONEFILE_NOOWNERCOPY     1
#define VFS_RENAME_SWAP         2
#define VFS_RENAME_EXCL         4
extern unsigned fake_vnodes;                    /* that there are */
extern unsigned fake_vnode_refuse;              /* this many vnode_create()s from now one fails; 0: none */

typedef struct { int32_t val[2]; } fake_fsid_t;
#define fsid_t          fake_fsid_t
struct vfsstatfs {
	uint64_t        f_bsize, f_iosize, f_blocks, f_bfree, f_bavail, f_bused, f_files, f_ffree;
	fsid_t          f_fsid;
	char            f_fstypename[16], f_mntfromname[MAXPATHLEN], f_mntonname[MAXPATHLEN];
};
struct vfs_attr;
struct vfsconf;
struct vfsops {
	int           (*vfs_mount)(mount_t mp, vnode_t devvp, user_addr_t data, vfs_context_t context);
	int           (*vfs_unmount)(mount_t mp, int flags, vfs_context_t context);
	int           (*vfs_root)(mount_t mp, vnode_t *vpp, vfs_context_t context);
	int           (*vfs_vget)(mount_t mp, uint64_t ino, vnode_t *vpp, vfs_context_t context);
	int           (*vfs_getattr)(mount_t mp, struct vfs_attr *attributes, vfs_context_t context);
	int           (*vfs_sync)(mount_t mp, int waitfor, vfs_context_t context);
	int           (*vfs_init)(struct vfsconf *conf);
};
struct fake_mount {
	struct vfsstatfs mnt_vfsstat;
	void           *fsprivate;
	struct fake_disk *disk;                 /* (the test's to name: where cluster_* reads and writes) */
	const struct vfsops *mnt_op;
	uint32_t        flags;                  /* MNT_* */
};
#define vfs_fsprivate(mp)               ((mp)->fsprivate)
#define vfs_setfsprivate(mp, p)         ((mp)->fsprivate = (p))
#define vfs_statfs(mp)                  (&(mp)->mnt_vfsstat)
#define vfs_isupdate(mp)                0
#define vfs_iswriteupgrade(mp)          0
#define vfs_iskernelmount(mp)           ((void)(mp), true)      /* (the mount's data is a host's string) */
#undef MNT_RDONLY
#define MNT_RDONLY                      0x00000001
#undef MNT_LOCAL
#define MNT_LOCAL                       0x00001000
#define vfs_setflags(mp, f)             ((void)((mp)->flags |= (f)))
#define vfs_clearflags(mp, f)           ((void)((mp)->flags &= ~(uint32_t)(f)))
#define vfs_isrdonly(mp)                (((mp)->flags & MNT_RDONLY) != 0)
#define vfs_setlocklocal(mp)            ((void)(mp))
#define vfs_setextendedsecurity(mp)     ((void)(mp))
#define vfs_getnewfsid(mp)              ((mp)->mnt_vfsstat.f_fsid.val[0] = 7)
#undef MNT_FORCE
#define MNT_FORCE                       0x80000
#define FORCECLOSE                      2
#undef MNT_WAIT
#define MNT_WAIT                        1
#define LK_NOWAIT                       1
#define vfs_busy(mp, flags)             ((void)(mp), 0)
#define vfs_unbusy(mp)                  ((void)(mp))
#define vfs_typenum(mp)                 ((void)(mp), 21)
int vflush(mount_t mp, vnode_t skip, int flags);
#define ino64_t                         uint64_t

/* a volume's attributes, as far as the test looks (sys/attr.h, sys/mount.h) */
#define VOL_CAPABILITIES_FORMAT         0
#define VOL_CAPABILITIES_INTERFACES     1
typedef struct { uint32_t capabilities[4], valid[4]; } vol_capabilities_attr_t;
typedef struct { uint32_t commonattr, volattr, dirattr, fileattr, forkattr; } attribute_set_t;
typedef struct { attribute_set_t validattr, nativeattr; } vol_attributes_attr_t;
typedef unsigned char fake_uuid_t[16];
#define uuid_t          fake_uuid_t
struct vfs_attr {
	uint64_t        f_objcount, f_bsize, f_iosize, f_blocks, f_bfree, f_bavail, f_bused, f_files, f_ffree, f_filecount, f_dircount,
	    f_maxobjcount, f_owner, f_fssubtype, f_signature, f_carbon_fsid, f_quota, f_reserved;
	fsid_t          f_fsid;
	struct timespec f_create_time, f_modify_time, f_access_time, f_backup_time;
	uuid_t          f_uuid;
	vol_capabilities_attr_t f_capabilities;
	vol_attributes_attr_t f_attributes;
	char            f_vol_name[MAXPATHLEN];
};
#define VFSATTR_RETURN(fsap, a, x)      ((fsap)->a = (x))
#define VFSATTR_IS_ACTIVE(fsap, a)      true
#define VFSATTR_SET_SUPPORTED(fsap, a)  ((void)(fsap))
enum {
	VOL_CAP_FMT_PERSISTENTOBJECTIDS = 0x1, VOL_CAP_FMT_SYMBOLICLINKS = 0x2, VOL_CAP_FMT_HARDLINKS = 0x4, VOL_CAP_FMT_JOURNAL = 0x8,
	VOL_CAP_FMT_JOURNAL_ACTIVE = 0x10, VOL_CAP_FMT_NO_ROOT_TIMES = 0x20, VOL_CAP_FMT_SPARSE_FILES = 0x40, VOL_CAP_FMT_ZERO_RUNS = 0x80,
	VOL_CAP_FMT_CASE_SENSITIVE = 0x100, VOL_CAP_FMT_CASE_PRESERVING = 0x200, VOL_CAP_FMT_FAST_STATFS = 0x400,
	VOL_CAP_FMT_2TB_FILESIZE = 0x800, VOL_CAP_FMT_OPENDENYMODES = 0x1000, VOL_CAP_FMT_HIDDEN_FILES = 0x2000,
	VOL_CAP_FMT_PATH_FROM_ID = 0x4000, VOL_CAP_FMT_DOCUMENT_ID = 0x80000, VOL_CAP_FMT_WRITE_GENERATION_COUNT = 0x100000,
	VOL_CAP_FMT_CLONE_MAPPING = 0x800000,
	ATTR_CMNEXT_PRIVATESIZE = 0x8, ATTR_CMNEXT_LINKID = 0x10, ATTR_CMNEXT_CLONEID = 0x100, ATTR_CMNEXT_EXT_FLAGS = 0x200,
	ATTR_CMNEXT_CLONE_REFCNT = 0x1000,
	VOL_CAP_INT_SEARCHFS = 0x1, VOL_CAP_INT_ATTRLIST = 0x2, VOL_CAP_INT_NFSEXPORT = 0x4, VOL_CAP_INT_READDIRATTR = 0x8,
	VOL_CAP_INT_EXCHANGEDATA = 0x10, VOL_CAP_INT_COPYFILE = 0x20, VOL_CAP_INT_ALLOCATE = 0x40, VOL_CAP_INT_VOL_RENAME = 0x80,
	VOL_CAP_INT_ADVLOCK = 0x100, VOL_CAP_INT_FLOCK = 0x200, VOL_CAP_INT_EXTENDED_SECURITY = 0x400, VOL_CAP_INT_USERACCESS = 0x800,
	VOL_CAP_INT_MANLOCK = 0x1000, VOL_CAP_INT_NAMEDSTREAMS = 0x2000, VOL_CAP_INT_EXTENDED_ATTR = 0x4000, VOL_CAP_INT_CLONE = 0x10000,
	VOL_CAP_INT_RENAME_SWAP = 0x40000, VOL_CAP_INT_RENAME_EXCL = 0x80000,
};
#undef ATTR_CMN_VALIDMASK
#undef ATTR_VOL_VALIDMASK
#undef ATTR_DIR_VALIDMASK
#undef ATTR_FILE_VALIDMASK
#define ATTR_CMN_VALIDMASK      ~0u
#define ATTR_VOL_VALIDMASK      ~0u
#define ATTR_DIR_VALIDMASK      ~0u
#define ATTR_FILE_VALIDMASK     ~0u
#define boottime_timeval(when)          ((void)gettimeofday((when), NULL))
#define PROC_NULL                       ((proc_t)NULL)
#define current_proc()                  PROC_NULL
#define proc_best_name(p)               ((void)(p), "test")
#define proc_getpid(p)                  ((void)(p), 1)

/* ---- the page cache (sys/ubc.h): each vnode's pages, a page at a time ---- */

typedef uint32_t upl_size_t, upl_offset_t;
typedef struct fake_upl *upl_t;
typedef struct fake_upl upl_page_info_t;
#define VM_PROT_WRITE                   2
#define UPL_NOCOMMIT                    1
#define UPL_SET_LITE                    0
#define UPL_WILL_MODIFY                 0
#define UPL_COMMIT_CLEAR_DIRTY          1
#define UPL_COMMIT_FREE_ON_EMPTY        2
#define UPL_ABORT_ERROR                 1
#define UPL_ABORT_FREE_ON_EMPTY         2
#define UBC_PUSHDIRTY                   1
#define UBC_SYNC                        2
off_t ubc_getsize(vnode_t vp);
int ubc_setsize(vnode_t vp, off_t size);
int ubc_msync(vnode_t vp, off_t from, off_t to, off_t *resid, int flags);
int ubc_pages_resident(vnode_t vp);
int ubc_page_op(vnode_t vp, off_t offset, int ops, uint32_t *physical, int *flags);
int ubc_create_upl_kernel(vnode_t vp, off_t offset, int size, upl_t *upl, upl_page_info_t **pl, int flags, int tag);
bool upl_page_present(upl_page_info_t *pl, int index);
int ubc_upl_map(upl_t upl, vm_offset_t *address);
int ubc_upl_unmap(upl_t upl);
int ubc_upl_commit_range(upl_t upl, uint32_t offset, uint32_t size, int flags);
int ubc_upl_abort_range(upl_t upl, uint32_t offset, uint32_t size, int flags);
extern unsigned fake_msyncs;                    /* how often a file's mapping was asked for its changes */
bool darwin_vm_privileged(void);
extern bool fake_privileged;
bool upl_valid_page(upl_page_info_t *pl, int index);
#define ubc_upl_pageinfo(upl)           (upl)
#define UBCINFOEXISTS(vp)               ((vp) != NULLVP)
#define UPL_COMMIT_INACTIVATE           4
#define UPL_COMMIT_WRITTEN_BY_KERNEL    8
/* a page list's pages where the physical aperture has them: a physical address is the host's, a page's number is of that */
#define upl_phys_page(pl, index)        fake_phys_page((pl), (index))
#define phystokv(pa)                    fake_phystokv(pa)
#define ptoa_64(pn)                     ((uint64_t)(pn) << PAGE_SHIFT)
#define vm_map_address_t                uint64_t
ppnum_t fake_phys_page(upl_page_info_t *pl, int index);
vm_map_address_t fake_phystokv(uint64_t pa);
int cluster_copy_ubc_data(vnode_t vp, struct uio *uio, int *resid, int dirty);         /* what the cache has, up to a page it has not */
int cluster_copy_upl_data(struct uio *uio, upl_t upl, int offset, int *resid);
/*
 * A copy between the kernel and a program (sys/uio.h). FAKE_BUFFER_OF: the program's buffer is a private mapping of that
 * file, its page not in memory, so every copy brings one in first -- through the file system, on the copying thread, as
 * the fault it takes in copyout() does. Whoever copies with a lock held that a page-in takes finds it held.
 */
extern vnode_t fake_buffer_of;
int fake_uiomove(caddr_t kernel, int n, struct uio *uio);
#define uiomove(kernel, n, uio)         fake_uiomove((kernel), (n), (uio))
/* for a test, a program's mapping of a file: the page at OFFSET, brought in if need be, and written to */
uint8_t *fake_mapped(vnode_t vp, uint64_t offset, bool write);

#define PAGE_MASK_64                    ((unsigned long long)PAGE_MASK)
#define round_page_64(x)                (((unsigned long long)(x) + PAGE_MASK_64) & ~PAGE_MASK_64)

/* ---- I/O by the cluster (bsd/vfs/vfs_cluster.c): between the page cache and the blocks VNOP_BLOCKMAP names ---- */

#define IO_SYNC                         0x0004
#define IO_HEADZEROFILL                 0x0008
#define IO_TAILZEROFILL                 0x0010
#define IO_NOZEROVALID                  0x0020
#define IO_NOZERODIRTY                  0x0040
#define VNODE_READ                      1
#define VNODE_WRITE                     2
int cluster_read(vnode_t vp, struct uio *uio, off_t size, int flags);
int cluster_write(vnode_t vp, struct uio *uio, off_t old_size, off_t new_size, off_t head, off_t tail, int flags);
int cluster_push(vnode_t vp, int flags);         /* (what it returns is no error: how many clusters it had room for) */
int cluster_push_err(vnode_t vp, int flags, int (*callback)(buf_t, void *), void *argument, int *error);
int cluster_pagein(vnode_t vp, upl_t upl, uint32_t upl_offset, off_t offset, int size, off_t file_size, int flags);
int cluster_pageout(vnode_t vp, upl_t upl, uint32_t upl_offset, off_t offset, int size, off_t file_size, int flags);
extern void (*fake_writing)(vnode_t vp);        /* called by cluster_write() before it copies: what else happens meanwhile */
extern bool fake_push_early;                    /* cluster_write() writes what it dirtied to the disk itself, as under load */

/* ---- the disk (sys/buf.h, sys/disk.h): a device's vnode over memory ---- */

typedef int64_t daddr64_t;
struct fake_disk {
	uint8_t *data;                          /* as a read has it */
	uint8_t *safe;                          /* as it was when it was last flushed */
	uint8_t *written;                       /* for each block, whether it was written since */
	uint64_t size;
	uint32_t block;                         /* bytes: 512 or 4096 */
	uint64_t reads, writes, flushes;
	uint64_t fail_write, fail_read;         /* the write (read) that many from now fails, EIO, and all after it; 0: none */
	bool fail_once;                         /* ... it alone */
};
vnode_t fake_disk_vnode(struct fake_disk *disk);        /* (its size, data and block set; the rest made here) */
/* the power gone: of what was not flushed each block is there or is not, by SEED; the disk goes on from that */
void fake_disk_crash(struct fake_disk *disk, unsigned seed);
typedef struct { uint64_t offset, length; uint32_t options; uint32_t reserved; } dk_synchronize_t;
#define B_WRITE                         0
buf_t buf_alloc(vnode_t vp);
void buf_free(buf_t bp);
#define buf_reset(bp, flag)             ((bp)->flags = (flag))
#define buf_setblkno(bp, n)             ((bp)->blkno = (n))
#define buf_setlblkno(bp, n)            ((void)(bp), (void)(n))
#define buf_setcount(bp, n)             ((bp)->count = (n))
#define buf_setdataptr(bp, p)           ((bp)->data = (void *)(p))
#define buf_resid(bp)                   ((bp)->resid)
#define buf_biowait(bp)                 ((bp)->error)
int buf_meta_bread(vnode_t vp, daddr64_t block, int size, kauth_cred_t cred, buf_t *bpp);
void buf_brelse(buf_t bp);
#define buf_markinvalid(bp)             ((void)(bp))
#define vnode_startwrite(vp)            ((void)(vp))
vnode_t buf_vnode(buf_t bp);
#define buf_strategy(devvp, arguments)  ((void)(devvp), (void)(arguments), ENOTSUP)      /* (cluster_* here goes to the disk itself) */
int VNOP_STRATEGY(buf_t bp);
int VNOP_IOCTL(vnode_t vp, unsigned long command, caddr_t data, int flags, vfs_context_t context);
#define VNOP_OPEN(vp, flags, context)   ((void)(vp), 0)
#define VNOP_CLOSE(vp, flags, context)  ((void)(vp), 0)
#define vnode_specrdev(vp)              ((void)(vp), 0x0e000001)
int vnode_ref(vnode_t vp);
void vnode_rele(vnode_t vp);
#define vnode_getalways(vp)             vnode_get(vp)
#ifndef F_FULLFSYNC
#define F_FULLFSYNC                     51
#endif
#ifndef F_BARRIERFSYNC
#define F_BARRIERFSYNC                  85
#endif
#ifndef _PC_XATTR_SIZE_BITS
#define _PC_XATTR_SIZE_BITS             26
#endif
#ifndef UF_COMPRESSED
#define UF_COMPRESSED                   0x20
#endif

/* ---- the operations (sys/vnode_if.h): what each is called with, as far as ramfs looks ---- */

struct vnodeop_desc { int number; };
struct vnodeopv_entry_desc { struct vnodeop_desc *opve_op; int (*opve_impl)(void *); };
struct vnodeopv_desc { int (***opv_desc_vector_p)(void *); const struct vnodeopv_entry_desc *opv_desc_ops; };
#define FAKE_OPERATIONS(each) each(default) each(lookup) each(create) each(mknod) each(open) each(close) each(getattr) each(setattr) \
	each(read) each(write) each(ioctl) each(fsync) each(remove) each(link) each(rename) each(renamex) each(clonefile) each(mkdir) \
	each(rmdir) each(symlink) each(readdir) each(readlink) each(inactive) each(reclaim) each(pathconf) each(mmap) each(mnomap) \
	each(pagein) each(pageout) each(getxattr) each(setxattr) each(removexattr) each(listxattr) each(blktooff) each(offtoblk) \
	each(blockmap) each(strategy)
#define FAKE_DESC(name) extern struct vnodeop_desc vnop_##name##_desc;
FAKE_OPERATIONS(FAKE_DESC)
/* what VFS does with a file system's table when it is made known, and an operation asked of a vnode as VFS asks it */
void fake_vfs_start(const struct vnodeopv_desc *table);
int fake_vnop(vnode_t vp, int number, void *arguments);
#define VNOP(vp, name, ...) \
	fake_vnop((vp), vnop_##name##_desc.number, &(struct vnop_##name##_args){ .a_desc = &vnop_##name##_desc, __VA_ARGS__ })
/* a vnode nobody holds, taken for another file as the system takes one that lay unused: what is dirty is written, then it is reclaimed */
void fake_evict(vnode_t vp);
/* the machine gone (a panic): every vnode of the volume and its pages forgotten, nothing written, no file system asked */
void fake_vfs_crash(mount_t mp);
int vn_default_error(void *arguments);
#define nop_fsync vn_default_error
/* the calling thread, as the scheduler counts it (kern/thread.h) */
typedef int fake_integer_t;
#define integer_t                       fake_integer_t
integer_t thread_kern_get_pri(thread_t thread);         /* (31) */
void thread_runnable_and_run_self(uint64_t *runnable, uint64_t *run);           /* (none) */
#define cpu_number()                    0

#define CAST_DOWN(type, address)        ((type)(uintptr_t)(address))
int scnprintf(char *into, size_t size, const char *format, ...) __attribute__((format(printf, 3, 4)));  /* what is in it, not what would be */
int copyinstr(user_addr_t from, char *into, size_t size, size_t *length);

#define A(name, ...) struct vnop_##name##_args { struct vnodeop_desc *a_desc; __VA_ARGS__ vfs_context_t a_context; }
A(lookup, vnode_t a_dvp; vnode_t *a_vpp; struct componentname *a_cnp;);
A(create, vnode_t a_dvp; vnode_t *a_vpp; struct componentname *a_cnp; struct vnode_attr *a_vap;);
A(mknod, vnode_t a_dvp; vnode_t *a_vpp; struct componentname *a_cnp; struct vnode_attr *a_vap;);
A(mkdir, vnode_t a_dvp; vnode_t *a_vpp; struct componentname *a_cnp; struct vnode_attr *a_vap;);
A(symlink, vnode_t a_dvp; vnode_t *a_vpp; struct componentname *a_cnp; struct vnode_attr *a_vap; char *a_target;);
A(open, vnode_t a_vp; int a_mode;);
A(close, vnode_t a_vp; int a_fflag;);
A(getattr, vnode_t a_vp; struct vnode_attr *a_vap;);
A(setattr, vnode_t a_vp; struct vnode_attr *a_vap;);
A(read, vnode_t a_vp; struct uio *a_uio; int a_ioflag;);
A(write, vnode_t a_vp; struct uio *a_uio; int a_ioflag;);
A(ioctl, vnode_t a_vp; unsigned long a_command; caddr_t a_data; int a_fflag;);
A(remove, vnode_t a_dvp; vnode_t a_vp; struct componentname *a_cnp; int a_flags;);
A(rmdir, vnode_t a_dvp; vnode_t a_vp; struct componentname *a_cnp;);
A(link, vnode_t a_vp; vnode_t a_tdvp; struct componentname *a_cnp;);
A(rename, vnode_t a_fdvp; vnode_t a_fvp; struct componentname *a_fcnp; vnode_t a_tdvp; vnode_t a_tvp; struct componentname *a_tcnp;);
A(renamex, vnode_t a_fdvp; vnode_t a_fvp; struct componentname *a_fcnp; vnode_t a_tdvp; vnode_t a_tvp; struct componentname *a_tcnp;
    struct vnode_attr *a_vap; int a_flags;);
A(clonefile, vnode_t a_fvp; vnode_t a_dvp; vnode_t *a_vpp; struct componentname *a_cnp; struct vnode_attr *a_vap; uint32_t a_flags;);
A(readdir, vnode_t a_vp; struct uio *a_uio; int a_flags; int *a_eofflag; int *a_numdirent;);
A(readlink, vnode_t a_vp; struct uio *a_uio;);
A(fsync, vnode_t a_vp; int a_waitfor;);
A(blockmap, vnode_t a_vp; off_t a_foffset; size_t a_size; daddr64_t *a_bpn; size_t *a_run; void *a_poff; int a_flags;);
A(strategy, buf_t a_bp;);
A(inactive, vnode_t a_vp;);
A(reclaim, vnode_t a_vp;);
A(pathconf, vnode_t a_vp; int a_name; int32_t *a_retval;);
A(mmap, vnode_t a_vp; int a_fflags;);
A(mnomap, vnode_t a_vp;);
A(pagein, vnode_t a_vp; upl_t a_pl; uint32_t a_pl_offset; off_t a_f_offset; size_t a_size; int a_flags;);
A(pageout, vnode_t a_vp; upl_t a_pl; uint32_t a_pl_offset; off_t a_f_offset; size_t a_size; int a_flags;);
A(getxattr, vnode_t a_vp; const char *a_name; struct uio *a_uio; size_t *a_size; int a_options;);
A(setxattr, vnode_t a_vp; const char *a_name; struct uio *a_uio; int a_options;);
A(removexattr, vnode_t a_vp; const char *a_name; int a_options;);
A(listxattr, vnode_t a_vp; struct uio *a_uio; size_t *a_size; int a_options;);
A(blktooff, vnode_t a_vp; daddr64_t a_lblkno; off_t *a_offset;);
A(offtoblk, vnode_t a_vp; off_t a_offset; daddr64_t *a_lblkno;);
#undef A

#undef XATTR_CREATE
#undef XATTR_REPLACE
#define XATTR_CREATE                    2
#define XATTR_REPLACE                   4
#undef XATTR_MAXNAMELEN
#define XATTR_MAXNAMELEN                127
#define KAUTH_FILESEC_XATTR             "com.apple.system.Security"
#define IO_APPEND                       2
#undef _IOWR
#undef _IOR
#undef _IOW
#undef IOCGROUP
#define FAKE_IOC(way, group, number, type) ((unsigned long)((way) | sizeof(type) << 16 | (unsigned long)(group) << 8 | (number)))
#define _IOR(group, number, type)       FAKE_IOC(0x40000000ul, group, number, type)
#define _IOW(group, number, type)       FAKE_IOC(0x80000000ul, group, number, type)
#define _IOWR(group, number, type)      FAKE_IOC(0xc0000000ul, group, number, type)
#define IOCGROUP(command)               (((command) >> 8) & 0xff)
#define SPOTLIGHT_IOC_GET_MOUNT_TIME    _IOR('h', 18, uint32_t)
#define SPOTLIGHT_IOC_GET_LAST_MTIME    _IOR('h', 19, uint32_t)
#ifndef _PC_CASE_SENSITIVE
#define _PC_CASE_SENSITIVE              1001
#define _PC_CASE_PRESERVING             1002
#endif
#ifndef _PC_FILESIZEBITS
#define _PC_FILESIZEBITS                1003
#endif

#endif /* FAKEVFS_H */
