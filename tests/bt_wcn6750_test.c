/*
 * Host tests of the pure parts of redwood's WCN6750 driver (bsd/dev/board/bluetooth/bt_wcn6750.c): the firmware and answers
 * (bt_wcn6750_qca.h) and the two queues it shares with bt_host.c (bt_queue.h). The byte strings are the phone's own,
 * from its log (bt=2, bt_trace=N).
 */
#include <stdio.h>
#include <string.h>

#include "fakekernel.h"
#include "board/bt_hci.h"
#include "board/bt_wcn6750_qca.h"
#include "board/bt_queue.h"

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

/* an NVM of three tags as the phone's msnv11.bin has them (tag 2 the address, 17 the transport, 27 deep sleep) */
static unsigned
make_nvm(uint8_t *nvm, int set)
{
	static const uint8_t tag2[] = { 0xad, 0x5a, 0x00, 0x00, 0x90, 0x64 };
	static const uint8_t tag17[] = { 0x15, 0x11, 0x22, 0x00, 0x2e, 0x00 };
	static const uint8_t tag27[] = { 0x01, 0x01, 0x0a, 0x28 };
	static const uint8_t tag161[] = { 0x01, 0xf0, 0x0f, 0x00, 0x09, 0x00 };
	const struct { uint16_t id; const uint8_t *data; uint16_t n; } tags[] = { { 2, tag2, 6 }, { 17, tag17, 6 }, { 27, tag27, 4 },
	    { 161, tag161, 6 } };
	unsigned at = set ? 8 : 4, length = 0;

	for (unsigned t = 0; t < 4; t++) {
		uint8_t *p = nvm + at + length;

		memset(p, 0, 12);
		p[0] = (uint8_t)tags[t].id;
		p[2] = (uint8_t)tags[t].n;
		memcpy(p + 12, tags[t].data, tags[t].n);
		length += 12 + tags[t].n;
	}
	if (set) {
		uint32_t outer = (length + 4) << 8 | 4;

		memcpy(nvm, &outer, 4);
	}
	{
		uint32_t word = length << 8 | 2;

		memcpy(nvm + at - 4, &word, 4);
	}
	return at + length;
}

