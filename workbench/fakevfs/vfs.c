/*
 * The kernel's file system layer for a host test (vfs.h says what it holds its users to): memory with its size
 * remembered, vnodes with their counts, a page cache of 16 KB pages a vnode.
 */
#include "vfs.h"
#include <stdarg.h>

/* ---- memory ---- */

struct block {
	size_t size;
	uint64_t mark;                  /* BLOCK_LIVE, or BLOCK_FREED (the block is kept a while: a double free is told) */
};
#define BLOCK_LIVE              0x4c4956454c495645ull
#define BLOCK_FREED             0x4652454546524545ull

size_t fake_memory;
unsigned fake_refuse_waiting;
struct fake_lock *fake_no_waiting[4];
uint64_t max_mem = 1ull << 30;
unsigned int vm_page_free_count = 1000;

void *
fake_kalloc(size_t size, int flags, bool array)
{
	struct block *block;

	(void)array;
	for (unsigned i = 0; !(flags & Z_NOWAIT) && i < 4 && fake_no_waiting[i] != NULL; i++) {
		if (pthread_mutex_trylock(&fake_no_waiting[i]->mutex) != 0) {
			panic("%zu bytes waited for with a lock held that the pageout daemon takes (%u)", size, i);
		}
		pthread_mutex_unlock(&fake_no_waiting[i]->mutex);
	}
	if (size > KHEAP_MAX_SIZE) {
		if (flags & Z_NOFAIL) {
			panic("trying to kalloc(Z_NOFAIL) with a large size (%zu)", size);
		}
		if (flags & Z_NOWAIT) {
			return NULL;
		}
	}
	if (!(flags & Z_NOFAIL) && fake_refuse_waiting != 0 && --fake_refuse_waiting == 0) {
		return NULL;
	}
	block = malloc(sizeof(*block) + size);
	if (block == NULL) {
		abort();
	}
	block->size = size;
	block->mark = BLOCK_LIVE;
	memset(block + 1, flags & Z_ZERO ? 0 : 0xa5, size);
	fake_memory += size;
	return block + 1;
}

void
fake_kfree(void *memory, size_t size)
{
	struct block *block = (struct block *)memory - 1;

	if (memory == NULL) {
		return;
	}
	if (block->mark != BLOCK_LIVE) {
		panic("%p given back %s", memory, block->mark == BLOCK_FREED ? "twice" : "that was never given");
	}
	if (block->size != size) {
		panic("%zu bytes given back as %zu", block->size, size);
	}
	fake_memory -= size;
	block->mark = BLOCK_FREED;
	memset(memory, 0x5a, size);
	free(block);
}

/* ---- strings, and the calling thread ---- */

int
scnprintf(char *into, size_t size, const char *format, ...)
{
	va_list arguments;
	int length;

	va_start(arguments, format);
	length = vsnprintf(into, size, format, arguments);
	va_end(arguments);
	return size == 0 ? 0 : MIN(length, (int)size - 1);
}

int
copyinstr(user_addr_t from, char *into, size_t size, size_t *length)
{
	const char *text = (const char *)(uintptr_t)from;

	if (text == NULL) {
		return EFAULT;
	}
	*length = strnlen(text, size) + 1;
	if (*length > size) {
		return ENAMETOOLONG;
	}
	memcpy(into, text, *length);
	return 0;
}

integer_t thread_kern_get_pri(thread_t thread) { (void)thread; return 31; }
void thread_runnable_and_run_self(uint64_t *runnable, uint64_t *run) { *runnable = *run = 0; }

/* ---- locks ---- */

void
fake_mtx_init(struct fake_lock *lock)
{
	pthread_mutexattr_t attributes;

	pthread_mutexattr_init(&attributes);
	pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_ERRORCHECK);
	pthread_mutex_init(&lock->mutex, &attributes);
	pthread_mutexattr_destroy(&attributes);
}

int
fake_mtx_lock(struct fake_lock *lock)
{
	if (pthread_mutex_lock(&lock->mutex) != 0) {
		panic("a mutex taken by the thread that has it");
	}
	return 0;
}

int
fake_mtx_unlock(struct fake_lock *lock)
{
	if (pthread_mutex_unlock(&lock->mutex) != 0) {
		panic("a mutex let go of by a thread that does not have it");
	}
	return 0;
}

static bool
rw_mine(lck_rw_t *lock)
{
	return lock->exclusive && pthread_equal(lock->owner, pthread_self());
}

