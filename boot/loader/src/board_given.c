/* Part of the loader (included by loader.c, not compiled alone): the board OpenCore or UEFI FDT provides. */
/* ------------------------------------------------------------------------ */
/* The board of the boot data                                                */

/*
 * A loader knows the boards it was built with (platforms.h). A phone it was not built with is described by the boot
 * image instead ("board" payload entry from tools/boarddata.py) or by the firmware's own FDT configuration table
 * (uefi_fdt.c). Its "loader." lines become a struct platform; the whole text goes on to the kernel
 * (/chosen/opencore-board, bsd/dev/board/core/opencore_import.c). It is taken whole or not at all.
 */
#define BOARD_GIVEN_MAX 0x8000          /* (the device tree has 64 KB, and the text goes into it) */
#define BOARD_GIVEN_MAGIC "darwin-board 1\n"

static struct platform platform_given;
static char platform_given_name[32];

/* the value of the line "loader.KEY value" of TEXT, and its length; NULL when there is none */
static const char *
board_line(const char *text, uint32_t size, const char *key, uint32_t *length)
{
	uint32_t key_length = (uint32_t)str_len(key);

	for (uint32_t at = 0; at < size;) {
		uint32_t end = at;

		while (end < size && text[end] != '\n') {
			end++;
		}
		if (end - at > 7 + key_length + 1 && memcmp(text + at, "loader.", 7) == 0 &&
		    memcmp(text + at + 7, key, key_length) == 0 && text[at + 7 + key_length] == ' ') {
			*length = end - at - 7 - key_length - 1;
			return text + at + 7 + key_length + 1;
		}
		at = end + 1;
	}
	return NULL;
}

/* the number of the line KEY, no larger than MOST; 1, or 0 when the line is there and is not that. A line that is not
 * there leaves *VALUE and is 1 unless NEEDED. */
static int
board_number(const char *text, uint32_t size, const char *key, int needed, uint64_t most, uint64_t *value)
{
	uint32_t length, at = 0;
	const char *c = board_line(text, size, key, &length);
	unsigned base = 10;
	uint64_t v = 0;

	if (c == NULL) {
		return !needed;
	}
	if (length > 2 && c[0] == '0' && c[1] == 'x') {
		base = 16;
		at = 2;
	}
	for (; at < length; at++) {
		unsigned digit = digit_of(c[at]);

		if (digit >= base || v > (~0ULL - digit) / base) {
			return 0;
		}
		v = v * base + digit;
	}
	if (v > most) {
		return 0;
	}
	*value = v;
	return 1;
}

/* the 16 bytes of a GUID written as 32 hexadecimal digits, in the order the partition table has them */
static int
board_guid(const char *text, uint32_t size, const char *key, efi_guid *guid)
{
	uint32_t length;
	const char *c = board_line(text, size, key, &length);
	uint8_t bytes[16];

	if (c == NULL || length != 2 * sizeof(bytes)) {
		return 0;
	}
	for (unsigned i = 0; i < sizeof(bytes); i++) {
		unsigned high = digit_of(c[2 * i]), low = digit_of(c[2 * i + 1]);

		if (high > 15 || low > 15) {
			return 0;
		}
		bytes[i] = (uint8_t)(high << 4 | low);
	}
	memcpy(guid, bytes, sizeof(bytes));
	return 1;
}

