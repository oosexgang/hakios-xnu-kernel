/*
 * Runtime board import for a universal kernel (bsd/dev/board/core/board.c includes this):
 *
 *  1. darwin_opencore_import(): parses /chosen/opencore-board ("darwin-board 1" text written by
 *     tools/boards.py data or synthesized by loader.efi) using board_fields.h offsets so ANY phone
 *     can describe itself without compiling a board row into board_table.h.
 *  2. darwin_uefi_import(): fallback synthesis from /chosen/uefi-* properties populated by loader.efi
 *     from live UEFI configuration tables (FDT) and GOP when no compiled row or opencore-board matched.
 */
#include <stddef.h>
#include "board_fields.h"

#define OC_TEXT_MAX     32768u  /* (BOARD_GIVEN_MAX, boot/loader/src/board_given.c: the loader takes no longer one) */

static char oc_strings[4096];
static size_t oc_strings_used;

static const char *
oc_strdup(const char *s, size_t len)
{
	char *dst;

	if (len + 1 > sizeof(oc_strings) - oc_strings_used) {
		return NULL;
	}
	dst = oc_strings + oc_strings_used;
	memcpy(dst, s, len);
	dst[len] = 0;
	oc_strings_used += len + 1;
	return dst;
}

static bool
oc_parse_u64(const char *s, size_t len, uint64_t *out)
{
	uint64_t v = 0;
	unsigned base = 10;
	size_t i = 0;

	if (len == 0) {
		return false;
	}
	if (len > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		base = 16;
		i = 2;
	}
	if (i >= len) {
		return false;
	}
	for (; i < len; i++) {
		unsigned d;
		char c = s[i];

		if (c >= '0' && c <= '9') {
			d = (unsigned)(c - '0');
		} else if (base == 16 && c >= 'a' && c <= 'f') {
			d = (unsigned)(c - 'a' + 10);
		} else if (base == 16 && c >= 'A' && c <= 'F') {
			d = (unsigned)(c - 'A' + 10);
		} else {
			return false;
		}
		if (v > (~0ULL - d) / base) {
			return false;
		}
		v = v * base + d;
	}
	*out = v;
	return true;
}

static bool
oc_parse_i64(const char *s, size_t len, int64_t *out)
{
	bool neg = false;
	uint64_t mag = 0;

	if (len == 0) {
		return false;
	}
	if (s[0] == '-') {
		neg = true;
		s++;
		len--;
	} else if (s[0] == '+') {
		s++;
		len--;
	}
	if (!oc_parse_u64(s, len, &mag)) {
		return false;
	}
	if (neg) {
		if (mag > 0x8000000000000000ULL) {
			return false;
		}
		*out = mag == 0x8000000000000000ULL ? (-9223372036854775807LL - 1) : -(int64_t)mag;
	} else {
		if (mag > 0x7fffffffffffffffULL) {
			return false;
		}
		*out = (int64_t)mag;
	}
	return true;
}

static bool
oc_match_path(const char *tmpl, const char *key, size_t klen, unsigned idx[2], unsigned *idx_count)
{
	size_t ti = 0, ki = 0;

	*idx_count = 0;
	while (tmpl[ti] != 0 || ki < klen) {
		if (tmpl[ti] == '[' && tmpl[ti + 1] == ']') {
			uint64_t v = 0;
			size_t start;

			if (ki >= klen || key[ki] != '[' || *idx_count >= 2) {
				return false;
			}
			ki++;
			start = ki;
			while (ki < klen && key[ki] >= '0' && key[ki] <= '9') {
				ki++;
			}
			if (ki == start || ki >= klen || key[ki] != ']' ||
			    !oc_parse_u64(key + start, ki - start, &v) || v > 0xffffULL) {
				return false;
			}
			idx[(*idx_count)++] = (unsigned)v;
			ti += 2;
			ki++;
			continue;
		}
		if (tmpl[ti] == 0 || ki >= klen || tmpl[ti] != key[ki]) {
			return false;
		}
		ti++;
		ki++;
	}
	return true;
}

