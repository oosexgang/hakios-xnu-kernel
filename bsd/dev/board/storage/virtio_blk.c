/*
 * A virtio block device, so that a disk image on the host can be a block device in the
 * guest (/dev/rvblk0).  Only with boot-arg virtio_blk=1: the bus address is QEMU's and
 * means nothing on the phone.
 *
 * This exists for the APFS driver.  The volume in darwin165/rootfs.dmg is 5.6 GB, which is
 * too much to hold in guest memory as a RAM disk the way this port's own images are held, and the
 * point of reading APFS is to read a real image rather than one cut down to fit.  QEMU
 * serves it straight off the host's disk:
 *
 *   -drive file=rootfs.apfs,format=raw,if=none,id=d,readonly=on
 *   -device virtio-blk-device,drive=d
 *
 * Under QEMU's "virt" machine the transport is virtio-mmio and must be the current one,
 * not "legacy" (-global virtio-mmio.force-legacy=false).
 *
 * No interrupt is used and only one request is outstanding at a time: a request is put on
 * the queue, the device is notified, and the used ring is watched until it comes back.
 * That is slow in principle and entirely adequate here -- reads come from the APFS
 * driver's own block cache misses, and the host is serving them out of its page cache.
 *
 * Read only.  A write request is refused: nothing in this port has any business writing
 * to the image, and refusing is one less way to damage it by accident.
 */

#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/board/storage.h>
#include <sys/board/drivers.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "virtio.h"
#include "kernel.h"

/* the request types we use */
#define VIRTIO_BLK_T_IN         0
#define VIRTIO_BLK_T_OUT        1
#define VIRTIO_BLK_T_FLUSH      4
#define VIRTIO_BLK_S_OK         0

#define VIRTIO_BLK_SECTOR       512             /* virtio-blk counts in these, always */

/*
 * The most one request may carry.  A request needs one descriptor for its header, one for
 * its status byte and one per page of the data, so this bounds the chain well inside the
 * queue.
 */
#define BLK_MAX_XFER            (64 * 1024)
#define BLK_MAX_DATA_DESC       (BLK_MAX_XFER / PAGE_SIZE + 1)

struct blk_req_hdr {
	uint32_t type;
	uint32_t reserved;
	uint64_t sector;
};

/* the ring and the small request pieces share one page */
#define OFFSET_HDR              VIRTIO_RING_BYTES
#define OFFSET_STATUS           (OFFSET_HDR + 0x40)

struct blk_device {
	struct virtio_device device;
	struct virtio_ring   ring;
	vm_offset_t          page;
	uint64_t             page_phys;
	struct blk_req_hdr  *hdr;
	volatile uint8_t    *status;
	uint64_t             capacity;  /* in 512-byte sectors */
};

static LCK_GRP_DECLARE(blk_lck_grp, "darwin-virtio-blk");
static LCK_MTX_DECLARE(blk_lock, &blk_lck_grp);         /* one request at a time */
static struct blk_device blk_dev = { .device = { .name = "virtio-blk" } };
static bool blk_ready, blk_rw;
static int blk_bmajor = -1, blk_cmajor = -1;

/* One of this driver's devices: every request is a trip through the hypervisor */
bool
darwin_virtio_blk_dev(dev_t dev)
{
	return (blk_bmajor >= 0 && major(dev) == blk_bmajor) ||
	       (blk_cmajor >= 0 && major(dev) == blk_cmajor);
}

/*
 * One I/O request (VIRTIO_BLK_T_IN, _OUT, or _FLUSH). `data` is kernel memory that need not be page aligned.
 */
