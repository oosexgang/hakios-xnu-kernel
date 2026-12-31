/*
 * Darwin GSI: disks. A file of the Linux the kernel runs on -- or one of its block devices -- is a disk of the
 * kernel's: `darwin-launcher -d NAME=PATH` (read only) or `-D NAME=PATH` (written too) opens it, and the kernel has it
 * as /dev/gsi_NAME and /dev/rum_NAME. The system volume of a GSI, an APFS image on the phone's storage, is one
 * (userland/init/stage0dsu.c mounts it). NAME:ALSO: the nodes /dev/ALSO and /dev/rALSO too, the names a phone has its own
 * partition by, for the code that is the phones' as well -- init's data volume, /dev/ufs_darwin_var (var_apfs=1),
 * is the GSI's -D var:ufs_darwin_var=FILE.
 *
 * The launcher lists them in the device tree, /gsi-disks/diskN: "disk-name", "fd" (its descriptor, which the kernel's
 * threads share: they are the launcher's), "size" in bytes and "writable". A request is a pread or pwrite made by
 * the thread that asks: that processor waits for the storage as a phone's waits for a controller it polls, and
 * Linux's page cache serves most of it. The page cache's requests (a UPL's pages) go from the pages where they lie in
 * the machine's memory, a preadv or pwritev over the physical aperture, as a controller's DMA would: mapped first
 * (buf_map()), each page was a mmap of Linux's to put in and another to take out.
 */
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/buf_internal.h>
#include <sys/ubc.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_pageout_xnu.h>
#include <vm/vm_ubc.h>

/* (osfmk/gsi/gsi_linux.h: the one way the kernel asks Linux for something) */
extern long gsi_linux_syscall(long nr, long a, long b, long c, long d, long e, long f);
#define LNX_pread64             67
#define LNX_pwrite64            68
#define LNX_preadv              69
#define LNX_pwritev             70
#define LNX_fdatasync           83
#define LNX_EINTR               4

struct lnx_iovec {
	void            *base;
	size_t          len;
};

/* (osfmk/gsi/gsi_mmu.c: a page of the machine's memory in the physical aperture, NULL if it is none) */
extern void *gsi_phys_page_kva(ppnum_t pn);

#define GSI_DISK_MAX            8
#define GSI_DISK_MAX_XFER       (1024 * 1024)   /* the most one request carries (and the character device's buffer) */
#define GSI_DISK_IOV            (GSI_DISK_MAX_XFER / PAGE_SIZE + 2) /* its pages, the first and the last maybe in part */

struct umd {
	char            name[32];
	int32_t         fd;
	bool            writable;
	uint32_t        bsize;          /* the block the device is counted in: 512 unless a file system asks for more */
	uint64_t        size;           /* in bytes */
};

static struct umd umd[GSI_DISK_MAX];
static int gsi_disk_count, gsi_disk_bmajor = -1, gsi_disk_cmajor = -1;

void darwin_gsi_disk_init(void);

static struct umd *
gsi_disk_of(dev_t dev)
{
	return minor(dev) < gsi_disk_count ? &umd[minor(dev)] : NULL;
}

/* len bytes at offset, between the disk and the kernel's buf; past a file's end is read as zeros */
static int
gsi_disk_io(struct umd *d, bool write, uint64_t offset, uint8_t *buf, size_t len)
{
	while (len > 0) {
		long n = gsi_linux_syscall(write ? LNX_pwrite64 : LNX_pread64, d->fd, (long)buf, (long)len, (long)offset, 0, 0);

		if (n == -LNX_EINTR) {
			continue;
		}
		if (n < 0) {
			printf("gsi-disk: %s: %s of %zu bytes at %llu: Linux error %ld\n", d->name, write ? "write" : "read",
			    len, offset, -n);
			return EIO;
		}
		if (n == 0) {
			if (write) {
				return EIO;
			}
			bzero(buf, len);
			return 0;
		}
		buf += n;
		offset += (uint64_t)n;
		len -= (size_t)n;
	}
	return 0;
}