static const struct darwin_field *
oc_find_field(const char *key, size_t klen, unsigned idx[2], unsigned *idx_count, bool *oob)
{
	*oob = false;
	for (size_t i = 0; i < sizeof(darwin_fields) / sizeof(darwin_fields[0]); i++) {
		const struct darwin_field *f = &darwin_fields[i];

		if (oc_match_path(f->path, key, klen, idx, idx_count)) {
			for (unsigned d = 0; d < *idx_count; d++) {
				if (idx[d] >= f->counts[d]) {
					*oob = true;
					return NULL;
				}
			}
			return f;
		}
	}
	return NULL;
}

static bool
oc_apply_features(struct darwin_board *out, const char *val, size_t vlen)
{
	size_t at = 0;

	while (at < vlen) {
		while (at < vlen && (val[at] == ' ' || val[at] == '\t')) {
			at++;
		}
		if (at >= vlen) {
			break;
		}
		size_t start = at;
		while (at < vlen && val[at] != ' ' && val[at] != '\t') {
			at++;
		}
		size_t nlen = at - start;
		for (unsigned bit = 0; bit < darwin_feature_count; bit++) {
			if (strlen(darwin_feature_names[bit]) == nlen &&
			    memcmp(darwin_feature_names[bit], val + start, nlen) == 0) {
				out->features |= 1u << bit;
				break;
			}
		}
	}
	return true;
}

static bool
oc_apply_field(struct darwin_board *out, const char *key, size_t klen, const char *val, size_t vlen)
{
	unsigned idx[2] = { 0, 0 }, idx_count = 0;
	bool oob = false;
	const struct darwin_field *f = oc_find_field(key, klen, idx, &idx_count, &oob);
	uint8_t *dst;
	size_t off;

	if (oob) {
		return false;
	}
	if (f == NULL) {
		return true;    /* forward-compatible: ignore unknown keys cleanly */
	}
	off = (size_t)f->offset + (size_t)idx[0] * f->strides[0] + (size_t)idx[1] * f->strides[1];
	if (off + f->size > sizeof(*out)) {
		return false;
	}
	dst = (uint8_t *)out + off;

	switch (f->kind) {
	case DARWIN_FIELD_UINT: {
		uint64_t v = 0;

		if (!oc_parse_u64(val, vlen, &v)) {
			return false;
		}
		if (f->size == 1 && v <= 0xffULL) {
			uint8_t b = (uint8_t)v;
			memcpy(dst, &b, 1);
		} else if (f->size == 2 && v <= 0xffffULL) {
			uint16_t h = (uint16_t)v;
			memcpy(dst, &h, 2);
		} else if (f->size == 4 && v <= 0xffffffffULL) {
			uint32_t w = (uint32_t)v;
			memcpy(dst, &w, 4);
		} else if (f->size == 8) {
			memcpy(dst, &v, 8);
		} else {
			return false;
		}
		return true;
	}
	case DARWIN_FIELD_INT: {
		int64_t v = 0;

		if (!oc_parse_i64(val, vlen, &v)) {
			return false;
		}
		if (f->size == 1 && v >= -128 && v <= 127) {
			int8_t b = (int8_t)v;
			memcpy(dst, &b, 1);
		} else if (f->size == 2 && v >= -32768 && v <= 32767) {
			int16_t h = (int16_t)v;
			memcpy(dst, &h, 2);
		} else if (f->size == 4 && v >= (-2147483647LL - 1) && v <= 2147483647LL) {
			int32_t w = (int32_t)v;
			memcpy(dst, &w, 4);
		} else if (f->size == 8) {
			memcpy(dst, &v, 8);
		} else {
			return false;
		}
		return true;
	}
	case DARWIN_FIELD_STRING: {
		const char *s = oc_strdup(val, vlen);

		if (s == NULL) {
			return false;
		}
		memcpy(dst, &s, sizeof(s));
		return true;
	}
	case DARWIN_FIELD_CHARS: {
		/* (whole or not at all: a regulator's name cut short is another regulator's, or nobody's) */
		if (vlen >= f->size) {
			return false;
		}
		memset(dst, 0, f->size);
		memcpy(dst, val, vlen);
		return true;
	}
	}
	return false;
}

#define OC_COUNT(array) (sizeof(array) / sizeof((array)[0]))

/*
 * What a row of the built-in table has because tools/boards.py checked it, and a text need not: that no count is larger
 * than the array it counts, and that a camera counted is described. The drivers loop to these counts and follow these
 * names as they are. NULL, or which value is wrong.
 */
