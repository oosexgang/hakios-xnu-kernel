/*
 * The memory of memoryless textures, kept for the next frame's instead of made again.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/*
 * Memoryless textures' memory, kept for the next one. iOS 27's window server asks for its main pass's colour attachments
 * 1 and 2 (RGBA16F and the path renderer's R32F mask, 828x1792 here) memoryless, and anew for every frame: 17.5 MB a
 * frame from the kernel, zeroed and mapped for the GPU and given back, 40 buffers and 350 MB in 2 s at 10 frames a second
 * on the home screen at rest (fps: ... buffers, logs/102547-run.log). Nothing of a memoryless texture outlives its pass,
 * so the memory of one given up is as good as new for the next of the same shape: it is kept here (up to
 * HM_MEMORYLESS_KEEP bytes) and handed out again, uncleared, as Metal leaves a memoryless texture's contents undefined. A
 * command buffer still drawing into the old one is no hazard: the GPU takes passes one after the other off one ring, as
 * it does two passes into the same texture.
 */
#define HM_MEMORYLESS_KEEP      (96u << 20)
#define HM_MEMORYLESS_SLOTS     32

struct hm_memoryless {
	arcturus_engine_texture *texture;  /* NULL: an empty slot */
	unsigned type, format, width, height, levels;
	MTLTextureUsage usage;
	uint64_t bytes, given;          /* its size, and when it was given up (a count): the oldest makes way */
};
static uint64_t hm_memoryless_gives;
static struct hm_memoryless hm_memoryless_kept[HM_MEMORYLESS_SLOTS];
static uint64_t hm_memoryless_bytes;
static pthread_mutex_t hm_memoryless_lock = PTHREAD_MUTEX_INITIALIZER;
struct hm_memoryless_stat hm_memoryless_stat;

static uint64_t
hm_memoryless_size(unsigned format, unsigned width, unsigned height, unsigned levels)
{
	unsigned bw = 1, bh = 1, bytes = 0;
	uint64_t total = 0;

	if (!arcturus_engine_format_block(format, &bw, &bh, &bytes) || bytes == 0) return 0;
	for (unsigned l = 0; l < levels; l++) {
		const unsigned w = MAX(1u, width >> l), h = MAX(1u, height >> l);
		total += (uint64_t)((w + bw - 1) / bw) * ((h + bh - 1) / bh) * bytes;
	}
	return total;
}

/* a kept texture of this shape, the caller's now; NULL when there is none */
arcturus_engine_texture *
hm_memoryless_take(unsigned type, unsigned format, unsigned width, unsigned height, unsigned levels, MTLTextureUsage usage)
{
	arcturus_engine_texture *t = NULL;

	pthread_mutex_lock(&hm_memoryless_lock);
	for (unsigned i = 0; i < HM_MEMORYLESS_SLOTS; i++) {
		struct hm_memoryless *k = &hm_memoryless_kept[i];
		if (k->texture != NULL && k->type == type && k->format == format && k->width == width && k->height == height &&
		    k->levels == levels && k->usage == usage) {
			t = k->texture;
			hm_memoryless_bytes -= k->bytes;
			k->texture = NULL;
			break;
		}
	}
	if (t != NULL) hm_memoryless_stat.again++;
	else hm_memoryless_stat.made++;
	pthread_mutex_unlock(&hm_memoryless_lock);
	return t;
}

/* T, of that shape, kept for the next memoryless texture like it, the ones kept longest freed to make room (the lock
 * screen's shapes are not asked for again on the home screen, and kept they took the room of the home screen's) */
void
hm_memoryless_give(arcturus_engine_texture *t, unsigned type, unsigned format, unsigned width, unsigned height, unsigned levels,
		   MTLTextureUsage usage)
{
	const uint64_t bytes = hm_memoryless_size(format, width, height, levels);
	arcturus_engine_texture *out[HM_MEMORYLESS_SLOTS];
	unsigned outs = 0;

	pthread_mutex_lock(&hm_memoryless_lock);
	while (bytes != 0 && bytes <= HM_MEMORYLESS_KEEP) {
		struct hm_memoryless *free_slot = NULL, *oldest = NULL;
		for (unsigned i = 0; i < HM_MEMORYLESS_SLOTS; i++) {
			struct hm_memoryless *k = &hm_memoryless_kept[i];
			if (k->texture == NULL) {
				if (free_slot == NULL) free_slot = k;
			} else if (oldest == NULL || k->given < oldest->given) {
				oldest = k;
			}
		}
		if (free_slot != NULL && hm_memoryless_bytes + bytes <= HM_MEMORYLESS_KEEP) {
			*free_slot = (struct hm_memoryless){ t, type, format, width, height, levels, usage, bytes, ++hm_memoryless_gives };
			hm_memoryless_bytes += bytes;
			t = NULL;
			break;
		}
		if (oldest == NULL) break;
		out[outs++] = oldest->texture;
		hm_memoryless_bytes -= oldest->bytes;
		oldest->texture = NULL;
	}
	if (t != NULL) hm_memoryless_stat.freed++;
	else hm_memoryless_stat.kept++;
	pthread_mutex_unlock(&hm_memoryless_lock);
	if (t != NULL) arcturus_engine_texture_free(t);
	for (unsigned i = 0; i < outs; i++) arcturus_engine_texture_free(out[i]);
}
