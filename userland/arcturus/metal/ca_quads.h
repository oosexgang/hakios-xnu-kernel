/*
 * CoreAnimation's rectangles (iOS 27): whether one covers the whole target.
 *
 * QuartzCore's vertex functions named VfxXh and VfxU..Xh read their vertices, 48 bytes each, from buffer 1 -- the position a
 * float4 first -- and take them through the float4x4 at buffer 2 into clip space. A layer that is a rectangle on the screen is
 * two triangles over four of them. One that covers the target and is opaque hides all that was drawn before it, which an
 * Apple GPU leaves unshaded and an Adreno does not: told so (arcturus_engine_cb_set_covers), the engine leaves it out.
 *
 * Plain C, as ca_paths.h is: the plug-in compiles it, and the host's tests (tests/ca_quads_test.cpp) include it.
 */
#ifndef CA_QUADS_H
#define CA_QUADS_H

#include "ca_paths.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CA_QUADS_STRIDE 48              /* bytes a vertex */

/* whether a program of this name reads its vertices so */
int ca_quads_reads(const char *program);

/* whether the two triangles of the six vertices numbered in INDEX, of VERTICES (as many as they name, CA_QUADS_STRIDE bytes
 * each) through MATRIX and VIEWPORT, cover every pixel of a target WIDTH x HEIGHT; 0 where that cannot be told */
int ca_quads_covers(const uint8_t *vertices, const unsigned index[6], const float matrix[16], const struct ca_paths_viewport *viewport,
	double width, double height);

#ifdef __cplusplus
}
#endif

#endif