void
lck_rw_lock_exclusive(lck_rw_t *lock)
{
	pthread_mutex_lock(&lock->mutex);
	if (rw_mine(lock)) {
		panic("a lock taken by the thread that has it");
	}
	while (lock->exclusive || lock->shared != 0) {
		pthread_cond_wait(&lock->changed, &lock->mutex);
	}
	lock->exclusive = true;
	lock->owner = pthread_self();
	pthread_mutex_unlock(&lock->mutex);
}

bool
lck_rw_try_lock(lck_rw_t *lock, int type)
{
	bool got;

	(void)type;
	pthread_mutex_lock(&lock->mutex);
	if ((got = !lock->exclusive && lock->shared == 0)) {
		lock->exclusive = true;
		lock->owner = pthread_self();
	}
	pthread_mutex_unlock(&lock->mutex);
	return got;
}

void
lck_rw_unlock_exclusive(lck_rw_t *lock)
{
	pthread_mutex_lock(&lock->mutex);
	if (!rw_mine(lock)) {
		panic("a lock let go of by a thread that does not have it");
	}
	lock->exclusive = false;
	pthread_cond_broadcast(&lock->changed);
	pthread_mutex_unlock(&lock->mutex);
}

void
lck_rw_lock_shared(lck_rw_t *lock)
{
	pthread_mutex_lock(&lock->mutex);
	if (rw_mine(lock)) {
		panic("a lock shared by the thread that has it alone");
	}
	while (lock->exclusive) {
		pthread_cond_wait(&lock->changed, &lock->mutex);
	}
	lock->shared++;
	pthread_mutex_unlock(&lock->mutex);
}

void
lck_rw_unlock_shared(lck_rw_t *lock)
{
	pthread_mutex_lock(&lock->mutex);
	if (lock->shared-- <= 0) {
		panic("a shared lock let go of that nobody has");
	}
	pthread_cond_broadcast(&lock->changed);
	pthread_mutex_unlock(&lock->mutex);
}

void
fake_rw_destroyed(lck_rw_t *lock)
{
	if (lock->exclusive || lock->shared != 0) {
		panic("a lock destroyed that is held");
	}
}

/* ---- vnodes ---- */

struct fake_vfs_context fake_kernel_context, fake_current;

struct page {
	struct page *next;
	uint64_t offset;
	bool dirty;
	uint8_t data[PAGE_SIZE];
};

struct fake_vnode {
	struct fake_vnode *next;        /* (a vnode's memory is never given back: an old pointer with its vid is asked about) */
	struct vnode_fsparam from;
	int (**operations)(void *);
	void *fsnode;
	uint32_t vid;
	int count;
	int used;                       /* (vnode_ref) */
	bool recycle, dead;
	off_t size;
	struct fake_disk *disk;         /* of a device */
	struct page *pages;
};

/* a name the name cache has */
struct name {
	struct name *next;
	vnode_t dvp, vp;                /* (VP NULLVP: known not to be there) */
	size_t length;
	char text[];
};

static struct name *names;
static vnode_t vnodes;
vnode_t rootvnode, fake_buffer_of;
int (*fake_path)(const char *path, vnode_t *vpp);
static uint32_t last_vid;
unsigned fake_vnodes, fake_vnode_refuse, fake_msyncs;
bool fake_privileged;

enum { FAKE_NUMBER_none
#define FAKE_NUMBER(name) , FAKE_NUMBER_##name
FAKE_OPERATIONS(FAKE_NUMBER)
, FAKE_NUMBERS };
#define FAKE_DEFINED(name) struct vnodeop_desc vnop_##name##_desc = { FAKE_NUMBER_##name };
FAKE_OPERATIONS(FAKE_DEFINED)

void
fake_vfs_start(const struct vnodeopv_desc *table)
{
	int (**vector)(void *) = calloc(FAKE_NUMBERS, sizeof(*vector));

	for (const struct vnodeopv_entry_desc *entry = table->opv_desc_ops; entry->opve_op != NULL; entry++) {
		vector[entry->opve_op->number] = entry->opve_impl;
	}
	*table->opv_desc_vector_p = vector;
}

int
fake_vnop(vnode_t vp, int number, void *arguments)
{
	if (vp->dead) {
		panic("operation %d of a vnode that was reclaimed", number);
	}
	return vp->operations[number] != NULL ? vp->operations[number](arguments) : ENOTSUP;
}

int vn_default_error(void *arguments) { (void)arguments; return ENOTSUP; }

