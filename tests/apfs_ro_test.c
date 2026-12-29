/*
 * APFS mounted to be read only (bsd/miscfs/apfs/apfs_vfsops.c and apfs_vnops.c over the reader: iOS's system volume), as the
 * kernel compiles it, against the file system layer and the disk of tests/fakevfs. What it reads was put there by
 * two others: tools/apfs/mkapfs.py (files, compressed and not, a symbolic link) and, for what that does not make -- extended
 * attributes, a directory of many names -- the layer that writes (apfs_rw*.c), on the same disk before.
 *
 *   apfs_ro_test                       the scenarios' names
 *   apfs_ro_test NAME IMAGE TREE       one of them, on a copy in memory of the container in the file IMAGE, made of the
 *                                      directory TREE (apfs_ro_test.sh)
 */
#include "fakevfs/vfs.h"
#include "fakevfs/calls.h"
#include "miscfs/apfs/apfs.h"
#include "miscfs/apfs/apfs_rw.h"
#include <sys/unicode.h>

#define NAMES           400             /* in the directory "many": 0 to 399, some of them long */
#define LONG_ATTRIBUTE  40000

static struct fake_disk disk;
static vnode_t device;
static struct fake_mount writable;      /* (`volume` is the one read only) */
static size_t memory_before;
static size_t image_size;
static uint8_t *image;
static const char *tree;

/* (names here are ASCII: sys/unicode.h) */
int
utf8_normalizeOptCaseFoldAndHash(const char *str, size_t str_len, bool case_sens, void (*hash_func)(void *, size_t, void *), void *hash_ctx)
{
	for (size_t i = 0; i < str_len; i++) {
		uint32_t c = (uint8_t)str[i];

		c = !case_sens && c >= 'A' && c <= 'Z' ? c + 32 : c;
		hash_func(&c, sizeof(c), hash_ctx);
	}
	return 0;
}

int
utf8_normalizeOptCaseFoldAndCompare(const char *a, size_t a_len, const char *b, size_t b_len, bool case_sens, bool *are_equal)
{
	*are_equal = a_len == b_len && (case_sens ? strncmp(a, b, a_len) : strncasecmp(a, b, a_len)) == 0;
	return 0;
}

/* ---- the volumes ---- */

/* a name as namei() asks for it: what is found, or known not to be there, may go into the name cache */
static int
seek(vnode_t dir, const char *name, vnode_t *vpp)
{
	struct componentname cn;

	(void)called(&cn, name, LOOKUP);
	cn.cn_flags |= MAKEENTRY;
	return VNOP(dir, lookup, .a_dvp = dir, .a_vpp = vpp, .a_cnp = &cn, .a_context = asking);
}

/* "etc/deep/er" from a directory on, with a reference to it */
static int
walk(vnode_t from, const char *path, vnode_t *vpp)
{
	char name[MAXNAMLEN + 1];
	vnode_t vp = from, next;
	int error;

	vnode_get(vp);
	while (*path != '\0') {
		const size_t length = strcspn(path, "/");

		memcpy(name, path, length);
		name[length] = '\0';
		path += length + (path[length] == '/');
		if (length == 0) {
			continue;
		}
		error = seek(vp, name, &next);
		vnode_put(vp);
		if (error != 0) {
			return error;
		}
		vp = next;
	}
	*vpp = vp;
	return 0;
}

/* the system's paths: the disk's node, /system (the volume read only) and /data (the one written) */
static int
path_of(const char *path, vnode_t *vpp)
{
	struct fake_mount *mp = strncmp(path, "/system", 7) == 0 ? &volume : strncmp(path, "/data", 5) == 0 ? &writable : NULL;
	vnode_t top;
	int error;

	if (strcmp(path, "/dev/disk") == 0) {
		*vpp = device;
		return vnode_get(device);
	}
	if (mp == NULL || vfs_fsprivate(mp) == NULL) {
		return ENOENT;
	}
	if ((error = apfs_vfsops.vfs_root(mp, &top, &as_root)) == 0) {
		error = walk(top, strchr(path + 1, '/') != NULL ? strchr(path + 1, '/') + 1 : "", vpp);
		vnode_put(top);
	}
	return error;
}

