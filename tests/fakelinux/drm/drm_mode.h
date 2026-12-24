/* As much of Linux's <drm/drm_mode.h> as darwin-launcher asks for, for the build machine */
#ifndef FAKE_DRM_DRM_MODE_H
#define FAKE_DRM_DRM_MODE_H

#include <stdint.h>

#define DRM_MODE_TYPE_PREFERRED         (1 << 3)
#define DRM_MODE_CONNECTOR_LVDS         7
#define DRM_MODE_CONNECTOR_eDP          14
#define DRM_MODE_CONNECTOR_DSI          16
#define DRM_MODE_CONNECTOR_DPI          17
#define DRM_MODE_PAGE_FLIP_EVENT        0x01
#define DRM_MODE_ATOMIC_TEST_ONLY       0x0100
#define DRM_MODE_ATOMIC_NONBLOCK        0x0200
#define DRM_MODE_OBJECT_PLANE           0xeeeeeeee

struct drm_mode_modeinfo {
	uint32_t clock;
	uint16_t hdisplay, vdisplay;
	uint32_t vrefresh, flags, type;
	char name[32];
};
struct drm_mode_card_res {
	uint64_t fb_id_ptr, crtc_id_ptr, connector_id_ptr, encoder_id_ptr;
	uint32_t count_fbs, count_crtcs, count_connectors, count_encoders;
};
struct drm_mode_get_connector {
	uint64_t encoders_ptr, modes_ptr, props_ptr, prop_values_ptr;
	uint32_t count_modes, count_props, count_encoders, encoder_id, connector_id, connector_type, connection;
};
struct drm_mode_get_encoder { uint32_t encoder_id, encoder_type, crtc_id, possible_crtcs; };
struct drm_mode_crtc {
	uint64_t set_connectors_ptr;
	uint32_t count_connectors, crtc_id, fb_id, x, y, mode_valid;
	struct drm_mode_modeinfo mode;
};
struct drm_mode_create_dumb { uint32_t height, width, bpp, flags, handle, pitch; uint64_t size; };
struct drm_mode_map_dumb { uint32_t handle, pad; uint64_t offset; };
struct drm_mode_fb_cmd { uint32_t fb_id, width, height, pitch, bpp, depth, handle; };
struct drm_mode_fb_cmd2 { uint32_t fb_id, width, height, pixel_format, flags, handles[4], pitches[4], offsets[4]; };
struct drm_mode_fb_dirty_cmd { uint32_t fb_id, flags; };
struct drm_mode_crtc_page_flip { uint32_t crtc_id, fb_id, flags; };
struct drm_mode_atomic {
	uint32_t flags, count_objs;
	uint64_t objs_ptr, count_props_ptr, props_ptr, prop_values_ptr;
};
struct drm_mode_obj_get_properties { uint64_t props_ptr, prop_values_ptr; uint32_t count_props, obj_id, obj_type; };
struct drm_mode_get_property { uint32_t prop_id; char name[32]; };
struct drm_mode_get_plane_res { uint64_t plane_id_ptr; uint32_t count_planes; };
struct drm_mode_get_plane { uint32_t plane_id, crtc_id, fb_id; };

#endif
