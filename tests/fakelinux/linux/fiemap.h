/* As much of Linux's <linux/fiemap.h> as dsuput asks for, for the build machine */
#ifndef FAKE_LINUX_FIEMAP_H
#define FAKE_LINUX_FIEMAP_H

#include <stdint.h>
#include <sys/ioctl.h>

struct fiemap_extent {
	uint64_t fe_logical, fe_physical, fe_length, fe_reserved64[2];
	uint32_t fe_flags, fe_reserved[3];
};
struct fiemap {
	uint64_t fm_start, fm_length;
	uint32_t fm_flags, fm_mapped_extents, fm_extent_count, fm_reserved;
	struct fiemap_extent fm_extents[];
};

#define FS_IOC_FIEMAP                   _IOWR('f', 11, struct fiemap)
#define FIEMAP_MAX_OFFSET               (~0ULL)
#define FIEMAP_FLAG_SYNC                0x1
#define FIEMAP_EXTENT_LAST              0x1
#define FIEMAP_EXTENT_UNKNOWN           0x2
#define FIEMAP_EXTENT_DELALLOC          0x4
#define FIEMAP_EXTENT_ENCODED           0x8
#define FIEMAP_EXTENT_DATA_ENCRYPTED    0x80
#define FIEMAP_EXTENT_NOT_ALIGNED       0x100
#define FIEMAP_EXTENT_DATA_INLINE       0x200
#define FIEMAP_EXTENT_DATA_TAIL         0x400
#define FIEMAP_EXTENT_UNWRITTEN         0x800
#define FIEMAP_EXTENT_SHARED            0x2000

#endif
