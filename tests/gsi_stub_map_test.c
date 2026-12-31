/*
 * A process's mappings as its stub makes and takes them away (gsi/stub/stubmap.h), under a Linux of the test's own that
 * gives no more than so many: pages that follow each other in the memory are one mapping, a hole in one makes two, and at the
 * limit mmap() and such an munmap() fail as Linux's do. A page the kernel had taken away must be gone, whatever the count is.
 */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gsi_boot.h"
#include "gsi_user.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- Linux ---- */

#define PAGES           256
#define PG              0x4000ULL
#define NONE            (~0ULL)

static uint64_t page[PAGES];            /* what each has: its place in the memory, and whose memory in the low bits */
static unsigned most;                   /* vm.max_map_count */
static unsigned drops;
static bool never;                      /* nothing can be taken away either */

static unsigned
mappings(const uint64_t *p)
{
	unsigned n = 0;

	for (int i = 0; i < PAGES; i++) {
		n += p[i] != NONE && (i == 0 || p[i - 1] == NONE || p[i] != p[i - 1] + PG);
	}
	return n;
}

static long
linux_call(long nr, uint64_t va, uint64_t len, uint64_t fd, uint64_t off)
{
	uint64_t next[PAGES];
	const uint64_t first = va / PG, n = len / PG;

	if (never) {
		return -EINVAL;
	}
	memcpy(next, page, sizeof(next));
	for (uint64_t i = first; i < first + n && i < PAGES; i++) {
		next[i] = nr == 222 ? (off + (i - first) * PG) | fd : NONE;
	}
	if (mappings(next) > most) {
		return -ENOMEM;
	}
	drops += nr != 222 && va == 0 && len == GSI_USER_END;
	memcpy(page, next, sizeof(page));
	return nr == 222 ? (long)va : 0;
}

/* ---- the stub's ---- */

#define NR_munmap       215
#define NR_mmap         222
#undef MAP_SHARED
#undef MAP_FIXED
#define MAP_SHARED      0x01
#define MAP_FIXED       0x10
#define sys6(n, a, b, prot, flags, fd, off) \
	((void)(prot), (void)(flags), linux_call(n, (uint64_t)(a), (uint64_t)(b), (uint64_t)(fd), (uint64_t)(off)))
#define sys(n, a, b, c) linux_call(n, (uint64_t)(a), (uint64_t)(b), 0, 0)

static bool died;

static void
say(const char *what, uint64_t value)
{
	(void)what, (void)value;
}

static void
die(const char *what, uint64_t value)
{
	(void)what, (void)value;
	died = true;
}

#include "../gsi/stub/stubmap.h"

/* ---- the test ---- */

static void
map(uint64_t at, uint64_t n, uint64_t off)
{
	const struct gsi_op op = { .kind = GSI_OP_MAP, .va = at * PG, .len = n * PG, .prot = 1, .off = off };

	apply_map(&op);
}

static void
unmap(uint64_t at, uint64_t n)
{
	const struct gsi_op op = { .kind = GSI_OP_UNMAP, .va = at * PG, .len = n * PG };

	apply_unmap(&op);
}

int
main(void)
{
	uint64_t want[PAGES];
	uint32_t random = 1;

	/* a mapping of ten pages, no more to be had, and its fifth taken away */
	memset(page, 0xff, sizeof(page));
	most = 1;
	map(10, 10, 100 * PG);
	CHECK(mappings(page) == 1 && page[14] == ((104 * PG) | GSI_FD_RAM), "mapped");
	unmap(14, 1);
	CHECK(page[14] == NONE && drops == 1 && !died, "the page the kernel took away is still the process's");
	map(3, 1, 7 * PG);
	map(5, 1, 7 * PG);                      /* (one too many: the other goes) */
	CHECK(page[5] == ((7 * PG) | GSI_FD_RAM) && drops == 2 && !died, "mapped at the limit");

	/* whose memory it is */
	most = 100;
	map(20, 1, 7 * PG | GSI_OFF_GPU);
	map(21, 1, 7 * PG | GSI_OFF_SCANOUT);
	CHECK(page[20] == ((7 * PG) | GSI_FD_GPU) && page[21] == ((7 * PG) | GSI_FD_SCANOUT), "the GPU's and the display's");

	/* whatever is done, at any limit: no page has anything but what it was last given */
	for (most = 1; most <= 64; most *= 2) {
		memset(want, 0xff, sizeof(want));
		memset(page, 0xff, sizeof(page));
		for (int step = 0; step < 20000 && failures == 0; step++) {
			random = random * 1664525 + 1013904223;
			const uint64_t at = (random >> 8) % (PAGES - 16), n = 1 + (random >> 20) % 16, off = (random >> 24) * PG;
			const unsigned before = drops;

			if (random >> 31) {
				map(at, n, off);
			} else {
				unmap(at, n);
			}
			for (uint64_t i = 0; i < PAGES; i++) {
				if (i >= at && i < at + n) {
					want[i] = random >> 31 ? (off + (i - at) * PG) | GSI_FD_RAM : NONE;
				}
				CHECK(page[i] == want[i] || (page[i] == NONE && drops != before), "page %d at limit %u, step %d",
				    (int)i, most, step);
				want[i] = page[i];
			}
		}
	}
	CHECK(!died, "the process was ended");

	/* outside the process's range, or a Linux that does not do it at all: the end of the process */
	map(GSI_USER_END / PG, 1, 0);
	CHECK(died, "a mapping past the end");
	died = false;
	const struct gsi_op round = { .kind = GSI_OP_UNMAP, .va = PG, .len = ~0ULL };
	never = true;
	apply_unmap(&round);
	CHECK(died, "an unmapping that goes round");
	died = false;
	unmap(1, 1);
	CHECK(died, "a mapping that stays");
	fprintf(stderr, "gsi_stub_map_test: %s\n", failures ? "FAILED" : "ok");
	return failures != 0;
}
