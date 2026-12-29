/*
 * Host tests for boot/loader/src/uefi_fdt.c and boot/loader/src/board_given.c:
 * parsing flattened device trees (Qualcomm SoC, QEMU virt, disabled nodes, truncated/malformed blobs),
 * synthesizing darwin-board 1 text and reading it back via the kernel's opencore_import_text(),
 * and validating loader.ufs_irq + FB matching in board_given()/platform_choose().
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fakekernel.h"
#include "efi.h"

#define memset loader_memset
#define memcpy loader_memcpy
#define memcmp loader_memcmp
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"

static _Alignas(16) uint8_t payload_area[4096];
#define PAYLOAD_BASE ((uintptr_t)payload_area)

static char said[4096];
static void
print(const char *format, ...)
{
	va_list list;

	va_start(list, format);
	va_end(list);
	snprintf(said + strlen(said), sizeof(said) - strlen(said), "%s", format);
}

#include "src/conventions.h"
#include "src/xnu.h"
#include "src/base.c"
#include "src/platform.h"
static const struct platform *PLAT;
#include "src/payload.c"
#define UEFI_FDT_TEST 1
#include "src/uefi_fdt.c"
#include "src/board_given.c"

#undef memset
#undef memcpy
#undef memcmp

#include "board/board.c"

/* Minimal big-endian DTB builder for tests. */
struct dtb_buf {
	uint8_t st[8192];
	uint32_t st_len;
	char strs[2048];
	uint32_t strs_len;
	uint8_t out[12288];
};

static void
dtb_init(struct dtb_buf *b)
{
	loader_memset(b, 0, sizeof(*b));
}

static void
dtb_u32(struct dtb_buf *b, uint32_t v)
{
	uint8_t *p = b->st + b->st_len;

	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
	b->st_len += 4;
}

static void
dtb_begin(struct dtb_buf *b, const char *name)
{
	uint32_t nlen = (uint32_t)strlen(name) + 1;

	dtb_u32(b, FDT_BEGIN_NODE);
	loader_memcpy(b->st + b->st_len, name, nlen);
	b->st_len += nlen;
	while ((b->st_len & 3u) != 0) {
		b->st[b->st_len++] = 0;
	}
}

static void
dtb_end(struct dtb_buf *b)
{
	dtb_u32(b, FDT_END_NODE);
}

static uint32_t
dtb_str(struct dtb_buf *b, const char *name)
{
	uint32_t off = b->strs_len, nlen = (uint32_t)strlen(name) + 1;

	loader_memcpy(b->strs + off, name, nlen);
	b->strs_len += nlen;
	return off;
}

static void
dtb_prop(struct dtb_buf *b, const char *name, const void *val, uint32_t len)
{
	uint32_t soff = dtb_str(b, name);

	dtb_u32(b, FDT_PROP);
	dtb_u32(b, len);
	dtb_u32(b, soff);
	if (len > 0) {
		loader_memcpy(b->st + b->st_len, val, len);
		b->st_len += len;
	}
	while ((b->st_len & 3u) != 0) {
		b->st[b->st_len++] = 0;
	}
}

static void
dtb_prop_u32(struct dtb_buf *b, const char *name, uint32_t v)
{
	uint8_t buf[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };

	dtb_prop(b, name, buf, 4);
}

static void
dtb_prop_u64x2(struct dtb_buf *b, const char *name, uint64_t a0, uint64_t s0, uint64_t a1, uint64_t s1, int pairs)
{
	uint8_t buf[32];
	uint64_t vals[4] = { a0, s0, a1, s1 };

	for (int i = 0; i < pairs * 2; i++) {
		for (int k = 0; k < 8; k++) {
			buf[i * 8 + k] = (uint8_t)(vals[i] >> ((7 - k) * 8));
		}
	}
	dtb_prop(b, name, buf, (uint32_t)(pairs * 16));
}

