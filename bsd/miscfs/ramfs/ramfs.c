/*
 * ramfs: a read-write filesystem that lives entirely in kernel memory.
 *
 * The open-source kernel has no writable filesystem of its own, and the
 * bring-up system has no storage driver, so /private/var and /tmp are kept
 * here. Everything is lost at shutdown.
 *
 * Nodes (files, directories, symlinks, socket names, named pipes) are plain kernel
 * structures; a directory is a list of (name, node) entries, so hard links
 * are just two entries naming one node. File contents are kept in
 * individually allocated pages hanging off the node -- pageable kernel memory, slabs of it (ramfs_page_alloc),
 * which the VM's compressor takes when it lies cold, as it takes any process's. That copy is the truth:
 * read() and write() go straight to it, and the page cache is used only for
 * mmap, with page-in and page-out copying between the two. After a write(),
 * the pages of the page cache that hold what was written are brought up to
 * date in place (ramfs_refresh_cache()).
 *
 * One mutex per mount guards all of it. It is never held while user memory
 * is touched (a fault there could come back to this filesystem as a
 * page-in): data moves through a bounce buffer instead.
 *
 * A node lives while it is named by a directory or has a vnode; after the
 * last unlink it is freed when its vnode is reclaimed. *
 * The files: this one, nodes and their pages; ramfs_vnops.c, the vnode operations and their tables;
 * ramfs_xattr.c, extended attributes; ramfs_clone.c, clonefile(2); ramfs_vfsops.c, mounting. What they
 * share is in ramfs.h.
 */

#include "ramfs.h"

/* file pages in use on all the mounts together (each mount has its own lock): for the kernel's memory report */
_Atomic uint64_t ramfs_pages_in_use;
extern unsigned int vm_page_free_count;      /* osfmk/vm/vm_resident.c, for a refusal's line */

LCK_GRP_DECLARE(ramfs_lck_grp, "ramfs");

/* ------------------------------------------------------------------------ */
/* Nodes                                                                    */

