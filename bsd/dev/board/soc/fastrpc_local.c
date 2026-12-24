/*
 * What the DSP may call in us over FastRPC: remotectl and apps_std (bsd/dev/board/soc/fastrpc_local.h).
 *
 * The files are taken from the phone and never published; they are in the system image under fw/sensors/, at Android's paths, and
 * fw/sensors/manifest lists them, a path a line, sorted, relative to fw/sensors/: what makes directories of them.
 *
 * Called from the carrier's one thread.
 */
#include <libkern/libkern.h>
#include <sys/param.h>
#include <sys/systm.h>
#include "fastrpc_local.h"
#include "firmware.h"
#include "log.h"

#define FILES                   16              /* open at a time */
#define FILE_MOST               (64u << 20)
#define PATH_MOST               200
#define SAID_MOST               24              /* of a kind of complaint, then no more */

static struct darwin_firmware manifest;
static const char no_list[1];
static const char *list = no_list, *list_end = no_list; /* its text: a file's, with no zero behind it */
static const char *firmware_directory;
static struct frpc_counts counts;

static struct {
	bool used, dir;
	struct darwin_firmware file;            /* a file, whole */
	uint64_t at;                            /* our place in it; a directory's: the place in the manifest */
	char path[PATH_MOST];                   /* a directory's, with its slash */
} files[FILES];

/* ---- arguments ------------------------------------------------------------------------------------------------------ */

uint32_t
darwin_frpc_word(const struct frpc_buffers *in, uint32_t at)
{
	uint32_t w = 0;

	if (in->n > 0 && in->b[0].length >= 4 && at <= in->b[0].length - 4) {
		memcpy(&w, in->b[0].data + at, 4);
	}
	return w;
}

/* A string argument (input buffer N), as a C string in TO; false if it is not one. */
static bool
string_arg(const struct frpc_buffers *in, uint32_t n, char *to, size_t room)
{
	if (n >= in->n || in->b[n].length == 0 || in->b[n].length > room || in->b[n].data[in->b[n].length - 1] != 0) {
		return false;
	}
	memcpy(to, in->b[n].data, in->b[n].length);
	return true;
}

bool
darwin_frpc_unpack(const uint8_t *data, uint32_t length, uint32_t count, struct frpc_buffers *in)
{
	uint32_t at = 0;

	in->n = 0;
	for (uint32_t i = 0; i < count; i++) {
		uint32_t n;

		if (i >= FRPC_MAX_ARGS || length - at < 4) {
			return false;
		}
		memcpy(&n, data + at, 4);
		at += 4;
		if (n != 0) {
			at = (at + 7) & ~7u;
		}
		if (at > length || n > length - at) {
			return false;
		}
		in->b[i].data = data + at;
		in->b[i].length = n;
		at += n;
		in->n++;
	}
	return true;
}

uint32_t
darwin_frpc_pack(uint8_t *to, uint32_t room, uint8_t *const *out, const uint32_t *out_length, uint32_t count)
{
	uint32_t at = 0;

	for (uint32_t i = 0; i < count; i++) {
		/* (where its bytes go: behind its length, at a multiple of eight if there are any) */
		const uint32_t begin = out_length[i] == 0 ? at + 4 : (at + 4 + 7) & ~7u;

		if ((uint64_t)begin + out_length[i] > room) {
			return 0;
		}
		bzero(to + at, begin - at);
		memcpy(to + at, &out_length[i], 4);
		if (out_length[i] != 0) {
			memcpy(to + begin, out[i], out_length[i]);
		}
		at = begin + out_length[i];
	}
	return at;
}

/* ---- remotectl: an interface of ours opened by its name ---------------------------------------------------------------- */