static int
blk_io(struct blk_device *d, uint32_t type, uint64_t offset, void *data, size_t len)
{
	struct virtio_descriptor *piece = d->ring.descriptors;
	vm_offset_t va = (vm_offset_t)data;
	uint32_t written;
	uint16_t idx = 0, first;
	size_t done = 0;
	uint64_t deadline;
	int error = 0;

	if (type != VIRTIO_BLK_T_FLUSH) {
		if (len == 0 || len > BLK_MAX_XFER || (offset % VIRTIO_BLK_SECTOR) != 0 ||
		    (len % VIRTIO_BLK_SECTOR) != 0 || offset / VIRTIO_BLK_SECTOR >= d->capacity ||
		    (offset + len) / VIRTIO_BLK_SECTOR > d->capacity) {
			return EINVAL;
		}
	}

	lck_mtx_lock(&blk_lock);

	d->hdr->type = type;
	d->hdr->reserved = 0;
	d->hdr->sector = type == VIRTIO_BLK_T_FLUSH ? 0 : offset / VIRTIO_BLK_SECTOR;
	*d->status = 0xff;

	/* descriptor 0: the header, which the device reads */
	piece[0] = (struct virtio_descriptor){ .address = d->page_phys + OFFSET_HDR, .length = sizeof(struct blk_req_hdr),
		                               .flags = VIRTIO_NEXT, .next = 1 };
	idx = 1;

	/* then the data, one descriptor per run of bytes inside a page */
	if (type != VIRTIO_BLK_T_FLUSH) {
		uint16_t dflags = VIRTIO_NEXT | (type == VIRTIO_BLK_T_IN ? VIRTIO_DEVICE_WRITES : 0);

		while (done < len) {
			vm_offset_t at = va + done;
			size_t chunk = PAGE_SIZE - (at & PAGE_MASK);

			if (chunk > len - done) {
				chunk = len - done;
			}
			if (idx >= 1 + BLK_MAX_DATA_DESC) {
				lck_mtx_unlock(&blk_lock);
				return EINVAL;
			}
			piece[idx] = (struct virtio_descriptor){ .address = kvtophys(at), .length = (uint32_t)chunk,
				                                 .flags = dflags, .next = (uint16_t)(idx + 1) };
			idx++;
			done += chunk;
		}
	}

	/* last: the status byte, which the device writes */
	piece[idx] = (struct virtio_descriptor){ .address = d->page_phys + OFFSET_STATUS, .length = 1, .flags = VIRTIO_DEVICE_WRITES };
	darwin_virtio_offer(&d->ring, 0);
	darwin_virtio_notify(&d->ring);

	/* wait for it to come back; a read/write off the host's disk should take microseconds */
	clock_interval_to_deadline(10, NSEC_PER_SEC, &deadline);
	for (;;) {
		/* (the clock before the look: a thread held up between the two would give up on what has come meanwhile) */
		bool late = mach_absolute_time() > deadline;

		if (darwin_virtio_used(&d->ring, &first, &written) && first == 0) {
			break;
		}
		if (late) {
			printf("virtio-blk: request type %u of %lu bytes at %llu went unanswered: the disk is given up on\n",
			    type, (unsigned long)len, offset);
			blk_ready = false;
			lck_mtx_unlock(&blk_lock);
			return EIO;
		}
		delay(10);
	}

	if (*d->status != VIRTIO_BLK_S_OK) {
		printf("virtio-blk: request type %u of %lu bytes at %llu failed with status %u\n",
		    type, (unsigned long)len, offset, *d->status);
		error = EIO;
	}
	lck_mtx_unlock(&blk_lock);
	return error;
}

/* ---- the block device ---- */

static int
blk_dev_open(__unused dev_t dev, int flags, __unused int devtype, __unused proc_t p)
{
	if (!blk_ready) {
		return ENXIO;
	}
	if ((flags & FWRITE) && !blk_rw) {
		return EROFS;
	}
	return 0;
}

static int
blk_dev_close(__unused dev_t dev, __unused int flags, __unused int devtype,
    __unused proc_t p)
{
	return 0;
}