/* mount(2), of "/dev/disk" and the options after it */
static int
mounting(struct fake_mount *mp, const char *options, uint32_t flags)
{
	char from[64];

	snprintf(from, sizeof(from), "/dev/disk%s", options);
	*mp = (struct fake_mount){ .disk = &disk, .flags = flags };
	strcpy(mp->mnt_vfsstat.f_fstypename, "apfs");           /* (the kernel names every mount after its type) */
	return apfs_vfsops.vfs_mount(mp, NULLVP, (user_addr_t)(uintptr_t)from, &as_root);
}

static void
disk_of(const uint8_t *data, size_t size)
{
	static bool started;

	if (!started) {
		fake_vfs_start(&apfs_vnodeop_opv_desc);
		fake_vfs_start(&apfs_rw_vnodeop_opv_desc);
		fake_path = path_of;
		started = true;
	}
	disk = (struct fake_disk){ .data = malloc(size), .size = size, .block = 4096 };
	memcpy(disk.data, data, size);
	device = fake_disk_vnode(&disk);
	memory_before = fake_memory;
}

static vnode_t
top_of(struct fake_mount *mp)
{
	vnode_t vp = NULLVP;

	CHECK(apfs_vfsops.vfs_root(mp, &vp, &as_root) == 0, "a volume's root");
	return vp;
}

static void
unmounted(struct fake_mount *mp)
{
	CHECK(apfs_vfsops.vfs_unmount(mp, 0, &as_root) == 0, "unmounted");
	vfs_setfsprivate(mp, NULL);
}

static void
nothing_left(void)
{
	CHECK(fake_vnodes == 0, "%u vnodes left", fake_vnodes);
	CHECK(fake_memory == memory_before, "%zu bytes not given back", fake_memory - memory_before);
}

static char *
long_name(int n)
{
	static char name[64];

	snprintf(name, sizeof(name), n % 7 == 0 ? "%d-and-a-name-that-is-a-good-deal-longer" : "%d", n);
	return name;
}

/* what mkapfs.py does not make, by the layer that writes */
static void
furnished(void)
{
	uint8_t *data = bytes(LONG_ATTRIBUTE, 5);
	vnode_t top, dir, vp;

	CHECK(mounting(&writable, ",rw", 0) == 0, "mounted to be written");
	top = top_of(&writable);
	vp = made(top, "attributed", VREG);
	CHECK(set_attribute(vp, "one", "1", 1, 0) == 0 && set_attribute(vp, "org.test.second", "two", 3, 0) == 0 &&
	    set_attribute(vp, "long", data, LONG_ATTRIBUTE, 0) == 0, "its attributes");
	CHECK(wrote(vp, 0, data, 20000, 0) == 20000, "its bytes");
	vnode_put(vp);
	dir = made(top, "many", VDIR);
	for (int n = 0; n < NAMES; n++) {
		vnode_put(made(dir, long_name(n), VREG));
	}
	vnode_put(dir);
	vnode_put(top);
	unmounted(&writable);
	free(data);
}

static void
mounted(void)
{
	disk_of(image, image_size);
	furnished();
	CHECK(mounting(&volume, "", MNT_RDONLY) == 0, "mounted");
	root = top_of(&volume);
}

static void
done(void)
{
	vnode_put(root);
	unmounted(&volume);
	nothing_left();
}

static vnode_t
found(const char *path)
{
	vnode_t vp = NULLVP;
	int error = walk(root, path, &vp);

	CHECK(error == 0, "%s: %d", path, error);
	return vp;
}