/* len bytes at offset, between the disk and the memory iov says (n of them, consumed); as gsi_disk_io() */
static int
gsi_disk_iov(struct umd *d, bool write, uint64_t offset, struct lnx_iovec *iov, int n, size_t len)
{
	while (len > 0) {
		long done = gsi_linux_syscall(write ? LNX_pwritev : LNX_preadv, d->fd, (long)iov, n, (long)offset, 0, 0);

		if (done == -LNX_EINTR) {
			continue;
		}
		if (done < 0) {
			printf("gsi-disk: %s: %s of %zu bytes at %llu: Linux error %ld\n", d->name, write ? "write" : "read",
			    len, offset, -done);
			return EIO;
		}
		if (done == 0) {
			if (write) {
				return EIO;
			}
			for (int i = 0; i < n; i++) {
				bzero(iov[i].base, iov[i].len);
			}
			return 0;
		}
		offset += (uint64_t)done;
		len -= (size_t)done;
		while (n > 0 && (size_t)done >= iov->len) {
			done -= (long)iov->len;
			iov++;
			n--;
		}
		if (n > 0) {
			iov->base = (uint8_t *)iov->base + done;
			iov->len -= (size_t)done;
		}
	}
	return 0;
}

/* what was written, on the storage: out of Linux's page cache, and out of the storage's own */
static int
gsi_disk_flush(struct umd *d)
{
	long r;

	if (!d->writable) {
		return 0;
	}
	while ((r = gsi_linux_syscall(LNX_fdatasync, d->fd, 0, 0, 0, 0, 0)) == -LNX_EINTR) {
	}
	if (r < 0) {
		printf("gsi-disk: %s: not flushed: Linux error %ld\n", d->name, -r);
	}
	return r < 0 ? EIO : 0;
}

/*
 * The pages of a page cache's request (B_CLUSTER: its UPL's, from b_uploffset, as buf_map() would map them), as
 * iovecs on the physical aperture, the pages that follow each other there in one: how many, or 0 when a page has no
 * address there or the request is not one UPL's (then buf_map() gives it one).
 */
static int
gsi_disk_upl_iov(buf_t bp, size_t len, struct lnx_iovec *iov, int max)
{
	upl_t upl = buf_upl(bp);
	upl_page_info_t *pl;
	uint64_t at;
	int n = 0;

	if (!(buf_flags(bp) & B_CLUSTER) || upl == NULL || vector_upl_is_valid(upl) ||
	    (bp->b_real_bp != NULL && buf_dataptr((buf_t)bp->b_real_bp) != 0)) {
		return 0;
	}
	pl = ubc_upl_pageinfo(upl);
	at = (uint64_t)upl_get_data_offset(upl) + buf_uploffset(bp);
	while (len > 0) {
		const size_t in = (size_t)(at & PAGE_MASK), chunk = MIN((size_t)PAGE_SIZE - in, len);
		const ppnum_t pn = upl_phys_page(pl, (int)(at / PAGE_SIZE));
		uint8_t *va = pn != 0 ? gsi_phys_page_kva(pn) : NULL;

		if (va == NULL) {
			return 0;
		}
		va += in;
		if (n > 0 && (uint8_t *)iov[n - 1].base + iov[n - 1].len == va) {
			iov[n - 1].len += chunk;
		} else if (n == max) {
			return 0;
		} else {
			iov[n].base = va;
			iov[n].len = chunk;
			n++;
		}
		at += chunk;
		len -= chunk;
	}
	return n;
}

static int
gsi_disk_open(dev_t dev, int flags, __unused int devtype, __unused proc_t p)
{
	struct umd *d = gsi_disk_of(dev);

	if (d == NULL) {
		return ENXIO;
	}
	if ((flags & FWRITE) && !d->writable) {
		return EROFS;
	}
	return 0;
}

static int
gsi_disk_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	return 0;
}