struct ramfs_node *
ramfs_node_alloc(struct ramfs_mount *rm, enum vtype type, struct vnode_attr *vap)
{
	struct ramfs_node *node = kalloc_type(struct ramfs_node, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	struct timespec now;

	nanotime(&now);
	node->rn_mount = rm;
	node->rn_type = type;
	node->rn_mode = type == VLNK ? 0755 : (type == VDIR ? 0755 : 0644);
	/*
	 * darwin: a protection class for every file. Darwin 26 checks the class of what it stores (PosterBoard's data
	 * store must be NSFileProtectionNone throughout, and migrates it there when it is not); without one the check
	 * fails, setting it fails, and the wallpaper store is never made. The class is kept and told, nothing is
	 * encrypted. One not asked for is its directory's, as APFS gives it (ramfs_make), and the root's is C, the data
	 * volume's default on a phone (NSFileProtectionCompleteUntilFirstUserAuthentication): with D for every file not
	 * given one, spotlightknowledged found its DocumentProcessing directory "NSURLFileProtectionNone", made it again,
	 * found it so again and stopped with a fatal error, over and over (27.11).
	 */
	node->rn_dpclass = PROTECTION_CLASS_C;
	node->rn_gencount = 1;
	node->rn_atime = node->rn_mtime = node->rn_ctime = node->rn_btime = now;
	TAILQ_INIT(&node->rn_entries);
	TAILQ_INIT(&node->rn_xattrs);
	lck_rw_init(&node->rn_io_lock, &ramfs_lck_grp, LCK_ATTR_NULL);

	if (vap != NULL) {
		if (VATTR_IS_ACTIVE(vap, va_mode)) {
			node->rn_mode = vap->va_mode & ALLPERMS;
			VATTR_SET_SUPPORTED(vap, va_mode);
		}
		if (VATTR_IS_ACTIVE(vap, va_uid)) {
			node->rn_uid = vap->va_uid;
			VATTR_SET_SUPPORTED(vap, va_uid);
		}
		if (VATTR_IS_ACTIVE(vap, va_gid)) {
			node->rn_gid = vap->va_gid;
			VATTR_SET_SUPPORTED(vap, va_gid);
		}
		if (VATTR_IS_ACTIVE(vap, va_flags)) {
			node->rn_bsdflags = vap->va_flags;
			VATTR_SET_SUPPORTED(vap, va_flags);
		}
		if (VATTR_IS_ACTIVE(vap, va_create_time)) {
			node->rn_btime = vap->va_create_time;
			VATTR_SET_SUPPORTED(vap, va_create_time);
		}
		if (VATTR_IS_ACTIVE(vap, va_modify_time)) {
			node->rn_mtime = vap->va_modify_time;
			VATTR_SET_SUPPORTED(vap, va_modify_time);
		}
		if (VATTR_IS_ACTIVE(vap, va_access_time)) {
			node->rn_atime = vap->va_access_time;
			VATTR_SET_SUPPORTED(vap, va_access_time);
		}
		if (VATTR_IS_ACTIVE(vap, va_change_time)) {
			node->rn_ctime = vap->va_change_time;
			VATTR_SET_SUPPORTED(vap, va_change_time);
		}
		if (VATTR_IS_ACTIVE(vap, va_dataprotect_class)) {
			node->rn_dpclass = vap->va_dataprotect_class;
			VATTR_SET_SUPPORTED(vap, va_dataprotect_class);
		}
		VATTR_SET_SUPPORTED(vap, va_type);
	}
	return node;
}

/*
 * A file's pages. They were first zone memory, then a wired page of kernel_map each, as the contents of a RAM disk
 * are -- and /private/var, kept across boots by var_store, came to a gigabyte of the 4.2 GB this kernel has (its
 * map caches, IconServices', the window server's shaders, locationd's and the rest, cold nearly all of it), wired:
 * the VM could neither compress any of it nor give its room to anything else, and what it took back instead was the
 * pages of the system's libraries -- code. Opening an application read 2 to 46 MB of them from the flash again each
 * time (kern.darwin.ufs_bytes), SpringBoard waiting on the reads, the hashing of the pages and their inflating
 * (darwin_prof: ufs_request, ccsha256, libdeflate the most of its kernel samples), the opening animation standing
 * still for 210-320 ms (26.11). So the pages are pageable kernel memory now, as imageboot's RAM disks are: slabs of
 * RAMFS_SLAB_PAGES pages (kmem_alloc KMA_PAGEABLE), each page of a slab given out on its own, a slab given back to
 * the VM whole once none of its pages is in use. Cold pages go to the compressor like any process's. (A page given
 * back stays in its slab till it is given out again, zeroed then: the VM's REUSABLE hint is refused on kernel_map --
 * vm_map.c's "map->pmap != kernel_pmap" -- and a cold one costs the compressor what it holds, nothing for zeros.)
 *
 * A page of a slab can be compressed, so touching it can fault, and the fault can wait for memory: the mount lock
 * may be held across that (it is not a spin lock), but the pageout daemon must never wait for the mount lock in
 * turn -- ramfs_pageout only tries it (darwin_vm_privileged), and the page stays dirty for another round.
 *
 * That daemon also takes ramfs_slab_lock (a page of a mapping's that the file has none for yet), so nothing waits for
 * memory with it held: what a new slab needs is allocated before.
 *
 * wait=false: never wait for memory (the page-out path): a page never used of a slab (zero, untouched) or a slab
 * made without waiting. wait=true: a page given back before one never used, whose memory would be more.
 */
#define RAMFS_SLAB_PAGES        128u    /* 2 MB a slab */
struct ramfs_slab {
	vm_offset_t base;
	uint64_t    used[RAMFS_SLAB_PAGES / 64];        /* given out */
	uint64_t    touched[RAMFS_SLAB_PAGES / 64];     /* given out before: to be zeroed when given out again */
	uint32_t    nused, ntouched;                    /* how many of each (every page used was touched) */
	TAILQ_ENTRY(ramfs_slab) fresh_link, back_link;
};
static LCK_MTX_DECLARE(ramfs_slab_lock, &ramfs_lck_grp);
static struct ramfs_slab **ramfs_slabs;         /* by base, ascending */
static uint32_t ramfs_nslabs, ramfs_slabs_room;
static TAILQ_HEAD(, ramfs_slab) ramfs_slabs_fresh = TAILQ_HEAD_INITIALIZER(ramfs_slabs_fresh);  /* with a page never used */
static TAILQ_HEAD(, ramfs_slab) ramfs_slabs_back = TAILQ_HEAD_INITIALIZER(ramfs_slabs_back);    /* with a page given back */
static _Atomic uint64_t ramfs_slab_bytes;              /* pageable memory held for pages (the kernel's memory report) */

/* the slab holding ADDR, by its base (ramfs_slab_lock held) */
static struct ramfs_slab *
ramfs_slab_of(vm_offset_t addr, uint32_t *at)
{
	uint32_t lo = 0, hi = ramfs_nslabs;

	while (lo < hi) {
		uint32_t mid = (lo + hi) / 2;

		if (addr < ramfs_slabs[mid]->base) {
			hi = mid;
		} else if (addr >= ramfs_slabs[mid]->base + RAMFS_SLAB_PAGES * PAGE_SIZE) {
			lo = mid + 1;
		} else {
			*at = mid;
			return ramfs_slabs[mid];
		}
	}
	return NULL;
}

/* a free page, from the first slab with one: no slab that is full is looked at (ramfs_slab_lock held) */
static void *
ramfs_slab_take(bool wait, bool *zero)
{
	/* (a page given back wants zeroing, and touching it may wait for memory) */
	struct ramfs_slab *slab = wait ? TAILQ_FIRST(&ramfs_slabs_back) : NULL;
	const bool again = slab != NULL;

	if (slab == NULL && (slab = TAILQ_FIRST(&ramfs_slabs_fresh)) == NULL) {
		return NULL;
	}
	for (uint32_t w = 0; w < RAMFS_SLAB_PAGES / 64; w++) {
		const uint64_t free = again ? slab->touched[w] & ~slab->used[w] : ~slab->touched[w];

		if (free == 0) {
			continue;
		}
		const uint32_t bit = (uint32_t)__builtin_ctzll(free);

		slab->used[w] |= 1ull << bit;
		slab->nused++;
		if (!again) {
			slab->touched[w] |= 1ull << bit;
			if (++slab->ntouched == RAMFS_SLAB_PAGES) {
				TAILQ_REMOVE(&ramfs_slabs_fresh, slab, fresh_link);
			}
		} else if (slab->nused == slab->ntouched) {
			TAILQ_REMOVE(&ramfs_slabs_back, slab, back_link);
		}
		*zero = again;
		return (void *)(slab->base + (w * 64 + bit) * PAGE_SIZE);
	}
	panic("ramfs: a slab listed with a page free has none");
}

/* room in the table for one slab more; false: no memory for it. The lock is held on entry and return, dropped to allocate */
static bool
ramfs_slabs_reserve(bool wait)
{
	while (ramfs_nslabs == ramfs_slabs_room) {
		const uint32_t had = ramfs_slabs_room, room = had ? 2 * had : 64;
		struct ramfs_slab **more, **old = NULL;

		lck_mtx_unlock(&ramfs_slab_lock);
		more = kalloc_type(struct ramfs_slab *, room, (wait ? Z_WAITOK : Z_NOWAIT) | Z_ZERO);
		lck_mtx_lock(&ramfs_slab_lock);
		if (more == NULL) {
			return ramfs_nslabs < ramfs_slabs_room;
		}
		if (ramfs_slabs_room == had) {
			old = ramfs_slabs;
			if (old != NULL) {
				memcpy(more, old, ramfs_nslabs * sizeof(*more));
			}
			ramfs_slabs = more;
			ramfs_slabs_room = room;
			more = NULL;
		}
		if (more != NULL) {
			kfree_type(struct ramfs_slab *, room, more);    /* (somebody else made it larger meanwhile) */
		}
		if (old != NULL) {
			kfree_type(struct ramfs_slab *, had, old);
		}
	}
	return true;
}

void *
ramfs_page_alloc(bool wait)
{
	struct ramfs_slab *slab;
	vm_offset_t base = 0;
	bool zero = false;
	void *page;

	lck_mtx_lock(&ramfs_slab_lock);
	page = ramfs_slab_take(wait, &zero);
	lck_mtx_unlock(&ramfs_slab_lock);
	if (page == NULL) {
		/* a slab more: its memory is the VM's to give when touched, zero */
		slab = kalloc_type(struct ramfs_slab, (wait ? Z_WAITOK : Z_NOWAIT) | Z_ZERO);
		if (slab == NULL || kmem_alloc(kernel_map, &base, RAMFS_SLAB_PAGES * PAGE_SIZE,
		    KMA_PAGEABLE | KMA_DATA_SHARED | (wait ? KMA_NONE : KMA_NOPAGEWAIT), VM_KERN_MEMORY_FILE) != KERN_SUCCESS) {
			if (slab != NULL) {
				kfree_type(struct ramfs_slab, slab);
			}
			return NULL;
		}
		slab->base = base;
		lck_mtx_lock(&ramfs_slab_lock);
		if (!ramfs_slabs_reserve(wait)) {
			lck_mtx_unlock(&ramfs_slab_lock);
			kmem_free(kernel_map, base, RAMFS_SLAB_PAGES * PAGE_SIZE);
			kfree_type(struct ramfs_slab, slab);
			return NULL;
		}
		uint32_t at = ramfs_nslabs;

		while (at > 0 && ramfs_slabs[at - 1]->base > base) {
			ramfs_slabs[at] = ramfs_slabs[at - 1];
			at--;
		}
		ramfs_slabs[at] = slab;
		ramfs_nslabs++;
		TAILQ_INSERT_TAIL(&ramfs_slabs_fresh, slab, fresh_link);
		os_atomic_add(&ramfs_slab_bytes, (uint64_t)RAMFS_SLAB_PAGES * PAGE_SIZE, relaxed);
		page = ramfs_slab_take(wait, &zero);
		lck_mtx_unlock(&ramfs_slab_lock);
	}
	if (zero) {
		bzero(page, PAGE_SIZE);
	}
	return page;
}

void
ramfs_page_free(void *page)
{
	struct ramfs_slab *slab, *gone = NULL;
	uint32_t at = 0;
	const vm_offset_t addr = (vm_offset_t)page;

	lck_mtx_lock(&ramfs_slab_lock);
	slab = ramfs_slab_of(addr, &at);
	if (slab == NULL) {
		lck_mtx_unlock(&ramfs_slab_lock);
		panic("ramfs: a page %p not of a slab given back", page);
	}
	const uint32_t index = (uint32_t)((addr - slab->base) / PAGE_SIZE);

	if ((slab->used[index / 64] & (1ull << (index % 64))) == 0) {
		lck_mtx_unlock(&ramfs_slab_lock);
		panic("ramfs: page %p given back twice", page);
	}
	slab->used[index / 64] &= ~(1ull << (index % 64));
	if (slab->nused-- == slab->ntouched) {
		TAILQ_INSERT_TAIL(&ramfs_slabs_back, slab, back_link);
	}
	if (slab->nused == 0) {
		/* the whole slab back to the VM */
		memmove(&ramfs_slabs[at], &ramfs_slabs[at + 1], (ramfs_nslabs - at - 1) * sizeof(*ramfs_slabs));
		ramfs_nslabs--;
		TAILQ_REMOVE(&ramfs_slabs_back, slab, back_link);
		if (slab->ntouched < RAMFS_SLAB_PAGES) {
			TAILQ_REMOVE(&ramfs_slabs_fresh, slab, fresh_link);
		}
		gone = slab;
		os_atomic_sub(&ramfs_slab_bytes, (uint64_t)RAMFS_SLAB_PAGES * PAGE_SIZE, relaxed);
	}
	lck_mtx_unlock(&ramfs_slab_lock);
	if (gone != NULL) {
		kmem_free(kernel_map, gone->base, RAMFS_SLAB_PAGES * PAGE_SIZE);
		kfree_type(struct ramfs_slab, gone);
	}
}

/*
 * A file's table of its pages is made for its size, holes and all: 8 bytes for every page (16 KB here), so a truncate to
 * terabytes would take the kernel's memory in the table alone. The tables are charged to the mount's room,
 * all of them together rounded up to pages (one table of a small file would otherwise cost a whole page). The
 * mount lock is held.
 */
static uint64_t
ramfs_slot_pages(uint64_t bytes)
{
	return (bytes + PAGE_MASK) / PAGE_SIZE;
}

/* whether a table of `slots` may take the place of one of `had` */
static bool
ramfs_slots_fit(struct ramfs_mount *rm, uint64_t had, uint64_t slots)
{
	uint64_t now = ramfs_slot_pages(rm->rm_slot_bytes);
	uint64_t then = ramfs_slot_pages(rm->rm_slot_bytes - had * sizeof(void *) + slots * sizeof(void *));

	return then <= now || rm->rm_pages + (then - now) <= rm->rm_max_pages;
}

static void
ramfs_slots_charge(struct ramfs_mount *rm, uint64_t had, uint64_t slots)
{
	uint64_t now = ramfs_slot_pages(rm->rm_slot_bytes);

	rm->rm_slot_bytes = rm->rm_slot_bytes - had * sizeof(void *) + slots * sizeof(void *);
	rm->rm_pages = rm->rm_pages - now + ramfs_slot_pages(rm->rm_slot_bytes);
}

/*
 * Make the page array big enough for page `index`, before the mount lock is taken: under it the
 * array can only grow by an allocation that does not wait (ramfs_grow_slots), and one that failed
 * under memory pressure failed the write with ENOSPC. Nothing is promised: ramfs_store looks again.
 */
void
ramfs_reserve_slots(struct ramfs_mount *rm, struct ramfs_node *node, uint64_t index)
{
	for (int tries = 0; tries < 4; tries++) {
		uint64_t have, want;
		void **slots;

		lck_mtx_lock(&rm->rm_lock);
		have = node->rn_nslots;
		lck_mtx_unlock(&rm->rm_lock);
		if (index < have) {
			return;
		}
		for (want = have ? have : 4; want <= index; want *= 2) {
		}
		slots = kalloc_type(void *, want, Z_WAITOK | Z_ZERO);
		if (slots == NULL) {
			return;
		}
		lck_mtx_lock(&rm->rm_lock);
		if (node->rn_nslots == have && !ramfs_slots_fit(rm, have, want)) {
			/* (no room for it: ramfs_store finds the same and says ENOSPC) */
			lck_mtx_unlock(&rm->rm_lock);
			kfree_type(void *, want, slots);
			return;
		}
		if (node->rn_nslots == have) {
			ramfs_slots_charge(rm, have, want);
			if (node->rn_pages != NULL) {
				memcpy(slots, node->rn_pages, have * sizeof(void *));
				kfree_type(void *, have, node->rn_pages);
			}
			node->rn_pages = slots;
			node->rn_nslots = want;
			slots = NULL;
		}
		lck_mtx_unlock(&rm->rm_lock);
		if (slots == NULL) {
			return;
		}
		kfree_type(void *, want, slots);        /* it grew meanwhile: look again */
	}
}

/* Drop file pages from slot `from` on. The mount lock is held. */
static void
ramfs_free_pages(struct ramfs_node *node, uint64_t from)
{
	for (uint64_t i = from; i < node->rn_nslots; i++) {
		if (node->rn_pages[i] != NULL) {
			ramfs_page_free(node->rn_pages[i]);
			node->rn_pages[i] = NULL;
			node->rn_nalloc--;
			node->rn_mount->rm_pages--;
			os_atomic_dec(&ramfs_pages_in_use, relaxed);
		}
	}
}

/*
 * The pages a node's extended attributes are charged as, against the mount's budget: they are kernel memory
 * as much as a file's pages are, and with nothing counted anybody could set attributes until it ran out.
 */
uint64_t
ramfs_xattr_pages(size_t bytes)
{
	return ((uint64_t)bytes + PAGE_MASK) / PAGE_SIZE;
}

void
ramfs_xattr_free(struct ramfs_xattr *xa)
{
	kfree_data(xa->rx_name, xa->rx_namelen + 1);
	if (xa->rx_data != NULL) {
		kfree_data(xa->rx_data, xa->rx_size);
	}
	kfree_type(struct ramfs_xattr, xa);
}

/*
 * Nodes by their number. What asks for a file by number rather than by name -- fsgetpath(), and through
 * it LaunchServices, which keeps an application as its volume and file number and finds the path again
 * from them -- comes to vfs_vget, which this filesystem did not have: an application in /private/var
 * (the package manager's prefix, /var/jb/Applications) could not be registered at all ("Unable to
 * register"), while one on an APFS volume could. The mount lock is held.
 */
void
ramfs_hash_insert(struct ramfs_mount *rm, struct ramfs_node *node)
{
	struct ramfs_node **chain = &rm->rm_hash[node->rn_ino & (RAMFS_HASH_SIZE - 1)];

	node->rn_hnext = *chain;
	*chain = node;
	node->rn_hashed = true;
}

static void
ramfs_hash_remove(struct ramfs_mount *rm, struct ramfs_node *node)
{
	struct ramfs_node **link = &rm->rm_hash[node->rn_ino & (RAMFS_HASH_SIZE - 1)];

	while (*link != NULL && *link != node) {
		link = &(*link)->rn_hnext;
	}
	if (*link == node) {
		*link = node->rn_hnext;
	}
	node->rn_hashed = false;
}

/* The node is named by nothing and has no vnode. The mount lock is held. */
void
ramfs_node_free(struct ramfs_node *node)
{
	struct ramfs_xattr *xa;

	if (node->rn_hashed) {
		ramfs_hash_remove(node->rn_mount, node);
	}

	assert(TAILQ_EMPTY(&node->rn_entries));
	while ((xa = TAILQ_FIRST(&node->rn_xattrs)) != NULL) {
		TAILQ_REMOVE(&node->rn_xattrs, xa, rx_link);
		ramfs_xattr_free(xa);
	}
	node->rn_mount->rm_pages -= ramfs_xattr_pages(node->rn_xattr_bytes);
	ramfs_free_pages(node, 0);
	if (node->rn_pages != NULL) {
		kfree_type(void *, node->rn_nslots, node->rn_pages);
		ramfs_slots_charge(node->rn_mount, node->rn_nslots, 0);
	}
	if (node->rn_target != NULL) {
		kfree_data(node->rn_target, node->rn_size + 1);
	}
	node->rn_mount->rm_nodes--;
	lck_rw_destroy(&node->rn_io_lock, &ramfs_lck_grp);
	kfree_type(struct ramfs_node, node);
}

void
ramfs_touch(struct ramfs_node *node, bool modified)
{
	struct timespec now;

	nanotime(&now);
	node->rn_ctime = now;
	if (modified) {
		node->rn_mtime = now;
		if (++node->rn_gencount == 0) {
			node->rn_gencount = 1;
		}
	}
	node->rn_mount->rm_last_mtime = (uint32_t)now.tv_sec;
}

/* A document ID for NODE, if it has none yet. The mount lock is held. */
void
ramfs_track(struct ramfs_node *node)
{
	struct ramfs_mount *rm = node->rn_mount;

	if (node->rn_docid == 0) {
		if (rm->rm_next_docid == 0) {
			rm->rm_next_docid = 1;
		}
		node->rn_docid = rm->rm_next_docid++;
	}
}

struct ramfs_dirent *
ramfs_dirent_alloc(const char *name, size_t len)
{
	struct ramfs_dirent *de = kalloc_type(struct ramfs_dirent, Z_WAITOK | Z_ZERO | Z_NOFAIL);

	de->rd_name = kalloc_data(len + 1, Z_WAITOK | Z_NOFAIL);
	memcpy(de->rd_name, name, len);
	de->rd_name[len] = '\0';
	de->rd_namelen = (uint32_t)len;
	return de;
}

void
ramfs_dirent_free(struct ramfs_dirent *de)
{
	kfree_data(de->rd_name, de->rd_namelen + 1);
	kfree_type(struct ramfs_dirent, de);
}

/*
 * Entries by their names. A lookup went through the directory's list, name by name, with the mount's lock held -- and
 * every lookup is made here, for the name cache is not used (ramfs_vget_locked): a directory of 20000 files, as caches
 * and message attachments make them, took 10000 comparisons for each open() and as many again to make a file. Now all
 * the mount's entries are in one table, by the hash (FNV-1a) of the directory's number and the name.
 */
static uint32_t
ramfs_name_hash(const struct ramfs_node *dir, const char *name, size_t len)
{
	uint32_t hash = 2166136261u;

	for (unsigned shift = 0; shift < 64; shift += 8) {
		hash = (hash ^ (uint8_t)(dir->rn_ino >> shift)) * 16777619u;
	}
	for (size_t i = 0; i < len; i++) {
		hash = (hash ^ (uint8_t)name[i]) * 16777619u;
	}
	return hash;
}

static struct ramfs_dirent **
ramfs_name_chain(struct ramfs_mount *rm, uint32_t hash)
{
	return &rm->rm_names[(hash ^ hash >> 16) & (RAMFS_NAMES_SIZE - 1)];
}

/* DIR's entry of that name, or NULL. The mount lock is held. */
struct ramfs_dirent *
ramfs_dir_find(struct ramfs_node *dir, const char *name, size_t len)
{
	const uint32_t hash = ramfs_name_hash(dir, name, len);
	struct ramfs_dirent *de = *ramfs_name_chain(dir->rn_mount, hash);

	while (de != NULL && (de->rd_hash != hash || de->rd_dir != dir || de->rd_namelen != len || memcmp(de->rd_name, name, len) != 0)) {
		de = de->rd_hnext;
	}
	return de;
}

/* The entry DE names NODE from now on. */
void
ramfs_dirent_name(struct ramfs_dirent *de, struct ramfs_node *node)
{
	de->rd_node = node;
	if (node->rn_type == VDIR) {
		node->rn_entry = de;
	}
}

void
ramfs_dir_add(struct ramfs_node *dir, struct ramfs_dirent *de, struct ramfs_node *node)
{
	struct ramfs_dirent **chain;

	de->rd_dir = dir;
	de->rd_hash = ramfs_name_hash(dir, de->rd_name, de->rd_namelen);
	chain = ramfs_name_chain(dir->rn_mount, de->rd_hash);
	de->rd_hnext = *chain;
	*chain = de;
	ramfs_dirent_name(de, node);
	de->rd_cookie = 2 + dir->rn_cookies++;  /* (0 and 1 are . and ..) */
	TAILQ_INSERT_TAIL(&dir->rn_entries, de, rd_link);
	dir->rn_nentries++;
	ramfs_touch(dir, true);
}

void
ramfs_dir_remove(struct ramfs_node *dir, struct ramfs_dirent *de)
{
	struct ramfs_dirent **link = ramfs_name_chain(dir->rn_mount, de->rd_hash);

	while (*link != de) {
		link = &(*link)->rd_hnext;
	}
	*link = de->rd_hnext;
	TAILQ_REMOVE(&dir->rn_entries, de, rd_link);
	dir->rn_nentries--;
	ramfs_touch(dir, true);
	ramfs_dirent_free(de);
}

/*
 * Get the vnode of a node that is known to exist (it was just found in a
 * directory, or is the root). Called with the mount lock held; returns with
 * it dropped. 0: *vpp carries an iocount. EAGAIN: the node could not be
 * pinned (its vnode is on the way out, or another thread is creating one)
 * and may be gone by now; the caller must find it again.
 */
int
ramfs_vget_locked(struct ramfs_mount *rm, struct ramfs_node *node, vnode_t dvp, struct componentname *cnp, vnode_t *vpp)
{
	struct vnode_fsparam param;
	vnode_t vp;
	int error;

	if (node->rn_state & RAMFS_N_CREATING) {
		node->rn_state |= RAMFS_N_WANTED;
		msleep(node, &rm->rm_lock, PINOD | PDROP, "ramfs_create", NULL);
		return EAGAIN;
	}
	if (node->rn_vp != NULLVP) {
		uint32_t vid = node->rn_vid;

		vp = node->rn_vp;
		lck_mtx_unlock(&rm->rm_lock);
		if (vnode_getwithvid(vp, vid) == 0) {
			*vpp = vp;
			return 0;
		}
		/* being reclaimed: give it a moment */
		tsleep(rm, PINOD, "ramfs_reclaim", 1);
		return EAGAIN;
	}

	/* The CREATING mark keeps the node in place: nobody can unlink what they cannot get a vnode for. */
	node->rn_state |= RAMFS_N_CREATING;
	lck_mtx_unlock(&rm->rm_lock);

	bzero(&param, sizeof(param));
	param.vnfs_mp = rm->rm_mp;
	param.vnfs_vtype = node->rn_type;
	param.vnfs_str = "ramfs";
	param.vnfs_dvp = dvp;
	param.vnfs_fsnode = node;
#if FIFO && SOCKETS
	/* a named pipe: fifofs does its opening, reading and writing; its attributes and its end are ramfs' */
	param.vnfs_vops = node->rn_type == VFIFO ? ramfs_fifoop_p : ramfs_vnodeop_p;
#else
	param.vnfs_vops = ramfs_vnodeop_p;
#endif
	param.vnfs_markroot = (node == rm->rm_root);
	param.vnfs_filesize = node->rn_type == VREG ? (off_t)node->rn_size : 0;
	param.vnfs_cnp = cnp;
	/* names change under rename and unlink at any time: keep them out of the name cache */
	param.vnfs_flags = VNFS_NOCACHE | VNFS_CANTCACHE;
	error = vnode_create(VNCREATE_FLAVOR, VCREATESIZE, &param, &vp);

	lck_mtx_lock(&rm->rm_lock);
	if (!error) {
		node->rn_vp = vp;
		node->rn_vid = vnode_vid(vp);
	}
	if (node->rn_state & RAMFS_N_WANTED) {
		wakeup(node);
	}
	node->rn_state &= ~(RAMFS_N_CREATING | RAMFS_N_WANTED);
	lck_mtx_unlock(&rm->rm_lock);

	if (!error) {
		*vpp = vp;
	}
	return error;
}

/* ------------------------------------------------------------------------ */
/* File contents                                                            */

/* Make sure the page array has a slot for page `index`. The mount lock is held
 * on entry and return. A normal write/truncate may wait outside it: XNU's
 * kalloc_large always rejects Z_NOWAIT, even when plenty of RAM is free.
 * The pager cannot wait; truncate/write reserve its slots ahead of time. */
int
ramfs_grow_slots(struct ramfs_node *node, uint64_t index, bool can_wait)
{
	struct ramfs_mount *rm = node->rn_mount;
	uint64_t want = node->rn_nslots ? node->rn_nslots : 4;
	void **slots;

	if (index < node->rn_nslots) {
		return 0;
	}
	while (want <= index) {
		if (want > UINT64_MAX / 2) {
			return EFBIG;
		}
		want *= 2;
	}
	if (want > SIZE_MAX / sizeof(void *)) {
		return EFBIG;
	}
	if (!ramfs_slots_fit(rm, node->rn_nslots, want)) {
		return ENOSPC;
	}
	if (can_wait) {
		lck_mtx_unlock(&rm->rm_lock);
	}
	slots = kalloc_type(void *, want, (can_wait ? Z_WAITOK : Z_NOWAIT) | Z_ZERO);
	if (can_wait) {
		lck_mtx_lock(&rm->rm_lock);
	}
	if (slots == NULL) {
		printf("ramfs: slot allocation failed: inode %llu, index %llu, slots %llu, bytes %llu\n",
		    node->rn_ino, index, want, want * sizeof(void *));
		return can_wait ? ENOMEM : ENOSPC;
	}
	/* Another writer may have grown the table while the lock was dropped.
	 * The vnode keeps the node alive; copy the current table, never a snapshot. */
	if (index < node->rn_nslots) {
		kfree_type(void *, want, slots);
		return 0;
	}
	if (!ramfs_slots_fit(rm, node->rn_nslots, want)) {
		kfree_type(void *, want, slots);        /* (the room was taken meanwhile) */
		return ENOSPC;
	}
	ramfs_slots_charge(rm, node->rn_nslots, want);
	if (node->rn_pages != NULL) {
		memcpy(slots, node->rn_pages, node->rn_nslots * sizeof(void *));
		kfree_type(void *, node->rn_nslots, node->rn_pages);
	}
	node->rn_pages = slots;
	node->rn_nslots = want;
	return 0;
}

/* Whether LEN bytes at P are all zero. */
static bool
ramfs_zeros(const void *p, size_t len)
{
	const uint8_t *b = p;

	for (; len > 0 && ((uintptr_t)b & 7) != 0; len--) {
		if (*b++ != 0) {
			return false;
		}
	}
	for (; len >= 8; len -= 8, b += 8) {
		if (*(const uint64_t *)(const void *)b != 0) {
			return false;
		}
	}
	for (; len > 0; len--) {
		if (*b++ != 0) {
			return false;
		}
	}
	return true;
}

/*
 * After a file was cut: its table made as small as its size needs, and the room it took given back -- a
 * truncate to 32 GB and back to nothing must leave nothing charged. Only where a page of room is saved, so a
 * file cut and grown by a little does not make its table anew each time. The mount lock is held on entry and
 * return and dropped for the allocation; the node's I/O lock is held, so the size cannot move meanwhile.
 */
void
ramfs_shrink_slots(struct ramfs_node *node)
{
	struct ramfs_mount *rm = node->rn_mount;
	uint64_t need = (node->rn_size + PAGE_MASK) / PAGE_SIZE, have = node->rn_nslots, want = 4;
	void **slots = NULL;

	if (have == 0) {
		return;
	}
	if (need != 0) {
		while (want < need) {
			want *= 2;
		}
		if (ramfs_slot_pages(want * sizeof(void *)) >= ramfs_slot_pages(have * sizeof(void *))) {
			return;
		}
		lck_mtx_unlock(&rm->rm_lock);
		slots = kalloc_type(void *, want, Z_WAITOK | Z_ZERO);
		lck_mtx_lock(&rm->rm_lock);
		if (slots == NULL || node->rn_nslots != have) {
			/* (no memory for the smaller one: the big one stays, still charged) */
			if (slots != NULL) {
				kfree_type(void *, want, slots);
			}
			return;
		}
		/* (the slots past `need` are empty: ramfs_resize freed their pages) */
		memcpy(slots, node->rn_pages, want * sizeof(void *));
	} else {
		want = 0;
	}
	kfree_type(void *, have, node->rn_pages);
	node->rn_pages = slots;
	node->rn_nslots = want;
	ramfs_slots_charge(rm, have, want);
}

/*
 * Copy len bytes (within one page) into the file at offset off, extending
 * the file if needed. *spare is a zeroed page the caller allocated without
 * the lock; it is consumed if the slot was empty. The mount lock is held.
 *
 * A page of nothing but zeros is not kept: a hole reads as zeros all the same (ramfs_fetch, ramfs_pagein), and these
 * pages are wired memory the whole system goes short of. Zeros written where there is no page leave the hole; a page
 * that zeros written into leave all zero is given back. Biome's and the Duet expert center's streams are files of
 * 4 to 16 MB written through a mapping, a few KB of each used: 178 MB of the 1488 the data volume held were zero pages
 * (27.11, zeropg), while the system read 3.9 GB of pages in again in its first four minutes for want of memory.
 */
int
ramfs_store(struct ramfs_node *node, uint64_t off, const void *src, size_t len, void **spare, bool can_wait)
{
	struct ramfs_mount *rm = node->rn_mount;
	uint64_t index = off / PAGE_SIZE;
	int error = ramfs_grow_slots(node, index, can_wait);

	if (error) {
		return error;
	}
	if (ramfs_zeros(src, len)) {
		void *page = node->rn_pages[index];

		if (page != NULL) {
			bzero((char *)page + (off & PAGE_MASK), len);
			if (ramfs_zeros(page, PAGE_SIZE)) {
				ramfs_page_free(page);
				node->rn_pages[index] = NULL;
				node->rn_nalloc--;
				rm->rm_pages--;
				os_atomic_dec(&ramfs_pages_in_use, relaxed);
			}
		}
		if (off + len > node->rn_size) {
			node->rn_size = off + len;
		}
		return 0;
	}
	if (node->rn_pages[index] == NULL) {
		if (*spare == NULL || rm->rm_pages >= rm->rm_max_pages) {
			/* Count every failure without flooding the console under pressure. */
			uint64_t failures = ++rm->rm_alloc_failures;
			if ((failures & (failures - 1)) == 0) {
				printf("ramfs: page allocation failed (%llu total): inode %llu, offset %llu, spare %p, pages %llu/%llu\n",
				    failures, node->rn_ino, off, *spare, rm->rm_pages, rm->rm_max_pages);
			}
			return ENOSPC;
		}
		node->rn_pages[index] = *spare;
		*spare = NULL;
		node->rn_nalloc++;
		rm->rm_pages++;
		os_atomic_inc(&ramfs_pages_in_use, relaxed);
	}
	memcpy((char *)node->rn_pages[index] + (off & PAGE_MASK), src, len);
	if (off + len > node->rn_size) {
		node->rn_size = off + len;
	}
	return 0;
}

/* Copy len bytes (within one page) out of the file; holes read as zeros. The mount lock is held. */
void
ramfs_fetch(struct ramfs_node *node, uint64_t off, void *dst, size_t len)
{
	uint64_t index = off / PAGE_SIZE;

	if (index < node->rn_nslots && node->rn_pages[index] != NULL) {
		memcpy(dst, (char *)node->rn_pages[index] + (off & PAGE_MASK), len);
	} else {
		bzero(dst, len);
	}
}

/* Change the file size; shrinking frees pages and clears the tail of the last one. The mount lock is held. */
void
ramfs_resize(struct ramfs_node *node, uint64_t size)
{
	if (size < node->rn_size) {
		uint64_t keep = (size + PAGE_MASK) / PAGE_SIZE;

		ramfs_free_pages(node, keep);
		if ((size & PAGE_MASK) != 0 && keep - 1 < node->rn_nslots && node->rn_pages[keep - 1] != NULL) {
			bzero((char *)node->rn_pages[keep - 1] + (size & PAGE_MASK), PAGE_SIZE - (size & PAGE_MASK));
		}
	}
	node->rn_size = size;
	ramfs_touch(node, true);
}

/*
 * What a write() has changed, into the pages of the page cache that hold it, where there are such
 * pages: each is filled anew from the file, in place. Throwing them away instead, for the next
 * page-in to fetch again, is not enough: the page cache cannot throw away a page that somebody
 * holds wired, and that page goes on showing the file as it was. A surface made around memory that
 * maps a file wires the pages under it (MiniIOSurface.cpp; CoreAnimation's window server makes one
 * around every picture it shows, and the pictures of the home screen's icons are memory that maps
 * IconServices' cache, a file here). When SpringBoard wrote the Calendar's new icon into that
 * cache, the pages of the icon that it shares with the icons next to it were still held by those
 * icons' surfaces: they kept the old icon, in the top 16 rows and the bottom 4 of the new one, and
 * SpringBoard's own mapping of the cache, being of those very pages, showed the same.
 */
void
ramfs_refresh_cache(vnode_t vp, struct ramfs_node *node, uint64_t start, uint64_t end)
{
	struct ramfs_mount *rm = node->rn_mount;

	for (uint64_t page = trunc_page_64(start); page < end; page += PAGE_SIZE) {
		upl_t upl = NULL;
		upl_page_info_t *pl = NULL;
		vm_offset_t addr;
		int flags = 0;

		if (ubc_page_op(vp, (off_t)page, 0, NULL, &flags) != KERN_SUCCESS) {
			continue;                       /* not in the page cache: the next page-in fetches it */
		}
		if (ubc_create_upl_kernel(vp, (off_t)page, PAGE_SIZE, &upl, &pl, UPL_SET_LITE | UPL_WILL_MODIFY,
		    VM_KERN_MEMORY_FILE) != KERN_SUCCESS || upl == NULL) {
			continue;
		}
		if (!upl_page_present(pl, 0) || ubc_upl_map(upl, &addr) != KERN_SUCCESS) {
			/* (gone meanwhile: the page the request made is thrown away again) */
			ubc_upl_abort_range(upl, 0, PAGE_SIZE, UPL_ABORT_FREE_ON_EMPTY);
			continue;
		}
		lck_mtx_lock(&rm->rm_lock);
		if (page < node->rn_size) {
			size_t len = (size_t)MIN((uint64_t)PAGE_SIZE, node->rn_size - page);

			ramfs_fetch(node, page, (void *)addr, len);
			bzero((void *)(addr + len), PAGE_SIZE - len);
		} else {
			bzero((void *)addr, PAGE_SIZE);
		}
		lck_mtx_unlock(&rm->rm_lock);
		ubc_upl_unmap(upl);
		ubc_upl_commit_range(upl, 0, PAGE_SIZE, UPL_COMMIT_CLEAR_DIRTY | UPL_COMMIT_FREE_ON_EMPTY);
	}
}

/* A mapping may hold changes that have not been paged out to us yet: get them. */
void
ramfs_sync_mapping(vnode_t vp, struct ramfs_node *node)
{
	if (node->rn_mapped_write) {
		(void)ubc_msync(vp, 0, ubc_getsize(vp), NULL, UBC_PUSHDIRTY | UBC_SYNC);
	}
}