/* the file as the build machine has it */
static uint8_t *
original(const char *path, size_t *size)
{
	char name[1024];
	uint8_t *data;
	FILE *file;

	snprintf(name, sizeof(name), "%s/%s", tree, path);
	if ((file = fopen(name, "rb")) == NULL) {
		fprintf(stderr, "%s: not read\n", name);
		exit(2);
	}
	fseek(file, 0, SEEK_END);
	*size = (size_t)ftell(file);
	rewind(file);
	data = malloc(*size + 1);
	if (fread(data, 1, *size, file) != *size) {
		exit(2);
	}
	fclose(file);
	return data;
}

/* ---- the scenarios ---- */

static const char *const files[] = { "etc/big.txt", "etc/small", "etc/empty", "etc/deep/er/random.bin", "etc/deep/er/exact.bin" };

/* read(2) and a mapping, whichever comes first, give the file's bytes and nothing past its end but zeros */
static void
reading(void)
{
	mounted();
	for (unsigned way = 0; way < 3; way++) {
		for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
			size_t size;
			uint8_t *want = original(files[i], &size), *have = malloc(size + 100);
			vnode_t vp = found(files[i]);

			CHECK(told(vp).va_data_size == size, "%s: %llu bytes", files[i], (unsigned long long)told(vp).va_data_size);
			if (way == 1) {
				for (uint64_t at = 0; at < size; at += PAGE_SIZE) {
					const uint8_t *page = fake_mapped(vp, at, false);
					const size_t length = MIN(size - at, (size_t)PAGE_SIZE);

					CHECK(page != NULL && memcmp(page, want + at, length) == 0, "%s: its page at %llu", files[i], (unsigned long long)at);
					for (size_t n = length; page != NULL && n < PAGE_SIZE; n++) {
						CHECK(page[n] == 0, "%s: byte %zu past its end", files[i], n);
					}
				}
			}
			if (way == 2) {                         /* in pieces that fit nothing */
				for (size_t at = 0; at < size; at += 7001) {
					const size_t length = MIN(size - at, (size_t)7001);

					CHECK(got(vp, at, have, 7001) == (long)length && memcmp(have, want + at, length) == 0, "%s: at %zu", files[i], at);
				}
			}
			CHECK(got(vp, 0, have, size + 100) == (long)size && memcmp(have, want, size) == 0, "%s: whole", files[i]);
			CHECK(got(vp, size, have, 10) == 0 && got(vp, 1ull << 40, have, 10) == 0, "%s: past its end", files[i]);
			vnode_put(vp);
			fake_evict(vp);
			free(want);
			free(have);
		}
	}
	CHECK(got(root, 0, &(char){ 0 }, 1) == -EISDIR, "a directory read");
	CHECK(VNOP(root, open, .a_vp = root, .a_mode = FWRITE) == EROFS, "opened to be written");
	done();
}

static void
listing(void)
{
	static const size_t rooms[] = { PAGE_SIZE, 1000, 60 };
	vnode_t dir;

	mounted();
	dir = found("many");
	CHECK(told(dir).va_nlink == NAMES + 2, "%llu links", (unsigned long long)told(dir).va_nlink);
	for (unsigned i = 0; i < sizeof(rooms) / sizeof(rooms[0]); i++) {
		unsigned seen[NAMES] = { 0 };
		off_t position = 0;
		bool end = false;
		int total = 0;

		for (int calls = 0; !end && calls < 2 * NAMES; calls++) {
			int n = entries(dir, &position, rooms[i], seen, &end);

			CHECK(n > 0 || end, "%d entries in %zu bytes, and more to come", n, rooms[i]);
			if (n < 0) {
				break;
			}
			total += n;
		}
		CHECK(end && total == NAMES + 2, "%d entries in calls of %zu bytes", total, rooms[i]);
		for (int n = 0; n < NAMES; n++) {
			CHECK(seen[n] == 1, "%d given %u times", n, seen[n]);
		}
	}
	/* a buffer no entry fits in: an error, not "nothing yet", which has the reader ask for ever */
	{
		off_t position = 0;
		bool end = false;

		CHECK(entries(dir, &position, 8, NULL, &end) == -EINVAL, "no room for one entry");
		position = -1;
		CHECK(entries(dir, &position, PAGE_SIZE, NULL, &end) == -EINVAL, "from before its beginning");
	}
	vnode_put(dir);
	done();
}

