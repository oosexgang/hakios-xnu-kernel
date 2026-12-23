/*
 * Darwin arch/um: Darwin's own part of panfrost's DRM interface, which no panfrost kernel has; kbase_drm.c answers it,
 * and Mesa's panfrost kmod as Darwin builds it asks for it. GET_PARAM's DRM_PANFROST_PARAM_DARWIN_USERPTR answers 1,
 * and DRM_IOCTL_PANFROST_DARWIN_USERPTR makes a buffer object of the process's own memory, whole pages, which the GPU
 * reads and writes in place (VK_EXT_external_memory_host's import of a host pointer).
 */
#ifndef DARWIN_PANFROST_H
#define DARWIN_PANFROST_H

#include <stdint.h>

#define DRM_PANFROST_PARAM_DARWIN_USERPTR       0x48000
struct drm_panfrost_darwin_userptr {
	uint64_t ptr, size;     /* in: the memory, whole pages */
	uint32_t flags;         /* in: 0 */
	uint32_t handle;        /* out */
	uint64_t offset;        /* out: the GPU's address */
};
#define DRM_PANFROST_DARWIN_USERPTR             0x3f
#define DRM_IOCTL_PANFROST_DARWIN_USERPTR \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_PANFROST_DARWIN_USERPTR, struct drm_panfrost_darwin_userptr)

#endif
