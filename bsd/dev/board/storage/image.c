/*
 * A file of one of this port's RAM disks, by path, for the drivers that want one before there is
 * a root or without asking it: the GPU's firmware (bsd/dev/board/gpu/adreno_firmware.c), the Wi-Fi DSP's
 * (bsd/dev/board/net/wifi.c), the audio DSP's (bsd/dev/board/soc/adsp.c) -- "fw/NAME" of the image that travels with
 * the kernel (md1; md0 when there is nothing else) or of the resident one (md0).
 *
 * The image is an APFS container (tools/apfs/mkapfs.py: what the image's build makes).  A file
 * stored as it is in one piece is used where it lies in the RAM disk's memory, as the drivers
 * always did (build.sh has mkapfs.py store fw/ that way: --plain fw).
 * Any other APFS file is read out once by apfs_lib -- the same code as the volume's when
 * mounted, compressed or not -- into memory of its own, and kept: firmware is asked for once
 * or twice a session and its driver keeps it while the phone runs, so nothing gives it back.
 */
#include <kern/kalloc.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <miscfs/apfs/apfs_lib.h>

#include "firmware.h"
#include "kernel.h"

/* ---- APFS ---- */

struct mem_dev {
	const uint8_t *base;
	uint64_t       length;
};

static int
mem_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	struct mem_dev *m = ctx;

	if (off > m->length || len > m->length - off) {
		return EIO;
	}
	memcpy(buf, m->base + off, len);
	return 0;
}

static LCK_GRP_DECLARE(image_lck_grp, "darwin_image");
static LCK_MTX_DECLARE(image_lock, &image_lck_grp);    /* kept[]: the drivers start beside each other */
static struct {
	int       disk;
	char      path[200];      /* (the sensors' registry has paths of 97 and more: fw/sensors/mnt/vendor/persist/...) */
	uint8_t  *data;
	uint64_t  size;
} kept[64];

static const uint8_t *
apfs_file(int disk, const uint8_t *base, uint64_t length, const char *dir, const char *name, uint64_t *size)
{
	struct mem_dev m = { .base = base, .length = length };
	struct apfs_dev dev = { .ctx = &m, .size = length, .read = mem_read, .read_data = mem_read };
	struct apfs_nx *nx = NULL;
	struct apfs_vol *vol = NULL;
	struct apfs_inode ino;
	struct apfs_cfile cf;
	char path[200];
	uint64_t id = 0, fsize = 0, off = 0;
	uint8_t dt = 0, *data = NULL;
	uint32_t i;
	int error;

	if (length < 4096 || memcmp(base + 32, "NXSB", 4) != 0) {
		return NULL;
	}
	/* a path that does not fit is no file: cut short it could be another one's */
	if ((size_t)snprintf(path, sizeof(path), "/%s/%s", dir, name) >= sizeof(path)) {
		printf("darwin_image: /%s/%s: a path longer than %lu bytes is not looked up\n", dir, name,
		    (unsigned long)sizeof(path) - 1);
		return NULL;
	}
	lck_mtx_lock(&image_lock);
	for (i = 0; i < sizeof(kept) / sizeof(kept[0]) && kept[i].data != NULL; i++) {
		if (kept[i].disk == disk && strcmp(kept[i].path, path) == 0) {
			*size = kept[i].size;
			lck_mtx_unlock(&image_lock);
			return kept[i].data;
		}
	}
	nx = kalloc_type(struct apfs_nx, Z_WAITOK | Z_ZERO);
	vol = kalloc_type(struct apfs_vol, Z_WAITOK | Z_ZERO);
	if (nx == NULL || vol == NULL) {
		goto out;
	}
	if (apfs_nx_open(nx, &dev) != 0) {
		kfree_type(struct apfs_nx, nx);
		nx = NULL;
		goto out;
	}
	error = ENOENT;
	for (uint32_t v = 0; v < APFS_NX_MAX_FILE_SYSTEMS && error != 0; v++) {
		if (nx->fs_oid[v] != 0 && apfs_vol_open(nx, v, vol) == 0) {
			error = apfs_path_lookup(vol, path, &id, &dt);
		}
	}
	if (error == 0) {
		error = apfs_inode_get(vol, id, &ino);
	}
	if (error == 0 && (ino.mode & APFS_S_IFMT) != APFS_S_IFREG) {
		error = EISDIR;
	}
	if (error == 0) {
		error = apfs_inode_size(vol, &ino, &fsize);
	}
	if (error == 0 && (fsize == 0 || fsize > 256 * 1024 * 1024)) {
		error = EFBIG;
	}
	if (error == 0) {
		uint64_t addr = 0;

		/* in one piece as it is: where it lies, no copy */
		if (apfs_file_in_place(vol, &ino, &addr) == 0 && addr <= length / nx->block_size &&
		    fsize <= length - addr * nx->block_size) {
			apfs_nx_close(nx);
			*size = fsize;
			data = __DECONST(uint8_t *, base) + addr * nx->block_size;
			goto out;
		}
		if (i == sizeof(kept) / sizeof(kept[0])) {
			printf("darwin_image: %s of /dev/md%d: kept %lu files already, no room for a copy of another\n", path, disk,
			    (unsigned long)i);
			error = ENOSPC;
		}
	}
	if (error == 0) {
		data = kalloc_data((vm_size_t)fsize, Z_WAITOK);
		error = data == NULL ? ENOMEM : 0;
	}
	memset(&cf, 0, sizeof(cf));
	cf.held = APFS_NO_PIECE;
	while (error == 0 && off < fsize) {
		size_t got = 0;

		error = apfs_read_file(vol, &ino, &cf, off, data + off, (size_t)(fsize - off), &got);
		if (error == 0 && got == 0) {
			error = EIO;
		}
		off += got;
	}
	apfs_cfile_fini(&cf);
	apfs_nx_close(nx);
	if (error == 0) {
		kept[i].disk = disk;
		strlcpy(kept[i].path, path, sizeof(kept[i].path));
		kept[i].size = fsize;
		kept[i].data = data;            /* (last: a reader of the table sees all of it or none) */
		*size = fsize;
	} else if (data != NULL) {
		kfree_data(data, (vm_size_t)fsize);
		data = NULL;
	}
out:
	lck_mtx_unlock(&image_lock);
	if (vol != NULL) {
		kfree_type(struct apfs_vol, vol);
	}
	if (nx != NULL) {
		kfree_type(struct apfs_nx, nx);
	}
	return data;
}

