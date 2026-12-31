/*
 * The device tree darwin-launcher gives the kernel (gsi/host/tree.c), compiled as it is with the boot loader's code it takes in, and
 * read back by a reader of the test's own: a machine with nothing but processors, one with everything there can be, the same
 * unit from the same serial number, and a tree that does not fit.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "clock.h"
#include "machine.h"
#include "gsi_audio.h"
#include "gsi_gpu.h"
#include "gsi_haptic.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- what tree.c asks ---- */

static const char *serial = "R58N12ABCDE";

void
say(const char *format, ...)
{
	(void)format;
}

long
clock_start(void)
{
	return 1700000000;
}

ssize_t
getrandom(void *buffer, size_t n, unsigned flags)
{
	(void)flags;
	memset(buffer, 0x42, n);
	return (ssize_t)n;
}

int
__system_property_get(const char *name, char *value)
{
	strcpy(value, strcmp(name, "ro.serialno") == 0 ? serial : "");
	return (int)strlen(value);
}

/* ---- the tree read: a node is how many properties and nodes it has, then them ---- */

#define ROOM    (1u << 20)
static uint8_t tree[ROOM + 64];
static uint32_t size;

static uint32_t
u32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, 4);
	return v;
}

static uint64_t
u64(const uint8_t *p)
{
	uint64_t v;

	memcpy(&v, p, 8);
	return v;
}

/* past the property at p; NULL: it is not one, or not within the tree */
static const uint8_t *
after(const uint8_t *p)
{
	const uint8_t *const end = tree + size;

	if (p == NULL || end - p < 36 || memchr(p, 0, 32) == NULL || p[0] == 0 || (uint32_t)(end - p - 36) < ((u32(p + 32) + 3) & ~3u)) {
		return NULL;
	}
	return p + 36 + ((u32(p + 32) + 3) & ~3u);
}

/* the property of a node: its value, and how long it is */
static const uint8_t *
property(const uint8_t *node, const char *name, uint32_t *length)
{
	const uint8_t *p = node + 8;

	for (uint32_t i = 0; node != NULL && p != NULL && i < u32(node); i++, p = after(p)) {
		if (strcmp((const char *)p, name) == 0) {
			*length = u32(p + 32);
			return p + 36;
		}
	}
	return NULL;
}

/* past the node and all in it; the one at path below it in *found */
static const uint8_t *
walk(const uint8_t *node, const char *path, const uint8_t **found, int depth)
{
	const uint8_t *p = node + 8;
	uint32_t length = 0;

	if (node == NULL || tree + size - node < 8 || depth > 15) {
		return NULL;
	}
	if (path != NULL && *path == 0) {
		*found = node;
	}
	for (uint32_t i = 0; p != NULL && i < u32(node); i++) {
		p = after(p);
	}
	for (uint32_t i = 0; p != NULL && i < u32(node + 4); i++) {
		const char *name = (const char *)property(p, "name", &length), *rest = NULL;

		if (name == NULL) {
			return NULL;
		}
		if (path != NULL && path[0] == '/' && strncmp(path + 1, name, strlen(name)) == 0 &&
		    (path[1 + strlen(name)] == '/' || path[1 + strlen(name)] == 0)) {
			rest = path + 1 + strlen(name);
		}
		p = walk(p, rest, found, depth + 1);
	}
	return p;
}

static const uint8_t *
node(const char *path)
{
	const uint8_t *found = NULL;

	(void)walk(tree, path, &found, 0);
	return found;
}

static uint64_t
number(const char *path, const char *name)
{
	uint32_t length = 0;
	const uint8_t *const n = node(path), *const p = n != NULL ? property(n, name, &length) : NULL;

	return p == NULL ? ~0ULL : length == 8 ? u64(p) : length == 4 ? u32(p) : ~1ULL;
}

static const char *
text(const char *path, const char *name)
{
	uint32_t length = 0;
	const uint8_t *const n = node(path), *const p = n != NULL ? property(n, name, &length) : NULL;

	return p != NULL && length != 0 && memchr(p, 0, length) != NULL ? (const char *)p : "";
}

static void
built(const struct machine *m, int nargs, char **args)
{
	memset(tree, 0xee, sizeof(tree));
	tree_identity(NULL, 0, nargs, args);
	size = tree_build(m, tree, ROOM);
	CHECK(size > 1000 && size <= ROOM && tree[size] == 0xee, "%u bytes", size);
	CHECK(walk(tree, NULL, NULL, 0) == tree + size, "it does not end where it says");
}

static const uint8_t *past_room;

static void
at_end(void)
{
	for (int i = 0; i < 64; i++) {
		if (past_room[i] != 0xee) {
			_exit(3);
		}
	}
}