static uint32_t
remotectl_open(const struct frpc_buffers *in, uint8_t *const *out, const uint32_t *out_length)
{
	uint32_t handle = 0;
	int32_t error = 0;
	char name[64];

	if (!string_arg(in, 1, name, sizeof(name)) || out_length[0] < 8) {
		return AEE_EBADPARM;
	}
	if (strcmp(name, "apps_std") == 0) {
		handle = FRPC_APPS_STD;
	} else if (strcmp(name, "apps_mem") == 0) {
		handle = FRPC_APPS_MEM;
	} else {
		error = -5;
	}
	memcpy(out[0], &handle, 4);
	memcpy(out[0] + 4, &error, 4);
	darwin_say("fastrpc: the DSP opens our \"%s\": %s\n", name, error == 0 ? "given" : "WE HAVE NO SUCH INTERFACE");
	return (uint32_t)error;
}

static uint32_t
remotectl_close(__unused const struct frpc_buffers *in, uint8_t *const *out, const uint32_t *out_length)
{
	if (out_length[0] >= 4) {
		bzero(out[0], 4);
	}
	return 0;
}

/* ---- the files ------------------------------------------------------------------------------------------------------- */

static void
file_close(uint64_t fd)
{
	if (fd < FILES && files[fd].used) {
		darwin_firmware_release(&files[fd].file);
		bzero(&files[fd], sizeof(files[fd]));
	}
}

bool
darwin_frpc_files_open(const char *firmware)
{
	firmware_directory = firmware;
	bzero(&counts, sizeof(counts));
	if (!darwin_firmware_read(&manifest, firmware, "sensors/manifest", FILE_MOST)) {
		return false;
	}
	list = (const char *)manifest.data;
	list_end = list + manifest.size;
	return true;
}

void
darwin_frpc_files_close(void)
{
	for (unsigned fd = 0; fd < FILES; fd++) {
		file_close(fd);
	}
	list = list_end = no_list;
	darwin_firmware_release(&manifest);
}

struct frpc_counts
darwin_frpc_counts(void)
{
	return counts;
}

static int
file_slot(void)
{
	for (int i = 0; i < FILES; i++) {
		if (!files[i].used) {
			return i;
		}
	}
	return -1;
}

/*
 * The path THEIRS names as a file of the firmware's: under sensors/, Android's names for the same place taken to one; a relative one is
 * the DSP's of the directory BESIDE. False: it does not fit, or leaves the directory.
 */
static bool
our_path(const char *theirs, const char *beside, char *ours, size_t room)
{
	char whole[2 * PATH_MOST];
	const char *p = whole, *moved = "";

	snprintf(whole, sizeof(whole), "%s%s", theirs[0] == '/' ? "" : beside, theirs);
	while (*p == '/') {
		p++;
	}
	if (strncmp(p, "persist/", 8) == 0) {
		moved = "mnt/vendor/";
	} else if (strncmp(p, "system/vendor/", 14) == 0) {
		p += 7;
	}
	return (size_t)snprintf(ours, room, "%s%s", moved, p) < room && strnstr(ours, "..", room) == NULL;
}

/* ... and as the name of a file for darwin_firmware_read(). */
static void
firmware_name(const char *ours, char *name, size_t room)
{
	snprintf(name, room, "sensors/%s", ours);
}

/* The line of the manifest after the one at LINE; its end: there is none. */
static const char *
manifest_next(const char *line)
{
	const char *const newline = memchr(line, '\n', (size_t)(list_end - line));

	return newline == NULL ? list_end : newline + 1;
}

/* Does the manifest, from LINE on, go on with the N bytes at BEGINS? */
static bool
manifest_begins(const char *line, const char *begins, size_t n)
{
	return (size_t)(list_end - line) >= n && memcmp(line, begins, n) == 0;
}

/* Whether a directory of that name (with its slash) has anything in the manifest. */
static bool
is_dir(const char *dir)
{
	for (const char *line = list; line < list_end; line = manifest_next(line)) {
		if (manifest_begins(line, dir, strlen(dir))) {
			return true;
		}
	}
	return false;
}

static uint32_t
not_here(const char *asked, const char *theirs)
{
	if (counts.missing++ < SAID_MOST) {
		darwin_say("fastrpc: the DSP %s \"%s\": not here\n", asked, theirs);
	}
	return AEE_EFAILED;
}

/* ---- apps_std: what a C library's files are --------------------------------------------------------------------------------- */

