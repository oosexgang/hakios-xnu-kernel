/*
 * What the phone gives its radio: the calibration of its board, the regulatory database, the radio's own address and the network it is
 * to join. All of it is looked up on demand, from memory; nothing here touches a register.
 *
 *   wifi_mac=XX:XX:XX:XX:XX:XX the radio's address for this run
 */
#include <libkern/libkern.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/systm.h>
#include "board.h"
#include "firmware.h"
#include "kernel.h"
#include "wifi.h"

/* ---- its files --------------------------------------------------------------------------------------------------------- */

/*
 * The radio's calibration and its regulatory database, for any phone. The names board.dts gives come first. Without them,
 * or where no such file is: the board's data under the names Qualcomm's own driver looks for, made from the board id the
 * radio itself reports (0xff: it has none); then the only bd_*.elf (Xiaomi's way of naming them) the loader found in the
 * phone's partitions. Of several none is taken: calibration that is another board's is worse than no Wi-Fi.
 */
static uint32_t radio_board_id = 0xff;

void
darwin_wifi_board_id(uint32_t id)
{
	radio_board_id = id;
}

const uint8_t *
darwin_wifi_calibration(bool regulatory, const char **name, uint64_t *size)
{
	static char made[2][4][24];
	char (*names)[24] = made[regulatory];
	const char *given = regulatory ? darwin_board()->wifi.regdb : darwin_board()->wifi.board_data;
	const uint8_t *data;
	unsigned count = 0, several = 0;

	if (given != NULL && given[0] != 0 && (data = darwin_image_file("fw", given, size, NULL)) != NULL) {
		*name = given;
		return data;
	}
	if (regulatory) {
		strlcpy(names[0], "regdb.bin", sizeof(names[0]));
		count = 1;
	} else {
		if (radio_board_id != 0xff) {
			snprintf(names[0], sizeof(names[0]), radio_board_id < 0xff ? "bdwlan.e%02x" : "bdwlan.e%04x", radio_board_id);
			snprintf(names[1], sizeof(names[1]), radio_board_id < 0xff ? "bdwlan.b%02x" : "bdwlan.b%04x", radio_board_id);
			count = 2;
		}
		strlcpy(names[count++], "bdwlan.elf", sizeof(names[0]));
		strlcpy(names[count++], "bdwlan.bin", sizeof(names[0]));
	}
	for (unsigned i = 0; i < count; i++) {
		if ((data = darwin_image_file("fw", names[i], size, NULL)) != NULL) {
			*name = names[i];
			return data;
		}
	}
	data = darwin_firmware_pack_only(regulatory ? "regdb" : "bd_", regulatory ? ".bin" : ".elf", name, size, &several);
	if (data == NULL) {
		darwin_wifi_tell("wifi: NO %s FOR THIS PHONE: board.dts names \"%s\", the radio's board id is %#x, and the phone's "
		    "partitions have %u files it could be: name the right one in board.dts\n", regulatory ? "REGULATORY DATABASE" :
		    "BOARD DATA", given != NULL ? given : "", radio_board_id, several);
	}
	return data;
}

/*
 * ath11k asks for files by the names Linux's firmware tree has ("ath11k/WCN6750/hw1.0/board.bin"). The others it asks
 * for first and can do without (a container of several boards' data, a table of the firmware's features) are not there.
 */
const uint8_t *
darwin_wifi_driver_file(const char *name, uint64_t *size)
{
	const char *last = strrchr(name, '/'), *found;

	last = last == NULL ? name : last + 1;
	if (strcmp(last, "board.bin") == 0 || strcmp(last, "regdb.bin") == 0) {
		return darwin_wifi_calibration(last[0] == 'r', &found, size);
	}
	return NULL;
}

/* ---- its address ------------------------------------------------------------------------------------------------------- */

#define ADDRESS_BYTES           6

/* An address a station may have: somebody's (not all zeros), and one station's (not a group's). */
static bool
address_of_a_station(const uint8_t *bytes)
{
	uint8_t any = 0;

	for (unsigned i = 0; i < ADDRESS_BYTES; i++) {
		any |= bytes[i];
	}
	return any != 0 && !(bytes[0] & 1);
}

