/* Part of the loader (included by loader.c, not compiled alone): live UEFI FDT discovery & board synthesis. */
/* ------------------------------------------------------------------------ */
/* UEFI Configuration Table FDT parser                                      */

#define FDT_MAGIC       0xd00dfeedu
#define FDT_BEGIN_NODE  1u
#define FDT_END_NODE    2u
#define FDT_PROP        3u
#define FDT_NOP         4u
#define FDT_END         9u
#define FDT_MAX_DEPTH   16
#define FDT_MAX_SIZE    (4u * 1024u * 1024u)

#define UEFI_DTB_GUID \
	{ 0xb1b621d5u, 0xf19cu, 0x41a5u, { 0x83u, 0x0bu, 0xd9u, 0x15u, 0x2cu, 0x69u, 0xaau, 0xe0u } }

struct uefi_fdt_info {
	int found;
	char model[64];
	char soc[32];
	char board_name[32];
	uint64_t gic_dist, gic_dist_size;
	uint64_t gic_redist, gic_redist_size, gic_redist_stride;
	uint64_t uart;
	uint64_t ufs;
	uint32_t ufs_irq;
	uint64_t cpufreq_epss;
	uint32_t cpufreq_domain_cores[8];
	uint32_t cpufreq_domains;
	uint64_t tlmm;
	uint64_t virtio_mmio;
	uint32_t virtio_transports;
	uint64_t io_base, io_size;
	int psci_hvc;
	int cores;
	int core_shift;
	uint32_t small_cores;
	int has_charger;
	int has_modem;
};

static struct uefi_fdt_info uefi_fdt;
static struct platform platform_uefi;
static char uefi_board_text[2048];
static uint32_t uefi_board_text_len;

static uint32_t
fdt_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t
fdt_be64(const uint8_t *p)
{
	return ((uint64_t)fdt_be32(p) << 32) | (uint64_t)fdt_be32(p + 4);
}

static uint64_t
fdt_cells(const uint8_t *p, uint32_t cells)
{
	if (cells == 1) {
		return (uint64_t)fdt_be32(p);
	}
	if (cells == 2) {
		return fdt_be64(p);
	}
	return 0;
}

static int
fdt_streq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++, b++;
	}
	return *a == *b;
}

static int
fdt_has_prefix(const char *s, const char *prefix)
{
	while (*prefix) {
		if (*s++ != *prefix++) {
			return 0;
		}
	}
	return 1;
}

static int
fdt_strstr(const char *hay, const char *needle)
{
	if (*needle == 0) {
		return 1;
	}
	for (; *hay; hay++) {
		const char *a = hay, *b = needle;
		while (*a && *b && *a == *b) {
			a++, b++;
		}
		if (*b == 0) {
			return 1;
		}
	}
	return 0;
}

/* 1 if NUL-separated string list PROP[0..LEN) contains an entry matching S (exact or substring) */
static int
fdt_compat_has(const uint8_t *prop, uint32_t len, const char *needle, int exact)
{
	uint32_t i = 0;

	while (i < len) {
		uint32_t end = i;
		const char *item = (const char *)(prop + i);

		while (end < len && prop[end] != 0) {
			end++;
		}
		if (end == len || end == i) {
			break;
		}
		if (exact ? fdt_streq(item, needle) : fdt_strstr(item, needle)) {
			return 1;
		}
		i = end + 1;
	}
	return 0;
}

static void
fdt_copy_str(char *dst, uint32_t cap, const uint8_t *src, uint32_t len)
{
	uint32_t i = 0;

	if (cap == 0) {
		return;
	}
	while (i + 1 < cap && i < len && src[i] != 0) {
		dst[i] = (char)src[i];
		i++;
	}
	dst[i] = 0;
}

static void
fdt_slugify_board(char *dst, uint32_t cap, const char *src)
{
	static const char prefix[] = "uefi-";
	uint32_t out = 0, last_dash = 0;

	if (cap < 8) {
		if (cap > 0) {
			dst[0] = 0;
		}
		return;
	}
	for (uint32_t i = 0; prefix[i] && out + 1 < cap; i++) {
		dst[out++] = prefix[i];
	}
	last_dash = 1;
	for (uint32_t i = 0; src[i] && out + 1 < cap; i++) {
		char c = src[i];
		if (c >= 'A' && c <= 'Z') {
			c = (char)(c - 'A' + 'a');
		}
		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
			dst[out++] = c;
			last_dash = 0;
		} else if (!last_dash) {
			dst[out++] = '-';
			last_dash = 1;
		}
	}
	while (out > 5 && dst[out - 1] == '-') {
		out--;
	}
	if (out == 5) {
		const char *fb = "generic";
		for (uint32_t i = 0; fb[i] && out + 1 < cap; i++) {
			dst[out++] = fb[i];
		}
	}
	dst[out] = 0;
}

