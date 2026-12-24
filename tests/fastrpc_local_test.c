/*
 * What the DSP may call in us over FastRPC (bsd/dev/board/soc/fastrpc_local.c): the DSP and the phone's files are this test.
 *
 *   fastrpc_local_test SCENARIO
 */
#include "fakekernel.h"
#include "board/fastrpc_local.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)


/* ---- the files -------------------------------------------------------------------------------------------------------------- */

/* (in memory of just their size, so that a read past one is seen) */
static const char the_list[] = "sys/devices/soc0/hw_platform\nsys/devices/soc0/soc_id\nvendor/etc/sensors/config/a.json\nvendor/etc/sensors/config/b/c.json\n"
    "vendor/etc/sensors/config/b/d.json\nvendor/etc/sensors/config/e.json";
static unsigned held;

static const char *
contents(const char *name)
{
	return strcmp(name, "sensors/manifest") == 0 ? the_list : strcmp(name, "sensors/vendor/etc/sensors/config/a.json") == 0 ? "{\"a\":1}" :
	       strcmp(name, "sensors/mnt/vendor/persist/x") == 0 ? "persist" : strcmp(name, "sensors/usr/lib/qcom/adsp/lib.so") == 0 ? "lib" : NULL;
}

bool
darwin_firmware_read(struct darwin_firmware *file, const char *root, const char *name, uint64_t most __unused)
{
	const char *const text = contents(name);

	CHECK(strcmp(root, "fw-board") == 0, "%s", root);
	*file = (struct darwin_firmware){ 0 };
	if (text == NULL) {
		return false;
	}
	*file = (struct darwin_firmware){ memcpy(malloc(strlen(text)), text, strlen(text)), strlen(text), true };
	held++;
	return true;
}

void
darwin_firmware_release(struct darwin_firmware *file)
{
	if (file->data != NULL) {
		free(__DECONST(void *, file->data));
		held--;
	}
	*file = (struct darwin_firmware){ 0 };
}

bool
darwin_firmware_exists(const char *root __unused, const char *name, uint64_t *size)
{
	const char *const text = contents(name);

	*size = text == NULL ? 0 : strlen(text);
	return text != NULL;
}

/* ---- the DSP: a call with its buffers packed, as they come; what it is answered ---------------------------------------------- */

static uint8_t packed[1024], answer[2][FRPC_OUT_MOST + 264];
static uint32_t packed_length, packed_count, answer_length[FRPC_MAX_ARGS];

static void
argument(const void *data, uint32_t length)
{
	memcpy(packed + packed_length, &length, 4);
	packed_length += 4;
	if (length != 0) {
		packed_length = (packed_length + 7) & ~7u;
		memcpy(packed + packed_length, data, length);
		packed_length += length;
	}
	packed_count++;
}

#define TEXT(s)         argument((s), (uint32_t)strlen(s) + 1)

static void
words(uint32_t a, uint32_t b, uint32_t c)
{
	const uint32_t w[3] = { a, b, c };

	memset(packed, 0xa5, sizeof(packed));
	packed_length = packed_count = 0;
	argument(w, sizeof(w));
}

static uint32_t
call(uint32_t handle, uint32_t method, uint32_t outs)
{
	uint8_t *const out[FRPC_MAX_ARGS] = { answer[0], answer[1] };
	uint8_t *exact = memcpy(malloc(packed_length), packed, packed_length);
	struct frpc_buffers in;
	uint32_t result = ~0u;

	memset(answer, 0xee, sizeof(answer));
	if (darwin_frpc_unpack(exact, packed_length, packed_count, &in) && darwin_frpc_out_sizes(handle, method, &in, outs, answer_length)) {
		result = darwin_frpc_local_call(handle, method, &in, out, answer_length);
		for (unsigned i = 0; i < 2; i++) {
			CHECK(answer[i][answer_length[i]] == 0xee, "no byte past buffer %u", i);
		}
	}
	free(exact);
	return result;
}

static uint32_t
answered(unsigned buffer, uint32_t at)
{
	uint32_t w;

	memcpy(&w, answer[buffer] + at, 4);
	return w;
}

static uint32_t
open_file(const char *path, const char *mode)
{
	words(0, 0, 0);
	TEXT("ADSP_LIBRARY_PATH");
	TEXT(";");
	TEXT(path);
	TEXT(mode);
	return call(1, 19, 1);
}

/* ---- scenarios ------------------------------------------------------------------------------------------------------------------ */