int
main(void)
{
	static char identity[] = "identity=0123456789abcdef", other[] = "wdt=0", *args[] = { other, identity };
	static const char *const devices[] = { "/gsi-disks", "/gsi-input", "/gsi-gpu", "/gsi-haptic", "/gsi-audio", "/gsi-sensors",
		"/gsi-bt", "/gsi-gnss", "/gsi-camera", "/gsi-wifi", "/gsi-modem", "/baseband", "/arm-io/isp" };
	struct machine m = { .ram_size = 2048ULL << 20, .ncpus = 8, .timebase = 19200000 };
	char first[33], unit[33];
	uint32_t length = 0;
	int status = 0;

	built(&m, 0, NULL);
	snprintf(first, sizeof(first), "%s", text("", "serial-number"));
	CHECK(first[0] != 0 && number("/chosen", "dram-size") == m.ram_size && number("/chosen", "boot-epoch") == 1700000000,
	    "the machine: %s", first);
	CHECK(number("/cpus/cpu7", "timebase-frequency") == m.timebase && node("/cpus/cpu8") == NULL &&
	    strcmp(text("/cpus/cpu0", "state"), "running") == 0 && strcmp(text("/cpus/cpu1", "state"), "waiting") == 0,
	    "its processors");
	for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++) {
		CHECK(node(devices[i]) == NULL, "%s: there is none", devices[i]);
	}
	CHECK(property(node("/chosen/memory-map"), "RAMDisk", &length) == NULL, "a RAM disk");

	m.rd_pa = 0x90000000;
	m.rd_size = 0x4000;
	m.rd1_pa = 0x90004000;
	m.rd1_size = 0x8000;
	for (m.ndisks = 0; m.ndisks < GSI_DISKS_MAX; m.ndisks++) {
		m.disks[m.ndisks].name = m.ndisks == 7 ? "of-24-characters-exactly" : "system";
		m.disks[m.ndisks].size = 6ULL << 30;
		m.disks[m.ndisks].writable = m.ndisks == 1;
	}
	m.ninputs = 2;
	m.inputs[0] = (struct input_dev){ 70, INPUT_TOUCH, 0, 1079, -1, 2399, "a touch screen" };
	m.inputs[1] = (struct input_dev){ 71, INPUT_KEYS, 0, 0, 0, 0, "keys" };
	m.gpu_region_size = 16ULL << 20;
	m.gpu_kind = GSI_GPU_KIND_KGSL;
	m.haptic_by = GSI_HAPTIC_BY_FF;
	m.audio_can = GSI_AUDIO_CAN_PLAY;
	m.camera_given = m.gnss_given = m.sensors_given = m.bt_given = m.wifi_given = m.modem_given = true;
	built(&m, 0, NULL);
	for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++) {
		CHECK(node(devices[i]) != NULL, "%s is not there", devices[i]);
	}
	CHECK(strcmp(text("", "serial-number"), first) == 0, "the same phone is another unit: %s", text("", "serial-number"));
	CHECK(number("/gsi-disks/disk7", "fd") == GSI_FD_DISK0 + 7 && number("/gsi-disks/disk7", "size") == 6ULL << 30 &&
	    strcmp(text("/gsi-disks/disk7", "disk-name"), "of-24-characters-exactly") == 0, "the last disk");
	CHECK(number("/gsi-disks/disk1", "writable") == 1 && number("/gsi-disks/disk0", "writable") == 0, "which is written");
	CHECK(number("/gsi-input/input0", "fd") == 70 && number("/gsi-input/input0", "y-min") == 0xffffffff &&
	    number("/gsi-input/input1", "kind") == INPUT_KEYS, "the touch screen and the keys");
	CHECK(number("/gsi-gpu", "region-size") == 16ULL << 20 && number("/gsi-gpu", "channel-fd") == GPU_CHANNEL_FD, "the GPU");
	CHECK(number("/gsi-camera", "mem-fd") == CAMERA_MEM_FD && number("/gsi-wifi", "fd") == WIFI_FD &&
	    number("/gsi-modem", "fd") == MODEM_FD && number("/chosen", "cellular-capable") == 1 &&
	    strcmp(text("/baseband", "compatible"), "apple,baseband-gsi") == 0 &&
	    number("/gsi-audio", "can") == GSI_AUDIO_CAN_PLAY, "the hosts");
	const uint8_t *const rd = property(node("/chosen/memory-map"), "RAMDisk1", &length);
	CHECK(rd != NULL && length == 16 && u64(rd) == m.rd1_pa && u64(rd + 8) == m.rd1_size, "the second RAM disk");

	built(&m, 2, args);
	snprintf(unit, sizeof(unit), "%s", text("", "serial-number"));
	serial = "another";
	built(&m, 2, args);
	CHECK(strcmp(unit, first) != 0 && strcmp(text("", "serial-number"), unit) == 0, "identity= is the unit: %s", unit);
	built(&m, 1, args);
	CHECK(strcmp(text("", "serial-number"), first) != 0, "another phone is the same unit");

	/* a tree that does not fit: the end, and nothing written past its room */
	for (uint32_t room = size - 1600; room < size; room += 4) {
		const pid_t pid = fork();

		if (pid == 0) {
			uint8_t *const place = malloc(room + 64);

			memset(place + room, 0xee, 64);
			past_room = place + room;
			atexit(at_end);
			(void)tree_build(&m, place, room);
			_exit(0);
		}
		waitpid(pid, &status, 0);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 1, "%u bytes: %s", room,
		    WIFEXITED(status) && WEXITSTATUS(status) == 3 ? "written past them" : "taken for enough");
	}
	fprintf(stderr, "gsi_tree_test: %s\n", failures ? "FAILED" : "ok");
	return failures != 0;
}