enum {
	FDT_NODE_NONE    = 0,
	FDT_NODE_PSCI    = 1 << 0,
	FDT_NODE_CPU     = 1 << 1,
	FDT_NODE_GICV3   = 1 << 2,
	FDT_NODE_UFSHC   = 1 << 3,
	FDT_NODE_PL011   = 1 << 4,
	FDT_NODE_CPUFREQ = 1 << 5,
	FDT_NODE_TLMM    = 1 << 6,
	FDT_NODE_VIRTIO  = 1 << 7,
	FDT_NODE_MODEM   = 1 << 8,
};

struct fdt_node_state {
	char name[48];
	uint32_t child_ac;
	uint32_t child_sc;
	unsigned kind;
	uint64_t reg_base[2];
	uint64_t reg_size[2];
	uint32_t reg_count;
	uint64_t redist_stride;
	uint32_t irq_spi;
	int has_irq_spi;
	int psci_hvc;
	int small_cpu;
	int status_disabled;
};

static void
fdt_commit_node(struct uefi_fdt_info *info, int depth, const struct fdt_node_state *st)
{
	if (st->status_disabled) {
		return;
	}
	if (depth == 1 && info->board_name[0] == 0) {
		if (info->model[0] != 0) {
			fdt_slugify_board(info->board_name, sizeof(info->board_name), info->model);
		} else if (info->soc[0] != 0) {
			fdt_slugify_board(info->board_name, sizeof(info->board_name), info->soc);
		}
	}
	if (st->kind & FDT_NODE_PSCI) {
		info->psci_hvc = st->psci_hvc;
	}
	if ((st->kind & FDT_NODE_CPU) && st->reg_count >= 1) {
		uint64_t mpidr = st->reg_base[0];
		int shift = ((mpidr & 0xffULL) == 0 && (mpidr & 0xff00ULL) != 0) ? 8 : 0;
		int core = (int)(mpidr >> shift);

		if (shift > info->core_shift) {
			info->core_shift = shift;
		}
		if (core >= 0 && core < 32) {
			if (core + 1 > info->cores) {
				info->cores = core + 1;
			}
			if (st->small_cpu) {
				info->small_cores |= (1u << core);
			}
		} else if (info->cores < 32) {
			info->cores++;
		}
	}
	if ((st->kind & FDT_NODE_GICV3) && st->reg_count >= 2 && info->gic_dist == 0) {
		info->gic_dist = st->reg_base[0];
		info->gic_dist_size = st->reg_size[0];
		info->gic_redist = st->reg_base[1];
		info->gic_redist_size = st->reg_size[1];
		if (st->redist_stride != 0) {
			info->gic_redist_stride = st->redist_stride;
		}
	}
	if ((st->kind & FDT_NODE_UFSHC) && st->reg_count >= 1 && info->ufs == 0) {
		info->ufs = st->reg_base[0];
		if (st->has_irq_spi) {
			info->ufs_irq = st->irq_spi;
		}
	}
	if ((st->kind & FDT_NODE_PL011) && st->reg_count >= 1 && info->uart == 0) {
		info->uart = st->reg_base[0];
	}
	if ((st->kind & FDT_NODE_CPUFREQ) && st->reg_count >= 1 && info->cpufreq_epss == 0) {
		info->cpufreq_epss = st->reg_base[0];
	}
	if ((st->kind & FDT_NODE_TLMM) && st->reg_count >= 1 && info->tlmm == 0) {
		info->tlmm = st->reg_base[0];
	}
	if ((st->kind & FDT_NODE_VIRTIO) && st->reg_count >= 1) {
		if (info->virtio_mmio == 0 || st->reg_base[0] < info->virtio_mmio) {
			info->virtio_mmio = st->reg_base[0];
		}
		info->virtio_transports++;
	}
	if (st->kind & FDT_NODE_MODEM) {
		info->has_modem = 1;
	}
}

/*
 * Parse a flattened device tree blob of up to MAX_BYTES safely into INFO.
 * Returns 1 if the FDT header is valid and structurally parsed, 0 otherwise.
 */
