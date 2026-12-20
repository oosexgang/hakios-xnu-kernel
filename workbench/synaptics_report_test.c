#include <assert.h>
#include <stdio.h>

#include "board/synaptics_report.h"

int
main(void)
{
	uint8_t report[SYNAPTICS_CONTACTS * SYNAPTICS_CONTACT_BYTES] = { 0 };
	struct synaptics_contact contacts[SYNAPTICS_CONTACTS];

	for (unsigned i = 0; i < SYNAPTICS_CONTACTS; i++) {
		report[i * SYNAPTICS_CONTACT_BYTES] = (uint8_t)(SYNAPTICS_CONTACTS - 1 - i);
	}
	report[0] |= 0x10;
	report[1] = 0xe8;
	report[2] = 0x03;
	report[3] = 0xf4;
	report[4] = 0x01;
	assert(synaptics_parse_contacts(report, sizeof(report), 1000, 1000, contacts));
	assert(contacts[9].active && contacts[9].x == UINT16_MAX && contacts[9].y == 32767);
	assert(!contacts[0].active);

	assert(!synaptics_parse_contacts(report, sizeof(report) - 1, 1000, 1000, contacts));
	assert(!synaptics_parse_contacts(report, sizeof(report), 999, 1000, contacts));
	report[sizeof(report) - SYNAPTICS_CONTACT_BYTES] = 9;
	assert(!synaptics_parse_contacts(report, sizeof(report), 1000, 1000, contacts));
	assert(contacts[9].active && contacts[9].x == UINT16_MAX);

	/* chenfeng S3905S hardware: only present contacts, 5 bytes each,
	 * coordinates pixels << 4; release is a 0-byte report. */
	const uint8_t one[] = { 0x10, 0x8b, 0x28, 0x5c, 0xa1 };
	assert(synaptics_parse_contacts(one, sizeof(one), 1236 << 4, 2750 << 4, contacts));
	assert(contacts[0].active && !contacts[1].active);
	assert(contacts[0].x == (0x288b * 65535u / (1236 << 4)));
	assert(contacts[0].y == (0xa15c * 65535u / (2750 << 4)));
	assert(synaptics_parse_contacts(one, 0, 1236 << 4, 2750 << 4, contacts));
	assert(!contacts[0].active);
	assert(!synaptics_parse_contacts(one, 6, 1236 << 4, 2750 << 4, contacts));

	puts("Synaptics report: valid, truncated, out-of-range, duplicate and variable-count contacts checked");
	return 0;
}
