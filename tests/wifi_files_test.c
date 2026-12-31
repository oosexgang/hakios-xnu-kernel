/*
 * What the phone gives its radio (bsd/dev/board/net/wifi_files.c): the board's calibration among the files there are, the address, the
 * network. The files, the board's names and the loader's /chosen are this test; every file is as long as it is, so that a byte read past
 * one is seen.
 *
 *   wifi_files_test SCENARIO
 */
#include "fakekernel.h"
#include <stdlib.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static const uint8_t *chosen_address;
static unsigned chosen_size;

static int
chosen_entry(const DTEntry search __unused, const char *path, DTEntry *entry)
{
	*entry = (DTEntry)&chosen_address;
	return strcmp(path, "/chosen") == 0 ? kSuccess : kError;
}

static int
chosen_property(const DTEntry entry __unused, const char *name, void const **value, unsigned int *size)
{
	*value = chosen_address;
	*size = chosen_size;
	return strcmp(name, "mac-address-wifi0") == 0 && chosen_address != NULL ? kSuccess : kError;
}

#define SecureDTLookupEntry chosen_entry
#define SecureDTGetProperty chosen_property
#include "board/wifi_files.c"
#undef SecureDTLookupEntry
#undef SecureDTGetProperty

static struct darwin_board the_board;
const struct darwin_board *darwin_board(void) { return &the_board; }

static char lines[2048];

int
darwin_wifi_say(const char *format, ...)
{
	va_list list;

	va_start(list, format);
	vsnprintf(lines, sizeof(lines), format, list);
	va_end(list);
	return 0;
}

int
darwin_wifi_tell(const char *format, ...)
{
	va_list list;

	va_start(list, format);
	vsnprintf(lines, sizeof(lines), format, list);
	va_end(list);
	return 0;
}

/* ---- the files ------------------------------------------------------------------------------------------------------------ */

static const char *there[8];                    /* their names; each holds its own name */
static uint8_t *network;                        /* ... but for this one */
static size_t network_size;
static const char *only;                        /* the only file of the loader's pack that could be it */
static unsigned several;

const uint8_t *
darwin_image_file(const char *dir, const char *name, uint64_t *size, int *disk)
{
	CHECK(strcmp(dir, "fw") == 0 && disk == NULL, "%s", dir);
	if (strcmp(name, "network") == 0) {
		*size = network_size;
		return network;
	}
	for (unsigned i = 0; i < 8 && there[i] != NULL; i++) {
		if (strcmp(there[i], name) == 0) {
			*size = strlen(name);
			return (const uint8_t *)there[i];
		}
	}
	return NULL;
}

const uint8_t *
darwin_firmware_pack_only(const char *begins, const char *ends, const char **name, uint64_t *size, unsigned *count)
{
	*count = several;
	if (only == NULL || strncmp(only, begins, strlen(begins)) != 0 || strcmp(only + strlen(only) - strlen(ends), ends) != 0) {
		return NULL;
	}
	*name = only;
	*size = strlen(only);
	return (const uint8_t *)only;
}

/* ---- scenarios -------------------------------------------------------------------------------------------------------------- */

static bool
calibration_is(bool regulatory, const char *expected)
{
	const char *name = "none";
	uint64_t size = 0;
	const uint8_t *const data = darwin_wifi_calibration(regulatory, &name, &size);

	if (expected == NULL) {
		return data == NULL;
	}
	return data != NULL && strcmp(name, expected) == 0 && size == strlen(expected);
}

static void
calibration(void)
{
	uint64_t size;

	there[0] = "bdwlan.elf";
	there[1] = "bdwlan.e05";
	there[2] = "bdwlan.b0123";
	there[3] = "mine.elf";
	there[4] = "regdb.bin";
	CHECK(calibration_is(false, "bdwlan.elf") && calibration_is(true, "regdb.bin"), "a radio with no board id: the common one");
	darwin_wifi_board_id(5);
	CHECK(calibration_is(false, "bdwlan.e05"), "its board's own first");
	darwin_wifi_board_id(0x123);
	CHECK(calibration_is(false, "bdwlan.b0123"), "a board id of two bytes");
	the_board.wifi.board_data = "mine.elf";
	CHECK(calibration_is(false, "mine.elf"), "the name the board file gives, before all");
	the_board.wifi.board_data = "gone.elf";
	CHECK(calibration_is(false, "bdwlan.b0123"), "... if there is such a file");
	CHECK(darwin_wifi_driver_file("ath11k/WCN6750/hw1.0/board.bin", &size) == (const uint8_t *)there[2] &&
	    darwin_wifi_driver_file("regdb.bin", &size) == (const uint8_t *)there[4], "by Linux's names");
	CHECK(darwin_wifi_driver_file("ath11k/WCN6750/hw1.0/board-2.bin", &size) == NULL, "the driver does without");
	there[0] = NULL;
	only = "bd_m16.elf";
	several = 1;
	CHECK(calibration_is(false, "bd_m16.elf"), "the only one the phone's partitions have");
	only = NULL;
	several = 3;
	CHECK(calibration_is(false, NULL) && strstr(lines, "3 files it could be") != NULL && strstr(lines, "gone.elf") != NULL, "%s", lines);
}