/* the names in a list of them, each with its NUL */
static bool
listed(const char *names, long size, const char *name)
{
	for (const char *at = names; at < names + size; at += strlen(at) + 1) {
		if (strcmp(at, name) == 0) {
			return true;
		}
	}
	return false;
}

static void
attributed(void)
{
	uint8_t *data = bytes(LONG_ATTRIBUTE, 5), *back = malloc(LONG_ATTRIBUTE);
	const long all = sizeof("one") + sizeof("org.test.second") + sizeof("long");
	char names[256];
	vnode_t vp;

	mounted();
	vp = found("attributed");
	CHECK(attributes(vp, NULL, 0) == all, "%ld bytes of names", attributes(vp, NULL, 0));
	CHECK(attributes(vp, names, sizeof(names)) == all && listed(names, all, "one") && listed(names, all, "org.test.second") &&
	    listed(names, all, "long"), "their names");
	CHECK(attributes(vp, names, (size_t)all) == all, "in just their room");
	CHECK(attributes(vp, names, (size_t)all - 1) == -ERANGE, "in a byte less");
	CHECK(attribute(vp, "org.test.second", NULL, 0) == 3 && attribute(vp, "org.test.second", back, 3) == 3 && memcmp(back, "two", 3) == 0,
	    "a short one");
	CHECK(attribute(vp, "org.test.second", back, 2) == -ERANGE && attribute(vp, "none", back, 10) == -ENOATTR, "no room; not there");
	CHECK(attribute(vp, "long", back, LONG_ATTRIBUTE) == LONG_ATTRIBUTE && memcmp(back, data, LONG_ATTRIBUTE) == 0, "a long one");
	vnode_put(vp);
	/* how a compressed file and a link are kept is nobody's to see */
	vp = found("etc/big.txt");
	CHECK(attributes(vp, names, sizeof(names)) == 0 && attribute(vp, "com.apple.decmpfs", back, 100) == -ENOATTR, "a compressed file's");
	vnode_put(vp);
	done();
	free(data);
	free(back);
}

static void
into_a_mapping(void)
{
	static const char *const mapped[] = { "etc/small", "etc/big.txt" };             /* (as it is; compressed) */

	mounted();
	for (unsigned i = 0; i < 2; i++) {
		vnode_t buffer = found(mapped[i]), dir = found("many"), file = found("attributed"), link = found("fw/link");

		copied_into(buffer, dir, file, link);
		vnode_put(buffer);
		vnode_put(dir);
		vnode_put(file);
		vnode_put(link);
	}
	done();
}

