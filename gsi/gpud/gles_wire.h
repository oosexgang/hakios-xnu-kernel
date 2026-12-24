/*
 * Darwin GSI: what a command of OpenGL ES (gsi_gles.h) may have the phone's driver read and write, for darwin-gpud (gles.cpp),
 * apart from the driver, so that the build machine can try it (workbench/gles_wire_test.cpp).
 *
 * The driver is given addresses and counts, and believes them: a draw of more vertices than the command has, or a texture
 * larger than its pixels, is read on past the command -- into the span of another process, whose picture or shaders would
 * be drawn, or past the region, and gpud ends with every process's graphics. Any process may write a command, so nothing
 * in one is believed: each count is held against the bytes there are. The span is the process's to write meanwhile, too:
 * what a check has looked at is copied first, and the copy is what the driver is given. (Pixels and vertices are not: a
 * process that changes those changes its own picture.)
 */
#ifndef _GSI_GPUD_GLES_WIRE_H_
#define _GSI_GPUD_GLES_WIRE_H_

#include <stdint.h>
#include <string.h>

#include <vector>

#include "gsi_gles.h"

namespace gles_wire {

/* GL_*, of OpenGL ES 3's headers and its extensions' */
enum : uint32_t {
	BYTE = 0x1400, UNSIGNED_BYTE = 0x1401, SHORT = 0x1402, UNSIGNED_SHORT = 0x1403, INT = 0x1404, UNSIGNED_INT = 0x1405,
	FLOAT = 0x1406, HALF_FLOAT = 0x140b, FIXED = 0x140c, HALF_FLOAT_OES = 0x8d61, INT_2_10_10_10_REV = 0x8d9f,
	UNSIGNED_INT_2_10_10_10_REV = 0x8368,
};

constexpr uint64_t UNKNOWN = ~0ull;             /* bytes of what is not known: more than there ever are */
constexpr unsigned ARRAYS = 16;                 /* vertex arrays: each driver of OpenGL ES 3 has as many */

/* the bytes of a pixel (the library's pixel_bytes(), gl_gpud.c); 0: not known */
inline uint32_t
pixel_bytes(uint32_t format, uint32_t type)
{
	uint32_t n;

	switch (format) {
	case 0x1908: case 0x80e1: case 0x8d99:          /* RGBA, BGRA, RGBA_INTEGER */
		n = 4;
		break;
	case 0x1907: case 0x8d98:                       /* RGB, RGB_INTEGER */
		n = 3;
		break;
	case 0x8227: case 0x8228: case 0x190a:          /* RG, RG_INTEGER, LUMINANCE_ALPHA */
		n = 2;
		break;
	case 0x1903: case 0x8d94: case 0x1906: case 0x1909:     /* RED, RED_INTEGER, ALPHA, LUMINANCE */
	case 0x1902: case 0x84f9:                       /* DEPTH_COMPONENT, DEPTH_STENCIL (its types are packed) */
		n = 1;
		break;
	default:
		return 0;
	}
	switch (type) {
	case BYTE: case UNSIGNED_BYTE:
		return n;
	case 0x8363: case 0x8033: case 0x8034:          /* 5_6_5, 4_4_4_4, 5_5_5_1 */
		return 2;
	case SHORT: case UNSIGNED_SHORT: case HALF_FLOAT: case HALF_FLOAT_OES:
		return 2 * n;
	case INT: case UNSIGNED_INT: case FLOAT:
		return 4 * n;
	case UNSIGNED_INT_2_10_10_10_REV: case 0x8c3b: case 0x8c3e: case 0x84fa: case 0x8367:
		return 4;                               /* ... 10F_11F_11F, 5_9_9_9, 24_8, 8_8_8_8 */
	case 0x8dad:                                    /* FLOAT_32_UNSIGNED_INT_24_8_REV */
		return 8;
	default:
		return 0;
	}
}

/* the bytes of a picture, its rows packed; UNKNOWN: of no picture (the sizes are GLsizei: signed) */
inline uint64_t
picture_bytes(uint32_t width, uint32_t height, uint32_t format, uint32_t type)
{
	const uint64_t pixel = pixel_bytes(format, type);

	if (pixel == 0 || width > 0xffff || height > 0xffff)
		return UNKNOWN;
	return pixel * width * height;
}

/* the bytes of a vertex in an array; 0: an array the driver would refuse, and so draw with the one before it */
inline uint32_t
vertex_bytes(uint32_t size, uint32_t type)
{
	if (size < 1 || size > 4)
		return 0;
	switch (type) {
	case BYTE: case UNSIGNED_BYTE:
		return size;
	case SHORT: case UNSIGNED_SHORT: case HALF_FLOAT: case HALF_FLOAT_OES:
		return 2 * size;
	case INT: case UNSIGNED_INT: case FLOAT: case FIXED:
		return 4 * size;
	case INT_2_10_10_10_REV: case UNSIGNED_INT_2_10_10_10_REV:
		return size == 4 ? 4 : 0;
	default:
		return 0;
	}
}

/* a draw as the driver may be given it: a copy, but for the vertices */
struct draw {
	uint32_t mode, count, type;             /* type: the indices' */
	uint32_t given;                         /* the attributes it has arrays of, a bit each */
	uint32_t arrays;
	gsi_gpu_gl_array array[ARRAYS];
	std::vector<uint32_t> indices;          /* (words, to be aligned) */
};

/*
 * DRAW_ARRAYS (or DRAW_ELEMENTS) at CMD, BYTES of it: into D, or false, it reads what the command has not. Of the vertices
 * each array must have as many as are drawn: the count, or one more than the highest index.
 */
inline bool
read_draw(const uint8_t *cmd, uint32_t bytes, bool elements, draw *d)
{
	const uint32_t arrays_at = (uint32_t)sizeof(gsi_gpu_gl_cmd) + 16;
	uint32_t w[4];
	uint64_t vertices = 0;

	if (bytes < arrays_at)
		return false;
	memcpy(w, cmd + sizeof(gsi_gpu_gl_cmd), sizeof(w));
	d->mode = w[0];
	d->count = elements ? w[1] : w[2];
	d->type = elements ? w[2] : 0;
	d->arrays = w[3];
	d->given = 0;
	d->indices.clear();
	if (d->count > INT32_MAX || d->arrays > ARRAYS || d->arrays * sizeof(gsi_gpu_gl_array) > bytes - arrays_at)
		return false;
	memcpy(d->array, cmd + arrays_at, d->arrays * sizeof(gsi_gpu_gl_array));
	if (elements) {
		const uint32_t at = arrays_at + d->arrays * (uint32_t)sizeof(gsi_gpu_gl_array);
		const uint32_t size = d->type == UNSIGNED_BYTE ? 1 : d->type == UNSIGNED_SHORT ? 2 : d->type == UNSIGNED_INT ? 4 : 0;

		if (size == 0 || (uint64_t)d->count * size > bytes - at)
			return false;
		d->indices.resize(((size_t)d->count * size + 3) / 4);
		if (d->count != 0)
			memcpy(d->indices.data(), cmd + at, (size_t)d->count * size);
		const uint8_t *index = (const uint8_t *)d->indices.data();
		for (uint32_t i = 0; i < d->count; i++, index += size) {
			uint32_t v = 0;

			memcpy(&v, index, size);
			vertices = (uint64_t)v + 1 > vertices ? (uint64_t)v + 1 : vertices;
		}
	} else {
		vertices = d->count;
	}
	for (uint32_t i = 0; i < d->arrays; i++) {
		const gsi_gpu_gl_array &a = d->array[i];
		const uint32_t each = vertex_bytes(a.size, a.type);

		if (a.index >= ARRAYS || each == 0 || a.offset > bytes || vertices * each > bytes - a.offset)
			return false;
		d->given |= 1u << a.index;
	}
	return true;
}

} // namespace gles_wire

#endif /* _GSI_GPUD_GLES_WIRE_H_ */
