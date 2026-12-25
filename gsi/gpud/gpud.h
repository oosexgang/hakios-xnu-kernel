/*
 * Darwin GSI: what darwin-gpud's ways to the phone's GPU have in common, and how main() starts each (gpud.cpp).
 */
#ifndef _GSI_GPUD_GPUD_H_
#define _GSI_GPUD_GPUD_H_

#include <stdint.h>

/* kgsl.cpp: the phone's Adreno through kgsl, for Arcturus Engine (gsi_gpu.h, GSI_GPU_KIND_KGSL) */
int kgsl_start(int ram_fd, void *ram, uint64_t ram_phys, uint64_t ram_bytes, int channels, int scan_fd);
void kgsl_end();
/* kbase.cpp: the phone's Mali through kbase, the Arcturus way (GSI_GPU_KIND_KBASE) */
int kbase_start(void *ram, uint64_t ram_phys, uint64_t ram_bytes, int channels, int scan_fd, uint64_t *region_size);
void kbase_end();
/* gles.cpp: the phone's OpenGL ES, for CoreAnimation's renderer of it (gsi_gles.h, GSI_GPU_KIND_GLES) */
int gles_start(int channels);
uint64_t gles_region_bytes();
/* vulkan.cpp: any GPU through the phone's Vulkan driver, for Arcturus Engine (GSI_GPU_KIND_VULKAN) */
int vulkan_start(int channels, uint64_t *region_size);
int vulkan_try(const char *scenes);
/* reims.cpp: reims-vgpu's device over the phone's Vulkan (GSI_GPU_KIND_REIMS), in a gpud built with it */
int reims_run(int ram_fd, void *ram, uint64_t ram_phys, uint64_t ram_bytes, int channels, unsigned width,
    unsigned height);

/* gpud.cpp: a word to the launcher -- GSI_GPU_HELLO with the region's size, its wire's version, its file and what kind
 * of GPU it is; GSI_GPU_FAIL */
void gpud_tell(uint32_t op, uint64_t a0, uint64_t a1, int fd, uint64_t kind = 0 /* GSI_GPU_KIND_REIMS */);
/* the phone's OpenGL ES until the launcher goes; or no GPU at all */
[[noreturn]] void gpud_gles_or_fail(int channels);

#endif /* _GSI_GPUD_GPUD_H_ */