static void
gsi_disk_strategy(buf_t bp)
{
	struct umd *d = gsi_disk_of(buf_device(bp));
	bool write = !(buf_flags(bp) & B_READ);
	uint64_t offset, len = buf_count(bp);
	struct lnx_iovec iov[GSI_DISK_IOV];
	caddr_t mapped;
	int error, n;

	if (d == NULL || (write && !d->writable)) {
		buf_seterror(bp, d == NULL ? ENXIO : EROFS);
		buf_setresid(bp, buf_count(bp));
		buf_biodone(bp);
		return;
	}
	if (buf_blkno(bp) < 0 || (uint64_t)buf_blkno(bp) > UINT64_MAX / d->bsize) {
		buf_seterror(bp, EINVAL);
		buf_setresid(bp, buf_count(bp));
		buf_biodone(bp);
		return;
	}
	offset = (uint64_t)buf_blkno(bp) * d->bsize;
	/* a request that starts at the end does nothing; one that runs past it is cut there */
	if (offset >= d->size) {
		buf_seterror(bp, offset == d->size ? 0 : EINVAL);
		buf_setresid(bp, buf_count(bp));
		buf_biodone(bp);
		return;
	}
	len = MIN(len, d->size - offset);
	/* cluster I/O hands over pages with no kernel address yet: where they lie, or buf_map() gives them one */
	if ((n = gsi_disk_upl_iov(bp, (size_t)len, iov, GSI_DISK_IOV)) != 0) {
		error = gsi_disk_iov(d, write, offset, iov, n, (size_t)len);
	} else if ((error = buf_map(bp, &mapped)) == 0) {
		error = gsi_disk_io(d, write, offset, (uint8_t *)mapped, (size_t)len);
		buf_unmap(bp);
	}
	/* (DK_FEATURE_FORCE_UNIT_ACCESS: done once it is on the storage, not once Linux's page cache has it) */
	if (error == 0 && write && buf_fua(bp)) {
		error = gsi_disk_flush(d);
	}
	buf_setresid(bp, (uint32_t)(buf_count(bp) - (error ? 0 : len)));
	if (error) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

static int
gsi_disk_ioctl(dev_t dev, u_long cmd, caddr_t data, __unused int fflag, __unused proc_t p)
{
	struct umd *d = gsi_disk_of(dev);
	uint32_t want;

	if (d == NULL) {
		return ENXIO;
	}
	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)data = d->bsize;
		return 0;
	case DKIOCSETBLOCKSIZE:
		/* (spec_open() sets 512 to count the disk and puts it back after: refusing either is a broken device) */
		want = *(uint32_t *)data;
		if (want < 512 || want > PAGE_SIZE || (want & (want - 1)) != 0) {
			return EINVAL;
		}
		d->bsize = want;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*(uint64_t *)data = d->size / d->bsize;
		return 0;
	case DKIOCGETPHYSICALBLOCKSIZE:
		*(uint32_t *)data = 4096;
		return 0;
	case DKIOCISWRITABLE:
		*(uint32_t *)data = d->writable;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD:
	case DKIOCGETMAXBLOCKCOUNTWRITE:
		*(uint64_t *)data = GSI_DISK_MAX_XFER / d->bsize;
		return 0;
	case DKIOCGETMAXBYTECOUNTREAD:
	case DKIOCGETMAXBYTECOUNTWRITE:
		*(uint64_t *)data = GSI_DISK_MAX_XFER;
		return 0;
	case DKIOCSYNCHRONIZE:
	case DKIOCSYNCHRONIZECACHE:
		return gsi_disk_flush(d);
	case DKIOCGETFEATURES:
		*(uint32_t *)data = d->writable ? DK_FEATURE_FORCE_UNIT_ACCESS : 0;
		return 0;
	default:
		return ENOTTY;
	}
}

static int
gsi_disk_psize(dev_t dev)
{
	struct umd *d = gsi_disk_of(dev);

	return d != NULL ? (int)d->bsize : -1;
}

/* the character device: through a buffer of the kernel's, whole blocks of 512 at a time, as a raw disk is used */
static int
gsi_disk_rw(dev_t dev, struct uio *uio, bool write)
{
	struct umd *d = gsi_disk_of(dev);
	vm_offset_t bounce = 0;
	int error = 0;

	if (d == NULL) {
		return ENXIO;
	}
	if (write && !d->writable) {
		return EROFS;
	}
	if (uio_offset(uio) < 0 || uio_offset(uio) % 512 != 0 || uio_resid(uio) % 512 != 0) {
		return EINVAL;
	}
	if (kmem_alloc(kernel_map, &bounce, GSI_DISK_MAX_XFER, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_FILE) != KERN_SUCCESS) {
		return ENOMEM;
	}
	while (uio_resid(uio) > 0 && error == 0) {
		uint64_t offset = (uint64_t)uio_offset(uio);
		size_t chunk = (size_t)MIN((uint64_t)uio_resid(uio), (uint64_t)GSI_DISK_MAX_XFER);

		if (offset >= d->size) {
			break;                  /* (the end of the disk: what was done is the request) */
		}
		chunk = (size_t)MIN((uint64_t)chunk, d->size - offset);
		if (write) {
			error = uiomove((caddr_t)bounce, (int)chunk, uio);
			if (error == 0) {
				error = gsi_disk_io(d, true, offset, (uint8_t *)bounce, chunk);
			}
		} else {
			error = gsi_disk_io(d, false, offset, (uint8_t *)bounce, chunk);
			if (error == 0) {
				error = uiomove((caddr_t)bounce, (int)chunk, uio);
			}
		}
	}
	kmem_free(kernel_map, bounce, GSI_DISK_MAX_XFER);
	return error;
}