/*
 * The phone's own firmware, read by the loader from the phone's partitions (its vendor, modem, bluetooth, dsp: fwread.c
 * of arm64-opencore's loader) each time it starts the kernel, and left in the kernel's static memory as one pack that
 * /chosen/memory-map names "FirmwarePack": "FWPK", the count, then entries of a 48-byte name, an offset and a size.
 * A file a RAM disk's fw/ has comes from there first: the pack is what a disk lacks, not what overrides it.
 */
#define FIRMWARE_PACK_MAGIC     0x4b505746u
struct firmware_pack_entry {
	char name[48];
	uint64_t offset, size;
};

/* The loader's pack of the phone's own firmware: how many files it has and its size; NULL where there is none. */
static const uint8_t *
firmware_pack(uint32_t *files, uint64_t *size)
{
	DTEntry map;
	const void *value;
	unsigned int length;
	const uint64_t *where;
	const uint8_t *pack;
	const uint32_t *head;

	if (SecureDTLookupEntry(NULL, "/chosen/memory-map", &map) != kSuccess ||
	    SecureDTGetProperty(map, "FirmwarePack", &value, &length) != kSuccess || length < 2 * sizeof(uint64_t)) {
		return NULL;
	}
	where = value;
	if (where[0] == 0 || where[1] < 4096) {
		return NULL;
	}
	pack = (const uint8_t *)ml_static_ptovirt((vm_offset_t)where[0]);
	head = (const uint32_t *)pack;
	if (head[0] != FIRMWARE_PACK_MAGIC || 16 + (uint64_t)head[1] * sizeof(struct firmware_pack_entry) > where[1]) {
		return NULL;
	}
	*files = head[1];
	*size = where[1];
	return pack;
}

/*
 * A file of the pack by its name. The loader keeps no folders: "image/NAME", as the modem's side has the files of the phone's firmware
 * partition, is NAME there. What lies further down (image/modem_pr/mcfg/...: many files of one name) is not in it to be told apart.
 */