static void
synthetic(void)
{
	const char *const setting = "apfs_synthetic";
	vnode_t vp, etc, other;
	off_t position = 0;
	bool end = false;
	int before, after;

	mounted();
	CHECK(seek(root, "mnt", &vp) == ENOENT && seek(root, "mnt", &vp) == ENOENT, "not there, and known not to be");
	before = entries(root, &position, PAGE_SIZE, NULL, &end);
	CHECK(write_text(setting, "/system/mnt/") == 0, "a directory that is not on the volume");
	CHECK(seek(root, "mnt", &vp) == 0 && told(vp).va_type == VDIR && told(vp).va_mode == 0755 && told(vp).va_nlink == 2, "is there");
	vnode_put(vp);
	CHECK(write_text(setting, "/system/mnt/below") == 0 && walk(root, "mnt/below", &vp) == 0, "one below it");
	CHECK(seek(vp, "..", &other) == 0 && told(other).va_fileid == told(vp).va_parentid, "and back up");
	vnode_put(other);
	vnode_put(vp);
	CHECK(write_text(setting, "/system/also=/system/etc") == 0, "another name for a directory");
	vp = found("also/small");
	etc = found("etc/small");
	CHECK(vp == etc, "the same file by both");
	vnode_put(vp);
	vnode_put(etc);
	position = 0;
	after = entries(root, &position, PAGE_SIZE, NULL, &end);
	CHECK(after == before + 2 && end, "%d entries, %d before", after, before);

	CHECK(write_text(setting, "/system/mnt") == EEXIST && write_text(setting, "/system/etc") == EEXIST, "there already");
	CHECK(write_text(setting, "") == EINVAL && write_text(setting, "name") == EINVAL && write_text(setting, "/system/..") == EINVAL,
	    "no name");
	CHECK(write_text(setting, "/system/none/x") == ENOENT && write_text(setting, "/system/x=/system/none") == ENOENT, "no parent, no target");
	CHECK(write_text(setting, "/system/x=/system/etc/small") == ENOTDIR, "a file's other name");
	fake_current.uid = 501;
	CHECK(write_text(setting, "/system/users") == EPERM, "a user's");
	fake_current.uid = 0;
	for (int i = 0; i < APFS_SYNTH_MAX; i++) {
		char path[64];

		snprintf(path, sizeof(path), "/system/mnt/%d", i);
		CHECK(write_text(setting, path) == (i < APFS_SYNTH_MAX - 3 ? 0 : ENOSPC), "the %dth", i);
	}
	done();
}

/*
 * A volume mounted to be written is "apfs" as well, and what it keeps for itself is laid out otherwise: the settings of the
 * layer that only reads leave it alone, though it is the root or their path leads to it.
 */
static void
the_other_layer(void)
{
	vnode_t top;

	disk_of(image, image_size);
	CHECK(mounting(&writable, ",rw", 0) == 0, "mounted to be written");
	top = rootvnode = top_of(&writable);
	CHECK(strcmp(get_string("apfs_stats"), "apfs: nothing mounted\n") == 0, "the counts of a volume that has none: %.60s", get_string("apfs_stats"));
	CHECK(write_text("apfs_stats", "0") == 0, "... zeroed");
	CHECK(write_text("apfs_synthetic", "/data/mnt") == ENOTSUP, "a directory added to it");
	CHECK(write_text("apfs_synthetic", "/data/mnt=/data/etc") == ENOTDIR, "another name in it");
	CHECK(!there(top, "mnt"), "nothing was made");
	rootvnode = NULLVP;
	vnode_put(top);
	unmounted(&writable);
	nothing_left();
}

static void
counts(void)
{
	char into[100];
	vnode_t vp;

	mounted();
	vp = found("etc/big.txt");
	CHECK(got(vp, 0, into, sizeof(into)) == sizeof(into) && fake_mapped(vp, PAGE_SIZE * 8, false) != NULL, "read");
	CHECK(strstr(get_string("apfs_stats"), "read     1 calls") != NULL && strstr(get_string("apfs_stats"), "pagein   1 calls") != NULL,
	    "counted: %.200s", get_string("apfs_stats"));
	CHECK(write_text("apfs_stats", "0") == 0 && strstr(get_string("apfs_stats"), "read     0 calls") != NULL, "zeroed");
	vnode_put(vp);
	done();
	CHECK(strcmp(get_string("apfs_stats"), "apfs: nothing mounted\n") == 0, "none once it is unmounted");
}

/* what a container's superblock says of its size: nx_block_count, at 40 */
static void
count_blocks(size_t container, uint64_t blocks)
{
	memcpy(disk.data + container + 40, &blocks, sizeof(blocks));
}