static uint32_t
std_flush(__unused const struct frpc_buffers *in, __unused uint8_t *const *out, __unused const uint32_t *out_length)
{
	return 0;
}

static uint32_t
std_close(const struct frpc_buffers *in, __unused uint8_t *const *out, __unused const uint32_t *out_length)
{
	if (in->n == 0 || in->b[0].length < 4) {
		return AEE_EBADPARM;
	}
	file_close(darwin_frpc_word(in, 0));
	return 0;
}

/* {fd, size} -> {read, eof}, the bytes */
static uint32_t
std_read(const struct frpc_buffers *in, uint8_t *const *out, const uint32_t *out_length)
{
	const uint32_t fd = darwin_frpc_word(in, 0), size = darwin_frpc_word(in, 4);
	uint32_t n, eof;

	if (fd >= FILES || !files[fd].used || files[fd].dir || out_length[0] < 8 || out_length[1] < size) {
		return AEE_EBADPARM;
	}
	n = files[fd].at >= files[fd].file.size ? 0 : (uint32_t)MIN((uint64_t)size, files[fd].file.size - files[fd].at);
	if (n != 0) {
		memcpy(out[1], files[fd].file.data + files[fd].at, n);
	}
	files[fd].at += n;
	eof = n < size;
	memcpy(out[0], &n, 4);
	memcpy(out[0] + 4, &eof, 4);
	counts.reads++;
	return 0;
}

/* {fd, offset, whence} */
static uint32_t
std_seek(const struct frpc_buffers *in, __unused uint8_t *const *out, __unused const uint32_t *out_length)
{
	const uint32_t fd = darwin_frpc_word(in, 0), whence = darwin_frpc_word(in, 8);
	int64_t to = (int32_t)darwin_frpc_word(in, 4);

	if (fd >= FILES || !files[fd].used || files[fd].dir || whence > 2) {
		return AEE_EBADPARM;
	}
	to += whence == 0 ? 0 : whence == 1 ? (int64_t)files[fd].at : (int64_t)files[fd].file.size;
	if (to < 0) {
		return AEE_EBADPARM;
	}
	files[fd].at = (uint64_t)to;
	return 0;
}

/* the variable, the delimiter, the name, the mode -> fd */
static uint32_t
std_open(const struct frpc_buffers *in, uint8_t *const *out, const uint32_t *out_length)
{
	char theirs[PATH_MOST], ours[PATH_MOST], name[PATH_MOST + 16], mode[8], variable[32];
	uint32_t fd;
	int slot;

	if (!string_arg(in, 1, variable, sizeof(variable)) || !string_arg(in, 3, theirs, sizeof(theirs)) ||
	    !string_arg(in, 4, mode, sizeof(mode)) || out_length[0] < 4) {
		return AEE_EBADPARM;
	}
	counts.opens++;
	if (mode[0] == 'w' || mode[0] == 'a' || strchr(mode, '+') != NULL) {
		counts.refused++;
		darwin_say("fastrpc: the DSP opens \"%s\" to write (\"%s\"): refused, files are read only here\n", theirs, mode);
		return AEE_EUNSUPPORTED;
	}
	/* (a name on a search path: the DSP's libraries, ADSP_LIBRARY_PATH, or the audio's, ADSP_AVS_CFG_PATH) */
	if (!our_path(theirs, strcmp(variable, "ADSP_AVS_CFG_PATH") == 0 ? "/vendor/etc/acdbdata/" : "/usr/lib/qcom/adsp/", ours,
	    sizeof(ours)) || (slot = file_slot()) < 0) {
		return AEE_EFAILED;
	}
	firmware_name(ours, name, sizeof(name));
	if (!darwin_firmware_read(&files[slot].file, firmware_directory, name, FILE_MOST)) {
		return not_here("opens", theirs);
	}
	files[slot].used = true;
	files[slot].at = 0;
	fd = (uint32_t)slot;
	memcpy(out[0], &fd, 4);
	return 0;
}