static void
files_read(void)
{
	CHECK(darwin_frpc_files_open("fw-board") && held == 1, "the list");
	words(0, 16, 0);
	TEXT("apps_std");
	CHECK(call(0, 0, 2) == 0 && answered(0, 0) == 1 && answered(0, 4) == 0, "our interface");
	words(0, 16, 0);
	TEXT("apps_other");
	CHECK(call(0, 0, 2) == (uint32_t)-5 && answered(0, 4) == (uint32_t)-5, "none of ours");
	CHECK(open_file("/vendor/etc/sensors/config/a.json", "r") == 0 && answered(0, 0) == 0 && held == 2, "opened");
	words(0, 4, 0);
	CHECK(call(1, 4, 2) == 0 && answered(0, 0) == 4 && answered(0, 4) == 0 && memcmp(answer[1], "{\"a\"", 4) == 0, "four bytes");
	words(0, 100, 0);
	CHECK(call(1, 4, 2) == 0 && answered(0, 0) == 3 && answered(0, 4) == 1 && memcmp(answer[1], ":1}", 3) == 0, "the rest, and its end");
	words(0, (uint32_t)-2, 2);
	CHECK(call(1, 9, 0) == 0, "back two from the end");
	words(0, 1, 0);
	CHECK(call(1, 4, 2) == 0 && answered(0, 0) == 1 && answer[1][0] == '1', "there");
	words(0, 1000, 0);
	CHECK(call(1, 9, 0) == 0, "past the end");
	words(0, 4, 0);
	CHECK(call(1, 4, 2) == 0 && answered(0, 0) == 0 && answered(0, 4) == 1, "nothing there");
	words(0, (uint32_t)-1, 0);
	CHECK(call(1, 9, 0) == AEE_EBADPARM, "before the beginning");
	CHECK(open_file("/persist/x", "r") == 0 && open_file("lib.so", "rb") == 0 && held == 4, "Android's other names, and the search path");
	CHECK(open_file("/vendor/none", "r") == AEE_EFAILED && open_file("/vendor/../manifest", "r") == AEE_EFAILED, "not here, and not out of here");
	CHECK(open_file("/persist/x", "w") == AEE_EUNSUPPORTED && open_file("/persist/x", "r+") == AEE_EUNSUPPORTED, "never written");
	words(0, 0, 0);
	CHECK(call(1, 3, 0) == 0 && held == 3, "closed");
	words(0, 4, 0);
	CHECK(call(1, 4, 2) == AEE_EBADPARM, "a closed one is not read");
	CHECK(darwin_frpc_counts().opens == 7 && darwin_frpc_counts().refused == 2 && darwin_frpc_counts().missing == 1, "counted");
	darwin_frpc_files_close();
	CHECK(held == 0, "what it left open, closed");
}

static const char *
next_name(void)
{
	words(0, 0, 0);
	CHECK(call(1, 28, 1) == 0, "read");
	return answered(0, DIRENT_END) ? NULL : (const char *)answer[0] + DIRENT_NAME;
}

static uint32_t
open_dir(const char *path)
{
	words(0, 0, 0);
	TEXT(path);
	return call(1, 26, 1);
}

static void
directories(void)
{
	const char *name;

	CHECK(darwin_frpc_files_open("fw-board"), "the list");
	CHECK(open_dir("/vendor/etc/sensors/config") == 0 && answered(0, 0) == 0, "opened");
	CHECK((name = next_name()) != NULL && strcmp(name, "a.json") == 0, "a file");
	CHECK((name = next_name()) != NULL && strcmp(name, "b") == 0, "a directory, once");
	CHECK((name = next_name()) != NULL && strcmp(name, "e.json") == 0, "the last line, with no end to it");
	CHECK(next_name() == NULL && next_name() == NULL, "no more");
	words(0, 4, 0);
	CHECK(call(1, 4, 2) == AEE_EBADPARM, "a directory is not read as a file");
	words(0, 0, 0);
	CHECK(call(1, 27, 0) == 0 && open_dir("/vendor/etc/none") == AEE_EFAILED, "closed; none");
	CHECK(open_dir("/vendor/etc/sensors/config/e.json.more.than.the.list.has") == AEE_EFAILED, "compared no further than the list goes");
	words(0, 0, 0);
	TEXT("/vendor/etc/sensors/config/a.json");
	CHECK(call(1, 31, 1) == 0 && answered(0, STAT_MODE) == 0100444 && answered(0, STAT_FILE_SIZE) == 7, "a file's");
	words(0, 0, 0);
	TEXT("/sys/devices/soc0");
	CHECK(call(1, 31, 1) == 0 && answered(0, STAT_MODE) == 040555 && answered(0, STAT_FILE_SIZE) == 0, "a directory's");
	words(0, 0, 0);
	TEXT("/sys/devices/soc1");
	CHECK(call(1, 31, 1) == AEE_EFAILED, "none's");
	for (unsigned i = 0; i < FILES; i++) {
		CHECK(open_dir("/sys") == 0, "%u", i);
	}
	CHECK(open_dir("/sys") == AEE_EFAILED && open_file("/persist/x", "r") == AEE_EFAILED, "no more than there is room for");
	darwin_frpc_files_close();
	CHECK(open_dir("/sys") == AEE_EFAILED && held == 0, "without a list there are none");
}