static int
uefi_fdt_parse(const void *dtb, uint32_t max_bytes, struct uefi_fdt_info *info)
{
	static struct fdt_node_state stack[FDT_MAX_DEPTH];
	const uint8_t *b = (const uint8_t *)dtb;
	uint32_t magic, totalsize, off_struct, off_strings, size_struct, size_strings;
	uint32_t cur, struct_end;
	int depth = 0;

	memset(info, 0, sizeof(*info));
	if (b == NULL || max_bytes < 40u) {
		return 0;
	}
	magic = fdt_be32(b + 0);
	totalsize = fdt_be32(b + 4);
	off_struct = fdt_be32(b + 8);
	off_strings = fdt_be32(b + 12);
	size_strings = fdt_be32(b + 32);
	size_struct = fdt_be32(b + 36);

	if (magic != FDT_MAGIC || totalsize < 40u || totalsize > max_bytes || totalsize > FDT_MAX_SIZE) {
		return 0;
	}
	if (off_struct < 40u || (off_struct & 3u) != 0 || size_struct > totalsize - off_struct) {
		return 0;
	}
	if (off_strings < 40u || size_strings > totalsize - off_strings) {
		return 0;
	}

	cur = off_struct;
	struct_end = off_struct + size_struct;
	while (cur + 4u <= struct_end) {
		uint32_t tok = fdt_be32(b + cur);
		cur += 4u;

		if (tok == FDT_NOP) {
			continue;
		}
		if (tok == FDT_END) {
			break;
		}
		if (tok == FDT_BEGIN_NODE) {
			uint32_t name_start = cur;
			while (cur < struct_end && b[cur] != 0) {
				cur++;
			}
			if (cur >= struct_end) {
				return 0;
			}
			if (depth < FDT_MAX_DEPTH) {
				struct fdt_node_state *st = &stack[depth];
				memset(st, 0, sizeof(*st));
				fdt_copy_str(st->name, sizeof(st->name), b + name_start, cur - name_start);
				st->child_ac = fdt_streq(st->name, "cpus") ? 1u : 2u;
				st->child_sc = fdt_streq(st->name, "cpus") ? 0u : 2u;
				if (depth > 0 && fdt_streq(stack[depth - 1].name, "cpus") &&
				    fdt_has_prefix(st->name, "cpu")) {
					st->kind |= FDT_NODE_CPU;
				}
			}
			depth++;
			cur = (cur + 1u + 3u) & ~3u;
		} else if (tok == FDT_END_NODE) {
			if (depth == 0) {
				return 0;
			}
			if (depth <= FDT_MAX_DEPTH) {
				fdt_commit_node(info, depth, &stack[depth - 1]);
			}
			depth--;
		} else if (tok == FDT_PROP) {
			uint32_t plen, nameoff;
			const uint8_t *pval;
			const char *pname;

			if (cur + 8u > struct_end) {
				return 0;
			}
			plen = fdt_be32(b + cur);
			nameoff = fdt_be32(b + cur + 4);
			cur += 8u;
			if (plen > struct_end - cur || nameoff >= size_strings) {
				return 0;
			}
			pval = b + cur;
			pname = (const char *)(b + off_strings + nameoff);
			/* Verify property name terminates inside strings block */
			{
				uint32_t s = nameoff;
				while (s < size_strings && b[off_strings + s] != 0) {
					s++;
				}
				if (s >= size_strings) {
					return 0;
				}
			}
			cur = (cur + ((plen + 3u) & ~3u));
			if (depth > 0 && depth <= FDT_MAX_DEPTH) {
				struct fdt_node_state *st = &stack[depth - 1];
				uint32_t pac = (depth >= 2) ? stack[depth - 2].child_ac : 2u;
				uint32_t psc = (depth >= 2) ? stack[depth - 2].child_sc : 2u;

				if (fdt_streq(pname, "#address-cells") && plen == 4u) {
					st->child_ac = fdt_be32(pval);
				} else if (fdt_streq(pname, "#size-cells") && plen == 4u) {
					st->child_sc = fdt_be32(pval);
				} else if (fdt_streq(pname, "status")) {
					if (fdt_compat_has(pval, plen, "disabled", 1)) {
						st->status_disabled = 1;
					}
				} else if (depth == 1 && fdt_streq(pname, "model")) {
					fdt_copy_str(info->model, sizeof(info->model), pval, plen);
				} else if (depth == 1 && fdt_streq(pname, "compatible")) {
					/* Take the last / SoC-looking compatible token ("qcom,sm7325" -> "sm7325") */
					uint32_t i = 0;
					while (i < plen) {
						uint32_t end = i;
						const char *toks = (const char *)(pval + i);
						while (end < plen && pval[end] != 0) {
							end++;
						}
						if (end == plen || end == i) {
							break;
						}
						if (fdt_has_prefix(toks, "qcom,") && toks[5] != 0) {
							fdt_copy_str(info->soc, sizeof(info->soc),
							    (const uint8_t *)(toks + 5), end - i - 5);
						} else if (info->soc[0] == 0) {
							const char *comma = toks;
							for (uint32_t j = 0; j < end - i; j++) {
								if (toks[j] == ',') {
									comma = toks + j + 1;
									break;
								}
							}
							fdt_copy_str(info->soc, sizeof(info->soc),
							    (const uint8_t *)comma,
							    (uint32_t)(end - i - (uint32_t)(comma - toks)));
						}
						i = end + 1;
					}
				} else if (fdt_streq(pname, "device_type")) {
					if (fdt_compat_has(pval, plen, "cpu", 1)) {
						st->kind |= FDT_NODE_CPU;
					}
				} else if (fdt_streq(pname, "compatible")) {
					if (fdt_compat_has(pval, plen, "arm,psci", 0)) {
						st->kind |= FDT_NODE_PSCI;
					}
					if (fdt_compat_has(pval, plen, "arm,gic-v3", 1)) {
						st->kind |= FDT_NODE_GICV3;
					}
					if (fdt_compat_has(pval, plen, "qcom,ufshc", 0) ||
					    fdt_compat_has(pval, plen, "jedec,ufs", 0)) {
						st->kind |= FDT_NODE_UFSHC;
					}
					if (fdt_compat_has(pval, plen, "arm,pl011", 1)) {
						st->kind |= FDT_NODE_PL011;
					}
					if (fdt_compat_has(pval, plen, "qcom,cpufreq-hw", 1)) {
						st->kind |= FDT_NODE_CPUFREQ;
					}
					if (fdt_compat_has(pval, plen, "-tlmm", 0)) {
						st->kind |= FDT_NODE_TLMM;
					}
					if (fdt_compat_has(pval, plen, "virtio,mmio", 1)) {
						st->kind |= FDT_NODE_VIRTIO;
					}
					if (fdt_compat_has(pval, plen, "qcom,mss", 0) ||
					    fdt_compat_has(pval, plen, "qcom,mpss", 0) ||
					    fdt_compat_has(pval, plen, "modem-pas", 0)) {
						st->kind |= FDT_NODE_MODEM;
					}
					if (fdt_compat_has(pval, plen, "cortex-a53", 0) ||
					    fdt_compat_has(pval, plen, "cortex-a55", 0) ||
					    fdt_compat_has(pval, plen, "cortex-a510", 0) ||
					    fdt_compat_has(pval, plen, "cortex-a520", 0)) {
						st->small_cpu = 1;
					}
				} else if (fdt_streq(pname, "method")) {
					if (fdt_compat_has(pval, plen, "hvc", 1)) {
						st->psci_hvc = 1;
					}
				} else if (fdt_streq(pname, "redistributor-stride") && (plen == 4u || plen == 8u)) {
					st->redist_stride = fdt_cells(pval, plen / 4u);
				} else if (fdt_streq(pname, "interrupts") && plen >= 12u) {
					/* GIC triple: <type(0=SPI,1=PPI) num flags> */
					if (fdt_be32(pval) == 0u) {
						st->irq_spi = fdt_be32(pval + 4u);
						st->has_irq_spi = 1;
					}
				} else if (fdt_streq(pname, "reg") && (pac == 1u || pac == 2u) && psc <= 2u) {
					uint32_t stride = (pac + psc) * 4u;
					uint32_t off = 0, idx = 0;

					while (stride != 0 && off + stride <= plen && idx < 2u) {
						st->reg_base[idx] = fdt_cells(pval + off, pac);
						st->reg_size[idx] = psc != 0 ? fdt_cells(pval + off + pac * 4u, psc) : 0;
						off += stride;
						idx++;
					}
					st->reg_count = idx;
				}
			}
		} else {
			return 0;
		}
	}

	if (depth != 0) {
		return 0;
	}
	info->found = 1;
	if (info->cores <= 0) {
		info->cores = 1;
	}
	if (info->board_name[0] == 0) {
		fdt_copy_str(info->board_name, sizeof(info->board_name), (const uint8_t *)"uefi-generic", 12);
	}
	if (info->soc[0] == 0) {
		fdt_copy_str(info->soc, sizeof(info->soc), (const uint8_t *)"unknown", 7);
	}
	if (info->model[0] == 0) {
		fdt_copy_str(info->model, sizeof(info->model), (const uint8_t *)"UEFI DeviceTree Board", 21);
	}
	return 1;
}