static const char *
oc_wrong(const struct darwin_board *b)
{
	unsigned cores = 0;

	if (b->camera.mclk_count > OC_COUNT(b->camera.mclk_rcg)) {
		return "camera.mclk_count";
	}
	if (b->camera.csiphy_count > OC_COUNT(b->camera.csiphy_branch)) {
		return "camera.csiphy_count";
	}
	if (b->lpass.swr_tx_pin_count > OC_COUNT(b->lpass.swr_tx_pins)) {
		return "lpass.swr_tx_pin_count";
	}
	if (b->bluetooth.supply_count > OC_COUNT(b->bluetooth.supplies)) {
		return "bluetooth.supply_count";
	}
	for (unsigned i = 0; i < b->bluetooth.supply_count; i++) {
		if (b->bluetooth.supplies[i] == NULL) {
			return "bluetooth.supplies";
		}
	}
	if (b->cameras.sensor_count > OC_COUNT(b->cameras.sensors)) {
		return "cameras.sensor_count";
	}
	for (unsigned i = 0; i < b->cameras.sensor_count; i++) {
		if (b->cameras.sensors[i].name == NULL || b->cameras.sensors[i].chip == NULL) {
			return "cameras.sensors";
		}
	}
	for (unsigned i = 0; i < OC_COUNT(b->cpufreq.domain_cores); i++) {
		cores += b->cpufreq.domain_cores[i];
	}
	return cores > MAX_CPUS ? "cpufreq.domain_cores" : NULL;
}

/* A board's text into OUT: true, or false with why in the log -- the board is then looked for elsewhere. */
static bool
opencore_import_text(const char *text, size_t size, struct darwin_board *out)
{
	const char *wrong;
	const char magic[] = "darwin-board 1";
	size_t mlen = sizeof(magic) - 1;
	size_t pos = 0;

	if (text == NULL) {
		return false;
	}
	while (size > 0 && text[size - 1] == 0) {
		size--;
	}
	if (size > OC_TEXT_MAX || size < mlen || memcmp(text, magic, mlen) != 0 ||
	    (size > mlen && text[mlen] != '\n' && text[mlen] != '\r')) {
		darwin_say("board: the description given (%lu bytes) is not one of version 1, or over %u bytes: not used\n",
		    (unsigned long)size, OC_TEXT_MAX);
		return false;
	}
	memset(out, 0, sizeof(*out));
	oc_strings_used = 0;

	/* Skip first line */
	pos = mlen;
	while (pos < size && text[pos] != '\n') {
		pos++;
	}
	if (pos < size && text[pos] == '\n') {
		pos++;
	}

	while (pos < size) {
		size_t end = pos;

		while (end < size && text[end] != '\n') {
			end++;
		}
		size_t line_end = end;
		if (line_end > pos && text[line_end - 1] == '\r') {
			line_end--;
		}
		if (line_end > pos && text[pos] != '#') {
			size_t sp = pos;

			while (sp < line_end && text[sp] != ' ' && text[sp] != '\t') {
				sp++;
			}
			size_t klen = sp - pos;
			while (sp < line_end && (text[sp] == ' ' || text[sp] == '\t')) {
				sp++;
			}
			size_t vlen = line_end - sp;
			const char *key = text + pos;
			const char *val = text + sp;

			if (klen > 7 && memcmp(key, "loader.", 7) == 0) {
				/* consumed by UEFI loader */
			} else if (klen == 8 && memcmp(key, "features", 8) == 0) {
				oc_apply_features(out, val, vlen);
			} else if (klen > 0) {
				if (!oc_apply_field(out, key, klen, val, vlen)) {
					darwin_say("board: the description given is not used: \"%.*s\" is no value for %.*s\n",
					    (int)(vlen < 64 ? vlen : 64), val, (int)(klen < 64 ? klen : 64), key);
					return false;
				}
			}
		}
		pos = end + 1;
	}
	if ((wrong = oc_wrong(out)) != NULL) {
		darwin_say("board: the description given is not used: %s is more than there is room for, or not all given\n", wrong);
		return false;
	}
	if (out->name == NULL || out->name[0] == 0) {
		out->name = "opencore";
	}
	if (out->description == NULL) {
		out->description = "OpenCore runtime board";
	}
	if (out->soc == NULL) {
		out->soc = "unknown";
	}
	return true;
}

