#include "../fakekernel.h"
/* (here and under a name of its own, not in fakekernel.h: the image reader's test brings zlib.h, whose crc32() is of other types) */
#define crc32 fake_crc32
uint32_t crc32(uint32_t crc, const void *data, size_t size);