static void
fdt_span_add(uint64_t *lo, uint64_t *hi, uint64_t base, uint64_t size)
{
	if (base == 0) {
		return;
	}
	if (size == 0) {
		size = 0x10000ULL;
	}
	if (*lo == 0 || base < *lo) {
		*lo = base;
	}
	if (base + size > *hi) {
		*hi = base + size;
	}
}

/*
 * Populate P from parsed UEFI FDT INFO and firmware FB_BASE / HAS_CHARGER.
 */
static void
uefi_fill_platform(struct platform *p, const struct uefi_fdt_info *info, uint64_t fb_base, int has_charger)
{
	uint64_t io_lo = 0, io_hi = 0;

	memset(p, 0, sizeof(*p));
	p->name = info->board_name[0] ? info->board_name : "uefi-generic";
	p->gic_dist = info->gic_dist;
	p->gic_redist = info->gic_redist;
	p->gic_redist_size = info->gic_redist_size ? info->gic_redist_size : 0x100000ULL;
	p->gic_redist_stride = info->gic_redist_stride;
	p->uart = info->uart;
	p->ufs = info->ufs;
	p->ufs_irq = info->ufs_irq;
	p->psci_hvc = info->psci_hvc;
	p->uefi_charger = has_charger ? 1 : 0;
	p->cores = info->cores > 0 ? info->cores : 1;
	p->core_shift = info->core_shift;
	p->small_cores = info->small_cores;
	p->fb_base = fb_base;

	fdt_span_add(&io_lo, &io_hi, p->gic_dist, info->gic_dist_size ? info->gic_dist_size : 0x10000ULL);
	fdt_span_add(&io_lo, &io_hi, p->gic_redist, p->gic_redist_size);
	fdt_span_add(&io_lo, &io_hi, p->uart, 0x1000ULL);
	fdt_span_add(&io_lo, &io_hi, p->ufs, 0x10000ULL);
	fdt_span_add(&io_lo, &io_hi, info->cpufreq_epss, 0x10000ULL);
	fdt_span_add(&io_lo, &io_hi, info->tlmm, 0x1000000ULL);
	fdt_span_add(&io_lo, &io_hi, info->virtio_mmio, 0x10000ULL);

	if (io_lo != 0 && io_hi > io_lo) {
		uint64_t align = 0x1000000ULL;
		p->io_base = io_lo & ~(align - 1ULL);
		p->io_size = ((io_hi - p->io_base) + align - 1ULL) & ~(align - 1ULL);
	}
}