int
vnode_create(int flavor, size_t size, void *parameters, vnode_t *vpp)
{
	vnode_t vp;

	(void)flavor;
	(void)size;
	if (fake_vnode_refuse != 0 && --fake_vnode_refuse == 0) {
		return ENFILE;
	}
	vp = calloc(1, sizeof(*vp));
	vp->from = *(struct vnode_fsparam *)parameters;
	vp->operations = vp->from.vnfs_vops;
	vp->fsnode = vp->from.vnfs_fsnode;
	vp->size = vp->from.vnfs_filesize;
	vp->vid = ++last_vid;
	vp->count = 1;
	vp->next = vnodes;
	vnodes = vp;
	fake_vnodes++;
	if (vp->from.vnfs_dvp != NULLVP && vp->from.vnfs_cnp != NULL && !(vp->from.vnfs_flags & VNFS_NOCACHE) &&
	    (vp->from.vnfs_cnp->cn_flags & MAKEENTRY)) {
		cache_enter(vp->from.vnfs_dvp, vp, vp->from.vnfs_cnp);
	}
	*vpp = vp;
	return 0;
}

/* ---- the name cache ---- */

static struct name **
name_at(vnode_t dvp, const struct componentname *cnp)
{
	struct name **at = &names;

	while (*at != NULL && ((*at)->dvp != dvp || (*at)->length != (size_t)cnp->cn_namelen ||
	    memcmp((*at)->text, cnp->cn_nameptr, (size_t)cnp->cn_namelen) != 0)) {
		at = &(*at)->next;
	}
	return at;
}

static void
name_gone(struct name **at)
{
	struct name *name = *at;

	*at = name->next;
	free(name);
}

int
cache_lookup(vnode_t dvp, vnode_t *vpp, struct componentname *cnp)
{
	struct name **at = name_at(dvp, cnp);

	if (*at == NULL) {
		return 0;
	}
	if ((*at)->vp != NULLVP) {
		*vpp = (*at)->vp;
		return vnode_get(*vpp) == 0 ? -1 : 0;
	}
	if (cnp->cn_nameiop == CREATE || cnp->cn_nameiop == RENAME) {
		name_gone(at);
		return 0;
	}
	return ENOENT;
}

void
cache_enter(vnode_t dvp, vnode_t vp, struct componentname *cnp)
{
	struct name **at = name_at(dvp, cnp), *name;

	if (*at != NULL) {
		name_gone(at);
	}
	name = calloc(1, sizeof(*name) + (size_t)cnp->cn_namelen);
	*name = (struct name){ .next = names, .dvp = dvp, .vp = vp, .length = (size_t)cnp->cn_namelen };
	memcpy(name->text, cnp->cn_nameptr, name->length);
	names = name;
}

static void
names_forgotten(vnode_t vp, bool negative_only)
{
	for (struct name **at = &names; *at != NULL;) {
		if (((*at)->dvp == vp && (!negative_only || (*at)->vp == NULLVP)) || (!negative_only && (*at)->vp == vp)) {
			name_gone(at);
		} else {
			at = &(*at)->next;
		}
	}
}

void cache_purge(vnode_t vp) { names_forgotten(vp, false); }
void cache_purge_negatives(vnode_t vp) { names_forgotten(vp, true); }

int
vnode_lookup(const char *path, int flags, vnode_t *vpp, vfs_context_t context)
{
	(void)flags;
	(void)context;
	return fake_path != NULL ? fake_path(path, vpp) : ENOENT;
}

/* ---- a vnode's end ---- */

static void
reclaim(vnode_t vp)
{
	(void)ubc_msync(vp, 0, vp->size, NULL, UBC_PUSHDIRTY);
	(void)VNOP(vp, reclaim, .a_vp = vp);
	if (vp->fsnode != NULL) {
		panic("a vnode reclaimed with its node still on it");
	}
	for (struct page *page; (page = vp->pages) != NULL;) {
		vp->pages = page->next;
		free(page);
	}
	cache_purge(vp);
	vp->dead = true;
	vp->vid = 0;
	fake_vnodes--;
}

int
vnode_get(vnode_t vp)
{
	if (vp->dead) {
		return ENOENT;
	}
	vp->count++;
	return 0;
}

int
vnode_getwithvid(vnode_t vp, uint32_t vid)
{
	return vp->vid == vid ? vnode_get(vp) : ENOENT;
}

int
vnode_put(vnode_t vp)
{
	if (vp->dead || vp->count <= 0) {
		panic("a vnode let go of that nobody holds");
	}
	if (--vp->count == 0 && vp->disk == NULL) {
		(void)VNOP(vp, inactive, .a_vp = vp);
		if (vp->recycle && vp->count == 0) {
			reclaim(vp);
		}
	}
	return 0;
}

void
vnode_recycle(vnode_t vp)
{
	vp->recycle = true;
}

void
fake_evict(vnode_t vp)
{
	if (!vp->dead) {
		if (vp->count != 0) {
			panic("a vnode evicted that is held %d times", vp->count);
		}
		reclaim(vp);
	}
}

