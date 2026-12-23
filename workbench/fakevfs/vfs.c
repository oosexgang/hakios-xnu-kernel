/*
 * The kernel's file system layer for a host test (vfs.h says what it holds its users to): memory with its size
 * remembered, vnodes with their counts, a page cache of 16 KB pages a vnode.
 */
#include "vfs.h"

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

/* ---- vnodes ---- */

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
	bool recycle, dead, pages_asked;
	off_t size;
	struct page *pages;
};

static vnode_t vnodes;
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
	*vpp = vp;
	return 0;
}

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
	if (--vp->count == 0) {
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
	made->data = malloc((size_t)size);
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
	return 1;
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