/* which container of the disk and which of its volumes; and a disk that says strange things of them */
static void
which_volume(void)
{
	uint8_t *twice = malloc(2 * image_size);
	uint64_t blocks;

	memcpy(twice, image, image_size);
	memcpy(twice + image_size, image, image_size);
	memcpy(&blocks, image + 40, sizeof(blocks));
	CHECK(blocks * 4096 == image_size, "an image of %llu blocks, %zu bytes", (unsigned long long)blocks, image_size);
	disk_of(twice, 2 * image_size);
	CHECK(mounting(&volume, ",c=1", MNT_RDONLY) == 0 && strcmp(vfs_statfs(&volume)->f_mntfromname, "/dev/disk,c=1") == 0, "the second container");
	/* (the first stays a container of its own, the device open already) */
	CHECK(mounting(&writable, ",c=0,v=0", MNT_RDONLY) == 0, "the first as well");
	CHECK(volume.mnt_vfsstat.f_fsid.val[1] != writable.mnt_vfsstat.f_fsid.val[1], "told apart");
	unmounted(&writable);
	unmounted(&volume);
	CHECK(mounting(&volume, ",c=2", MNT_RDONLY) != 0, "a third, past the disk's end");
	CHECK(mounting(&volume, ",v=1", MNT_RDONLY) == EINVAL && mounting(&volume, ",x", MNT_RDONLY) == EINVAL, "no such volume; no such option");
	nothing_left();
	/* the second says it reaches to the end of 64 bits, where the sum of its start and its size is 0 again: the first's start */
	count_blocks(image_size, (0 - (uint64_t)image_size) / 4096);
	CHECK(mounting(&volume, ",c=2", MNT_RDONLY) == EINVAL, "the first taken for a third");
	CHECK(mounting(&volume, ",c=1", MNT_RDONLY) == EINVAL, "a container larger than the disk");
	count_blocks(image_size, 0);
	CHECK(mounting(&volume, ",c=1", MNT_RDONLY) == EINVAL, "a container of nothing");
	nothing_left();
	free(twice);
}

/* a disk that fails at every read in turn, mounting and after: an error each time, everything given back, and right once it reads */
static void
failing(void)
{
	size_t size;
	uint8_t *want = original("etc/deep/er/random.bin", &size), *have = malloc(size);
	unsigned refused = 0;

	disk_of(image, image_size);
	for (uint64_t n = 1; n < 400; n++) {
		vnode_t vp = NULLVP;

		disk.fail_read = n;
		if (mounting(&volume, "", MNT_RDONLY) != 0) {
			refused++;
			disk.fail_read = 0;
			nothing_left();
			continue;
		}
		if (apfs_vfsops.vfs_root(&volume, &root, &as_root) == 0) {
			if (walk(root, "etc/deep/er/random.bin", &vp) == 0) {
				const long length = got(vp, 0, have, size);

				CHECK(length == -EIO || (length == (long)size && memcmp(have, want, size) == 0), "read %llu failed: %ld bytes", (unsigned long long)n, length);
				disk.fail_read = 0;
				CHECK(got(vp, 0, have, size) == (long)size && memcmp(have, want, size) == 0, "read again");
				vnode_put(vp);
			}
			vnode_put(root);
		}
		disk.fail_read = 0;
		unmounted(&volume);
		nothing_left();
	}
	CHECK(refused > 3 && refused < 390, "%u mounts refused", refused);
	free(want);
	free(have);
}

static const struct { const char *name; void (*run)(void); } scenarios[] = {
	{ "reading", reading }, { "listing", listing }, { "attributed", attributed }, { "into_a_mapping", into_a_mapping },
	{ "synthetic", synthetic }, { "the_other_layer", the_other_layer }, { "counts", counts }, { "which_volume", which_volume },
	{ "failing", failing },
};

int
main(int argc, char **argv)
{
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (argc >= 4 && strcmp(argv[1], scenarios[i].name) == 0) {
			char *slash = strrchr(argv[2], '/');

			tree = slash != NULL ? (*slash = '\0', argv[2]) : ".";
			image = original(slash != NULL ? slash + 1 : argv[2], &image_size);
			tree = argv[3];
			scenarios[i].run();
			printf("%-18s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures != 0;
		}
	}
	return argc < 2 ? 0 : 2;
}