void
fake_vfs_crash(mount_t mp)
{
	for (vnode_t vp = vnodes; vp != NULL; vp = vp->next) {
		if (!vp->dead && vp->from.vnfs_mp == mp) {
			for (struct page *page; (page = vp->pages) != NULL;) {
				vp->pages = page->next;
				free(page);
			}
			cache_purge(vp);
			vp->dead = true;
			vp->vid = 0;
			fake_vnodes--;
		}
	}
}

int
vflush(mount_t mp, vnode_t skip, int flags)
{
	for (vnode_t vp = vnodes; vp != NULL; vp = vp->next) {
		if (!vp->dead && vp->from.vnfs_mp == mp && vp != skip && vp->count != 0 && !(flags & FORCECLOSE)) {
			return EBUSY;
		}
	}
	for (vnode_t vp = vnodes; vp != NULL; vp = vp->next) {
		if (!vp->dead && vp->from.vnfs_mp == mp && vp != skip) {
			reclaim(vp);
		}
	}
	return 0;
}

int
vnode_iterate(mount_t mp, int flags, int (*call)(vnode_t vp, void *argument), void *argument)
{
	(void)flags;
	for (vnode_t vp = vnodes; vp != NULL; vp = vp->next) {
		if (!vp->dead && vp->from.vnfs_mp == mp && vnode_get(vp) == 0) {
			(void)call(vp, argument);
			vnode_put(vp);
		}
	}
	return 0;
}

int vnode_isrecycled(vnode_t vp) { return vp->recycle; }
int vnode_ref(vnode_t vp) { vp->used++; return 0; }
void vnode_rele(vnode_t vp) { vp->used--; }
uint32_t vnode_vid(vnode_t vp) { return vp->vid; }
void *vnode_fsnode(vnode_t vp) { return vp->fsnode; }
void vnode_clearfsnode(vnode_t vp) { vp->fsnode = NULL; }
enum vtype vnode_vtype(vnode_t vp) { return vp->from.vnfs_vtype; }
mount_t vnode_mount(vnode_t vp) { return vp->from.vnfs_mp; }
int vnode_isinuse(vnode_t vp, int count) { return vp->count > count + 1; }
bool darwin_vm_privileged(void) { return fake_privileged; }

/* ---- the page cache ---- */

/* some pages of a file while they are read or written: a copy, which is the cache's once it is committed */
struct fake_upl {
	vnode_t vp;
	uint64_t offset;
	uint32_t size, left;            /* (what was neither committed nor aborted yet) */
	bool mapped;
	uint8_t *data;
};

static struct page *
page_at(vnode_t vp, uint64_t offset)
{
	struct page *page = vp->pages;

	while (page != NULL && page->offset != offset) {
		page = page->next;
	}
	return page;
}

static struct page *
page_made(vnode_t vp, uint64_t offset)
{
	struct page *page = page_at(vp, offset);

	if (page == NULL) {
		page = calloc(1, sizeof(*page));
		page->offset = offset;
		page->next = vp->pages;
		vp->pages = page;
	}
	return page;
}

static void
page_dropped(vnode_t vp, uint64_t offset)
{
	for (struct page **at = &vp->pages; *at != NULL; at = &(*at)->next) {
		if ((*at)->offset == offset) {
			struct page *page = *at;

			*at = page->next;
			free(page);
			return;
		}
	}
}

int
ubc_create_upl_kernel(vnode_t vp, off_t offset, int size, upl_t *upl, upl_page_info_t **pl, int flags, int tag)
{
	upl_t made = calloc(1, sizeof(*made));

	(void)flags;
	(void)tag;
	made->vp = vp;
	made->offset = (uint64_t)offset;
	made->size = made->left = (uint32_t)size;
	if (posix_memalign((void **)&made->data, PAGE_SIZE, (size_t)size) != 0) {
		abort();
	}
	memset(made->data, 0xa5, (size_t)size);
	for (uint32_t at = 0; at < made->size; at += PAGE_SIZE) {
		struct page *page = page_at(vp, made->offset + at);

		if (page != NULL) {
			memcpy(made->data + at, page->data, PAGE_SIZE);
		}
	}
	*upl = made;
	if (pl != NULL) {
		*pl = made;
	}
	return KERN_SUCCESS;
}

bool upl_valid_page(upl_page_info_t *pl, int index) { return upl_page_present(pl, index); }

/* (a number is 32 bits and a host's address may need more: numbers are counted from the first page anyone asked for) */
static uint64_t aperture;