static bool
address_is(const char *arguments, const uint8_t *expected)
{
	static const uint8_t untouched[6] = { 9, 9, 9, 9, 9, 9 };
	uint8_t address[6] = { 9, 9, 9, 9, 9, 9 };

	boot_args = arguments;
	return darwin_wifi_radio_address(address) == (expected != NULL) &&
	       memcmp(address, expected != NULL ? expected : untouched, sizeof(address)) == 0;
}

static void
address(void)
{
	static const uint8_t given[6] = { 0x02, 0xa1, 0x0b, 0, 0xff, 0x5c }, units[6] = { 0x06, 1, 2, 3, 4, 5 }, group[6] = { 0x01, 1, 2, 3, 4, 5 };
	static const uint8_t zeros[6] = { 0 };
	static const char *const wrong[] = {
		"wifi_mac=02:a1:0b:00:ff", "wifi_mac=02:a1:0b:00:ff:5c:01", "wifi_mac=02:a1:0b:00:ff:", "wifi_mac=02:a1::00:ff:5c",
		"wifi_mac=02:a1:0b:000:ff:5c", "wifi_mac=02-a1-0b-00-ff-5c", "wifi_mac=02a10b00ff5c", "wifi_mac=03:a1:0b:00:ff:5c",
		"wifi_mac=00:00:00:00:00:00", "wifi_mac=:",
	};

	CHECK(address_is("", NULL), "none anywhere");
	chosen_address = units;
	chosen_size = 6;
	CHECK(address_is("", units), "this unit's, from the loader");
	CHECK(address_is("wifi_mac=02:A1:b:0:fF:5c", given), "the one given goes before it: %s", lines);
	CHECK(strstr(lines, "5c") == NULL && strstr(lines, "15 characters") != NULL, "and is not in the log: %s", lines);
	for (unsigned i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
		CHECK(address_is(wrong[i], NULL), "%s", wrong[i]);
	}
	chosen_size = 5;
	CHECK(address_is("", NULL), "five bytes are no address");
	chosen_size = 6;
	chosen_address = group;
	CHECK(address_is("", NULL), "nor is a group's");
	chosen_address = zeros;
	CHECK(address_is("", NULL), "nor nobody's");
}

/* the file `network` with those bytes and not one more behind them; what is found in it */
static bool
network_is(const char *text, const char *name, const char *passphrase)
{
	uint8_t n[32], p[64];
	unsigned n_length = sizeof(n), p_length = sizeof(p);
	bool found, good;

	network_size = strlen(text);
	network = malloc(network_size);
	memcpy(network, text, network_size);
	found = darwin_wifi_network(n, &n_length, p, &p_length);
	good = name == NULL ? !found : found && n_length == strlen(name) && memcmp(n, name, n_length) == 0 &&
	    p_length == strlen(passphrase) && memcmp(p, passphrase, p_length) == 0;
	free(network);
	network = NULL;
	return good;
}

static void
networks(void)
{
	uint8_t n[32], p[64];
	unsigned n_length = sizeof(n), p_length = sizeof(p);

	CHECK(!darwin_wifi_network(n, &n_length, p, &p_length) && n_length == 32, "no such file");
	CHECK(network_is("a name\nsome words\n", "a name", "some words"), "two lines");
	CHECK(network_is("a name\r\nsome words\r\n", "a name", "some words"), "as Windows ends them");
	CHECK(network_is("a name\nsome words", "a name", "some words") && network_is("n\n12345678\nmore\n", "n", "12345678"), "with no end, and with more");
	CHECK(strstr(lines, "12345678") == NULL && strstr(lines, "name of 1 bytes and a passphrase of 8 bytes") != NULL, "the log has lengths only: %s", lines);
	CHECK(network_is("a name", NULL, NULL) && network_is("a name\n", NULL, NULL) && network_is("\n12345678\n", NULL, NULL) &&
	    network_is("a name\n1234567\n", NULL, NULL), "a half of it, or too short");
	CHECK(network_is("0123456789abcdef0123456789abcdef\n0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcde\n",
	    "0123456789abcdef0123456789abcdef", "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcde"), "the longest of each");
	CHECK(network_is("0123456789abcdef0123456789abcdefg\n12345678\n", NULL, NULL) && network_is(
	    "n\n0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n", NULL, NULL) && network_is(
	    "n\n0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0\n", NULL, NULL), "and one more");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "calibration", calibration }, { "address", address }, { "networks", networks },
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
