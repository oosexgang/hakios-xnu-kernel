/*
 * Files of a FAT volume (bsd/dev/board/storage/fat_read.h), and which of the phone's partitions the modem's files are read from
 * (bsd/dev/board/modem/modem_files.c), on volumes made here. tests/run.sh builds and runs it.
 *
 *   fat_read_test SCENARIO
 */
#include "fakekernel.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define MODEM_HAS_FILES
#include "modem_service_model.h"
#include "board/modem_files.c"

/* ---- a volume made ------------------------------------------------------------------------------------------------- */

struct made {
	uint8_t *bytes;
	uint64_t size;
	bool wide;
	uint32_t per, table, folder, data, clusters, next;      /* sectors a cluster; the places in bytes; the next free cluster */
	uint32_t root_used;
};

static void
put(uint8_t *p, uint32_t v, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		p[i] = (uint8_t)(v >> (8 * i));
	}
}

static struct made
make(bool wide)
{
	const uint32_t clusters = wide ? 65600 : 4200, per = wide ? 1 : 4, reserved = wide ? 32 : 1, entries = wide ? 0 : 512;
	const uint32_t table = ((clusters + 2) * (wide ? 4 : 2) + 511) / 512, sectors = reserved + 2 * table + entries / 16 + clusters * per;
	struct made m = { .size = (uint64_t)sectors * 512, .wide = wide, .per = per, .table = reserved * 512, .clusters = clusters, .next = 2 };
	uint8_t *b;

	m.folder = m.table + 2 * table * 512;
	m.data = m.folder + entries * 32;
	b = m.bytes = calloc(1, m.size);
	put(b + 11, 512, 2);
	b[13] = (uint8_t)per;
	put(b + 14, reserved, 2);
	b[16] = 2;
	put(b + 17, entries, 2);
	put(b + (sectors < 65536 ? 19 : 32), sectors, sectors < 65536 ? 2 : 4);
	put(b + (wide ? 36 : 22), table, wide ? 4 : 2);
	put(b + 44, wide ? m.next++ : 0, 4);
	b[510] = 0x55;
	b[511] = 0xaa;
	if (wide) {
		put(b + m.table + 2 * 4, 0x0fffffff, 4);
	}
	return m;
}

static void
chain(struct made *m, uint32_t cluster, uint32_t next)
{
	const unsigned w = m->wide ? 4 : 2;

	put(m->bytes + m->table + cluster * w, next, w);
}

static uint8_t *
place(struct made *m, uint32_t cluster)
{
	return m->bytes + m->data + (uint64_t)(cluster - 2) * m->per * 512;
}