ppnum_t
fake_phys_page(upl_page_info_t *pl, int index)
{
	const uint64_t page = ((uint64_t)(uintptr_t)pl->data >> PAGE_SHIFT) + (uint64_t)index;

	if (aperture == 0) {
		aperture = page - (1u << 31);
	}
	if (index < 0 || (uint32_t)index >= pl->size / PAGE_SIZE || page - aperture > UINT32_MAX) {
		panic("page %d of a page list of %u bytes", index, pl->size);
	}
	return (ppnum_t)(page - aperture);
}

vm_map_address_t fake_phystokv(uint64_t pa) { return pa + (aperture << PAGE_SHIFT); }

bool upl_page_present(upl_page_info_t *pl, int index) { return page_at(pl->vp, pl->offset + (uint64_t)index * PAGE_SIZE) != NULL; }

int
ubc_upl_map(upl_t upl, vm_offset_t *address)
{
	if (upl->mapped) {
		panic("a page list mapped twice");
	}
	upl->mapped = true;
	*address = (vm_offset_t)upl->data;
	return KERN_SUCCESS;
}

int
ubc_upl_unmap(upl_t upl)
{
	if (!upl->mapped) {
		panic("a page list unmapped that was not mapped");
	}
	upl->mapped = false;
	return KERN_SUCCESS;
}

static void
upl_done(upl_t upl, uint32_t offset, uint32_t size)
{
	if (upl->mapped || offset + size > upl->size || size > upl->left) {
		panic("%u bytes at %u of a page list of %u finished, %u left%s", size, offset, upl->size, upl->left, upl->mapped ? ", mapped" : "");
	}
	upl->left -= size;
	if (upl->left == 0) {
		free(upl->data);
		free(upl);
	}
}

int
ubc_upl_commit_range(upl_t upl, uint32_t offset, uint32_t size, int flags)
{
	for (uint32_t at = offset; at < offset + size; at += PAGE_SIZE) {
		struct page *page = page_made(upl->vp, upl->offset + at);

		memcpy(page->data, upl->data + at, PAGE_SIZE);
		if (flags & UPL_COMMIT_CLEAR_DIRTY) {
			page->dirty = false;
		}
	}
	upl_done(upl, offset, size);
	return KERN_SUCCESS;
}

int
ubc_upl_abort_range(upl_t upl, uint32_t offset, uint32_t size, int flags)
{
	(void)flags;
	upl_done(upl, offset, size);
	return KERN_SUCCESS;
}

off_t ubc_getsize(vnode_t vp) { return vp->size; }

int
ubc_setsize(vnode_t vp, off_t size)
{
	struct page *next;

	for (struct page *page = vp->pages; page != NULL; page = next) {
		next = page->next;
		if (page->offset >= (uint64_t)size) {
			page_dropped(vp, page->offset);
		} else if (page->offset + PAGE_SIZE > (uint64_t)size && size < vp->size) {
			memset(page->data + (size - (off_t)page->offset), 0, PAGE_SIZE - (size_t)(size - (off_t)page->offset));
		}
	}
	vp->size = size;
	return 0;
}

int
ubc_msync(vnode_t vp, off_t from, off_t to, off_t *resid, int flags)
{
	int error = 0;

	(void)resid;
	(void)flags;
	fake_msyncs++;
	for (struct page *page = vp->pages; page != NULL; page = page->next) {
		if (page->dirty && (off_t)page->offset >= from && (off_t)page->offset < to) {
			upl_t upl;
			int one;

			ubc_create_upl_kernel(vp, (off_t)page->offset, PAGE_SIZE, &upl, NULL, 0, 0);
			one = VNOP(vp, pageout, .a_vp = vp, .a_pl = upl, .a_f_offset = (off_t)page->offset, .a_size = PAGE_SIZE);
			error = error ? error : one;
		}
	}
	return error;
}

int ubc_pages_resident(vnode_t vp) { return vp->pages != NULL; }

int
ubc_page_op(vnode_t vp, off_t offset, int ops, uint32_t *physical, int *flags)
{
	(void)ops;
	(void)physical;
	(void)flags;
	return page_at(vp, (uint64_t)offset) != NULL ? KERN_SUCCESS : KERN_FAILURE;
}

uint8_t *
fake_mapped(vnode_t vp, uint64_t offset, bool write)
{
	const uint64_t start = offset & ~(uint64_t)PAGE_MASK;
	struct page *page = page_at(vp, start);

	if (page == NULL) {
		upl_t upl;

		ubc_create_upl_kernel(vp, (off_t)start, PAGE_SIZE, &upl, NULL, 0, 0);
		if (VNOP(vp, pagein, .a_vp = vp, .a_pl = upl, .a_f_offset = (off_t)start, .a_size = PAGE_SIZE) != 0) {
			return NULL;            /* (SIGBUS) */
		}
		page = page_at(vp, start);
	}
	page->dirty = page->dirty || write;
	return page->data + (offset & PAGE_MASK);
}