/*
 * Synthesize a "darwin-board 1\n" text from INFO and PLAT into BUF[0..CAP) so the kernel's
 * opencore_import_text() receives a full dynamic board description even without a "board" payload entry.
 */
static uint32_t
uefi_synthesize_board_text(char *buf, uint32_t cap, const struct uefi_fdt_info *info, const struct platform *plat)
{
	const char *features[8];
	unsigned nf = 0;
	uint32_t len;
	char feat_line[96];
	struct text_room fr = { feat_line, sizeof(feat_line) };

	if (cap < 64 || !info->found || plat == NULL) {
		return 0;
	}
	/* Recompute features present from discovered nodes */
	if (info->cpufreq_epss != 0) {
		features[nf++] = "cpufreq-epss";
	}
	if (info->has_charger || plat->uefi_charger) {
		features[nf++] = "battery-uefi";
	}
	if (info->virtio_mmio != 0) {
		features[nf++] = "virtio";
	}
	if (info->has_modem) {
		features[nf++] = "modem";
	}

	for (unsigned i = 0; i < nf; i++) {
		if (i > 0 && fr.left > 1) {
			text_put(' ', &fr);
		}
		for (const char *s = features[i]; *s; s++) {
			text_put(*s, &fr);
		}
	}
	*fr.at = 0;

	format_into(buf, cap,
	    "darwin-board 1\n"
	    "name %s\n"
	    "description %s\n"
	    "soc %s\n"
	    "features %s\n"
	    "loader.name %s\n"
	    "loader.io_base 0x%x\n"
	    "loader.io_size 0x%x\n"
	    "loader.gic_dist 0x%x\n"
	    "loader.gic_redist 0x%x\n"
	    "loader.gic_redist_size 0x%x\n"
	    "loader.uart 0x%x\n"
	    "loader.ufs 0x%x\n"
	    "loader.ufs_irq %u\n"
	    "loader.psci_hvc %d\n"
	    "loader.uefi_charger %d\n"
	    "loader.cores %d\n"
	    "loader.core_shift %d\n"
	    "loader.small_cores 0x%x\n"
	    "loader.fb_base 0x%x\n"
	    "platform.ufs 0x%x\n"
	    "platform.ufs_irq %u\n"
	    "backlight.type 2\n",
	    plat->name,
	    info->model,
	    info->soc,
	    feat_line,
	    plat->name,
	    (uint64_t)plat->io_base, (uint64_t)plat->io_size,
	    (uint64_t)plat->gic_dist, (uint64_t)plat->gic_redist, (uint64_t)plat->gic_redist_size,
	    (uint64_t)plat->uart, (uint64_t)plat->ufs, (unsigned)plat->ufs_irq,
	    (uint64_t)plat->psci_hvc, (uint64_t)plat->uefi_charger,
	    (uint64_t)plat->cores, (uint64_t)plat->core_shift,
	    (uint64_t)plat->small_cores, (uint64_t)plat->fb_base,
	    (uint64_t)plat->ufs, (unsigned)plat->ufs_irq);
	len = 0;
	while (len < cap && buf[len] != 0) {
		len++;
	}
	if (info->cpufreq_epss != 0 && len + 64 < cap) {
		format_into(buf + len, cap - len,
		    "cpufreq.epss 0x%x\n"
		    "cpufreq.epss_domain_size 0x1000\n",
		    (uint64_t)info->cpufreq_epss);
		while (len < cap && buf[len] != 0) {
			len++;
		}
	}
	if (info->tlmm != 0 && len + 48 < cap) {
		format_into(buf + len, cap - len, "pins.tlmm 0x%x\n", (uint64_t)info->tlmm);
		while (len < cap && buf[len] != 0) {
			len++;
		}
	}
	if (info->virtio_mmio != 0 && len + 64 < cap) {
		format_into(buf + len, cap - len,
		    "virtio.mmio 0x%x\n"
		    "virtio.transports %u\n",
		    (uint64_t)info->virtio_mmio,
		    (unsigned)(info->virtio_transports ? info->virtio_transports : 32u));
		while (len < cap && buf[len] != 0) {
			len++;
		}
	}
	return len;
}