static void
blk_dev_strategy(buf_t bp)
{
	struct blk_device *d = &blk_dev;
	uint64_t offset;
	size_t len;
	int error;
	bool write = !(buf_flags(bp) & B_READ);

	if (!blk_ready) {
		buf_seterror(bp, ENXIO);
		buf_biodone(bp);
		return;
	}
	if (write && !blk_rw) {
		buf_seterror(bp, EROFS);
		buf_biodone(bp);
		return;
	}
	if (buf_blkno(bp) < 0 || (uint64_t)buf_blkno(bp) > UINT64_MAX / VIRTIO_BLK_SECTOR) {
		buf_seterror(bp, EINVAL);       /* (a block whose offset wraps is not a small one in range) */
		buf_setresid(bp, buf_count(bp));
		buf_biodone(bp);
		return;
	}
	offset = (uint64_t)buf_blkno(bp) * VIRTIO_BLK_SECTOR;
	len = buf_count(bp);

	/* trim a request that runs off the end, and refuse one that starts past it */
	if (offset >= d->capacity * VIRTIO_BLK_SECTOR) {
		buf_seterror(bp, offset == d->capacity * VIRTIO_BLK_SECTOR ? 0 : EINVAL);
		buf_setresid(bp, buf_count(bp));
		buf_biodone(bp);
		return;
	}
	if (offset + len > d->capacity * VIRTIO_BLK_SECTOR) {
		len = (size_t)(d->capacity * VIRTIO_BLK_SECTOR - offset);
	}

	error = 0;
	{
		uint8_t *buf = (uint8_t *)buf_dataptr(bp);
		size_t done = 0;

		while (done < len && error == 0) {
			size_t chunk = len - done;

			if (chunk > BLK_MAX_XFER) {
				chunk = BLK_MAX_XFER;
			}
			error = blk_io(d, write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN, offset + done, buf + done, chunk);
			done += chunk;
		}
		buf_setresid(bp, (uint32_t)(buf_count(bp) - (error ? 0 : done)));
	}
	if (error) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

static int
blk_dev_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int fflag,
    __unused proc_t p)
{
	struct blk_device *d = &blk_dev;

	if (!blk_ready) {
		return ENXIO;
	}
	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)data = VIRTIO_BLK_SECTOR;
		return 0;
	case DKIOCSETBLOCKSIZE:
		/*
		 * spec_open() sets the block size to 512 to count the device in 512-byte
		 * blocks and then sets it back, and treats a refusal of either as the device
		 * being broken (ENXIO).  virtio-blk counts in 512-byte sectors and nothing
		 * else, so that is the only size to agree to.
		 */
		if (*(uint32_t *)data != VIRTIO_BLK_SECTOR) {
			return EINVAL;
		}
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*(uint64_t *)data = d->capacity;
		return 0;
	case DKIOCISWRITABLE:
		*(uint32_t *)data = blk_rw ? 1 : 0;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*(uint64_t *)data = BLK_MAX_XFER / VIRTIO_BLK_SECTOR;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTWRITE:
		if (!blk_rw) {
			return ENOTTY;
		}
		*(uint64_t *)data = BLK_MAX_XFER / VIRTIO_BLK_SECTOR;
		return 0;
	case DKIOCSYNCHRONIZE:
	case DKIOCSYNCHRONIZECACHE:
		return blk_rw ? blk_io(d, VIRTIO_BLK_T_FLUSH, 0, NULL, 0) : 0;
	default:
		return ENOTTY;
	}
}

static int
blk_dev_size(dev_t dev)
{
	(void)dev;
	return blk_ready ? VIRTIO_BLK_SECTOR : -1;
}

/*
 * The character device: read through a buffer of the kernel's. physio() would hand the strategy routine the reader's own
 * address, which kvtophys() cannot translate -- the device was told to write at physical 0 (bsd/dev/board/storage/ufs.c says the same of
 * physio in this kernel).
 */
static int
blk_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct blk_device *d = &blk_dev;
	vm_offset_t bounce = 0;
	int error = 0;

	if (!blk_ready) {
		return ENXIO;
	}
	if (uio_offset(uio) < 0 || uio_offset(uio) % VIRTIO_BLK_SECTOR != 0 || uio_resid(uio) % VIRTIO_BLK_SECTOR != 0) {
		return EINVAL;          /* (whole sectors, as a raw disk is read) */
	}
	if (kmem_alloc(kernel_map, &bounce, BLK_MAX_XFER, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return ENOMEM;
	}
	while (uio_resid(uio) > 0 && error == 0) {
		uint64_t offset = (uint64_t)uio_offset(uio), end = d->capacity * VIRTIO_BLK_SECTOR;
		size_t chunk = (size_t)MIN((uint64_t)uio_resid(uio), (uint64_t)BLK_MAX_XFER);

		if (offset >= end) {
			break;                  /* (the end of the disk: what was read is the read) */
		}
		chunk = (size_t)MIN((uint64_t)chunk, end - offset);
		error = blk_io(d, VIRTIO_BLK_T_IN, offset, (void *)bounce, chunk);
		if (error == 0) {
			error = uiomove((caddr_t)bounce, (int)chunk, uio);
		}
	}
	kmem_free(kernel_map, bounce, BLK_MAX_XFER);
	return error;
}