/* An entry of the name NAME in the folder of the first cluster FOLDER (0: FAT16's first one), which has room; the long name before it. */
static void
enter(struct made *m, uint32_t folder, const char *name, const char *brief, uint8_t attributes, uint32_t cluster, uint32_t size)
{
	static const uint8_t places[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
	uint8_t *e = folder == 0 ? m->bytes + m->folder : place(m, folder);
	const size_t length = name == NULL ? 0 : strlen(name);
	const unsigned pieces = (unsigned)((length + 12) / 13);
	uint8_t sum = 0;

	for (unsigned i = 0; i < 11; i++) {
		sum = (uint8_t)((sum >> 1 | sum << 7) + (uint8_t)brief[i]);
	}
	while (e[0] != 0) {
		e += 32;
	}
	for (unsigned p = pieces; p > 0; p--, e += 32) {
		e[0] = (uint8_t)(p | (p == pieces ? 0x40 : 0));
		e[11] = 0x0f;
		e[13] = sum;
		for (unsigned i = 0; i < 13; i++) {
			const size_t at = (p - 1) * 13 + i;

			put(e + places[i], at < length ? (uint8_t)name[at] : at == length ? 0 : 0xffff, 2);
		}
	}
	memcpy(e, brief, 11);
	e[11] = attributes;
	put(e + 26, cluster & 0xffff, 2);
	put(e + 20, cluster >> 16, 2);
	put(e + 28, size, 4);
}

static uint32_t
folder(struct made *m, uint32_t in, const char *name, const char *brief)
{
	const uint32_t cluster = m->next++;

	chain(m, cluster, 0x0fffffff);
	enter(m, in, name, brief, 0x10, cluster, 0);
	return cluster;
}

static uint8_t
byte_of(uint32_t seed, uint32_t at)
{
	return (uint8_t)(seed + at * 13 + (at >> 9));
}

/* a file of SIZE bytes, its clusters in runs of RUN with one left out between them */
static void
file(struct made *m, uint32_t in, const char *name, const char *brief, uint32_t size, uint32_t run, uint32_t seed)
{
	const uint32_t cluster = m->per * 512, first = size == 0 ? 0 : m->next;
	uint32_t last = 0, n = 0;

	for (uint32_t at = 0; at < size; at += cluster) {
		uint32_t now = m->next++;

		if (last != 0) {
			chain(m, last, now);
		}
		for (uint32_t i = at; i < size && i < at + cluster; i++) {
			place(m, now)[i - at] = byte_of(seed, i);
		}
		last = now;
		if (++n % run == 0) {
			m->next++;
		}
	}
	if (last != 0) {
		chain(m, last, 0x0fffffff);
	}
	enter(m, in, name, brief, 0x20, first, size);
}

/* a phone's: image/modem.mdt, and folders further down */
static struct made
phone(bool wide, uint32_t version)
{
	struct made m = make(wide);
	const uint32_t root = wide ? 2 : 0, image = folder(&m, root, NULL, "IMAGE      "), pr = folder(&m, image, "modem_pr", "MODEM_PR   ");
	const uint32_t so = folder(&m, pr, NULL, "SO         "), mcfg = folder(&m, pr, NULL, "MCFG       ");
	const uint32_t generic = folder(&m, mcfg, "a folder of a long name, of three pieces", "AFOLDE~1   ");

	file(&m, image, NULL, "MODEM   MDT", 700, 9, version);
	file(&m, so, "665_0_0.mbn", "665_0_0 MBN", 10000, 2, 1);
	file(&m, generic, "mcfg_sw.mbn", "MCFG_SW MBN", 5 * m.per * 512, 1, 2);
	file(&m, generic, "empty", "EMPTY      ", 0, 1, 0);
	return m;
}

/* ---- the kernel's side ---------------------------------------------------------------------------------------------- */

static struct { const char *name; struct made m; } partitions[3];
static uint32_t running;                        /* the version of the modem's image the loader brought */
static bool fails;

int
darwin_ufs_read_partition(const char *name, uint64_t offset, uint8_t *dst, uint64_t len, uint64_t *bytes)
{
	for (unsigned i = 0; i < countof(partitions); i++) {
		const struct made *m = &partitions[i].m;

		if (partitions[i].name == NULL || strcmp(partitions[i].name, name) != 0) {
			continue;
		}
		if (bytes != NULL) {
			*bytes = m->size;
		}
		CHECK(offset <= m->size && len <= m->size - offset, "%llu bytes at %llu of %llu", len, offset, m->size);
		if (len != 0) {
			if (fails) {
				return EIO;
			}
			memcpy(dst, m->bytes + offset, len);
		}
		return 0;
	}
	return ENOENT;
}

bool
darwin_firmware_read(struct darwin_firmware *f, const char *root, const char *name, uint64_t most)
{
	uint8_t *data = kalloc_data(700, 0);

	(void)root;
	CHECK(strcmp(name, "modem.mdt") == 0 && most >= 700, "%s", name);
	for (uint32_t i = 0; i < 700; i++) {
		data[i] = byte_of(running, i);
	}
	*f = (struct darwin_firmware){ .data = data, .size = 700, .ours = true };
	return true;
}

/* The modem's file at PATH is there, SIZE bytes made of SEED. */
static bool
has(const char *path, uint32_t size, uint32_t seed)
{
	struct darwin_firmware f;
	bool same = darwin_modem_file(&f, path, 1u << 20) && f.size == size;

	for (uint32_t i = 0; same && i < size; i++) {
		same = f.data[i] == byte_of(seed, i);
	}
	darwin_firmware_release(&f);
	return same;
}

/* ---- scenarios ------------------------------------------------------------------------------------------------------ */

static void
files_of(bool wide)
{
	struct darwin_firmware f;

	running = 7;
	partitions[0].name = "modem_b";
	partitions[0].m = phone(wide, 7);
	CHECK(has("image/modem_pr/so/665_0_0.mbn", 10000, 1), "in pieces");
	CHECK(has("IMAGE/Modem_PR/SO/665_0_0.MBN", 10000, 1), "in any case");
	CHECK(has("/image//modem_pr/mcfg/a folder of a long name, of three pieces/mcfg_sw.mbn", 5 * partitions[0].m.per * 512, 2), "whole clusters");
	CHECK(has("image/modem_pr/mcfg/AFOLDE~1/mcfg_sw.mbn", 5 * partitions[0].m.per * 512, 2), "by the short name");
	CHECK(!darwin_modem_file(&f, "image/modem_pr/so", 1u << 20) && !darwin_modem_file(&f, "image/modem_pr/so/665", 1u << 20) &&
	    !darwin_modem_file(&f, "image/modem_pr/so/665_0_0.mbnx", 1u << 20) && !darwin_modem_file(&f, "image/modem.mdt/x", 1u << 20) &&
	    !darwin_modem_file(&f, "", 1u << 20) && f.data == NULL, "what is not a file");
	CHECK(!darwin_modem_file(&f, "image/modem_pr/mcfg/AFOLDE~1/empty", 1u << 20), "an empty one");
	CHECK(!darwin_modem_file(&f, "image/modem_pr/so/665_0_0.mbn", 9999), "a larger one than is wanted");
	fails = true;
	CHECK(!darwin_modem_file(&f, "image/modem_pr/so/665_0_0.mbn", 1u << 20) && f.data == NULL, "a read that fails");
	fails = false;
	CHECK(has("image/modem_pr/so/665_0_0.mbn", 10000, 1), "and again");
}

static void fat16(void) { files_of(false); }
static void fat32(void) { files_of(true); }

/* the slot whose firmware runs, not the first there is */
static void
slot(void)
{
	partitions[0].name = "modem_a";
	partitions[0].m = phone(false, 3);
	partitions[1].name = "modem_b";
	partitions[1].m = phone(false, 4);
	running = 4;
	CHECK(has("image/modem_pr/so/665_0_0.mbn", 10000, 1) && strcmp(modem_partition, "modem_b") == 0, "%s", modem_partition);
}

static void
neither(void)
{
	struct darwin_firmware f;

	partitions[0].name = "modem_a";
	partitions[0].m = phone(false, 3);
	running = 5;
	CHECK(!darwin_modem_file(&f, "image/modem_pr/so/665_0_0.mbn", 1u << 20) && modem_partition == NULL, "another version's");
	CHECK(!darwin_modem_file(&f, "image/modem_pr/so/665_0_0.mbn", 1u << 20), "nor later");
}

/* bytes changed: nothing is read outside (the partition above says so), and every walk ends */
static void
damaged(void)
{
	uint8_t window[FAT_WINDOW], *was, *to = malloc(1u << 20);
	unsigned found = 0;

	srandom(1);
	for (unsigned round = 0; round < 6000; round++) {
		static const char *const paths[] = { "image/modem_pr/so/665_0_0.mbn", "image/modem_pr/mcfg/AFOLDE~1/mcfg_sw.mbn", "image/none" };
		const bool wide = round % 64 == 0;
		struct made *m = &partitions[wide].m;
		struct fat_volume v = { .read = modem_read, .window = window };
		struct fat_file f;
		uint64_t at[8];
		uint8_t before[8];

		if (partitions[wide].name == NULL) {
			partitions[wide].name = wide ? "modem_b" : "modem_a";
			*m = phone(wide, 1);
		}
		was = m->bytes;
		v.context = (void *)(uintptr_t)partitions[wide].name;
		v.size = m->size;
		for (unsigned i = 0; i < countof(at); i++) {
			const unsigned where = (unsigned)random() % 3;

			at[i] = where == 0 ? 11 + (uint64_t)random() % 40 : where == 1 ? m->table + (uint64_t)random() % 128 :
			    (m->wide ? m->data : m->folder) + (uint64_t)random() % (m->wide ? 4096 : m->data - m->folder + 16384);
			if (i > round % 8) {
				at[i] = 600;
			}
			before[i] = was[at[i]];
			was[at[i]] = (uint8_t)random();
		}
		if (fat_open(&v)) {
			for (unsigned p = 0; p < countof(paths); p++) {
				if (fat_find(&v, paths[p], &f) == 0 && f.size <= 1u << 20) {
					found += fat_load(&v, &f, to) == 0;
				}
			}
		}
		for (unsigned i = countof(at); i-- > 0;) {
			was[at[i]] = before[i];
		}
	}
	CHECK(found > 100, "%u", found);
	free(to);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "fat16", fat16 }, { "fat32", fat32 }, { "slot", slot }, { "neither", neither }, { "damaged", damaged },
	};

	(void)host_strnstr;                             /* (the model's, not wanted here) */
	(void)ports_open;
	if (argc < 2) {
		for (unsigned i = 0; i < countof(scenarios); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < countof(scenarios); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-18s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