/* the name -> a directory (u64) */
static uint32_t
std_open_dir(const struct frpc_buffers *in, uint8_t *const *out, const uint32_t *out_length)
{
	char theirs[PATH_MOST], ours[PATH_MOST];
	uint64_t dir;
	int slot;

	if (!string_arg(in, 1, theirs, sizeof(theirs)) || out_length[0] < 8 || !our_path(theirs, "", ours, sizeof(ours) - 1)) {
		return AEE_EBADPARM;
	}
	if (ours[0] != 0 && ours[strlen(ours) - 1] != '/') {
		strlcat(ours, "/", sizeof(ours));
	}
	if (!is_dir(ours) || (slot = file_slot()) < 0) {
		return not_here("opens the directory", theirs);
	}
	files[slot].used = files[slot].dir = true;
	files[slot].at = 0;
	strlcpy(files[slot].path, ours, sizeof(files[slot].path));
	dir = (uint64_t)slot;
	memcpy(out[0], &dir, 8);
	darwin_say("fastrpc: the DSP lists \"%s\"\n", theirs);
	return 0;
}

/* The number of a directory, from the plain words of a method of one; none, if they are not there. */
static uint64_t
directory_arg(const struct frpc_buffers *in)
{
	uint64_t dir = FILES;

	if (in->n > 0 && in->b[0].length >= sizeof(dir)) {
		memcpy(&dir, in->b[0].data, sizeof(dir));
	}
	return dir;
}

static uint32_t
std_close_dir(const struct frpc_buffers *in, __unused uint8_t *const *out, __unused const uint32_t *out_length)
{
	file_close(directory_arg(in));
	return 0;
}

#define DIRENT_NAME             4               /* a directory's entry: {inode, the name, whether that was all} */
#define DIRENT_NAME_MOST        256
#define DIRENT_END              260
#define DIRENT_SIZE             264

/*
 * The next of the directory: the next line of the manifest in it, itself (a file) or the first part of its path (a directory under it).
 * Each name once: the manifest is sorted, so what a directory has lies together, and its other lines are passed over at its first.
 */
static uint32_t
std_read_dir(const struct frpc_buffers *in, uint8_t *const *out, const uint32_t *out_length)
{
	const uint64_t dir = directory_arg(in);
	uint32_t eof = 1;
	size_t n;

	if (dir >= FILES || !files[dir].used || !files[dir].dir || out_length[0] < DIRENT_SIZE) {
		return AEE_EBADPARM;
	}
	bzero(out[0], DIRENT_SIZE);
	n = strlen(files[dir].path);
	while (files[dir].at < (uint64_t)(list_end - list)) {
		const char *const line = list + files[dir].at, *next = manifest_next(line), *slash;
		const size_t length = (size_t)(next - line) - (next[-1] == '\n');
		size_t k;

		files[dir].at = (uint64_t)(next - list);
		if (length <= n || !manifest_begins(line, files[dir].path, n)) {
			continue;
		}
		slash = memchr(line + n, '/', length - n);
		k = slash == NULL ? length - n : (size_t)(slash - (line + n));
		if (slash != NULL) {
			while (next < list_end && manifest_begins(next, line, n + k + 1)) {
				next = manifest_next(next);
			}
			files[dir].at = (uint64_t)(next - list);
		}
		if (k == 0 || k >= DIRENT_NAME_MOST) {
			continue;
		}
		memcpy(out[0] + DIRENT_NAME, line + n, k);
		eof = 0;
		break;
	}
	memcpy(out[0] + DIRENT_END, &eof, 4);
	return 0;
}

#define STAT_MODE               24
#define STAT_LINKS              28
#define STAT_FILE_SIZE          40
#define STAT_SIZE               96