/* Six bytes in hexadecimal, of one digit or two, with colons between them and nothing after them. */
static bool
address_parse(const char *text, uint8_t *bytes)
{
	unsigned count = 0, digits = 0, value = 0;

	for (const char *c = text;; c++) {
		const int digit = *c >= '0' && *c <= '9' ? *c - '0' : *c >= 'a' && *c <= 'f' ? *c - 'a' + 10 :
		    *c >= 'A' && *c <= 'F' ? *c - 'A' + 10 : -1;

		if (digit >= 0 && digits < 2) {
			value = value << 4 | (unsigned)digit;
			digits++;
		} else if ((*c == ':' || *c == 0) && digits != 0 && count < ADDRESS_BYTES) {
			bytes[count++] = (uint8_t)value;
			digits = value = 0;
		} else {
			return false;
		}
		if (*c == 0) {
			return count == ADDRESS_BYTES;
		}
	}
}

/*
 * The radio's own address. Its firmware has none (it says zeros): Android keeps the phone's in
 * its storage and hands it to the radio's driver (dt: "use-nv-mac"). Here it is given to the
 * kernel when that is started -- boot-arg wifi_mac, six bytes in hexadecimal with colons
 * between -- and is nowhere in these sources. The log says that one was given and how long it
 * was, not which. Without one: this unit's own, which the loader puts into /chosen as iBoot does (mac-address-wifi0, unicast and
 * locally administered, from the seed of identity= or a new one each start): the address MobileGestalt already reads, so the radio and
 * Darwin's Wi-Fi side say the same.
 */
bool
darwin_wifi_radio_address(uint8_t *address)
{
	char text[32] = "";
	uint8_t bytes[ADDRESS_BYTES];
	DTEntry chosen;
	const void *given;
	unsigned int size = 0;

	if (PE_parse_boot_arg_str("wifi_mac", text, sizeof(text)) && text[0] != 0) {
		const bool good = address_parse(text, bytes) && address_of_a_station(bytes);

		darwin_wifi_say("wifi: the driver asks for the radio's address: one was given, %lu characters, %s\n", (unsigned long)strlen(text),
		    good ? "six bytes: it is the radio's for this run" : "WHICH IS NOT A STATION'S ADDRESS: not used");
		if (good) {
			memcpy(address, bytes, sizeof(bytes));
		}
		return good;
	}
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess &&
	    SecureDTGetProperty(chosen, "mac-address-wifi0", &given, &size) == kSuccess && size == ADDRESS_BYTES &&
	    address_of_a_station(given)) {
		memcpy(address, given, ADDRESS_BYTES);
		darwin_wifi_say("wifi: the driver asks for the radio's address: this unit's, from the loader (mac-address-wifi0)\n");
		return true;
	}
	darwin_wifi_say("wifi: the driver asks for the radio's address: none was given (wifi_mac), none in /chosen\n");
	return false;
}

/* ---- its network ------------------------------------------------------------------------------------------------------- */

/*
 * The network the radio is to join: the file "network" among the firmware in the small image,
 * the name on its first line, the passphrase on its second (userland/build.sh takes it from
 * fw-wifi/network, which is in no repository). Not a boot argument: those are echoed by the
 * loader and printed with a panic. The log says how long the two are, and nothing else of them.
 */
bool
darwin_wifi_network(uint8_t *name, unsigned *name_length, uint8_t *passphrase, unsigned *passphrase_length)
{
	uint64_t size = 0;
	const uint8_t *const file = darwin_image_file("fw", "network", &size, NULL), *line = file, *end;
	unsigned lengths[2] = { 0, 0 }, sizes[2] = { *name_length, *passphrase_length };
	uint8_t *where[2] = { name, passphrase };

	if (file == NULL) {
		darwin_wifi_say("wifi: which network to join: none was given (fw/network of the small image)\n");
		return false;
	}
	end = file + size;
	for (unsigned n = 0; n < 2 && line < end; n++) {
		const uint8_t *stop = line;

		while (stop < end && *stop != '\n') {
			stop++;
		}
		lengths[n] = (unsigned)(stop - line) - (stop > line && stop[-1] == '\r' ? 1 : 0);
		if (lengths[n] > sizes[n]) {
			lengths[n] = 0;
		} else {
			memcpy(where[n], line, lengths[n]);
		}
		line = stop < end ? stop + 1 : end;
	}
	darwin_wifi_say("wifi: which network to join: a name of %u bytes and a passphrase of %u bytes were given%s\n",
	    lengths[0], lengths[1], lengths[0] == 0 || lengths[1] < 8 || lengths[1] > 63 ? ": NOT A NAME OF 1 TO 32 BYTES AND A "
	    "PASSPHRASE OF 8 TO 63" : "");
	if (lengths[0] == 0 || lengths[1] < 8 || lengths[1] > 63) {
		return false;
	}
	*name_length = lengths[0];
	*passphrase_length = lengths[1];
	return true;
}