#ifndef UEFI_FDT_TEST
/* Look up EFI_DTB_GUID in EFI system configuration tables and check charger protocol presence. */
static void
uefi_fdt_discover(void)
{
	static const efi_guid dtb_guid = UEFI_DTB_GUID;
	static const efi_guid charger_ex_guid = QCOM_CHARGER_EX_GUID;
	static const efi_guid qcom_charger_guid = QCOM_CHARGER_GUID;
	void *charger_proto = NULL;

	memset(&uefi_fdt, 0, sizeof(uefi_fdt));
	if (ST != NULL && ST->tables != NULL) {
		for (uint64_t i = 0; i < ST->nr_tables; i++) {
			if (memcmp(&ST->tables[i].guid, &dtb_guid, sizeof(dtb_guid)) == 0 &&
			    ST->tables[i].table != NULL) {
				if (uefi_fdt_parse(ST->tables[i].table, FDT_MAX_SIZE, &uefi_fdt)) {
					print("uefi-fdt: %s (soc=%s gic=%x ufs=%x irq=%u cpus=%d)\n",
					    uefi_fdt.model, uefi_fdt.soc, uefi_fdt.gic_dist,
					    uefi_fdt.ufs, uefi_fdt.ufs_irq, (uint64_t)uefi_fdt.cores);
				}
				break;
			}
		}
	}
	if (BS != NULL && BS->locate_protocol != NULL) {
		if (!EFI_ERROR(BS->locate_protocol(&charger_ex_guid, NULL, &charger_proto)) && charger_proto != NULL) {
			uefi_fdt.has_charger = 1;
		} else if (!EFI_ERROR(BS->locate_protocol(&qcom_charger_guid, NULL, &charger_proto)) &&
		    charger_proto != NULL) {
			uefi_fdt.has_charger = 1;
		}
	}
}
#endif