static void
wcn6750(void)
{
	/* the version, as the WCN6750 answers it: a Command Complete, one byte (0x0c) before the version (btqca.c: data + 1) */
	{
		static const uint8_t answer[] = { 0x04, 0x0e, 0x12, 0x01, 0x00, 0xfc, 0x00, 0x19, 0x0c, 0x15, 0x00, 0x00, 0x00, 0xc7,
		    0x24, 0x01, 0x01, 0x10, 0x01, 0x14, 0x40 };
		struct bt_qca_version v = { 0 };

		CHECK(bt_qca_version_answer(answer, sizeof(answer), &v), "the phone's answer");
		CHECK(v.product == 0x15 && v.patch == 0x24c7 && v.rom == 0x0101 && v.soc_id == 0x40140110, "%#x %#x %#x %#x", v.product,
		    v.patch, v.rom, v.soc_id);
		CHECK(bt_qca_rom_digits(&v) == 0x11, "msbtfw11, msnv11: %#x", bt_qca_rom_digits(&v));
		CHECK(!bt_qca_version_answer(answer, sizeof(answer) - 1, &v), "cut short");
	}
	/* the patch configuration's answer, and a segment's */
	{
		static const uint8_t config[] = { 0x04, 0x0e, 0x05, 0x01, 0x00, 0xfc, 0x00, 0x28 };
		static const uint8_t segment[] = { 0x04, 0x0e, 0x05, 0x01, 0x00, 0xfc, 0x00, 0x1e };
		static const uint8_t refused[] = { 0x04, 0x0e, 0x05, 0x01, 0x00, 0xfc, 0x01, 0x1e };
		uint8_t code = 0xff;

		CHECK(bt_qca_answer(config, sizeof(config), BT_QCA_OPCODE, BT_QCA_PATCH_CONFIG, &code) == 8 && code == 0, "config");
		CHECK(bt_qca_segment_answer(config, sizeof(config)) == 0, "the configuration's answer is no segment's");
		CHECK(bt_qca_segment_answer(segment, sizeof(segment)) == 1, "taken");
		CHECK(bt_qca_segment_answer(refused, sizeof(refused)) == -1, "refused");
	}
	/* an ELF patch: the last segment alone is answered (Linux: QCA_SKIP_EVT_VSE_CC) */
	{
		uint8_t elf[600] = { 0x7f, 'E', 'L', 'F' };
		struct bt_qca_file f = bt_qca_identify(elf, sizeof(elf));
		uint8_t command[BT_QCA_COMMAND_MOST];

		CHECK(f.kind == BT_QCA_ELF && f.mode == BT_QCA_NO_EITHER, "%d %d", f.kind, f.mode);
		CHECK(bt_qca_segments(sizeof(elf)) == 3, "%u", bt_qca_segments(sizeof(elf)));
		CHECK(!bt_qca_answered(f.mode, sizeof(elf), 0) && !bt_qca_answered(f.mode, sizeof(elf), 1) &&
		    bt_qca_answered(f.mode, sizeof(elf), 2), "only the last");
		CHECK(bt_qca_segment(command, sizeof(command), elf, sizeof(elf), 2) == 6 + 600 - 2 * 243, "the last segment's length");
		CHECK(command[4] == BT_QCA_TLV_REQUEST && command[5] == 600 - 2 * 243, "its head");
	}
	/* the NVM made fit: 115200, no in-band or deep sleep, Darwin's address -- plain and inside a set */
	for (int set = 0; set < 2; set++) {
		uint8_t nvm[128] = { 0 };
		unsigned size = make_nvm(nvm, set), at = set ? 8 : 4;
		static const uint8_t address[6] = { 0x02, 0x52, 0x44, 0x57, 0x00, 0x02 };
		char said[256];
		int changed = bt_qca_nvm_fit(nvm, size, BT_QCA_BAUD_115200, address, said, sizeof(said), 0);

		CHECK(changed == 4, "%d tags changed (%s)", changed, said);
		CHECK(bt_qca_identify(nvm, size).kind == BT_QCA_NVM, "still an NVM");
		CHECK(nvm[at + 12] == 0x02 && nvm[at + 17] == 0x02, "the address least significant byte first");
		CHECK(nvm[at + 18 + 12] == 0x15 && nvm[at + 18 + 13] == BT_QCA_BAUD_115200, "tag 17: %02x %02x", nvm[at + 18 + 12],
		    nvm[at + 18 + 13]);
		CHECK(nvm[at + 36 + 12] == 0x00, "tag 27: deep sleep off");
		CHECK(nvm[at + 52 + 12] == 0x01 && nvm[at + 52 + 13] == 0xf0 && nvm[at + 52 + 14] == 0x0d, "tag 161: bit 17 clear, the rest kept");
		CHECK(bt_qca_nvm_fit(nvm, size, BT_QCA_BAUD_115200, address, NULL, 0, 0) == 0, "fit already: nothing changed");
		{
			uint8_t again[128] = { 0 };
			unsigned n2 = make_nvm(again, set);

			CHECK(bt_qca_nvm_fit(again, n2, BT_QCA_BAUD_115200, NULL, NULL, 0, BT_QCA_NVM_KEEP_DEEP_SLEEP) == 2 &&
			    again[at + 36 + 12] == 0x01, "bt_nvm=2: deep sleep kept");
		}
		CHECK(bt_qca_nvm_fit(nvm, 3, 0, NULL, NULL, 0, 0) == -1, "no NVM");
	}
	/* vendor commands answered here, with what bluetoothd's parser reads */
	{
		uint8_t event[300];
		static const uint8_t props[] = { 0x01, 0xda, 0xfd, 0x00 };
		static const uint8_t scan_limits[] = { 0x01, 0xe2, 0xfc, 0x05, 0x2c, 0x01, 0x00, 0x00, 0x00 };
		static const uint8_t host_wake[] = { 0x01, 0xe2, 0xfc, 0x02, 0x2a, 0x01 };
		static const uint8_t calibration[] = { 0x01, 0x1b, 0xfd, 0x01, 0x51 };
		static const uint8_t reset[] = { 0x01, 0x03, 0x0c, 0x00 };
		static const uint8_t erroneous[] = { 0x01, 0x5b, 0x0c, 0x01, 0x01 };
		unsigned n;

		n = bt_answer_here(props, sizeof(props), BT_Q_DEFAULT, event, sizeof(event));
		CHECK(n == 11 && event[2] == 8, "0xfdda: four bytes after the status (%u)", n);
		n = bt_answer_here(scan_limits, sizeof(scan_limits), BT_Q_DEFAULT, event, sizeof(event));
		CHECK(n == 7 + 16, "0xfce2/0x2c: a byte stream (%u)", n);
		n = bt_answer_here(host_wake, sizeof(host_wake), BT_Q_DEFAULT, event, sizeof(event));
		CHECK(n == 7, "0xfce2/0x2a: the status alone (%u)", n);
		n = bt_answer_here(calibration, sizeof(calibration), BT_Q_DEFAULT, event, sizeof(event));
		CHECK(n == 7 + 64 && event[7] == 0x51, "0xfd1b: the table's number first (%u)", n);
		CHECK(bt_answer_here(reset, sizeof(reset), BT_Q_DEFAULT, event, sizeof(event)) == 0, "HCI_Reset goes to the controller");
		CHECK(bt_answer_here(erroneous, sizeof(erroneous), BT_Q_DEFAULT, event, sizeof(event)) == 7, "0x0c5b here");
		CHECK(bt_answer_here(props, sizeof(props), BT_Q_DEFAULT & ~BT_Q_VENDOR, event, sizeof(event)) == 0, "quirk off");
		CHECK(bt_vendor_answer_length(0xfce2, 0x0d) == 8 && bt_vendor_answer_length(0xfce2, 0x77) == 0, "the table");
	}
	/* Broadcom's multi-core scan carried out as HCI's extended scan (the phone's bytes, bt_trace) */
	{
		static const uint8_t params[] = { 0x01, 0x37, 0xfe, 0x0c, 0x01, 0x00, 0x01, 0x02, 0x01, 0x01, 0x40, 0x00, 0x30, 0x00,
		    0x1e, 0x00 };
		static const uint8_t enable[] = { 0x01, 0x29, 0xfe, 0x09, 0x01, 0x02, 0x01, 0x02, 0x01, 0x00, 0x00, 0x00, 0x00 };
		static const uint8_t disable[] = { 0x01, 0x29, 0xfe, 0x09, 0x00, 0x02, 0x00, 0x02, 0x03, 0x00, 0x00, 0x00, 0x00 };
		static const uint8_t want_params[] = { 0x01, 0x41, 0x20, 0x08, 0x01, 0x00, 0x01, 0x01, 0x40, 0x00, 0x30, 0x00 };
		static const uint8_t want_enable[] = { 0x01, 0x42, 0x20, 0x06, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00 };
		uint8_t out[64], complete[] = { 0x04, 0x0e, 0x04, 0x01, 0x41, 0x20, 0x00 };
		uint16_t asked = 0;
		unsigned n = bt_translate(params, sizeof(params), BT_Q_DEFAULT, out, sizeof(out), &asked);

		CHECK(n == sizeof(want_params) && memcmp(out, want_params, n) == 0 && asked == 0xfe37, "0xfe37 -> 0x2041 (%u)", n);
		n = bt_translate(enable, sizeof(enable), BT_Q_DEFAULT, out, sizeof(out), &asked);
		CHECK(n == sizeof(want_enable) && memcmp(out, want_enable, n) == 0 && asked == 0xfe29, "0xfe29 -> 0x2042 (%u)", n);
		n = bt_translate(disable, sizeof(disable), BT_Q_DEFAULT, out, sizeof(out), &asked);
		CHECK(n == 10 && out[4] == 0 && out[5] == 0, "disabled, duplicates not filtered");
		CHECK(bt_translate(params, sizeof(params), BT_Q_DEFAULT & ~BT_Q_SCAN, out, sizeof(out), &asked) == 0, "quirk off");
		CHECK(bt_translate(params, sizeof(params) - 1, BT_Q_DEFAULT, out, sizeof(out), &asked) == 0, "cut short");
		CHECK(bt_untranslate(complete, sizeof(complete), 0x2041, 0xfe37) && complete[4] == 0x37 && complete[5] == 0xfe,
		    "the answer goes back as 0xfe37's");
		CHECK(!bt_untranslate(complete, sizeof(complete), 0x2041, 0xfe37), "not twice");
	}
	/* what the controller says: its own log and its vendor events are not bluetoothd's */
	{
		uint8_t log[] = { 0x02, 0xdc, 0x2e, 0x03, 0x00, 0x01, 0x02, 0x03 };
		uint8_t acl[] = { 0x02, 0x01, 0x20, 0x03, 0x00, 0x01, 0x02, 0x03 };
		uint8_t vendor[] = { 0x04, 0xff, 0x01, 0x00 };

		CHECK(bt_rewrite(log, sizeof(log), BT_Q_DEFAULT) == 0, "the controller's log (handle 0x2edc) dropped");
		CHECK(bt_rewrite(acl, sizeof(acl), BT_Q_DEFAULT) == sizeof(acl), "a connection's data kept");
		CHECK(bt_rewrite(vendor, sizeof(vendor), BT_Q_DEFAULT) == 0, "vendor events dropped");
	}
	/* the match table bluetoothd sets up for a scan: the answer begins with its sub-command */
	{
		static const uint8_t table[] = { 0x01, 0x2c, 0xfe, 0x09, 0x0c, 0x00, 0x01, 0x01, 0xbf, 0x00, 0x00, 0x00, 0x00 };
		uint8_t event[32];
		unsigned n = bt_answer_here(table, sizeof(table), BT_Q_DEFAULT, event, sizeof(event));

		CHECK(n == 8 && event[6] == 0 && event[7] == 0x0c, "0xfe2c answered with its sub-command (%u)", n);
	}
	/* advertising sets: an address asked for before the set is made, kept and given it once it is */
	{
		static const uint8_t address[] = { 0x01, 0x35, 0x20, 0x07, 0x02, 0x06, 0x25, 0x56, 0x00, 0x10, 0x43 };
		static const uint8_t made[] = { 0x01, 0x36, 0x20, 0x19, 0x02, 0x13, 0x00, 0xa0, 0x00, 0x00, 0xa0, 0x00, 0x00, 0x07,
		    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x7f, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00 };
		static const uint8_t other[] = { 0x01, 0x36, 0x20, 0x19, 0x01, 0x13, 0x00, 0xa0, 0x00, 0x00, 0xa0, 0x00, 0x00, 0x07,
		    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x7f, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00 };
		uint8_t refused[] = { 0x04, 0x0e, 0x04, 0x01, 0x35, 0x20, 0x42 };
		uint8_t done[] = { 0x04, 0x0e, 0x05, 0x01, 0x36, 0x20, 0x00, 0x07 };
		uint8_t done2[] = { 0x04, 0x0e, 0x05, 0x01, 0x36, 0x20, 0x00, 0x07 };
		uint8_t given[] = { 0x04, 0x0e, 0x04, 0x01, 0x35, 0x20, 0x00 };
		uint8_t command[16];
		unsigned length = 0;
		struct bt_adv a;

		memset(&a, 0, sizeof(a));
		bt_adv_sent(&a, address, sizeof(address));
		CHECK(bt_adv_answer(&a, refused, sizeof(refused), command, sizeof(command), &length) == BT_ADV_PASS && refused[6] == 0,
		    "the refusal (0x42) goes back as done");
		CHECK(a.kept == 1u << 2, "set 2's address kept (%#x)", a.kept);
		bt_adv_sent(&a, other, sizeof(other));
		CHECK(bt_adv_answer(&a, done2, sizeof(done2), command, sizeof(command), &length) == BT_ADV_PASS, "another set: as it is");
		bt_adv_sent(&a, made, sizeof(made));
		CHECK(bt_adv_answer(&a, done, sizeof(done), command, sizeof(command), &length) == BT_ADV_HOLD && length == 11 &&
		    memcmp(command, address, 11) == 0, "set 2 made: its 0x2035 sent again first (%u)", length);
		CHECK(bt_adv_answer(&a, given, sizeof(given), command, sizeof(command), &length) == BT_ADV_RELEASE && a.kept == 0,
		    "its answer not bluetoothd's");
		CHECK(bt_adv_answer(&a, given, sizeof(given), command, sizeof(command), &length) == BT_ADV_PASS, "then bluetoothd's again");
		bt_adv_sent(&a, address, sizeof(address));
		refused[6] = 0x42;
		(void)bt_adv_answer(&a, refused, sizeof(refused), command, sizeof(command), &length);
		bt_adv_sent(&a, (const uint8_t *)"\x01\x03\x0c\x00", 4);
		CHECK(a.kept == 0, "a reset forgets it");
	}
	/* the queues: whole packets out of a line, a ring across its end */
	{
		uint8_t bytes[32], out[32];
		struct bt_line line = { bytes, sizeof(bytes), 0 };
		static const uint8_t two[] = { 0x01, 0x03, 0x0c, 0x00, 0x01, 0x01, 0x10 };
		uint32_t dropped = 0;

		CHECK(bt_line_put(&line, two, sizeof(two)), "put");
		CHECK(bt_line_take(&line, out, sizeof(out), &dropped) == 4, "the first whole");
		CHECK(bt_line_take(&line, out, sizeof(out), &dropped) == 0, "the second not yet");
		CHECK(bt_line_put(&line, (const uint8_t *)"\x00", 1) && bt_line_take(&line, out, sizeof(out), &dropped) == 4, "now whole");
		{
			uint8_t ring_bytes[10];
			struct bt_ring ring = { ring_bytes, sizeof(ring_bytes), 6, 0 };
			static const uint8_t event[] = { 0x04, 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00 };

			CHECK(bt_ring_put(&ring, event, sizeof(event)) && bt_ring_next(&ring) == 7, "across the end");
			CHECK(bt_ring_take(&ring, out) == 7 && memcmp(out, event, 7) == 0 && ring.count == 0, "taken whole");
		}
	}
	printf("%d checks, %d failed\n", checks, failures);
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		printf("wcn6750\n");
		return 0;
	}
	if (strcmp(argv[1], "wcn6750") != 0) {
		fprintf(stderr, "no scenario %s\n", argv[1]);
		return 2;
	}
	wcn6750();
	fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}
