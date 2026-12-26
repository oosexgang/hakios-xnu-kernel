/* As much of Linux's <sys/statfs.h> as dsuput asks for, for the build machine */
#ifndef FAKE_SYS_STATFS_H
#define FAKE_SYS_STATFS_H

#include <stdint.h>

struct statfs {
	long f_type, f_bsize;
	uint64_t f_blocks, f_bavail;
};
#endif