static uint32_t
dtb_finish(struct dtb_buf *b)
{
	uint32_t off_struct = 40, off_strings, totalsize;
	uint8_t *o = b->out;

	dtb_u32(b, FDT_END);
	off_strings = off_struct + b->st_len;
	totalsize = off_strings + b->strs_len;

	uint32_t hdr[10] = {
		FDT_MAGIC, totalsize, off_struct, off_strings,
		40, 17, 16, 0, b->strs_len, b->st_len
	};
	for (int i = 0; i < 10; i++) {
		o[i * 4 + 0] = (uint8_t)(hdr[i] >> 24);
		o[i * 4 + 1] = (uint8_t)(hdr[i] >> 16);
		o[i * 4 + 2] = (uint8_t)(hdr[i] >> 8);
		o[i * 4 + 3] = (uint8_t)hdr[i];
	}
	loader_memcpy(o + off_struct, b->st, b->st_len);
	loader_memcpy(o + off_strings, b->strs, b->strs_len);
	return totalsize;
}

static int
scenario_qcom_fdt_parse(void)
{
	static struct dtb_buf db;
	struct uefi_fdt_info info;
	struct platform p;
	struct darwin_board imported;
	char board_txt[2048];
	uint32_t dtb_sz, txt_len;

	dtb_init(&db);
	dtb_begin(&db, "");
	dtb_prop_u32(&db, "#address-cells", 2);
	dtb_prop_u32(&db, "#size-cells", 2);
	dtb_prop(&db, "model", "Xiaomi POCO X5 Pro 5G", sizeof("Xiaomi POCO X5 Pro 5G"));
	{
		static const char comp[] = "xiaomi,redwood\0qcom,sm7325";
		dtb_prop(&db, "compatible", comp, sizeof(comp));
	}

	dtb_begin(&db, "cpus");
	dtb_prop_u32(&db, "#address-cells", 1);
	dtb_prop_u32(&db, "#size-cells", 0);
	for (int c = 0; c < 8; c++) {
		char cname[16];
		snprintf(cname, sizeof(cname), "cpu@%x", c * 0x100);
		dtb_begin(&db, cname);
		dtb_prop(&db, "device_type", "cpu", 4);
		dtb_prop_u32(&db, "reg", (uint32_t)(c * 0x100));
		dtb_prop(&db, "compatible", c < 4 ? "arm,cortex-a55" : "arm,cortex-a78", 15);
		dtb_end(&db);
	}
	dtb_end(&db);

	dtb_begin(&db, "psci");
	dtb_prop(&db, "compatible", "arm,psci-1.0", sizeof("arm,psci-1.0"));
	dtb_prop(&db, "method", "smc", sizeof("smc"));
	dtb_end(&db);

	dtb_begin(&db, "soc@0");
	dtb_prop_u32(&db, "#address-cells", 2);
	dtb_prop_u32(&db, "#size-cells", 2);

	/* Put reg BEFORE compatible intentionally */
	dtb_begin(&db, "interrupt-controller@17a00000");
	dtb_prop_u64x2(&db, "reg", 0x17a00000ULL, 0x10000ULL, 0x17a60000ULL, 0x100000ULL, 2);
	dtb_prop(&db, "compatible", "arm,gic-v3", sizeof("arm,gic-v3"));
	dtb_end(&db);

	/* Disabled UFSHC should be ignored */
	dtb_begin(&db, "ufshc@deadbeef");
	dtb_prop_u64x2(&db, "reg", 0xdeadbeefULL, 0x1000ULL, 0, 0, 1);
	dtb_prop(&db, "compatible", "qcom,ufshc", sizeof("qcom,ufshc"));
	dtb_prop(&db, "status", "disabled", sizeof("disabled"));
	dtb_end(&db);

	/* Active UFSHC */
	dtb_begin(&db, "ufshc@1d84000");
	dtb_prop(&db, "compatible", "qcom,ufshc\0jedec,ufs-2.0", sizeof("qcom,ufshc\0jedec,ufs-2.0"));
	dtb_prop_u64x2(&db, "reg", 0x01d84000ULL, 0x3000ULL, 0, 0, 1);
	{
		uint8_t irq[12] = { 0, 0, 0, 0, 0, 0, 1, 9, 0, 0, 0, 4 }; /* SPI 265 */
		dtb_prop(&db, "interrupts", irq, sizeof(irq));
	}
	dtb_end(&db);

	dtb_begin(&db, "cpufreq@18591000");
	dtb_prop(&db, "compatible", "qcom,cpufreq-hw", sizeof("qcom,cpufreq-hw"));
	dtb_prop_u64x2(&db, "reg", 0x18591000ULL, 0x3000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "pinctrl@f100000");
	dtb_prop(&db, "compatible", "qcom,sm7325-tlmm", sizeof("qcom,sm7325-tlmm"));
	dtb_prop_u64x2(&db, "reg", 0x0f100000ULL, 0x1000000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "remoteproc@4080000");
	dtb_prop(&db, "compatible", "qcom,sm7325-mpss-pas\0qcom,mss", sizeof("qcom,sm7325-mpss-pas\0qcom,mss"));
	dtb_prop_u64x2(&db, "reg", 0x04080000ULL, 0x10000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_end(&db); /* soc@0 */
	dtb_end(&db); /* root */
	dtb_sz = dtb_finish(&db);

	if (!uefi_fdt_parse(db.out, dtb_sz, &info) || !info.found) {
		return 1;
	}
	if (strcmp(info.soc, "sm7325") != 0 || strcmp(info.board_name, "uefi-xiaomi-poco-x5-pro-5g") != 0) {
		fprintf(stderr, "name/soc mismatch: %s / %s\n", info.board_name, info.soc);
		return 1;
	}
	if (info.cores != 8 || info.core_shift != 8 || info.small_cores != 0x0f || info.psci_hvc != 0) {
		fprintf(stderr, "cpu mismatch: cores=%d shift=%d small=%x hvc=%d\n",
		    info.cores, info.core_shift, info.small_cores, info.psci_hvc);
		return 1;
	}
	if (info.gic_dist != 0x17a00000ULL || info.gic_redist != 0x17a60000ULL ||
	    info.ufs != 0x01d84000ULL || info.ufs_irq != 265u ||
	    info.cpufreq_epss != 0x18591000ULL || info.tlmm != 0x0f100000ULL ||
	    !info.has_modem) {
		fprintf(stderr, "mmio mismatch: gic=%llx/%llx ufs=%llx irq=%u\n",
		    (unsigned long long)info.gic_dist, (unsigned long long)info.gic_redist,
		    (unsigned long long)info.ufs, info.ufs_irq);
		return 1;
	}

	info.has_charger = 1;
	uefi_fill_platform(&p, &info, 0xe1000000ULL, 1);
	if (p.io_base > 0x01d84000ULL || p.io_base + p.io_size < 0x17b60000ULL || p.ufs_irq != 265u) {
		fprintf(stderr, "io span invalid: %llx+%llx\n",
		    (unsigned long long)p.io_base, (unsigned long long)p.io_size);
		return 1;
	}
	txt_len = uefi_synthesize_board_text(board_txt, sizeof(board_txt), &info, &p);
	if (txt_len == 0 || !opencore_import_text(board_txt, txt_len, &imported)) {
		fprintf(stderr, "synthesized board text rejected by opencore_import_text\n%s\n", board_txt);
		return 1;
	}
	if (imported.platform.ufs != 0x01d84000ULL || imported.platform.ufs_irq != 265u ||
	    imported.backlight.type != DARWIN_BACKLIGHT_SOFT || imported.cpufreq.epss != 0x18591000ULL ||
	    imported.pins.tlmm != 0x0f100000ULL || (imported.features & DARWIN_HAS_BATTERY_UEFI) == 0) {
		fprintf(stderr, "imported synthesized board fields wrong\n");
		return 1;
	}
	return 0;
}

static int
scenario_qemu_fdt_and_virtio(void)
{
	static struct dtb_buf db;
	struct uefi_fdt_info info;
	struct platform p;
	uint32_t dtb_sz;

	dtb_init(&db);
	dtb_begin(&db, "");
	dtb_prop_u32(&db, "#address-cells", 2);
	dtb_prop_u32(&db, "#size-cells", 2);
	dtb_prop(&db, "compatible", "linux,dummy-virt", sizeof("linux,dummy-virt"));

	dtb_begin(&db, "psci");
	dtb_prop(&db, "compatible", "arm,psci-0.2", sizeof("arm,psci-0.2"));
	dtb_prop(&db, "method", "hvc", sizeof("hvc"));
	dtb_end(&db);

	dtb_begin(&db, "pl011@9000000");
	dtb_prop(&db, "compatible", "arm,pl011", sizeof("arm,pl011"));
	dtb_prop_u64x2(&db, "reg", 0x09000000ULL, 0x1000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "intc@8000000");
	dtb_prop(&db, "compatible", "arm,gic-v3", sizeof("arm,gic-v3"));
	dtb_prop_u64x2(&db, "reg", 0x08000000ULL, 0x10000ULL, 0x080a0000ULL, 0xf60000ULL, 2);
	dtb_end(&db);

	dtb_begin(&db, "virtio_mmio@a000000");
	dtb_prop(&db, "compatible", "virtio,mmio", sizeof("virtio,mmio"));
	dtb_prop_u64x2(&db, "reg", 0x0a000000ULL, 0x200ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "virtio_mmio@a000200");
	dtb_prop(&db, "compatible", "virtio,mmio", sizeof("virtio,mmio"));
	dtb_prop_u64x2(&db, "reg", 0x0a000200ULL, 0x200ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_end(&db);
	dtb_sz = dtb_finish(&db);

	if (!uefi_fdt_parse(db.out, dtb_sz, &info) || !info.found) {
		return 1;
	}
	if (!info.psci_hvc || info.uart != 0x09000000ULL ||
	    info.virtio_mmio != 0x0a000000ULL || info.virtio_transports != 2u) {
		return 1;
	}
	uefi_fill_platform(&p, &info, 0x40000000ULL, 0);
	return p.io_base <= 0x08000000ULL && p.io_base + p.io_size >= 0x0a010000ULL ? 0 : 1;
}

static int
scenario_malformed_fdt(void)
{
	static struct dtb_buf db;
	struct uefi_fdt_info info;
	uint32_t dtb_sz;

	if (uefi_fdt_parse(NULL, 1024, &info) || uefi_fdt_parse(db.out, 20, &info)) {
		return 1;
	}
	dtb_init(&db);
	dtb_begin(&db, "");
	dtb_prop(&db, "model", "bad", 4);
	dtb_end(&db);
	dtb_sz = dtb_finish(&db);

	/* Truncated max_bytes */
	if (uefi_fdt_parse(db.out, dtb_sz - 1, &info)) {
		return 1;
	}
	/* Bad magic */
	db.out[0] = 0x00;
	if (uefi_fdt_parse(db.out, dtb_sz, &info)) {
		return 1;
	}
	return 0;
}

static int
scenario_board_given_choose(void)
{
	static const char good_board[] =
		"darwin-board 1\n"
		"loader.name uefi-custom\n"
		"loader.io_base 0x01000000\n"
		"loader.io_size 0x20000000\n"
		"loader.gic_dist 0x17a00000\n"
		"loader.gic_redist 0x17a60000\n"
		"loader.cores 8\n"
		"loader.core_shift 8\n"
		"loader.ufs 0x01d84000\n"
		"loader.ufs_irq 265\n"
		"loader.psci_hvc 0\n"
		"loader.fb_base 0xe1000000\n";
	struct payload_info pi;

	loader_memset(&uefi_fdt, 0, sizeof(uefi_fdt));
	loader_memset(&pi, 0, sizeof(pi));
	pi.board = (const uint8_t *)good_board;
	pi.board_size = (uint32_t)sizeof(good_board) - 1u;

	platform_choose(&pi, 0xe1000000ULL);
	if (PLAT != &platform_given || strcmp(PLAT->name, "uefi-custom") != 0 || PLAT->ufs_irq != 265u) {
		return 1;
	}
	/* Mismatched FB must refuse another phone's board entry */
	platform_choose(&pi, 0x99990000ULL);
	if (PLAT == &platform_given) {
		return 1;
	}
	return 0;
}

int
main(int argc, char **argv)
{
	const struct {
		const char *name;
		int (*fn)(void);
	} list[] = {
		{ "qcom_fdt_parse", scenario_qcom_fdt_parse },
		{ "qemu_fdt_and_virtio", scenario_qemu_fdt_and_virtio },
		{ "malformed_fdt", scenario_malformed_fdt },
		{ "board_given_choose", scenario_board_given_choose },
	};
	if (argc < 2) {
		for (size_t i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
			printf("%s\n", list[i].name);
		}
		return 0;
	}
	for (size_t i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
		if (strcmp(argv[1], list[i].name) == 0) {
			return list[i].fn();
		}
	}
	return 2;
}