int
fake_uiomove(caddr_t kernel, int n, struct uio *uio)
{
	if (fake_buffer_of != NULLVP) {
		const struct page *page = page_at(fake_buffer_of, 0);

		if (page != NULL && !page->dirty) {
			page_dropped(fake_buffer_of, 0);
		}
		if (fake_mapped(fake_buffer_of, 0, false) == NULL) {
			return EFAULT;
		}
	}
	return (uiomove)(kernel, n, uio);
}

int
cluster_copy_ubc_data(vnode_t vp, struct uio *uio, int *resid, int dirty)
{
	int error = 0;

	(void)dirty;
	while (*resid > 0 && error == 0) {
		const uint64_t offset = (uint64_t)uio_offset(uio), start = offset & ~(uint64_t)PAGE_MASK;
		const int length = (int)MIN((uint64_t)*resid, start + PAGE_SIZE - offset);
		struct page *page = page_at(vp, start);

		if (page == NULL) {
			break;
		}
		if ((error = uiomove((caddr_t)page->data + (offset - start), length, uio)) == 0) {
			*resid -= length;
		}
	}
	return error;
}

int
cluster_copy_upl_data(struct uio *uio, upl_t upl, int offset, int *resid)
{
	int error;

	if (offset < 0 || *resid < 0 || (uint64_t)offset + (uint64_t)*resid > upl->size) {
		panic("%d bytes at %d of a page list of %u", *resid, offset, upl->size);
	}
	if ((error = uiomove((caddr_t)upl->data + offset, *resid, uio)) == 0) {
		*resid = 0;
	}
	return error;
}

/* ---- the disk ---- */

struct disk_buf {
	struct buf buf;                 /* (first: a buf_t is this) */
	vnode_t vp;
};

vnode_t
fake_disk_vnode(struct fake_disk *disk)
{
	vnode_t vp = calloc(1, sizeof(*vp));

	disk->safe = malloc(disk->size);
	memcpy(disk->safe, disk->data, disk->size);
	disk->written = calloc(1, disk->size / disk->block);
	vp->disk = disk;
	vp->count = 1;
	vp->from.vnfs_vtype = VBLK;
	return vp;
}

static int
disk_io(struct fake_disk *disk, bool write, uint64_t offset, void *data, size_t size)
{
	uint64_t *const fail = write ? &disk->fail_write : &disk->fail_read;

	if (offset % disk->block != 0 || size % disk->block != 0 || offset + size > disk->size) {
		panic("%zu bytes at %llu of a disk of %llu in blocks of %u", size, (unsigned long long)offset, (unsigned long long)disk->size, disk->block);
	}
	*(write ? &disk->writes : &disk->reads) += 1;
	if (*fail != 0 && --*fail == 0) {
		*fail = disk->fail_once ? 0 : 1;
		return EIO;
	}
	if (write) {
		memcpy(disk->data + offset, data, size);
		memset(disk->written + offset / disk->block, 1, size / disk->block);
	} else {
		memcpy(data, disk->data + offset, size);
	}
	return 0;
}

void
fake_disk_crash(struct fake_disk *disk, unsigned seed)
{
	for (uint64_t block = 0; block < disk->size / disk->block; block++) {
		if (disk->written[block]) {
			seed = seed * 1103515245u + 12345u;
			if (seed & 0x10000) {
				memcpy(disk->safe + block * disk->block, disk->data + block * disk->block, disk->block);
			}
			disk->written[block] = 0;
		}
	}
	memcpy(disk->data, disk->safe, disk->size);
}

buf_t
buf_alloc(vnode_t vp)
{
	struct disk_buf *bp = calloc(1, sizeof(*bp));

	bp->vp = vp;
	return &bp->buf;
}

void buf_free(buf_t bp) { free(bp); }

/* a block of metadata, read into memory of its own */
int
buf_meta_bread(vnode_t vp, daddr64_t block, int size, kauth_cred_t cred, buf_t *bpp)
{
	buf_t bp = buf_alloc(vp);

	(void)cred;
	bp->data = malloc((size_t)size);
	bp->count = (uint32_t)size;
	*bpp = bp;
	if ((uint64_t)block >= vp->disk->size / vp->disk->block) {
		return bp->error = ENXIO;               /* (a device answers for what it has not; the page cache's I/O is held to it) */
	}
	return bp->error = disk_io(vp->disk, false, (uint64_t)block * vp->disk->block, bp->data, (size_t)size);
}