/* TEXT's loader lines into platform_given: 1, or 0 with the reason said */
static int
board_given(const char *text, uint32_t size)
{
	static const struct {
		const char *key;
		int needed;
		uint64_t most;
	} numbers[] = {
		{ "io_base", 1, ~0ULL }, { "io_size", 1, ~0ULL }, { "gic_dist", 1, ~0ULL }, { "gic_redist", 1, ~0ULL },
		{ "cores", 1, 8 }, { "core_shift", 1, 24 }, { "gic_redist_size", 0, ~0ULL }, { "gic_redist_stride", 0, ~0ULL },
		{ "uart", 0, ~0ULL }, { "ufs", 0, ~0ULL }, { "ufs_irq", 0, 1020 },
		{ "psci_hvc", 1, 1 }, { "log_other_cpu", 0, 1 },
		{ "uefi_charger", 0, 1 }, { "timeout_scale", 0, 1000 }, { "small_cores", 0, 0xff }, { "fb_base", 0, ~0ULL },
	};
	uint64_t v[sizeof(numbers) / sizeof(numbers[0])] = { 0 };
	uint32_t length, name_length, magic = (uint32_t)str_len(BOARD_GIVEN_MAGIC);
	const char *name;
	struct platform p;

	if (size > BOARD_GIVEN_MAX || size < magic || memcmp(text, BOARD_GIVEN_MAGIC, magic) != 0) {
		print("board data: not a board's, or over %x bytes: left alone\n", BOARD_GIVEN_MAX);
		return 0;
	}
	name = board_line(text, size, "name", &name_length);
	if (name == NULL || name_length == 0 || name_length >= sizeof(platform_given_name)) {
		print("board data: no loader.name of 1 to %u letters: left alone\n", (unsigned)sizeof(platform_given_name) - 1);
		return 0;
	}
	for (unsigned i = 0; i < sizeof(numbers) / sizeof(numbers[0]); i++) {
		if (!board_number(text, size, numbers[i].key, numbers[i].needed, numbers[i].most, &v[i])) {
			print("board data: loader.%s is missing or is not a number it can be: left alone\n", numbers[i].key);
			return 0;
		}
	}
	memset(&p, 0, sizeof(p));
	p.io_base = v[0], p.io_size = v[1], p.gic_dist = v[2], p.gic_redist = v[3];
	p.cores = (int)v[4], p.core_shift = (int)v[5], p.gic_redist_size = v[6], p.gic_redist_stride = v[7];
	p.uart = v[8], p.ufs = v[9], p.ufs_irq = (uint32_t)v[10], p.psci_hvc = (int)v[11], p.log_other_cpu = (int)v[12];
	p.uefi_charger = (int)v[13], p.timeout_scale = (uint32_t)v[14], p.small_cores = (uint32_t)v[15], p.fb_base = v[16];
	if (p.cores == 0 || p.io_size == 0) {
		print("board data: no cores, or an empty window of peripherals: left alone\n");
		return 0;
	}
	/* the one partition a write may reach (platform.h): all five lines of it, or nothing is ever written */
	if (board_line(text, size, "own.type", &length) != NULL) {
		if (!board_guid(text, size, "own.type", &p.own.type) || !board_guid(text, size, "own.unique", &p.own.unique) ||
		    !board_number(text, size, "own.first_lba", 1, ~0ULL, &p.own.first_lba) ||
		    !board_number(text, size, "own.last_lba", 1, ~0ULL, &p.own.last_lba) ||
		    !board_number(text, size, "own.write_first", 1, ~0ULL, &p.own.write_first) ||
		    p.own.first_lba > p.own.last_lba || p.own.write_first > p.own.last_lba - p.own.first_lba) {
			print("board data: the darwin partition (loader.own.*) does not read: left alone\n");
			return 0;
		}
	}
	memcpy(platform_given_name, name, name_length);
	platform_given_name[name_length] = 0;
	p.name = platform_given_name;
	memcpy(&platform_given, &p, sizeof(p));
	return 1;
}

/*
 * Choose the platform from built-in boards (matching GOP FB) or live UEFI FDT (when no built-in matches
 * and the firmware FDT names hardware other than QEMU), else QEMU's default.
 */
static void
platform_choose_early(uint64_t fb)
{
	PLAT = &platform_qemu_virt;
	for (unsigned i = 0; fb != 0 && i < sizeof(platforms) / sizeof(platforms[0]); i++) {
		if (platforms[i]->fb_base == fb) {
			PLAT = platforms[i];
			return;
		}
	}
	if (uefi_fdt.found && (uefi_fdt.ufs != 0 || uefi_fdt.spmi_core != 0 || uefi_fdt.has_scmi ||
	    uefi_fdt.cpufreq_epss != 0 ||
	    (uefi_fdt.gic_dist != 0 && (uefi_fdt.gic_dist != 0x08000000ULL || fb != platform_qemu_virt.fb_base)))) {
		uefi_fill_platform(&platform_uefi, &uefi_fdt, fb, uefi_fdt.has_charger);
		uefi_board_text_len = uefi_synthesize_board_text(uefi_board_text, sizeof(uefi_board_text),
		    &uefi_fdt, &platform_uefi);
		PLAT = &platform_uefi;
	} else if (!uefi_fdt.found && fb != 0 && fb != platform_qemu_virt.fb_base) {
		memset(&platform_uefi, 0, sizeof(platform_uefi));
		platform_uefi.name = "uefi-generic";
		platform_uefi.cores = 1;
		platform_uefi.fb_base = fb;
		platform_uefi.io_base = 0x01000000ULL;
		platform_uefi.io_size = 0x3f000000ULL;
		platform_uefi.uefi_charger = uefi_fdt.has_charger;
		uefi_board_text_len = uefi_synthesize_generic_text(uefi_board_text, sizeof(uefi_board_text),
		    &platform_uefi, uefi_fdt.has_charger);
		PLAT = &platform_uefi;
	}
}

/*
 * Which machine this is: the payload's "board" when present and matching FB, else built-in / UEFI FDT.
 */
static void
platform_choose(const struct payload_info *pi, uint64_t fb)
{
	platform_choose_early(fb);
	if (pi == NULL || pi->board == NULL || !board_given((const char *)pi->board, pi->board_size)) {
		return;
	}
	if (platform_given.fb_base != 0 && fb != 0 && platform_given.fb_base != fb) {
		print("board data is for %s, whose screen is at %x, not %x: it is another phone's boot image, left alone\n",
		    platform_given.name, platform_given.fb_base, fb);
		return;
	}
	PLAT = &platform_given;
}
