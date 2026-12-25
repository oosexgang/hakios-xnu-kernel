/*
 * Whether a rectangle of CoreAnimation's covers the whole target (ca_quads.h).
 *
 * SPDX-License-Identifier: MIT
 */
#include "ca_quads.h"

#include <string.h>

int
ca_quads_reads(const char *program)
{
	const char *fragment;

	if (program == NULL || strncmp(program, "Vfx", 3) != 0) {
		return 0;
	}
	fragment = strchr(program, '+');
	return fragment != NULL && fragment - program >= 5 && strncmp(fragment - 2, "Xh", 2) == 0;
}

int
ca_quads_covers(const uint8_t *vertices, const unsigned index[6], const float given[16], const struct ca_paths_viewport *viewport,
	double width, double height)
{
	double x[6], y[6], left, right, top, bottom;
	unsigned missing[2];
	float matrix[16];

	/* (the matrix and the vertices are in the GPU's memory, which no processor's cache holds: each word is read once, and as
	 * few of them as tell -- a rectangle that covers has a corner of the target, or lies past one, at every vertex) */
	memcpy(matrix, given, sizeof(matrix));
	for (unsigned i = 0; i < 6; i++) {
		float p[4];
		unsigned same = 0;

		while (index[same] != index[i]) {
			same++;
		}
		if (same < i) {
			x[i] = x[same], y[i] = y[same];
			continue;
		}
		memcpy(p, vertices + (size_t)index[i] * CA_QUADS_STRIDE, sizeof(p));
		/* (flat and not in perspective: w stays 1 and the depth is between the near plane and the far one) */
		const double w = (double)p[0] * matrix[3] + (double)p[1] * matrix[7] + (double)p[2] * matrix[11] + (double)p[3] * matrix[15];
		const double z = (double)p[0] * matrix[2] + (double)p[1] * matrix[6] + (double)p[2] * matrix[10] + (double)p[3] * matrix[14];

		if (!(p[3] == 1 && w == 1 && z >= 0 && z <= 1)) {
			return 0;
		}
		const double cx = (double)p[0] * matrix[0] + (double)p[1] * matrix[4] + (double)p[2] * matrix[8] + matrix[12];
		const double cy = (double)p[0] * matrix[1] + (double)p[1] * matrix[5] + (double)p[2] * matrix[9] + matrix[13];

		x[i] = viewport->x + (cx + 1) * 0.5 * viewport->w;
		y[i] = viewport->y + (1 - cy) * 0.5 * viewport->h;
		if (!((x[i] <= 0.0625 || x[i] >= width - 0.0625) && (y[i] <= 0.0625 || y[i] >= height - 0.0625))) {
			return 0;
		}
	}
	left = right = x[0], top = bottom = y[0];
	for (unsigned i = 1; i < 6; i++) {
		left = x[i] < left ? x[i] : left, right = x[i] > right ? x[i] : right;
		top = y[i] < top ? y[i] : top, bottom = y[i] > bottom ? y[i] : bottom;
	}
	/* (a pixel is drawn when its centre is inside: a sixteenth short of the edge, what the arithmetic may lose, is none of it) */
	if (!(left <= 0.0625 && top <= 0.0625 && right >= width - 0.0625 && bottom >= height - 0.0625)) {
		return 0;
	}
	/* each triangle has three of the rectangle's corners, and the one it lacks is across from the one the other lacks */
	for (unsigned t = 0; t < 2; t++) {
		unsigned have = 0;

		for (unsigned i = 3 * t; i < 3 * t + 3; i++) {
			const int atRight = x[i] - left > 0.5 * (right - left), atBottom = y[i] - top > 0.5 * (bottom - top);
			const double ex = x[i] - (atRight ? right : left), ey = y[i] - (atBottom ? bottom : top);

			if (ex > 0.0625 || ex < -0.0625 || ey > 0.0625 || ey < -0.0625) {
				return 0;
			}
			have |= 1u << (atRight + 2 * atBottom);
		}
		switch (15u & ~have) {
		case 1: missing[t] = 0; break;
		case 2: missing[t] = 1; break;
		case 4: missing[t] = 2; break;
		case 8: missing[t] = 3; break;
		default: return 0;
		}
	}
	return (missing[0] ^ missing[1]) == 3;
}