/* What the DSP says of itself that is not so. */
static void
lies(void)
{
	uint8_t raw[64] = { 0 }, *exact;
	struct frpc_buffers in;
	uint32_t length;
	char longest[300];

	(void)darwin_frpc_files_open("fw-board");
	for (uint32_t n = 0; n < 24; n++) {
		exact = malloc(n + 1);
		memset(exact, 0, n + 1);
		length = 0xfffffff8u;           /* (goes round to a place before the buffer) */
		memcpy(exact, &length, n < 4 ? n : 4);
		CHECK(!darwin_frpc_unpack(exact, n, 1, &in), "%u bytes of a buffer of %#x", n, length);
		free(exact);
	}
	CHECK(!darwin_frpc_unpack(raw, sizeof(raw), FRPC_MAX_ARGS + 1, &in), "too many");
	CHECK(darwin_frpc_unpack(raw, 8, 2, &in) && in.n == 2 && in.b[1].length == 0 && !darwin_frpc_unpack(raw, 8, 3, &in), "empty ones");
	words(0, 0, 0);
	darwin_frpc_unpack(packed, packed_length, 1, &in);
	CHECK(darwin_frpc_word(&in, 9) == 0 && darwin_frpc_word(&in, 0xfffffffeu) == 0, "no word past the buffer");
	words(0, 0xffffffffu, 0);
	CHECK(call(1, 4, 2) == ~0u, "more than one read gives");
	words(0, FRPC_OUT_MOST, 0);
	CHECK(call(1, 4, 2) == AEE_EBADPARM, "no file of that number");
	words(0xffffffffu, 0, 0);
	CHECK(call(1, 3, 0) == 0 && call(1, 9, 0) == AEE_EBADPARM && call(1, 28, 1) == AEE_EBADPARM && call(1, 27, 0) == 0, "nor here");
	CHECK(call(1, 4, 0) == AEE_EBADPARM && call(1, 4, 1) == ~0u, "buffers that are not the method's");
	CHECK(call(1, 99, 0) == AEE_EUNSUPPORTED && call(5, 0, 0) == AEE_EUNSUPPORTED && call(5, 0, 1) == ~0u, "no such method");
	packed_length = packed_count = 0;
	CHECK(call(1, 3, 0) == AEE_EBADPARM && call(1, 28, 1) == AEE_EBADPARM, "no words at all");
	words(0, 0, 0);
	argument("/vendor", 7);
	CHECK(call(1, 26, 1) == AEE_EBADPARM && call(1, 31, 1) == AEE_EBADPARM, "a string without its end");
	memset(longest, 'x', sizeof(longest));
	longest[PATH_MOST - 1] = 0;
	CHECK(open_file(longest, "r") == AEE_EFAILED, "a path that does not fit behind its directory");
	longest[0] = '/';
	CHECK(open_dir(longest) == AEE_EFAILED && open_file(longest, "r") == AEE_EFAILED, "the longest");
	words(0, 0, 0);
	TEXT(longest);
	CHECK(call(1, 31, 1) == AEE_EFAILED, "its state");
	longest[PATH_MOST - 1] = 'x';
	longest[PATH_MOST] = 0;
	CHECK(open_dir(longest) == AEE_EBADPARM, "longer");
	darwin_frpc_files_close();
	CHECK(held == 0, "nothing kept");
}

static void
packing(void)
{
	uint8_t one[8] = "abcdefg", room[64];
	uint8_t *const out[2] = { one, one };
	struct frpc_buffers in;
	uint32_t n;

	memset(room, 0xee, sizeof(room));
	n = darwin_frpc_pack(room, sizeof(room), out, (const uint32_t[]){ 3, 8 }, 2);
	CHECK(n == 24 && room[n] == 0xee && darwin_frpc_unpack(room, n, 2, &in) && in.b[0].length == 3 && memcmp(in.b[0].data, "abc", 3) == 0 &&
	    in.b[1].length == 8 && memcmp(in.b[1].data, "abcdefg", 8) == 0, "there and back: %u", n);
	CHECK(darwin_frpc_pack(room, 23, out, (const uint32_t[]){ 3, 8 }, 2) == 0, "a byte too little");
	CHECK(darwin_frpc_pack(room, sizeof(room), out, (const uint32_t[]){ 0xfffffff0u }, 1) == 0, "a length that goes round");
	CHECK(darwin_frpc_pack(room, 24, out, (const uint32_t[]){ 3, 8 }, 2) == 24, "just enough");
	CHECK(darwin_frpc_pack(room, sizeof(room), out, (const uint32_t[]){ 0 }, 1) == 4, "an empty one");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "files_read", files_read }, { "directories", directories }, { "lies", lies }, { "packing", packing },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-18s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