/* the name -> {..., its mode, its size, ...} */
static uint32_t
std_stat(const struct frpc_buffers *in, uint8_t *const *out, const uint32_t *out_length)
{
	char theirs[PATH_MOST], ours[PATH_MOST + 1], name[PATH_MOST + 16];
	uint32_t mode = 0100444;
	const uint32_t links = 1;
	uint64_t size = 0;

	if (!string_arg(in, 1, theirs, sizeof(theirs)) || out_length[0] < STAT_SIZE) {
		return AEE_EBADPARM;
	}
	if (!our_path(theirs, "/usr/lib/qcom/adsp/", ours, PATH_MOST)) {
		return AEE_EFAILED;
	}
	firmware_name(ours, name, sizeof(name));
	if (!darwin_firmware_exists(firmware_directory, name, &size)) {
		if (ours[0] != 0 && ours[strlen(ours) - 1] != '/') {
			strlcat(ours, "/", sizeof(ours));
		}
		if (!is_dir(ours)) {
			return not_here("asks after", theirs);
		}
		mode = 040555;
	}
	bzero(out[0], STAT_SIZE);
	memcpy(out[0] + STAT_MODE, &mode, 4);
	memcpy(out[0] + STAT_LINKS, &links, 4);
	memcpy(out[0] + STAT_FILE_SIZE, &size, 8);
	return 0;
}

/* ---- the methods ------------------------------------------------------------------------------------------------------------ */

/*
 * What there is of both interfaces, by the number their definition gives it, and the buffers a method fills: the first its plain words, the
 * second, for one that has it, as long as the word at `second_at' of its arguments says.
 */
static const struct {
	uint32_t handle, method;
	uint32_t (*call)(const struct frpc_buffers *in, uint8_t *const *out, const uint32_t *out_length);
	uint32_t outs, first;
	uint32_t second_at;
} methods[] = {
	{ FRPC_REMOTECTL, 0, remotectl_open, 2, 8, 4 },         /* {handle, error}, the error's text */
	{ FRPC_REMOTECTL, 1, remotectl_close, 2, 4, 4 },
	{ FRPC_APPS_STD, 2, std_flush, 0, 0, 0 },
	{ FRPC_APPS_STD, 3, std_close, 0, 0, 0 },
	{ FRPC_APPS_STD, 4, std_read, 2, 8, 4 },
	{ FRPC_APPS_STD, 9, std_seek, 0, 0, 0 },
	{ FRPC_APPS_STD, 19, std_open, 1, 4, 0 },
	{ FRPC_APPS_STD, 26, std_open_dir, 1, 8, 0 },
	{ FRPC_APPS_STD, 27, std_close_dir, 0, 0, 0 },
	{ FRPC_APPS_STD, 28, std_read_dir, 1, DIRENT_SIZE, 0 },
	{ FRPC_APPS_STD, 31, std_stat, 1, STAT_SIZE, 0 },
};

static int
method_find(uint32_t handle, uint32_t method)
{
	for (unsigned m = 0; m < sizeof(methods) / sizeof(methods[0]); m++) {
		if (methods[m].handle == handle && methods[m].method == method) {
			return (int)m;
		}
	}
	return -1;
}

bool
darwin_frpc_out_sizes(uint32_t handle, uint32_t method, const struct frpc_buffers *in, uint32_t count, uint32_t *sizes)
{
	const int m = method_find(handle, method);

	bzero(sizes, sizeof(sizes[0]) * FRPC_MAX_ARGS);
	if (handle == FRPC_APPS_MEM && method == 2 && count == 1) {
		sizes[0] = 16;                  /* (request_map64, the carrier's: {for us, for the DSP}) */
		return true;
	}
	if (m < 0 || count != methods[m].outs) {
		return count == 0;              /* (nothing to fill: the call itself says that it is not served) */
	}
	if (count > 0) {
		sizes[0] = methods[m].first;
	}
	if (count > 1) {
		sizes[1] = darwin_frpc_word(in, methods[m].second_at);
	}
	return sizes[1] <= FRPC_OUT_MOST;
}

uint32_t
darwin_frpc_local_call(uint32_t handle, uint32_t method, const struct frpc_buffers *in, uint8_t *const *out, const uint32_t *out_length)
{
	const int m = method_find(handle, method);

	if (m < 0) {
		if (counts.refused++ < SAID_MOST) {
			darwin_say("fastrpc: the DSP asks our interface %u for method %u: not served\n", handle, method);
		}
		return AEE_EUNSUPPORTED;
	}
	return methods[m].call(in, out, out_length);
}
