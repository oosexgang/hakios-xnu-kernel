/*
 * The disks of this kernel, for who reads them past the file systems or has to know whose one is: the phone's own storage
 * (bsd/dev/board/storage/ufs.c), QEMU's (bsd/dev/board/storage/virtio_blk.c: /dev/rvblk0), and the parts of an image too big to hold
 * (bsd/dev/board/storage/sparse.c: /dev/rsp0, boot argument apfs_sparse=).
 */
#ifndef _SYS_BOARD_STORAGE_H_
#define _SYS_BOARD_STORAGE_H_

#include <stdbool.h>
#include <stdint.h>
#include <sys/cdefs.h>
#include <sys/types.h>

__BEGIN_DECLS
/*
 * LEN bytes at OFFSET of the phone's partition NAME (or of its _a or _b slot), and how big it is. 0; ENXIO without the storage, ENOENT
 * without the partition.
 */
int darwin_ufs_read_partition(const char *name, uint64_t offset, uint8_t *dst, uint64_t len, uint64_t *bytes);
bool darwin_ufs_dev(dev_t dev);                /* one of the storage's devices */
void darwin_ufs_report(const char *when);      /* where reading it has spent its time so far */

bool darwin_virtio_blk_dev(dev_t dev);
void darwin_sparse_report(void);               /* how many blocks were asked for that the image does not hold */

/* ---- what is asked of APFS on them (bsd/miscfs/apfs) ---- */

/* Every read-write volume's transaction committed, its files' pages first: the run is ending (darwin_var_save_on_return()). */
void apfs_rw_sync_all(void);
/* The breakdown of where the read-only driver's time went, straight to the log. */
void apfs_stats_print(void);
__END_DECLS

#endif /* _SYS_BOARD_STORAGE_H_ */