static int
blk_dev_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct blk_device *d = &blk_dev;
	vm_offset_t bounce = 0;
	int error = 0;

	if (!blk_ready) {
		return ENXIO;
	}
	if (!blk_rw) {
		return EROFS;
	}
	if (uio_offset(uio) < 0 || uio_offset(uio) % VIRTIO_BLK_SECTOR != 0 || uio_resid(uio) % VIRTIO_BLK_SECTOR != 0) {
		return EINVAL;
	}
	if (kmem_alloc(kernel_map, &bounce, BLK_MAX_XFER, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return ENOMEM;
	}
	while (uio_resid(uio) > 0 && error == 0) {
		uint64_t offset = (uint64_t)uio_offset(uio), end = d->capacity * VIRTIO_BLK_SECTOR;
		size_t chunk = (size_t)MIN((uint64_t)uio_resid(uio), (uint64_t)BLK_MAX_XFER);

		if (offset >= end || chunk > end - offset) {
			error = EINVAL;
			break;
		}
		error = uiomove((caddr_t)bounce, (int)chunk, uio);
		if (error == 0) {
			error = blk_io(d, VIRTIO_BLK_T_OUT, offset, (void *)bounce, chunk);
		}
	}
	kmem_free(kernel_map, bounce, BLK_MAX_XFER);
	return error;
}

static const struct bdevsw blk_bdevsw = {
	.d_open     = blk_dev_open,
	.d_close    = blk_dev_close,
	.d_strategy = blk_dev_strategy,
	.d_ioctl    = blk_dev_ioctl,
	.d_dump     = eno_dump,
	.d_psize    = blk_dev_size,
	.d_type     = D_DISK,
};

static const struct cdevsw blk_cdevsw = {
	.d_open       = blk_dev_open,
	.d_close      = blk_dev_close,
	.d_read       = blk_dev_read,
	.d_write      = blk_dev_write,
	.d_ioctl      = blk_dev_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};

/* ---- bringing it up ---- */

static bool
blk_attach(struct blk_device *d)
{
	if (kmem_alloc(kernel_map, &d->page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	d->page_phys = kvtophys(d->page);
	d->hdr = (struct blk_req_hdr *)(d->page + OFFSET_HDR);
	d->status = (volatile uint8_t *)(d->page + OFFSET_STATUS);
	/* (nothing of what it offers is wanted) */
	if (darwin_virtio_begin(&d->device, 0) && darwin_virtio_ring(&d->device, &d->ring, 0, d->page)) {
		d->capacity = darwin_virtio_config(&d->device, 0) | (uint64_t)darwin_virtio_config(&d->device, 4) << 32;
		if (d->capacity != 0) {
			darwin_virtio_ready(&d->device);
			return true;
		}
		printf("virtio-blk: slot %d: the disk is empty\n", d->device.slot);
	}
	kmem_free(kernel_map, d->page, PAGE_SIZE);      /* (the device was never told to begin: it has nothing of ours) */
	return false;
}

void
darwin_virtio_blk_init(void)
{
	struct blk_device *d = &blk_dev;
	uint32_t rw = 0;

	if (!darwin_virtio_wanted("virtio_blk", "virtio-blk")) {
		return;
	}
	/* boot-arg virtio_blk_rw=1: allow direct writes to /dev/rvblk0 (default 0: read only) */
	PE_parse_boot_argn("virtio_blk_rw", &rw, sizeof(rw));
	blk_rw = rw != 0;
	for (; darwin_virtio_find(&d->device, VIRTIO_ID_BLOCK); d->device.slot++) {
		if (!blk_attach(d)) {
			continue;
		}
		blk_bmajor = bdevsw_add(-1, &blk_bdevsw);
		if (blk_bmajor < 0) {
			printf("virtio-blk: bdevsw_add failed\n");
			return;
		}
		blk_cmajor = cdevsw_add_with_bdev(-1, &blk_cdevsw, blk_bmajor);
		if (blk_cmajor < 0) {
			printf("virtio-blk: cdevsw_add failed\n");
			return;
		}
		if (devfs_make_node(makedev(blk_bmajor, 0), DEVFS_BLOCK, UID_ROOT,
		    GID_OPERATOR, 0600, "rvblk0") == NULL ||
		    devfs_make_node(makedev(blk_cmajor, 0), DEVFS_CHAR, UID_ROOT,
		    GID_OPERATOR, 0600, "rrvblk0") == NULL) {
			printf("virtio-blk: devfs_make_node failed\n");
			return;
		}
		blk_ready = true;
		printf("virtio-blk: /dev/rvblk0 in slot %d, %llu sectors of %u (%llu MB)\n",
		    d->device.slot, d->capacity, VIRTIO_BLK_SECTOR,
		    d->capacity * VIRTIO_BLK_SECTOR / (1024 * 1024));
		return;
	}
	printf("virtio-blk: no block device on the bus\n");
}

void
darwin_virtio_blk_quiesce(void)
{
	darwin_virtio_reset(&blk_dev.device);   /* no request finished into this kernel's memory later */
}