static const uint8_t *
firmware_pack_file(const char *name, uint64_t *size)
{
	static const char folder[] = "image/";
	uint32_t files;
	uint64_t pack_size;
	const uint8_t *pack;

	if (strncmp(name, folder, sizeof(folder) - 1) == 0) {
		name += sizeof(folder) - 1;
	}
	if ((pack = firmware_pack(&files, &pack_size)) == NULL) {
		return NULL;
	}
	for (uint32_t i = 0; i < files; i++) {
		const struct firmware_pack_entry *e = (const struct firmware_pack_entry *)(pack + 16) + i;

		size_t n = strlen(name);
		bool prefix = n != 0 && name[n - 1] == '*';    /* "focaltech_ts_fw*": the first that begins so */

		if (e->offset > pack_size || e->size > pack_size - e->offset ||
		    (prefix ? strncasecmp(e->name, name, n - 1) : strncasecmp(e->name, name, sizeof(e->name))) != 0) {
			continue;
		}
		*size = e->size;
		return pack + e->offset;
	}
	return NULL;
}

/* The files of the loader's pack one after the other, for a driver that tells by what is in them which is its own (board/
 * touch_spi.c): the one at `index' from 0 on, NULL after the last. */
const uint8_t *
darwin_firmware_pack_file(uint32_t index, const char **name, uint64_t *size)
{
	uint32_t files;
	uint64_t pack_size;
	const uint8_t *pack;

	if ((pack = firmware_pack(&files, &pack_size)) == NULL) {
		return NULL;
	}
	for (uint32_t i = index; i < files; i++) {
		const struct firmware_pack_entry *e = (const struct firmware_pack_entry *)(pack + 16) + i;

		if (strnlen(e->name, sizeof(e->name)) < sizeof(e->name) && e->offset <= pack_size && e->size <= pack_size - e->offset) {
			*name = e->name;
			*size = e->size;
			return pack + e->offset;
		}
	}
	return NULL;
}

/*
 * The only file of the loader's pack whose name begins and ends so, or NULL: where there are none, and where there are
 * several with different contents, since which of them is this phone's is then not for a name to say. `count` is how many.
 */
const uint8_t *
darwin_firmware_pack_only(const char *begins, const char *ends, const char **name, uint64_t *size, unsigned *count)
{
	uint32_t files;
	uint64_t pack_size;
	const uint8_t *pack, *found = NULL;
	uint64_t found_size = 0;

	*count = 0;
	if ((pack = firmware_pack(&files, &pack_size)) == NULL) {
		return NULL;
	}
	for (uint32_t i = 0; i < files; i++) {
		const struct firmware_pack_entry *e = (const struct firmware_pack_entry *)(pack + 16) + i;
		size_t n = strnlen(e->name, sizeof(e->name)), b = strlen(begins), t = strlen(ends);

		if (n == sizeof(e->name) || n < b + t || strncasecmp(e->name, begins, b) != 0 ||
		    strncasecmp(e->name + n - t, ends, t) != 0 || e->offset > pack_size || e->size > pack_size - e->offset) {
			continue;
		}
		if (found != NULL && e->size == found_size && memcmp(found, pack + e->offset, (size_t)e->size) == 0) {
			continue;                       /* (the same file under a second name) */
		}
		(*count)++;
		found = pack + e->offset;
		found_size = e->size;
		*name = e->name;
	}
	if (*count != 1) {
		return NULL;
	}
	*size = found_size;
	return found;
}

const uint8_t *
darwin_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out)
{
	for (int disk = 1; disk >= 0; disk--) {
		vm_offset_t base = 0;
		uint64_t length = 0;
		const uint8_t *data;
		dev_t dev = mdevlookup(disk);

		if (dev == (dev_t)-1 || mdevgetkernelrange(dev, &base, &length) != 0) {
			continue;
		}
		data = apfs_file(disk, (const uint8_t *)base, length, dir, name, size);
		if (data != NULL) {
			if (disk_out != NULL) {
				*disk_out = disk;
			}
			return data;
		}
	}
	/* (the firmware's folders only, fw/ and a profile's fw-gpu/ and the like: the pack has nothing else) */
	if (strncmp(dir[0] == '/' ? dir + 1 : dir, "fw", 2) == 0) {
		const uint8_t *data = firmware_pack_file(name, size);

		if (data != NULL) {
			if (disk_out != NULL) {
				*disk_out = -1;
			}
			return data;
		}
	}
	return NULL;
}