static int
gsi_disk_read(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return gsi_disk_rw(dev, uio, false);
}

static int
gsi_disk_write(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return gsi_disk_rw(dev, uio, true);
}

static const struct bdevsw gsi_disk_bdevsw = {
	.d_open     = gsi_disk_open,
	.d_close    = gsi_disk_close,
	.d_strategy = gsi_disk_strategy,
	.d_ioctl    = gsi_disk_ioctl,
	.d_dump     = eno_dump,
	.d_psize    = gsi_disk_psize,
	.d_type     = D_DISK,
};

static const struct cdevsw gsi_disk_cdevsw = {
	.d_open       = gsi_disk_open,
	.d_close      = gsi_disk_close,
	.d_read       = gsi_disk_read,
	.d_write      = gsi_disk_write,
	.d_ioctl      = gsi_disk_ioctl,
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

/* the disks the launcher opened, from the device tree */
static void
gsi_disk_find(void)
{
	for (int i = 0; i < GSI_DISK_MAX; i++) {
		char path[24];
		DTEntry entry;
		void const *prop;
		unsigned int size;
		struct umd *d = &umd[gsi_disk_count];

		snprintf(path, sizeof(path), "/gsi-disks/disk%d", i);
		if (SecureDTLookupEntry(NULL, path, &entry) != kSuccess) {
			break;
		}
		if (SecureDTGetProperty(entry, "disk-name", &prop, &size) != kSuccess || size < 2 || size > sizeof(d->name)) {
			continue;
		}
		strlcpy(d->name, prop, MIN(size + 1, sizeof(d->name)));
		if (SecureDTGetProperty(entry, "fd", &prop, &size) != kSuccess || size != 4) {
			continue;
		}
		d->fd = *(const int32_t *)prop;
		if (SecureDTGetProperty(entry, "size", &prop, &size) != kSuccess || size != 8) {
			continue;
		}
		d->size = *(const uint64_t *)prop;
		d->writable = SecureDTGetProperty(entry, "writable", &prop, &size) == kSuccess && size == 4 &&
		    *(const uint32_t *)prop != 0;
		d->bsize = 512;
		gsi_disk_count++;
	}
}

void
darwin_gsi_disk_init(void)
{
	gsi_disk_find();
	if (gsi_disk_count == 0) {
		return;
	}
	gsi_disk_bmajor = bdevsw_add(-1, &gsi_disk_bdevsw);
	gsi_disk_cmajor = gsi_disk_bmajor < 0 ? -1 : cdevsw_add_with_bdev(-1, &gsi_disk_cdevsw, gsi_disk_bmajor);
	if (gsi_disk_cmajor < 0) {
		printf("gsi-disk: no device numbers left\n");
		gsi_disk_count = 0;
		return;
	}
	for (int i = 0; i < gsi_disk_count; i++) {
		struct umd *d = &umd[i];
		char *also = strchr(d->name, ':');

		if (also != NULL) {
			*also++ = '\0';
		}
		if (devfs_make_node(makedev(gsi_disk_bmajor, i), DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "gsi_%s", d->name) == NULL ||
		    devfs_make_node(makedev(gsi_disk_cmajor, i), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "rum_%s", d->name) == NULL) {
			printf("gsi-disk: %s: devfs_make_node failed\n", d->name);
			continue;
		}
		if (also != NULL && *also != '\0' &&
		    (devfs_make_node(makedev(gsi_disk_bmajor, i), DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "%s", also) == NULL ||
		    devfs_make_node(makedev(gsi_disk_cmajor, i), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "r%s", also) == NULL)) {
			printf("gsi-disk: %s: no /dev/%s\n", d->name, also);
		}
		printf("gsi-disk: /dev/gsi_%s%s%s, %llu MB%s\n", d->name, also != NULL ? " and /dev/" : "", also != NULL ? also : "",
		    d->size >> 20, d->writable ? "" : ", read only");
	}
}
