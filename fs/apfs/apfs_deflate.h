/*
 * What libdeflate allocates its decompressor with (apfs_deflate.c gives it these two): apfs_compressed.c has them, which knows how
 * the side it is built for allocates, the kernel or the tool on the build machine.
 */
#ifndef _MISCFS_APFS_APFS_DEFLATE_H_
#define _MISCFS_APFS_APFS_DEFLATE_H_

#include <stddef.h>

void *apfs_deflate_malloc(size_t size);
void apfs_deflate_free(void *ptr);

#endif /* _MISCFS_APFS_APFS_DEFLATE_H_ */