static bool
dt_chosen_u32(DTEntry chosen, const char *prop, uint32_t *out)
{
	const void *val;
	unsigned int sz = 0;

	if (SecureDTGetProperty(chosen, prop, &val, &sz) == kSuccess && sz == sizeof(uint32_t)) {
		memcpy(out, val, sizeof(uint32_t));
		return true;
	}
	return false;
}

static bool
dt_chosen_u64(DTEntry chosen, const char *prop, uint64_t *out)
{
	const void *val;
	unsigned int sz = 0;

	if (SecureDTGetProperty(chosen, prop, &val, &sz) == kSuccess && sz == sizeof(uint64_t)) {
		memcpy(out, val, sizeof(uint64_t));
		return true;
	}
	return false;
}

static const char *
dt_chosen_str(DTEntry chosen, const char *prop, const char *fallback)
{
	const void *val;
	unsigned int sz = 0;

	if (SecureDTGetProperty(chosen, prop, &val, &sz) == kSuccess && sz > 1) {
		const char *s = (const char *)val;
		if (s[sz - 1] == 0) {
			const char *dup = oc_strdup(s, sz - 1);
			if (dup != NULL) {
				return dup;
			}
		}
	}
	return fallback;
}

static bool
darwin_opencore_import(struct darwin_board *out)
{
	DTEntry chosen;
	const void *val;
	unsigned int sz = 0;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess) {
		return false;
	}
	if (SecureDTGetProperty(chosen, "opencore-board", &val, &sz) != kSuccess || sz == 0) {
		return false;
	}
	return opencore_import_text((const char *)val, sz, out);
}

static bool
darwin_uefi_import(struct darwin_board *out)
{
	DTEntry chosen;
	uint32_t ufs_irq = 0, uefi_fdt = 0, charger = 0, fb_present = 0, epss = 0, tlmm = 0, virtio_mmio = 0, virtio_n = 0;
	uint64_t ufs_base = 0;
	const void *val;
	unsigned int sz = 0;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess) {
		return false;
	}
	(void)dt_chosen_u32(chosen, "uefi-fdt-found", &uefi_fdt);
	(void)dt_chosen_u64(chosen, "uefi-ufs-base", &ufs_base);
	(void)dt_chosen_u32(chosen, "uefi-ufs-irq", &ufs_irq);
	(void)dt_chosen_u32(chosen, "uefi-charger", &charger);
	if (uefi_fdt == 0 && ufs_base == 0 && charger == 0) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	oc_strings_used = 0;
	out->name = dt_chosen_str(chosen, "uefi-board-name", dt_chosen_str(chosen, "darwin-board", "uefi-generic"));
	out->description = dt_chosen_str(chosen, "uefi-board-desc", "UEFI DeviceTree Board");
	out->soc = dt_chosen_str(chosen, "uefi-soc", "unknown");
	out->platform.ufs = ufs_base;
	out->platform.ufs_irq = ufs_irq;
	if (charger != 0) {
		out->features |= DARWIN_HAS_BATTERY_UEFI;
	}
	if (dt_chosen_u32(chosen, "uefi-cpufreq-epss", &epss) && epss != 0) {
		out->cpufreq.epss = epss;
		out->cpufreq.epss_domain_size = 0x1000;
		out->features |= DARWIN_HAS_CPUFREQ_EPSS;
	}
	if (SecureDTGetProperty(chosen, "uefi-cpufreq-domain-cores", &val, &sz) == kSuccess && sz >= 1 && sz <= DARWIN_CPU_GROUPS) {
		memcpy(out->cpufreq.domain_cores, val, sz);
	}
	if (dt_chosen_u32(chosen, "uefi-tlmm", &tlmm) && tlmm != 0) {
		out->pins.tlmm = tlmm;
	}
	if (dt_chosen_u32(chosen, "uefi-virtio-mmio", &virtio_mmio) && virtio_mmio != 0) {
		(void)dt_chosen_u32(chosen, "uefi-virtio-transports", &virtio_n);
		out->virtio.mmio = virtio_mmio;
		out->virtio.transports = virtio_n != 0 ? virtio_n : 32;
		out->features |= DARWIN_HAS_VIRTIO;
	}
	if (dt_chosen_u32(chosen, "uefi-fb-present", &fb_present) && fb_present != 0) {
		out->backlight.type = DARWIN_BACKLIGHT_SOFT;
	}
	return true;
}
