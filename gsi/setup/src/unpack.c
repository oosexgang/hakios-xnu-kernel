/* The kernel's decompressors (tools/apfs/lib), for darwin-setup: raw deflate, zlib with its checksum, LZBITMAP. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "libdeflate/lib/deflate_decompress.c"
#include "libdeflate/lib/zlib_decompress.c"
#include "libdeflate/lib/adler32.c"
#include "libzbitmap/libzbitmap.c"

malloc_func_t libdeflate_default_malloc_func = malloc;
free_func_t libdeflate_default_free_func = free;

#ifdef ARM_CPU_FEATURES_KNOWN
/* (on Linux libdeflate asks what the processor has for its checksums: what every arm64 one has does here) */
volatile u32 libdeflate_arm_cpu_features;
void
libdeflate_init_arm_cpu_features(void)
{
	libdeflate_arm_cpu_features = ARM_CPU_FEATURES_KNOWN | ARM_CPU_FEATURE_NEON;
}
#endif

int setup_unpack(int kind, const uint8_t *in, size_t n, uint8_t *out, size_t room, size_t *got);

/* 0, or not: KIND is 0 for raw deflate, else a file's decmpfs type (4 zlib, 14 LZBITMAP) and IN one of its pieces */
int
setup_unpack(int kind, const uint8_t *in, size_t n, uint8_t *out, size_t room, size_t *got)
{
	struct libdeflate_decompressor *d;
	enum libdeflate_result r;

	if (n == 0)
		return 1;
	if ((kind == 4 && in[0] == 0xff) || (kind == 14 && in[0] != 'Z' && (in[0] & 15) == 15)) {
		if (n - 1 > room)
			return 1;
		memcpy(out, in + 1, *got = n - 1);
		return 0;
	}
	if (kind == 14)
		return zbm_decompress(out, room, in, n, got) != 0;
	if (!(d = libdeflate_alloc_decompressor()))
		return 1;
	r = kind == 4 ? libdeflate_zlib_decompress(d, in, n, out, room, got) : libdeflate_deflate_decompress(d, in, n, out, room, got);
	libdeflate_free_decompressor(d);
	return r != LIBDEFLATE_SUCCESS;
}