void
buf_brelse(buf_t bp)
{
	free(bp->data);
	free(bp);
}
vnode_t buf_vnode(buf_t bp) { return ((struct disk_buf *)(void *)bp)->vp; }

int
VNOP_STRATEGY(buf_t bp)
{
	struct fake_disk *disk = buf_vnode(bp)->disk;

	bp->error = disk_io(disk, !(bp->flags & B_READ), (uint64_t)bp->blkno * disk->block, bp->data, bp->count);
	return 0;
}

int
VNOP_IOCTL(vnode_t vp, unsigned long command, caddr_t data, int flags, vfs_context_t context)
{
	struct fake_disk *disk = vp->disk;

	(void)flags;
	(void)context;
	switch (command) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)(void *)data = disk->block;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*(uint64_t *)(void *)data = disk->size / disk->block;
		return 0;
	case DKIOCSYNCHRONIZE:
	case DKIOCSYNCHRONIZECACHE:
		disk->flushes++;
		for (uint64_t block = 0; block < disk->size / disk->block; block++) {
			if (disk->written[block]) {
				memcpy(disk->safe + block * disk->block, disk->data + block * disk->block, disk->block);
				disk->written[block] = 0;
			}
		}
		return 0;
	}
	return ENOTTY;
}

/* ---- the cluster ---- */

void (*fake_writing)(vnode_t vp);
bool fake_push_early;

/* SIZE bytes from OFFSET of a file, between DATA and the blocks its file system says they are in */
static int
cluster_io(vnode_t vp, bool write, uint64_t offset, uint8_t *data, size_t size)
{
	while (size > 0) {
		struct fake_disk *disk;
		daddr64_t block = -2;
		size_t run = 0;
		int error = VNOP(vp, blockmap, .a_vp = vp, .a_foffset = (off_t)offset, .a_size = size, .a_bpn = &block, .a_run = &run,
		    .a_flags = write ? VNODE_WRITE : VNODE_READ);

		if (error != 0) {
			return error;
		}
		if (block == -2 || run == 0 || run > size || (write && block == -1)) {
			panic("%zu bytes at %llu to %s: block %lld, a run of %zu", size, (unsigned long long)offset, write ? "write" : "read",
			    (long long)block, run);
		}
		if (block == -1) {
			memset(data, 0, run);
		} else {
			disk = vnode_mount(vp)->disk;
			if ((error = disk_io(disk, write, (uint64_t)block * disk->block, data, run)) != 0) {
				return error;
			}
		}
		data += run;
		offset += run;
		size -= run;
	}
	return 0;
}

/* a page to the disk: what is behind the file's end goes out as zeros, to the block's end */
static int
page_written(vnode_t vp, uint64_t offset, uint8_t *data, off_t size)
{
	size_t length = PAGE_SIZE;

	if (offset + PAGE_SIZE > (uint64_t)size) {
		length = (size_t)((uint64_t)size - offset);
		memset(data + length, 0, PAGE_SIZE - length);
		length = (length + 4095) & ~(size_t)4095;
	}
	return cluster_io(vp, true, offset, data, length);
}

static int
page_read(vnode_t vp, uint64_t offset, uint8_t *data, off_t size)
{
	size_t length = offset + PAGE_SIZE > (uint64_t)size ? (size_t)((uint64_t)size - offset) : PAGE_SIZE;
	int error = cluster_io(vp, false, offset, data, (length + 4095) & ~(size_t)4095);

	memset(data + length, 0, PAGE_SIZE - length);
	return error;
}

int
cluster_read(vnode_t vp, struct uio *uio, off_t size, int flags)
{
	(void)flags;
	while (uio_resid(uio) > 0 && uio_offset(uio) < size) {
		const uint64_t offset = (uint64_t)uio_offset(uio), start = offset & ~(uint64_t)PAGE_MASK;
		const size_t in = (size_t)(offset - start), length = (size_t)MIN((uint64_t)MIN(PAGE_SIZE - in, (size_t)uio_resid(uio)), (uint64_t)size - offset);
		struct page *page = page_at(vp, start);
		int error;

		if (page == NULL) {
			page = page_made(vp, start);
			if ((error = page_read(vp, start, page->data, size)) != 0) {
				page_dropped(vp, start);
				return error;
			}
		}
		if ((error = uiomove((caddr_t)page->data + in, (int)length, uio)) != 0) {
			return error;
		}
	}
	return 0;
}

