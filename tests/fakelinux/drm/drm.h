/* As much of Linux's <drm/drm.h> as darwin-launcher asks for, for the build machine; the requests' numbers are this file's own */
#ifndef FAKE_DRM_DRM_H
#define FAKE_DRM_DRM_H

#include <stdint.h>

enum {
	DRM_IOCTL_SET_MASTER = 0x6400, DRM_IOCTL_SET_CLIENT_CAP, DRM_IOCTL_PRIME_FD_TO_HANDLE, DRM_IOCTL_GEM_CLOSE,
	DRM_IOCTL_MODE_GETRESOURCES, DRM_IOCTL_MODE_GETCONNECTOR, DRM_IOCTL_MODE_GETENCODER, DRM_IOCTL_MODE_SETCRTC,
	DRM_IOCTL_MODE_CREATE_DUMB, DRM_IOCTL_MODE_MAP_DUMB, DRM_IOCTL_MODE_ADDFB, DRM_IOCTL_MODE_ADDFB2, DRM_IOCTL_MODE_RMFB,
	DRM_IOCTL_MODE_PAGE_FLIP, DRM_IOCTL_MODE_DIRTYFB, DRM_IOCTL_MODE_ATOMIC, DRM_IOCTL_MODE_OBJ_GETPROPERTIES,
	DRM_IOCTL_MODE_GETPROPERTY, DRM_IOCTL_MODE_GETPLANERESOURCES, DRM_IOCTL_MODE_GETPLANE,
};
#define DRM_CLIENT_CAP_UNIVERSAL_PLANES 2
#define DRM_CLIENT_CAP_ATOMIC           3
#define DRM_EVENT_FLIP_COMPLETE         2

struct drm_event { uint32_t type, length; };
struct drm_set_client_cap { uint64_t capability, value; };
struct drm_prime_handle { uint32_t handle, flags; int32_t fd; };
struct drm_gem_close { uint32_t handle, pad; };

#endif
