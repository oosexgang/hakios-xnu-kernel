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
	uint8_t st[16384];
	uint32_t st_len;
	char strs[4096];
	uint32_t strs_len;
	uint8_t out[24576];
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
	char board_txt[8192];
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

static void
dtb_prop_u32_arr(struct dtb_buf *b, const char *name, const uint32_t *vals, uint32_t n)
{
	uint8_t buf[64];

	if (n > 16u) {
		n = 16u;
	}
	for (uint32_t i = 0; i < n; i++) {
		buf[i * 4 + 0] = (uint8_t)(vals[i] >> 24);
		buf[i * 4 + 1] = (uint8_t)(vals[i] >> 16);
		buf[i * 4 + 2] = (uint8_t)(vals[i] >> 8);
		buf[i * 4 + 3] = (uint8_t)vals[i];
	}
	dtb_prop(b, name, buf, n * 4u);
}

static int
scenario_universal_qcom_dt(void)
{
	static struct dtb_buf db;
	struct uefi_fdt_info info;
	struct platform p;
	struct darwin_board imported;
	char board_txt[8192];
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

	/* reserved-memory BEFORE soc@0 to exercise 2-pass phandle resolution */
	dtb_begin(&db, "reserved-memory");
	dtb_prop_u32(&db, "#address-cells", 2);
	dtb_prop_u32(&db, "#size-cells", 2);

	dtb_begin(&db, "cmd-db@80860000");
	dtb_prop(&db, "compatible", "qcom,cmd-db", sizeof("qcom,cmd-db"));
	dtb_prop_u64x2(&db, "reg", 0x80860000ULL, 0x20000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "smem@80900000");
	dtb_prop(&db, "compatible", "qcom,smem", sizeof("qcom,smem"));
	dtb_prop_u64x2(&db, "reg", 0x80900000ULL, 0x200000ULL, 0, 0, 1);
	{
		uint32_t hwl[2] = { 0x11u, 3u };
		dtb_prop_u32_arr(&db, "hwlocks", hwl, 2);
	}
	dtb_end(&db);

	dtb_begin(&db, "adsp@86700000");
	dtb_prop_u64x2(&db, "reg", 0x86700000ULL, 0x4000000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "ipa_fw@8b700000");
	dtb_prop_u64x2(&db, "reg", 0x8b700000ULL, 0x10000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "ipa_gsi@8b710000");
	dtb_prop_u64x2(&db, "reg", 0x8b710000ULL, 0xa000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "mpss@8b800000");
	dtb_prop_u64x2(&db, "reg", 0x8b800000ULL, 0xf600000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "wlan@9ae00000");
	dtb_prop_u64x2(&db, "reg", 0x9ae00000ULL, 0x1900000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "rmtfs@9c700000");
	dtb_prop_u64x2(&db, "reg", 0x9c700000ULL, 0x200000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "cont_splash_region@e1000000");
	dtb_prop_u64x2(&db, "reg", 0xe1000000ULL, 0x2300000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_end(&db); /* reserved-memory */

	dtb_begin(&db, "soc@0");
	dtb_prop_u32(&db, "#address-cells", 2);
	dtb_prop_u32(&db, "#size-cells", 2);

	dtb_begin(&db, "clock-controller@100000");
	dtb_prop(&db, "compatible", "qcom,sm7325-gcc", sizeof("qcom,sm7325-gcc"));
	dtb_prop_u64x2(&db, "reg", 0x00100000ULL, 0x1f0000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "ipcc@408000");
	dtb_prop(&db, "compatible", "qcom,ipcc", sizeof("qcom,ipcc"));
	dtb_prop_u64x2(&db, "reg", 0x00408000ULL, 0x1000ULL, 0, 0, 1);
	{
		uint32_t irq[3] = { 0u, 229u, 4u };
		dtb_prop_u32_arr(&db, "interrupts", irq, 3);
	}
	dtb_end(&db);

	dtb_begin(&db, "qfprom@780000");
	dtb_prop(&db, "compatible", "qcom,qfprom", sizeof("qcom,qfprom"));
	dtb_prop_u64x2(&db, "reg", 0x00780000ULL, 0x1000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "ufshc@1d84000");
	dtb_prop(&db, "compatible", "qcom,ufshc", sizeof("qcom,ufshc"));
	dtb_prop_u64x2(&db, "reg", 0x01d84000ULL, 0x3000ULL, 0, 0, 1);
	{
		uint32_t irq[3] = { 0u, 265u, 4u };
		dtb_prop_u32_arr(&db, "interrupts", irq, 3);
	}
	dtb_end(&db);

	dtb_begin(&db, "ipa@1e40000");
	dtb_prop(&db, "compatible", "qcom,sc7280-ipa", sizeof("qcom,sc7280-ipa"));
	{
		uint32_t regs[12] = { 0, 0x01e40000u, 0, 0x8000u, 0, 0x01e50000u, 0, 0x4000u, 0, 0x01e04000u, 0, 0xc000u };
		dtb_prop_u32_arr(&db, "reg", regs, 12);
	}
	dtb_prop(&db, "reg-names", "ipa-reg\0ipa-shared\0gsi", sizeof("ipa-reg\0ipa-shared\0gsi"));
	{
		uint32_t ioms[6] = { 0x10u, 0x480u, 0u, 0x10u, 0x482u, 0u };
		dtb_prop_u32_arr(&db, "iommus", ioms, 6);
	}
	dtb_prop(&db, "firmware-name", "qcom/sm7325/yupik_ipa_fws.mdt", sizeof("qcom/sm7325/yupik_ipa_fws.mdt"));
	dtb_end(&db);

	dtb_begin(&db, "mutex@1f40000");
	dtb_prop(&db, "compatible", "qcom,tcsr-mutex", sizeof("qcom,tcsr-mutex"));
	dtb_prop_u32(&db, "phandle", 0x11u);
	dtb_prop_u64x2(&db, "reg", 0x01f40000ULL, 0x40000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "gpu@3d00000");
	dtb_prop(&db, "compatible", "qcom,kgsl-3d0", sizeof("qcom,kgsl-3d0"));
	{
		uint32_t regs[12] = { 0, 0x03d00000u, 0, 0x40000u, 0, 0x03d9e000u, 0, 0x2000u, 0, 0x03de0000u, 0, 0x8000u };
		dtb_prop_u32_arr(&db, "reg", regs, 12);
	}
	dtb_prop(&db, "reg-names", "kgsl_3d0_reg_memory\0cx-misc\0rscc", sizeof("kgsl_3d0_reg_memory\0cx-misc\0rscc"));
	dtb_end(&db);

	dtb_begin(&db, "gmu@3d6a000");
	dtb_prop(&db, "compatible", "qcom,kgsl-gmu", sizeof("qcom,kgsl-gmu"));
	dtb_prop_u64x2(&db, "reg", 0x03d6a000ULL, 0x10000ULL, 0x0b290000ULL, 0x1000ULL, 2);
	dtb_prop(&db, "reg-names", "kgsl_gmu_reg\0kgsl_gmu_pdc_cfg", sizeof("kgsl_gmu_reg\0kgsl_gmu_pdc_cfg"));
	dtb_end(&db);

	dtb_begin(&db, "clock-controller@3d90000");
	dtb_prop(&db, "compatible", "qcom,sm7325-gpucc", sizeof("qcom,sm7325-gpucc"));
	dtb_prop_u64x2(&db, "reg", 0x03d90000ULL, 0x9000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "iommu@3da0000");
	dtb_prop(&db, "compatible", "qcom,kgsl-smmu-v2", sizeof("qcom,kgsl-smmu-v2"));
	dtb_prop_u64x2(&db, "reg", 0x03da0000ULL, 0x10000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "remoteproc@4080000");
	dtb_prop(&db, "compatible", "qcom,sm7325-mpss-pas\0qcom,mss", sizeof("qcom,sm7325-mpss-pas\0qcom,mss"));
	dtb_prop_u64x2(&db, "reg", 0x04080000ULL, 0x10000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "clock-controller@af00000");
	dtb_prop(&db, "compatible", "qcom,sm7325-dispcc", sizeof("qcom,sm7325-dispcc"));
	dtb_prop_u64x2(&db, "reg", 0x0af00000ULL, 0x10000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "tsens@c263000");
	dtb_prop(&db, "compatible", "qcom,tsens", sizeof("qcom,tsens"));
	dtb_prop_u64x2(&db, "reg", 0x0c263000ULL, 0x1000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "power-controller@c300000");
	dtb_prop(&db, "compatible", "qcom,qmp-mbox", sizeof("qcom,qmp-mbox"));
	dtb_prop_u64x2(&db, "reg", 0x0c300000ULL, 0x1000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "spmi@c440000");
	dtb_prop(&db, "compatible", "qcom,spmi-pmic-arb", sizeof("qcom,spmi-pmic-arb"));
	{
		uint32_t regs[16] = {
			0, 0x0c440000u, 0, 0x1000u,
			0, 0x0c40a000u, 0, 0x2000u,
			0, 0x0e600000u, 0, 0x100000u,
			0, 0x0c600000u, 0, 0x100000u,
		};
		dtb_prop_u32_arr(&db, "reg", regs, 16);
	}
	dtb_prop(&db, "reg-names", "core\0cnfg\0obsrvr\0chnls", sizeof("core\0cnfg\0obsrvr\0chnls"));
	dtb_prop_u32(&db, "qcom,ee", 0u);
	dtb_end(&db);

	dtb_begin(&db, "pinctrl@f100000");
	dtb_prop(&db, "compatible", "qcom,sm7325-tlmm", sizeof("qcom,sm7325-tlmm"));
	dtb_prop_u32(&db, "phandle", 0x12u);
	dtb_prop_u64x2(&db, "reg", 0x0f100000ULL, 0x1000000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "sram@14680000");
	dtb_prop(&db, "compatible", "qcom,imem\0syscon", sizeof("qcom,imem\0syscon"));
	dtb_prop_u64x2(&db, "reg", 0x14680000ULL, 0x3f000ULL, 0, 0, 1);
	dtb_begin(&db, "ipa-sram@28000");
	dtb_prop_u64x2(&db, "reg", 0x28000ULL, 0x2000ULL, 0, 0, 1);
	dtb_end(&db);
	dtb_end(&db);

	dtb_begin(&db, "iommu@15000000");
	dtb_prop(&db, "compatible", "qcom,smmu-500\0arm,mmu-500", sizeof("qcom,smmu-500\0arm,mmu-500"));
	dtb_prop_u32(&db, "phandle", 0x10u);
	dtb_prop_u64x2(&db, "reg", 0x15000000ULL, 0x100000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "remoteproc@17300000");
	dtb_prop(&db, "compatible", "qcom,sm7325-adsp-pas\0qcom,lpass-pas", sizeof("qcom,sm7325-adsp-pas\0qcom,lpass-pas"));
	dtb_prop_u64x2(&db, "reg", 0x17300000ULL, 0x10000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "fastrpc-sensors");
	dtb_prop(&db, "compatible", "qcom,fastrpc", sizeof("qcom,fastrpc"));
	{
		uint32_t ioms[3] = { 0x10u, 0x1803u, 0u };
		dtb_prop_u32_arr(&db, "iommus", ioms, 3);
	}
	dtb_end(&db);

	dtb_begin(&db, "remoteproc@8a00000");
	dtb_prop(&db, "compatible", "qcom,sm7325-wpss-pas", sizeof("qcom,sm7325-wpss-pas"));
	{
		uint32_t ioms[3] = { 0x10u, 0x1c00u, 1u };
		dtb_prop_u32_arr(&db, "iommus", ioms, 3);
	}
	{
		uint32_t gp[3] = { 0x12u, 84u, 0u };
		dtb_prop_u32_arr(&db, "enable-gpios", gp, 3);
	}
	dtb_end(&db);

	dtb_begin(&db, "interrupt-controller@17a00000");
	dtb_prop(&db, "compatible", "arm,gic-v3", sizeof("arm,gic-v3"));
	dtb_prop_u64x2(&db, "reg", 0x17a00000ULL, 0x10000ULL, 0x17a60000ULL, 0x100000ULL, 2);
	dtb_end(&db);

	dtb_begin(&db, "rsc@18220000");
	dtb_prop(&db, "compatible", "qcom,rpmh-rsc", sizeof("qcom,rpmh-rsc"));
	dtb_prop_u64x2(&db, "reg", 0x18220000ULL, 0x10000ULL, 0, 0, 1);
	dtb_prop(&db, "reg-names", "drv-2", sizeof("drv-2"));
	dtb_prop_u32(&db, "qcom,tcs-offset", 0xd00u);
	dtb_end(&db);

	dtb_begin(&db, "cpufreq@18591000");
	dtb_prop(&db, "compatible", "qcom,cpufreq-hw", sizeof("qcom,cpufreq-hw"));
	dtb_prop_u64x2(&db, "reg", 0x18591000ULL, 0x3000ULL, 0, 0, 1);
	dtb_end(&db);

	dtb_begin(&db, "i2c-imu");
	dtb_prop(&db, "compatible", "i2c-gpio", sizeof("i2c-gpio"));
	dtb_prop_u32(&db, "#address-cells", 1);
	dtb_prop_u32(&db, "#size-cells", 0);
	{
		uint32_t gp[6] = { 0x12u, 22u, 0u, 0x12u, 23u, 0u };
		dtb_prop_u32_arr(&db, "gpios", gp, 6);
	}
	dtb_begin(&db, "lsm6dso@6a");
	dtb_prop(&db, "compatible", "st,lsm6dso", sizeof("st,lsm6dso"));
	dtb_prop_u32(&db, "reg", 0x6au);
	dtb_end(&db);
	dtb_end(&db);

	dtb_end(&db); /* soc@0 */
	dtb_end(&db); /* root */
	dtb_sz = dtb_finish(&db);

	if (!uefi_fdt_parse(db.out, dtb_sz, &info) || !info.found) {
		fprintf(stderr, "universal parse failed\n");
		return 1;
	}
	uefi_fill_platform(&p, &info, 0xe1000000ULL, 1);
	txt_len = uefi_synthesize_board_text(board_txt, sizeof(board_txt), &info, &p);
	if (txt_len == 0 || !opencore_import_text(board_txt, txt_len, &imported)) {
		fprintf(stderr, "universal opencore_import_text rejected:\n%s\n", board_txt);
		return 1;
	}
	if ((imported.features & (DARWIN_HAS_MODEM_SM7325 | DARWIN_HAS_WIFI_WCN6750 |
	    DARWIN_HAS_ADSP | DARWIN_HAS_DDR_RPMH | DARWIN_HAS_IMU_LSM6DSO)) !=
	    (DARWIN_HAS_MODEM_SM7325 | DARWIN_HAS_WIFI_WCN6750 | DARWIN_HAS_ADSP |
	     DARWIN_HAS_DDR_RPMH | DARWIN_HAS_IMU_LSM6DSO)) {
		fprintf(stderr, "missing auto features: 0x%x\n", imported.features);
		return 1;
	}
	if (imported.modem.memory != 0x8b800000u || imported.modem.ipa_memory != 0x8b710000u ||
	    imported.modem.buffer != 0x9c700000u ||
	    strcmp(imported.modem.ipa_firmware, "yupik_ipa_fws") != 0 ||
	    imported.ipa.imem != 0x146a8000u || imported.ipc.smem_lock != 0x01f43000u ||
	    imported.smmu.ipa_stream[0] != 0x480u || imported.smmu.ipa_uc_stream[0] != 0x482u ||
	    imported.smmu.wifi_stream[0] != 0x1c00u || imported.smmu.wifi_stream[1] != 1u ||
	    imported.smmu.sensors_stream[0] != 0x1803u || imported.wifi.pin[0] != 84 ||
	    imported.wifi.pin[1] != -1 || imported.clocks.gcc != 0x00100000u ||
	    imported.clocks.dispcc != 0x0af00000u || imported.spmi.core != 0x0c440000u ||
	    imported.spmi.cnfg != 0x0c40a000u || imported.spmi.observer != 0x0e600000u ||
	    imported.spmi.channels != 0x0c600000u || imported.adreno.gpu != 0x03d00000u ||
	    imported.adreno.gmu != 0x03d6a000u || imported.adreno.gpucc != 0x03d90000u ||
	    imported.adreno.smmu != 0x03da0000u || imported.adreno.pdc != 0x0b290000u ||
	    imported.adreno.qfprom != 0x00780000u || imported.thermal.tsens[0] != 0x0c263000u ||
	    imported.display.flip_region != 0x2300000u ||
	    imported.imu.sda != 22 || imported.imu.scl != 23 || imported.imu.address != 0x6a) {
		fprintf(stderr, "imported universal fields mismatch\n%s\n", board_txt);
		return 1;
	}
	return 0;
}

static int
scenario_partial_dt_safe(void)
{
	static struct dtb_buf db;
	struct uefi_fdt_info info;
	struct platform p;
	struct darwin_board imported;
	char board_txt[8192];
	uint32_t dtb_sz, txt_len;

	dtb_init(&db);
	dtb_begin(&db, "");
	dtb_prop_u32(&db, "#address-cells", 2);
	dtb_prop_u32(&db, "#size-cells", 2);
	dtb_begin(&db, "reserved-memory");
	dtb_prop_u32(&db, "#address-cells", 2);
	dtb_prop_u32(&db, "#size-cells", 2);
	dtb_begin(&db, "mpss@8b800000");
	dtb_prop_u64x2(&db, "reg", 0x8b800000ULL, 0xf600000ULL, 0, 0, 1);
	dtb_end(&db);
	dtb_end(&db);
	dtb_begin(&db, "interrupt-controller@17a00000");
	dtb_prop(&db, "compatible", "arm,gic-v3", sizeof("arm,gic-v3"));
	dtb_prop_u64x2(&db, "reg", 0x17a00000ULL, 0x10000ULL, 0x17a60000ULL, 0x100000ULL, 2);
	dtb_end(&db);
	dtb_end(&db);
	dtb_sz = dtb_finish(&db);

	if (!uefi_fdt_parse(db.out, dtb_sz, &info)) {
		return 1;
	}
	uefi_fill_platform(&p, &info, 0xe1000000ULL, 0);
	txt_len = uefi_synthesize_board_text(board_txt, sizeof(board_txt), &info, &p);
	if (txt_len == 0 || !opencore_import_text(board_txt, txt_len, &imported)) {
		return 1;
	}
	if ((imported.features & (DARWIN_HAS_MODEM_SM7325 | DARWIN_HAS_WIFI_WCN6750 | DARWIN_HAS_ADSP)) != 0) {
		fprintf(stderr, "partial DTB falsely enabled device features: 0x%x\n", imported.features);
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

static void
dtb_prop_str(struct dtb_buf *b, const char *name, const char *s)
{
	dtb_prop(b, name, s, (uint32_t)strlen(s) + 1);
}

static void
dt_be32_w(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static uint8_t *
dt_push_u32s(uint8_t *p, const uint32_t *vals, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		dt_be32_w(p + i * 4, vals[i]);
	}
	return p;
}

/* what the touch screen's node of the phone below says it is (scenario_touch_makers) */
static const char *touch_compatible = "focaltech,ft3658u";
static int touch_compatible_only;
static uint32_t touch_features;

static int
scenario_universal_subsystems(void)
{
	static struct dtb_buf db;
	struct uefi_fdt_info info;
	struct platform p;
	static char board_txt[16384];
	static struct darwin_board imported;
	uint32_t dtb_sz, txt_len;
	uint8_t buf16[16], buf32[32];

	/* 1. SPMI v7 + PMIC PON/RTC/Torch + SCMI + Adreno A660 + GENI SPI FTS Touch + Backlight */
	dtb_init(&db);
	dtb_begin(&db, "");
	dtb_prop_str(&db, "model", "Universal Test Phone");
	dtb_prop(&db, "compatible", "vendor,univ\0qcom,sm7325", sizeof("vendor,univ\0qcom,sm7325"));
	dtb_prop_u32(&db, "#address-cells", 2);
	dtb_prop_u32(&db, "#size-cells", 2);

	dtb_begin(&db, "psci");
	dtb_prop_str(&db, "compatible", "arm,psci-1.0");
	dtb_prop_str(&db, "method", "smc");
	dtb_end(&db);

	dtb_begin(&db, "cpus");
	dtb_prop_u32(&db, "#address-cells", 1);
	dtb_prop_u32(&db, "#size-cells", 0);
	for (uint32_t c = 0; c < 8; c++) {
		char nm[16];
		snprintf(nm, sizeof(nm), "cpu@%u", c);
		dtb_begin(&db, nm);
		dtb_prop_str(&db, "device_type", "cpu");
		dtb_prop_str(&db, "compatible", c < 4 ? "arm,cortex-a55" : "arm,cortex-a78");
		dtb_prop_u32(&db, "reg", c << 8);
		dtb_end(&db);
	}
	dtb_end(&db);

	/* reserved-memory (cmd-db + splash) */
	dtb_begin(&db, "reserved-memory");
	dtb_prop_u32(&db, "#address-cells", 2);
	dtb_prop_u32(&db, "#size-cells", 2);
	dtb_begin(&db, "gpu_micro_code_region@8b51a000");
	dtb_prop_u32(&db, "phandle", 77);
	{
		uint32_t r[4] = { 0, 0x8b51a000u, 0, 0x2000u };
		dtb_prop(&db, "reg", dt_push_u32s(buf16, r, 4), sizeof(buf16));
	}
	dtb_end(&db);
	dtb_begin(&db, "cmd-db@85fe0000");
	dtb_prop_str(&db, "compatible", "qcom,cmd-db");
	{
		uint32_t r[4] = { 0, 0x85fe0000u, 0, 0x20000u };
		dtb_prop(&db, "reg", dt_push_u32s(buf16, r, 4), sizeof(buf16));
	}
	dtb_end(&db);
	dtb_end(&db);

	/* gpio-keys referencing SPMI PMIC GPIO */
	dtb_begin(&db, "gpio-keys");
	dtb_prop_str(&db, "compatible", "gpio-keys");
	dtb_begin(&db, "vol_up");
	dtb_prop_u32(&db, "linux,code", 115);
	{
		uint32_t g[3] = { 15, 6, 1 };
		dtb_prop(&db, "gpios", dt_push_u32s(buf16, g, 3), 12);
	}
	dtb_end(&db);
	dtb_end(&db);

	dtb_begin(&db, "soc@0");
	dtb_prop_u32(&db, "#address-cells", 2);
	dtb_prop_u32(&db, "#size-cells", 2);

	/* GICv3 */
	dtb_begin(&db, "interrupt-controller@17a00000");
	dtb_prop_str(&db, "compatible", "arm,gic-v3");
	{
		uint32_t r[8] = { 0, 0x17a00000u, 0, 0x10000u, 0, 0x17a60000u, 0, 0x100000u };
		dtb_prop(&db, "reg", dt_push_u32s(buf32, r, 8), sizeof(buf32));
	}
	dtb_end(&db);

	/* UFSHC */
	dtb_begin(&db, "ufshc@1d84000");
	dtb_prop_str(&db, "compatible", "qcom,ufshc");
	{
		uint32_t r[4] = { 0, 0x01d84000u, 0, 0x3000u };
		dtb_prop(&db, "reg", dt_push_u32s(buf16, r, 4), sizeof(buf16));
	}
	dtb_prop_str(&db, "reg-names", "std");
	dtb_end(&db);

	/* TLMM */
	dtb_begin(&db, "pinctrl@f100000");
	dtb_prop_u32(&db, "phandle", 10);
	dtb_prop_str(&db, "compatible", "qcom,sc7280-pinctrl");
	{
		uint32_t r[4] = { 0, 0x0f000000u, 0, 0x01000000u };
		dtb_prop(&db, "reg", dt_push_u32s(buf16, r, 4), sizeof(buf16));
	}
	dtb_begin(&db, "ts-pins");
	dtb_prop_u32(&db, "phandle", 11);
	dtb_prop(&db, "pins", "gpio20\0gpio21\0gpio22\0gpio23", 28);
	dtb_end(&db);
	dtb_end(&db);

	/* GCC */
	dtb_begin(&db, "clock-controller@100000");
	dtb_prop_str(&db, "compatible", "qcom,gcc-sc7280");
	{
		uint32_t r[4] = { 0, 0x00100000u, 0, 0x1f0000u };
		dtb_prop(&db, "reg", dt_push_u32s(buf16, r, 4), sizeof(buf16));
	}
	dtb_end(&db);

	/* SPMI v7 with 2 buses; PMK8350/PM8350 on bus 1, PON/RTC/Torch */
	dtb_begin(&db, "spmi@c42d000");
	dtb_prop_str(&db, "compatible", "qcom,spmi-pmic-arb");
	{
		uint32_t r[16] = {
			0, 0x0c42d000u, 0, 0x4000u,
			0, 0x0c500000u, 0, 0x800000u,
			0, 0x0c440000u, 0, 0x10000u,
			0, 0x0cc00000u, 0, 0x200000u,
		};
		uint8_t b64[64];
		dtb_prop(&db, "reg", dt_push_u32s(b64, r, 16), sizeof(b64));
	}
	dtb_prop(&db, "reg-names", "cnfg\0core\0obsrvr\0chnls", sizeof("cnfg\0core\0obsrvr\0chnls"));
	dtb_prop_u32(&db, "#address-cells", 2);
	dtb_prop_u32(&db, "#size-cells", 0);
	dtb_prop_u32(&db, "qcom,ee", 0);
	dtb_begin(&db, "pmic@0");
	{
		uint32_t r[2] = { 0x0, 0 };
		dtb_prop(&db, "reg", dt_push_u32s(buf16, r, 2), 8);
	}
	dtb_begin(&db, "pon_hlos@1300");
	dtb_prop_str(&db, "compatible", "qcom,pm8998-pon");
	dtb_prop_u32(&db, "reg", 0x1300);
	dtb_begin(&db, "pwrkey");
	dtb_prop_str(&db, "compatible", "qcom,pmk8350-pwrkey");
	dtb_end(&db);
	dtb_begin(&db, "resin");
	dtb_prop_str(&db, "compatible", "qcom,pmk8350-resin");
	dtb_end(&db);
	dtb_end(&db);
	dtb_begin(&db, "rtc@6100");
	dtb_prop_str(&db, "compatible", "qcom,pmk8350-rtc");
	dtb_prop_u32(&db, "reg", 0x6100);
	dtb_end(&db);
	dtb_begin(&db, "gpio@8800");
	dtb_prop_u32(&db, "phandle", 15);
	dtb_prop_str(&db, "compatible", "qcom,pm8350-gpio");
	dtb_prop_u32(&db, "reg", 0x8800);
	dtb_end(&db);
	dtb_end(&db);
	dtb_begin(&db, "pmic@2");
	{
		uint32_t r[2] = { 0x2, 0 };
		dtb_prop(&db, "reg", dt_push_u32s(buf16, r, 2), 8);
	}
	dtb_begin(&db, "flash@ee00");
	dtb_prop_str(&db, "compatible", "qcom,pm8350c-flash-led");
	dtb_prop_u32(&db, "reg", 0xee00);
	dtb_end(&db);
	dtb_begin(&db, "temp-alarm@a00");
	dtb_prop_str(&db, "compatible", "qcom,spmi-temp-alarm");
	dtb_prop_u32(&db, "reg", 0x0a00);
	dtb_end(&db);
	dtb_end(&db);
	dtb_end(&db);

	/* RPMh + regulator qcom,resource-name */
	dtb_begin(&db, "rpmh-rsc@18200000");
	dtb_prop_str(&db, "compatible", "qcom,rpmh-rsc");
	dtb_prop_str(&db, "reg-names", "drv-2");
	{
		uint32_t r[4] = { 0, 0x18200000u, 0, 0x10000u };
		dtb_prop(&db, "reg", dt_push_u32s(buf16, r, 4), sizeof(buf16));
	}
	dtb_begin(&db, "regulators-0");
	dtb_begin(&db, "ldo1");
	dtb_prop_u32(&db, "phandle", 12);
	dtb_prop_str(&db, "qcom,resource-name", "ldob1");
	dtb_end(&db);
	dtb_end(&db);
	dtb_end(&db);

	/* APCS mailbox + QFPROM */
	dtb_begin(&db, "mailbox@18280000");
	dtb_prop_u32(&db, "phandle", 21);
	dtb_prop_str(&db, "compatible", "qcom,sc7280-apss-shared");
	{
		uint32_t r[4] = { 0, 0x18280000u, 0, 0x1000u };
		dtb_prop(&db, "reg", dt_push_u32s(buf16, r, 4), sizeof(buf16));
	}
	dtb_end(&db);
	dtb_begin(&db, "qfprom@780000");
	dtb_prop_str(&db, "compatible", "qcom,qfprom");
	{
		uint32_t r[4] = { 0, 0x00780000u, 0, 0x7000u };
		dtb_prop(&db, "reg", dt_push_u32s(buf16, r, 4), sizeof(buf16));
	}
	dtb_end(&db);

	/* GENI SPI Touch FTS via parent pinctrl-0 + child spi-max-frequency + interrupts-extended */
	dtb_begin(&db, "spi@988000");
	dtb_prop_str(&db, "compatible", "qcom,geni-spi");
	dtb_prop_u32(&db, "pinctrl-0", 11);
	{
		uint32_t r[4] = { 0, 0x00988000u, 0, 0x4000u };
		dtb_prop(&db, "reg", dt_push_u32s(buf16, r, 4), sizeof(buf16));
	}
	dtb_begin(&db, "touch@0");
	dtb_prop_str(&db, "compatible", touch_compatible);
	dtb_prop_u32(&db, "spi-max-frequency", 9600000);
	{
		uint32_t r[3] = { 10, 30, 1 };
		dtb_prop(&db, "reset-gpios", dt_push_u32s(buf16, r, 3), 12);
		r[0] = 10; r[1] = 31; r[2] = 2;
		dtb_prop(&db, "interrupts-extended", dt_push_u32s(buf16, r, 3), 12);
	}
	dtb_prop_u32(&db, "touchscreen-size-x", 1080);
	dtb_prop_u32(&db, "touchscreen-size-y", 2400);
	dtb_prop_u32(&db, "vdd-io-supply", 12);
	dtb_end(&db);
	dtb_end(&db);

	/* Adreno A660 family + GMU + GPUCC + KGSL SMMU */
	dtb_begin(&db, "clock-controller@3d90000");
	dtb_prop_str(&db, "compatible", "qcom,yupik-gpucc");
	{
		uint32_t r[4] = { 0, 0x03d90000u, 0, 0x9000u };
		dtb_prop(&db, "reg", dt_push_u32s(buf16, r, 4), sizeof(buf16));
	}
	dtb_end(&db);
	dtb_begin(&db, "gmu@3d6a000");
	dtb_prop_str(&db, "compatible", "qcom,adreno-gmu-643.0");
	dtb_prop(&db, "reg-names", "kgsl_gmu_reg\0kgsl_gmu_pdc_cfg", sizeof("kgsl_gmu_reg\0kgsl_gmu_pdc_cfg"));
	{
		uint32_t r[8] = { 0, 0x03d6a000u, 0, 0x35000u, 0, 0x03d8b000u, 0, 0x1000u };
		dtb_prop(&db, "reg", dt_push_u32s(buf32, r, 8), sizeof(buf32));
	}
	dtb_end(&db);
	dtb_begin(&db, "iommu@3da0000");
	dtb_prop_str(&db, "compatible", "qcom,kgsl-smmu-v2");
	{
		uint32_t r[4] = { 0, 0x03da0000u, 0, 0x10000u };
		dtb_prop(&db, "reg", dt_push_u32s(buf16, r, 4), sizeof(buf16));
	}
	dtb_end(&db);
	dtb_begin(&db, "gpu@3d00000");
	dtb_prop_str(&db, "compatible", "qcom,adreno-643.0");
	dtb_prop(&db, "reg-names", "kgsl_3d0_reg_memory\0cx_misc\0rscc", sizeof("kgsl_3d0_reg_memory\0cx_misc\0rscc"));
	{
		uint32_t r[12] = { 0, 0x03d00000u, 0, 0x40000u, 0, 0x03db0000u, 0, 0x1000u, 0, 0x03d8c000u, 0, 0x1000u };
		uint8_t b48[48];
		dtb_prop(&db, "reg", dt_push_u32s(b48, r, 12), sizeof(b48));
	}
	dtb_begin(&db, "zap-shader");
	dtb_prop_u32(&db, "memory-region", 77);
	dtb_end(&db);
	dtb_end(&db);

	/* arm,scmi shmem + mailbox */
	dtb_begin(&db, "sram@10000000");
	dtb_prop_str(&db, "compatible", "mmio-sram");
	dtb_begin(&db, "scmi-buf@0");
	dtb_prop_u32(&db, "phandle", 20);
	{
		uint32_t r[4] = { 0, 0x10001000u, 0, 0x1000u };
		dtb_prop(&db, "reg", dt_push_u32s(buf16, r, 4), sizeof(buf16));
	}
	dtb_end(&db);
	dtb_end(&db);
	dtb_begin(&db, "scmi");
	dtb_prop_str(&db, "compatible", "arm,scmi");
	dtb_prop_u32(&db, "shmem", 20);
	{
		uint32_t m[2] = { 21, 16 };
		dtb_prop(&db, "mboxes", dt_push_u32s(buf16, m, 2), 8);
	}
	dtb_end(&db);

	/* Backlight DSI */
	dtb_begin(&db, "dsi@ae94000");
	dtb_prop_str(&db, "compatible", "qcom,mdss-dsi-ctrl");
	{
		uint32_t r[4] = { 0, 0x0ae94000u, 0, 0x400u };
		dtb_prop(&db, "reg", dt_push_u32s(buf16, r, 4), sizeof(buf16));
	}
	dtb_begin(&db, "panel@0");
	dtb_prop_str(&db, "qcom,mdss-dsi-panel-type", "dsi_cmd_mode");
	dtb_prop_str(&db, "qcom,mdss-dsi-bl-pmic-control-type", "bl_ctrl_dcs");
	dtb_prop_u32(&db, "qcom,mdss-dsi-bl-min-level", 10);
	dtb_prop_u32(&db, "qcom,mdss-dsi-bl-max-level", 2047);
	dtb_end(&db);
	dtb_end(&db);

	dtb_end(&db); /* soc@0 */
	dtb_end(&db); /* root */
	dtb_sz = dtb_finish(&db);

	if (!uefi_fdt_parse(db.out, dtb_sz, &info)) {
		fprintf(stderr, "scenario_universal_subsystems: parse failed\n");
		return 1;
	}
	uefi_fill_platform(&p, &info, 0xe1000000ULL, 1);
	txt_len = uefi_synthesize_board_text(board_txt, sizeof(board_txt), &info, &p);
	if (txt_len == 0 || !opencore_import_text(board_txt, txt_len, &imported)) {
		fprintf(stderr, "scenario_universal_subsystems: import failed\n");
		return 1;
	}
	if (touch_compatible_only) {
		touch_features = imported.features & (DARWIN_HAS_TOUCH_FT3658U | DARWIN_HAS_TOUCH_GOODIX | DARWIN_HAS_TOUCH_SPI |
		    DARWIN_HAS_TOUCH_SYNAPTICS);
		return 0;
	}
	if (!(imported.features & DARWIN_HAS_TOUCH_FT3658U) ||
	    !(imported.features & DARWIN_HAS_GPU_A660) ||
	    !(imported.features & DARWIN_HAS_CPUFREQ_SCMI) ||
	    !(imported.features & DARWIN_HAS_BUTTONS_PMIC) ||
	    imported.backlight.type != 1 || imported.backlight.raw_min != 10 || imported.backlight.raw_max != 2047) {
		fprintf(stderr, "scenario_universal_subsystems: missing features: 0x%llx bl=(%u,%u,%u) "
		    "gpu=(auto=%d %llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx) touch=%d spmi=%d pon=%#x vol=%#x\n",
		    (unsigned long long)imported.features, imported.backlight.type,
		    imported.backlight.raw_min, imported.backlight.raw_max, info.gpu_auto,
		    (unsigned long long)info.adreno_gpu, (unsigned long long)info.adreno_gmu,
		    (unsigned long long)info.adreno_gpucc, (unsigned long long)info.adreno_cx_misc,
		    (unsigned long long)info.adreno_rscc, (unsigned long long)info.adreno_smmu,
		    (unsigned long long)info.adreno_pdc, (unsigned long long)info.adreno_qfprom,
		    info.touch_kind, info.has_spmi, info.buttons_pon, info.buttons_vol_up);
		return 1;
	}
	if (imported.gpu.zap_memory != 0x8b51a000u) {
		fprintf(stderr, "scenario_universal_subsystems: the zap shader's memory is %#x\n", imported.gpu.zap_memory);
		return 1;
	}
	if (imported.touch.serial_engine != 0x00988000u ||
	    imported.touch.data_in != 20 || imported.touch.reset != 30 || imported.touch.interrupt != 31 ||
	    strcmp(imported.touch.io_supply, "ldob1") != 0) {
		fprintf(stderr, "scenario_universal_subsystems: touch mismatch\n");
		return 1;
	}
	if (imported.scmi_perf.shmem != 0x10001000u || imported.buttons.pon != 0x0013u ||
	    imported.rtc.peripheral != 0x0061u || imported.torch.flash != 0x02eeu) {
		fprintf(stderr, "scenario_universal_subsystems: pmic/scmi mismatch (scmi=%#llx pon=%#x rtc=%#x torch=%#x)\n",
		    (unsigned long long)imported.scmi_perf.shmem, imported.buttons.pon,
		    imported.rtc.peripheral, imported.torch.flash);
		return 1;
	}
	return 0;
}

/* Which driver begins with the touch screen, by what its node says: the one that knows that maker's chip. */
static int
scenario_touch_makers(void)
{
	static const struct {
		const char *compatible;
		uint32_t feature;
	} makers[] = {
		{ "goodix,gt9916S", DARWIN_HAS_TOUCH_GOODIX },
		{ "focaltech,ft3658u", DARWIN_HAS_TOUCH_FT3658U },
		{ "xiaomi,m20-spi", DARWIN_HAS_TOUCH_GOODIX },          /* either of two makers, both of that one driver */
		{ "novatek,NVT-ts-spi", DARWIN_HAS_TOUCH_SPI },
		{ "synaptics,tcm-spi", DARWIN_HAS_TOUCH_SYNAPTICS },
	};
	int failed = 0;

	touch_compatible_only = 1;
	for (unsigned i = 0; i < sizeof(makers) / sizeof(makers[0]); i++) {
		touch_compatible = makers[i].compatible;
		touch_features = 0;
		if (scenario_universal_subsystems() != 0 || touch_features != makers[i].feature) {
			fprintf(stderr, "scenario_touch_makers: %s: features %#x, not %#x\n", makers[i].compatible, touch_features,
			    makers[i].feature);
			failed = 1;
		}
	}
	return failed;
}

/*
 * Phones that are not the one this was written on: what is read is what their trees say, and what is not said is not made up. The
 * numbers are those of Linux's trees of these chips (sm8350.dtsi, sdm845.dtsi, sm6350.dtsi, kodiak.dtsi).
 */
static int
scenario_other_chips(void)
{
	static const struct {
		const char *soc, *gcc, *gpu;            /* the root's name of the chip, its clock controller's, its GPU's */
		uint32_t chipid;                        /* qcom,chipid; 0: not in the tree */
		uint32_t zap;                           /* the zap shader's memory; 0: not in the tree */
		int zap_linked;                         /* the GPU's node points at it, and its name says nothing */
		const char *freq;
		const char *radio;
		uint32_t fuse, first_bit;               /* gpu-speed-bin */
		uint32_t want_chip, want_zap, want_fuse;
		int want_osm, want_bluetooth, want_gpu;
		uint32_t rails;                         /* how many of the radio's six supplies the tree names */
	} phones[] = {
		{ "qcom,sm8350", "qcom,gcc-sm8350", "qcom,adreno-660.1", 0, 0x8b51a000, 1, "qcom,cpufreq-epss", "qcom,wcn6750-bt", 0, 0,
		    0x06060001, 0x8b51a000, 0, 0, 0, 1, 6 },
		{ "qcom,sdm845", "qcom,gcc-sdm845", "qcom,adreno-630.2", 0, 0x8c415000, 1, "qcom,cpufreq-hw", "qcom,wcn3990-bt", 0, 0,
		    0, 0x8c415000, 0, 1, 0, 0, 6 },
		{ "qcom,sm6350", "qcom,gcc-sm6350", "qcom,adreno-619.0", 0, 0xf0d00000, 0, "qcom,cpufreq-hw", "qcom,wcn3990-bt", 0x2015, 0,
		    0, 0xf0d00000, 0, 1, 0, 0, 6 },
		/* (a chip in no list at all, as every one sold after this was written is) */
		{ "qcom,sm9999", "qcom,gcc-sm9999", "qcom,adreno-43050a01", 0, 0, 0, "qcom,cpufreq-hw", "qcom,wcn7850-bt", 0, 0,
		    0, 0, 0, 1, 0, 0, 6 },
		/* (sold under a name of its own: the clock controller's says which chip it is) */
		{ "qcom,yupik", "qcom,yupik-gcc", "qcom,kgsl-3d0", 0x06030500, 0x8b71a000, 0, "qcom,cpufreq-hw", "qcom,wcn6750-bt", 0x1e9, 5,
		    0x06030500, 0x8b71a000, 0x1e9, 0, 1, 1, 6 },
		/* (the same, and one supply not said: none is guessed, and its Bluetooth stays off) */
		{ "qcom,yupik", "qcom,yupik-gcc", "qcom,kgsl-3d0", 0x06030500, 0x8b71a000, 0, "qcom,cpufreq-hw", "qcom,wcn6750-bt", 0x1e9, 5,
		    0x06030500, 0x8b71a000, 0x1e9, 0, 0, 1, 5 },
		{ "qcom,sm7325", "qcom,yupik-gcc", "qcom,kgsl-3d0", 0, 0, 0, "qcom,cpufreq-hw-epss", "qcom,wcn3990-bt", 0x1e9, 2,
		    0x06030500, 0, 0x1e9, 0, 0, 1, 6 },
	};
	int failed = 0;

	for (unsigned i = 0; i < sizeof(phones) / sizeof(phones[0]); i++) {
		static struct dtb_buf db;
		static struct uefi_fdt_info info;
		uint8_t b[24];
		char name[48];

		dtb_init(&db);
		dtb_begin(&db, "");
		dtb_prop_str(&db, "model", "Another Phone");
		dtb_prop_str(&db, "compatible", phones[i].soc);
		dtb_prop_u32(&db, "#address-cells", 2);
		dtb_prop_u32(&db, "#size-cells", 2);
		if (phones[i].zap != 0) {
			dtb_begin(&db, "reserved-memory");
			dtb_prop_u32(&db, "#address-cells", 2);
			dtb_prop_u32(&db, "#size-cells", 2);
			snprintf(name, sizeof(name), "%s@%x", phones[i].zap_linked ? "memory" : "gpu_micro_code_region", phones[i].zap);
			dtb_begin(&db, name);
			dtb_prop_u32(&db, "phandle", 5);
			dtb_prop(&db, "reg", dt_push_u32s(b, (uint32_t[]){ 0, phones[i].zap, 0, 0x2000 }, 4), 16);
			dtb_end(&db);
			dtb_end(&db);
		}
		dtb_begin(&db, "soc@0");
		dtb_prop_u32(&db, "#address-cells", 2);
		dtb_prop_u32(&db, "#size-cells", 2);
		/* (before the clock controller: the order of a tree's nodes says nothing) */
		dtb_begin(&db, "cpufreq@18591000");
		dtb_prop_str(&db, "compatible", phones[i].freq);
		dtb_prop(&db, "reg", dt_push_u32s(b, (uint32_t[]){ 0, 0x18591000, 0, 0x1000 }, 4), 16);
		dtb_end(&db);
		dtb_begin(&db, "gpu@3d00000");
		dtb_prop_str(&db, "compatible", phones[i].gpu);
		if (phones[i].chipid != 0) {
			dtb_prop_u32(&db, "qcom,chipid", phones[i].chipid);
		}
		dtb_prop(&db, "reg", dt_push_u32s(b, (uint32_t[]){ 0, 0x03d00000, 0, 0x40000 }, 4), 16);
		if (phones[i].zap_linked) {
			dtb_begin(&db, "zap-shader");
			dtb_prop_u32(&db, "memory-region", 5);
			dtb_end(&db);
		}
		dtb_end(&db);
		if (phones[i].fuse != 0) {
			dtb_begin(&db, "qfprom@780000");
			dtb_prop_str(&db, "compatible", "qcom,qfprom");
			dtb_prop(&db, "reg", dt_push_u32s(b, (uint32_t[]){ 0, 0x00780000, 0, 0x7000 }, 4), 16);
			snprintf(name, sizeof(name), "gpu-speed-bin@%x", phones[i].fuse);
			dtb_begin(&db, name);
			dtb_prop(&db, "bits", dt_push_u32s(b, (uint32_t[]){ phones[i].first_bit, 8 }, 2), 8);
			dtb_end(&db);
			dtb_end(&db);
		}
		dtb_begin(&db, "clock-controller@100000");
		dtb_prop_str(&db, "compatible", phones[i].gcc);
		dtb_prop(&db, "reg", dt_push_u32s(b, (uint32_t[]){ 0, 0x00100000, 0, 0x1f0000 }, 4), 16);
		dtb_end(&db);
		for (uint32_t r = 0; r < 6; r++) {
			static const char *const rails[6] = { "ldob3", "smpb7", "smpb1", "smpb8", "smpc1", "ldoc9" };

			snprintf(name, sizeof(name), "rpmh-regulator-%s", rails[r]);
			dtb_begin(&db, name);
			dtb_prop_str(&db, "qcom,resource-name", rails[r]);
			dtb_begin(&db, "regulator");
			dtb_prop_u32(&db, "phandle", 9 + r);
			dtb_end(&db);
			dtb_end(&db);
		}
		dtb_begin(&db, "geniqup@9c0000");
		dtb_prop_u32(&db, "#address-cells", 2);
		dtb_prop_u32(&db, "#size-cells", 2);
		dtb_begin(&db, "serial@99c000");
		dtb_prop_str(&db, "compatible", "qcom,geni-uart");
		dtb_prop(&db, "reg", dt_push_u32s(b, (uint32_t[]){ 0, 0x0099c000, 0, 0x4000 }, 4), 16);
		dtb_begin(&db, "bluetooth");
		for (uint32_t r = 0; r < phones[i].rails; r++) {
			static const char *const roles[6] = { "qcom,bt-vdd-io-supply", "qcom,bt-vdd-aon-supply", "qcom,bt-vdd-rfa1-supply",
				"qcom,bt-vdd-rfa2-supply", "qcom,bt-vdd-ipa-2p2-supply", "qcom,bt-vdd-asd-supply" };

			dtb_prop_u32(&db, roles[r], 9 + r);
		}
		dtb_prop_str(&db, "compatible", phones[i].radio);
		dtb_prop(&db, "qcom,bt-reset-gpio", dt_push_u32s(b, (uint32_t[]){ 3, 85, 0 }, 3), 12);
		dtb_prop(&db, "qcom,bt-sw-ctrl-gpio", dt_push_u32s(b, (uint32_t[]){ 3, 86, 0 }, 3), 12);
		dtb_end(&db);
		dtb_end(&db);
		dtb_end(&db);
		dtb_end(&db);
		dtb_end(&db);
		if (!uefi_fdt_parse(db.out, dtb_finish(&db), &info)) {
			fprintf(stderr, "scenario_other_chips: %s: not read\n", phones[i].soc);
			return 1;
		}
		if (info.gpu_chip_id != phones[i].want_chip || info.gpu_zap_memory != phones[i].want_zap ||
		    info.gpu_speed_fuse != phones[i].want_fuse || info.cpufreq_osm != phones[i].want_osm ||
		    info.has_bt_wcn6750 != phones[i].want_bluetooth || info.gpu_auto != phones[i].want_gpu ||
		    strcmp(info.bt_supply[1], "smpb7") != 0 || (info.bt_supply[5][0] != 0) != (phones[i].rails == 6)) {
			fprintf(stderr, "scenario_other_chips: %s: chip %#x, zap %#llx, fuse %#x, osm %d, bluetooth %d, gpu %d, supply \"%s\"\n",
			    phones[i].soc, info.gpu_chip_id, (unsigned long long)info.gpu_zap_memory, info.gpu_speed_fuse,
			    info.cpufreq_osm, info.has_bt_wcn6750, info.gpu_auto, info.bt_supply[1]);
			failed = 1;
		}
	}
	return failed;
}

/* The storage's host controller is a standard one: found whichever maker's name its node has. */
static int
scenario_storage_makers(void)
{
	static const char *const makers[] = { "qcom,ufshc", "mediatek,mt6895-ufshci", "samsung,exynos-ufs", "jedec,ufs-2.0" };
	static const int found[] = { 1, 1, 1, 1 };
	int failed = 0;

	for (unsigned i = 0; i < sizeof(makers) / sizeof(makers[0]); i++) {
		static struct dtb_buf db;
		static struct uefi_fdt_info info;
		uint8_t b[16];

		dtb_init(&db);
		dtb_begin(&db, "");
		dtb_prop_str(&db, "compatible", "maker,chip");
		dtb_prop_u32(&db, "#address-cells", 2);
		dtb_prop_u32(&db, "#size-cells", 2);
		dtb_begin(&db, "ufs@11270000");
		dtb_prop_str(&db, "compatible", makers[i]);
		dtb_prop(&db, "reg", dt_push_u32s(b, (uint32_t[]){ 0, 0x11270000, 0, 0x2300 }, 4), 16);
		dtb_end(&db);
		dtb_end(&db);
		if (!uefi_fdt_parse(db.out, dtb_finish(&db), &info) || (info.ufs == 0x11270000) != found[i]) {
			fprintf(stderr, "scenario_storage_makers: %s: %#llx\n", makers[i], (unsigned long long)info.ufs);
			failed = 1;
		}
	}
	return failed;
}

static int
scenario_generic_uefi_no_fdt(void)
{
	struct platform p;
	char buf[2048];
	struct darwin_board imported;
	uint32_t len;

	loader_memset(&p, 0, sizeof(p));
	p.name = "uefi-generic";
	p.cores = 1;
	p.fb_base = 0xe0000000ULL;
	p.io_base = 0x01000000ULL;
	p.io_size = 0x3f000000ULL;
	p.uefi_charger = 1;
	len = uefi_synthesize_generic_text(buf, sizeof(buf), &p, 1);
	if (len == 0 || !opencore_import_text(buf, len, &imported)) {
		fprintf(stderr, "scenario_generic_uefi_no_fdt: import failed\n");
		return 1;
	}
	if (!(imported.features & DARWIN_HAS_BATTERY_UEFI) ||
	    imported.backlight.type != 2) {
		fprintf(stderr, "scenario_generic_uefi_no_fdt: bad features %#llx bl.type=%u\n",
		    (unsigned long long)imported.features, imported.backlight.type);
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
		{ "universal_qcom_dt", scenario_universal_qcom_dt },
		{ "partial_dt_safe", scenario_partial_dt_safe },
		{ "board_given_choose", scenario_board_given_choose },
		{ "universal_subsystems", scenario_universal_subsystems },
		{ "touch_makers", scenario_touch_makers },
		{ "other_chips", scenario_other_chips },
		{ "storage_makers", scenario_storage_makers },
		{ "generic_uefi_no_fdt", scenario_generic_uefi_no_fdt },
	};
	if (argc < 2) {
		for (size_t i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
			printf("%s\n", list[i].name);
		}
		return 0;
	}
	for (size_t i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
		if (strcmp(argv[1], list[i].name) == 0) {
			int rc = list[i].fn();
			fprintf(stderr, "%-24s %s\n", argv[1], rc ? "FAILED" : "ok");
			return rc;
		}
	}
	return 2;
}