/* (as cluster_write_copy() does it: with IO_HEADZEROFILL every page from HEAD on is made, zero; without it only the write's own) */
int
cluster_write(vnode_t vp, struct uio *uio, off_t old_size, off_t new_size, off_t head, off_t tail, int flags)
{
	struct uio nothing = { .offset = new_size };    /* (no uio: only the zeroes, from HEAD to the new end) */
	const uint64_t first = (uint64_t)uio_offset(uio = uio != NULL ? uio : &nothing);
	uint64_t zero = first & ~(uint64_t)PAGE_MASK;
	int error = 0;

	(void)tail;
	if (fake_writing != NULL) {
		fake_writing(vp);
	}
	if ((flags & IO_HEADZEROFILL) && head < (off_t)first) {
		zero = (uint64_t)head;
	} else if ((off_t)zero < old_size) {
		zero = first;                   /* (the page has something of the file in it) */
	}
	while (error == 0 && (zero < first || uio_resid(uio) > 0)) {
		const uint64_t at = zero < first ? zero : (uint64_t)uio_offset(uio), start = at & ~(uint64_t)PAGE_MASK;
		struct page *page = page_at(vp, start);
		const size_t in = (size_t)(at - start);

		if (page == NULL) {
			const bool whole = zero >= first && in == 0 && ((size_t)uio_resid(uio) >= PAGE_SIZE || (off_t)(at + (uint64_t)uio_resid(uio)) >= old_size);

			page = page_made(vp, start);
			if (!whole && (off_t)start < old_size && (error = page_read(vp, start, page->data, old_size)) != 0) {
				page_dropped(vp, start);
				break;
			}
		}
		if (zero < first) {
			const size_t length = (size_t)MIN((uint64_t)(PAGE_SIZE - in), first - zero);

			memset(page->data + in, 0, length);
			zero += length;
		} else {
			error = uiomove((caddr_t)page->data + in, (int)MIN((size_t)uio_resid(uio), PAGE_SIZE - in), uio);
			if (error == 0 && uio_resid(uio) == 0 && uio_offset(uio) == new_size && new_size > old_size) {
				memset(page->data + ((size_t)new_size - start), 0, PAGE_SIZE - ((size_t)new_size - start));
			}
		}
		page->dirty = true;
		if (fake_push_early && error == 0) {
			page->dirty = (error = page_written(vp, start, page->data, MAX(old_size, uio_offset(uio)))) != 0;
		}
	}
	return error;
}

int
cluster_push(vnode_t vp, int flags)
{
	return cluster_push_err(vp, flags, NULL, NULL, NULL);
}

int
cluster_push_err(vnode_t vp, int flags, int (*callback)(buf_t, void *), void *argument, int *errorp)
{
	int error = 0;

	(void)callback;
	(void)argument;
	for (struct page *page = vp->pages; page != NULL && error == 0; page = page->next) {
		if (page->dirty && (off_t)page->offset < vp->size && (error = page_written(vp, page->offset, page->data, vp->size)) == 0) {
			page->dirty = false;
		}
	}
	if (errorp != NULL) {
		*errorp = error;
	}
	return flags & IO_SYNC ? 8 : 0;                 /* (MAX_CLUSTERS: the empty slots of the vnode's write-behind) */
}

int
cluster_pagein(vnode_t vp, upl_t upl, uint32_t upl_offset, off_t offset, int size, off_t file_size, int flags)
{
	int error = offset >= file_size || size != PAGE_SIZE ? EINVAL : page_read(vp, (uint64_t)offset, upl->data + upl_offset, file_size);

	if (!(flags & UPL_NOCOMMIT)) {
		if (error) {
			ubc_upl_abort_range(upl, upl_offset, (uint32_t)size, UPL_ABORT_ERROR | UPL_ABORT_FREE_ON_EMPTY);
		} else {
			ubc_upl_commit_range(upl, upl_offset, (uint32_t)size, UPL_COMMIT_CLEAR_DIRTY | UPL_COMMIT_FREE_ON_EMPTY);
		}
	}
	return error;
}

int
cluster_pageout(vnode_t vp, upl_t upl, uint32_t upl_offset, off_t offset, int size, off_t file_size, int flags)
{
	int error = offset >= file_size || size != PAGE_SIZE ? EINVAL : page_written(vp, (uint64_t)offset, upl->data + upl_offset, file_size);

	if (!(flags & UPL_NOCOMMIT)) {
		if (error) {
			ubc_upl_abort_range(upl, upl_offset, (uint32_t)size, UPL_ABORT_FREE_ON_EMPTY);
		} else {
			ubc_upl_commit_range(upl, upl_offset, (uint32_t)size, UPL_COMMIT_CLEAR_DIRTY | UPL_COMMIT_FREE_ON_EMPTY);
		}
	}
	return error;
}
