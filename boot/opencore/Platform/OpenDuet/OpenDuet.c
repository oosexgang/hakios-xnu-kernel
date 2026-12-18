/*
 * OpenDuet: a UEFI of OpenCore's own for Snapdragon phones, in place of a per-phone Mu-Silicium.
 *
 * A phone's ABL starts it as it starts Linux (`fastboot boot`), with the device tree it gives every Linux kernel: the
 * phone's memory and its reserved regions are in that tree, on every Snapdragon, so nothing here is per phone. What it
 * does, in order:
 *
 *   1. reads the tree: the RAM, the reserved regions, the UART (QEMU), how PSCI is called;
 *   2. maps the RAM that is free 1:1, cached, and nothing that is reserved (a cached mapping of a protected region
 *      faults on a Qualcomm phone the moment the CPU reads ahead into it); the screen uncached; the turns the MMU on;
 *   3. copies the payload OpenCore put behind it (the XNUP container: loader, kernel, RAM disk, boot arguments) to
 *      where the loader looks for it;
 *   4. builds the UEFI the loader needs -- the memory map, page and pool allocation, the screen (GOP, the framebuffer
 *      the phone's own bootloader left lit), a timer, text out, reset through PSCI -- and nothing else;
 *   5. loads the loader (a PE32+ program: HackiOS's loader.efi) and starts it, as any UEFI would.
 *
 * Where it stands is painted as stripes across the top of the screen (white, blue, green, yellow), and a fault as a
 * red screen, so that a phone with no serial port shows how far it came.
 */
#include "Efi.h"

/* --- what OpenCore writes into the image (OpenDuet.S, 0x40) --------------------------------------------------- */
struct duet_config {
	char magic[4];                  /* "ODCF" */
	uint32_t version;
	uint64_t payload_offset;        /* where the payload starts in the image as ABL put it; 0: none */
	uint64_t payload_base;          /* where the loader looks for it (HackiOS: PAYLOAD_BASE) */
	uint64_t payload_max;           /* the room kept for it there */
	uint64_t fb_base;               /* the framebuffer the phone's bootloader left lit; 0: no screen */
	uint32_t fb_width, fb_height, fb_stride, fb_bpp;        /* pixels, pixels, pixels a line, bits a pixel */
	uint64_t uart_base;             /* a PL011's registers; 0: the tree's, if it has one */
	uint32_t flags, pad;
	uint64_t epoch;                 /* seconds since 1970 when OpenCore packed the image; 0: no clock */
};
extern struct duet_config duet_config;

extern uint8_t _head[], _image_end[];
void duet_mmu_on(uint64_t table, uint64_t tcr, uint64_t mair);
uint64_t duet_smc(uint64_t fn, uint64_t a, uint64_t b, uint64_t c);
uint64_t duet_hvc(uint64_t fn, uint64_t a, uint64_t b, uint64_t c);
efi_status duet_call_image(efi_handle image, efi_system_table *st, uint64_t entry);
void duet_main(const uint8_t *dtb, uint8_t *base);
void duet_fault(uint64_t vector, uint64_t esr, uint64_t elr, uint64_t far);

#define PAGE            4096ULL
#define MiB             (1ULL << 20)
#define GiB             (1ULL << 30)
#define READ_SYSREG(r)  ({ uint64_t v; __asm__ volatile ("mrs %0, " #r : "=r"(v)); v; })

/* --- memory, strings: no libc here, and until the MMU is on every access must be aligned --------------------- */
void *memset(void *to, int value, size_t n)
{
	uint8_t *t = to;

	if (((uintptr_t)t & 7) == 0 && value == 0) {
		for (; n >= 8; n -= 8, t += 8) {
			*(volatile uint64_t *)t = 0;
		}
	}
	while (n--) {
		*(volatile uint8_t *)t++ = (uint8_t)value;
	}
	return to;
}

void *memmove(void *to, const void *from, size_t n)
{
	uint8_t *t = to;
	const uint8_t *f = from;

	if (t == f || n == 0) {
		return to;
	}
	if (t < f || t >= f + n) {
		if ((((uintptr_t)t | (uintptr_t)f) & 7) == 0) {
			for (; n >= 8; n -= 8, t += 8, f += 8) {
				*(volatile uint64_t *)t = *(const volatile uint64_t *)f;
			}
		}
		while (n--) {
			*(volatile uint8_t *)t++ = *f++;
		}
	} else {
		t += n;
		f += n;
		while (n--) {
			*(volatile uint8_t *)--t = *--f;
		}
	}
	return to;
}

void *memcpy(void *to, const void *from, size_t n)
{
	return memmove(to, from, n);
}

static int bytes_same(const void *a, const void *b, size_t n)
{
	const uint8_t *x = a, *y = b;

	while (n--) {
		if (*x++ != *y++) {
			return 0;
		}
	}
	return 1;
}

static size_t cstrlen(const char *s)
{
	size_t n = 0;

	while (s[n]) {
		n++;
	}
	return n;
}

static int starts(const char *s, const char *prefix)
{
	return bytes_same(s, prefix, cstrlen(prefix));
}

/* --- the UART (QEMU's PL011; a phone has none OpenDuet can use) ------------------------------------------------ */
static volatile uint32_t *uart;
static void screen_putc(char c);

static void putc_(char c)
{
	screen_putc(c);
	if (uart == NULL) {
		return;
	}
	if (c == '\n') {
		putc_('\r');
	}
	while (uart[0x18 / 4] & (1 << 5)) {
	}
	uart[0] = (uint32_t)(uint8_t)c;
}

static void puts_(const char *s)
{
	while (*s) {
		putc_(*s++);
	}
}

static void puthex(uint64_t v)
{
	puts_("0x");
	for (int i = 60; i >= 0; i -= 4) {
		putc_("0123456789abcdef"[(v >> i) & 15]);
	}
}

static void say(const char *what, uint64_t value)
{
	puts_("OpenDuet: ");
	puts_(what);
	puts_(" ");
	puthex(value);
	puts_("\n");
}

/* --- the screen: stripes for where it stands --------------------------------------------------------------- */
static int screen_ready;

static void stripe(unsigned n, uint32_t rgb)
{
	struct duet_config *c = &duet_config;

	if (!screen_ready || c->fb_base == 0 || c->fb_bpp != 32) {
		return;
	}
	for (uint32_t y = n * 12; y < n * 12 + 10 && y < c->fb_height; y++) {
		volatile uint32_t *row = (volatile uint32_t *)(uintptr_t)(c->fb_base + (uint64_t)y * c->fb_stride * 4);
		for (uint32_t x = 0; x < c->fb_width; x++) {
			row[x] = rgb;
		}
	}
}

/* --- the screen: text, for what stopped OpenDuet on a phone with no serial port -------------------------------- */
/* 5 x 7 capitals, figures and a few marks, ' ' to 'Z' (a row's bit 4 is its left pixel); small letters are drawn as
 * capitals, and what has no glyph as ? */
static const uint8_t font[59][7] = {
	{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },   /*   */
	{ 0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04 },   /* ! */
	{ 0 },                                         /* ": drawn as ? */
	{ 0 },                                         /* #: drawn as ? */
	{ 0 },                                         /* $: drawn as ? */
	{ 0 },                                         /* %: drawn as ? */
	{ 0 },                                         /* &: drawn as ? */
	{ 0x0c, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00 },   /* ' */
	{ 0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02 },   /* ( */
	{ 0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08 },   /* ) */
	{ 0 },                                         /* star: drawn as ? */
	{ 0x00, 0x04, 0x04, 0x1f, 0x04, 0x04, 0x00 },   /* + */
	{ 0x00, 0x00, 0x00, 0x00, 0x0c, 0x04, 0x08 },   /* , */
	{ 0x00, 0x00, 0x00, 0x1f, 0x00, 0x00, 0x00 },   /* - */
	{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x0c },   /* . */
	{ 0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x00 },   /* slash */
	{ 0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e },   /* 0 */
	{ 0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e },   /* 1 */
	{ 0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f },   /* 2 */
	{ 0x1f, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0e },   /* 3 */
	{ 0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02 },   /* 4 */
	{ 0x1f, 0x10, 0x1e, 0x01, 0x01, 0x11, 0x0e },   /* 5 */
	{ 0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e },   /* 6 */
	{ 0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 },   /* 7 */
	{ 0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e },   /* 8 */
	{ 0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x0c },   /* 9 */
	{ 0x00, 0x0c, 0x0c, 0x00, 0x0c, 0x0c, 0x00 },   /* : */
	{ 0 },                                         /* ;: drawn as ? */
	{ 0 },                                         /* <: drawn as ? */
	{ 0x00, 0x00, 0x1f, 0x00, 0x1f, 0x00, 0x00 },   /* = */
	{ 0 },                                         /* >: drawn as ? */
	{ 0x0e, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04 },   /* ? */
	{ 0 },                                         /* @: drawn as ? */
	{ 0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11 },   /* A */
	{ 0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e },   /* B */
	{ 0x0e, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0e },   /* C */
	{ 0x1e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1e },   /* D */
	{ 0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x1f },   /* E */
	{ 0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x10 },   /* F */
	{ 0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0f },   /* G */
	{ 0x11, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11 },   /* H */
	{ 0x0e, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e },   /* I */
	{ 0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0c },   /* J */
	{ 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 },   /* K */
	{ 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f },   /* L */
	{ 0x11, 0x1b, 0x15, 0x15, 0x11, 0x11, 0x11 },   /* M */
	{ 0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11 },   /* N */
	{ 0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e },   /* O */
	{ 0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10 },   /* P */
	{ 0x0e, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0d },   /* Q */
	{ 0x1e, 0x11, 0x11, 0x1e, 0x14, 0x12, 0x11 },   /* R */
	{ 0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e },   /* S */
	{ 0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 },   /* T */
	{ 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e },   /* U */
	{ 0x11, 0x11, 0x11, 0x11, 0x11, 0x0a, 0x04 },   /* V */
	{ 0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0a },   /* W */
	{ 0x11, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x11 },   /* X */
	{ 0x11, 0x11, 0x0a, 0x04, 0x04, 0x04, 0x04 },   /* Y */
	{ 0x1f, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1f },   /* Z */
};
static unsigned text_line;

static void draw_char(uint64_t x0, uint64_t y0, unsigned scale, char ch, uint32_t rgb)
{
	struct duet_config *c = &duet_config;
	unsigned code = (unsigned char)ch;

	if (code >= 'a' && code <= 'z') {
		code -= 'a' - 'A';
	}
	if (code < ' ' || code > 'Z') {
		code = '?';
	}
	uint8_t lit = 0;
	for (unsigned row = 0; row < 7; row++) {
		lit |= font[code - ' '][row];
	}
	if (!lit && code != ' ') {
		code = '?';                     /* (a mark with no glyph) */
	}
	for (unsigned row = 0; row < 7; row++) {
		for (unsigned col = 0; col < 5; col++) {
			if (!(font[code - ' '][row] & (0x10 >> col))) {
				continue;
			}
			for (unsigned dy = 0; dy < scale; dy++) {
				uint64_t y = y0 + row * scale + dy;
				volatile uint32_t *line = (volatile uint32_t *)(uintptr_t)(c->fb_base + y * c->fb_stride * 4);
				for (unsigned dx = 0; dx < scale && x0 + col * scale + dx < c->fb_width && y < c->fb_height; dx++) {
					line[x0 + col * scale + dx] = rgb;
				}
			}
		}
	}
}

/* The console on the screen: what OpenDuet and the loader write (the loader's log comes through ConOut), grey, small,
 * below the stripes; at the bottom it starts again at the top, the line after the newest one cleared. A phone has no
 * serial port: without this the loader's reason for a reset is seen nowhere. */
static unsigned con_col, con_row;
static int con_started;

static void screen_clear_row(uint64_t y0, uint64_t height)
{
	struct duet_config *c = &duet_config;

	for (uint64_t y = y0; y < y0 + height && y < c->fb_height; y++) {
		volatile uint32_t *line = (volatile uint32_t *)(uintptr_t)(c->fb_base + y * c->fb_stride * 4);
		for (uint32_t x = 0; x < c->fb_width; x++) {
			line[x] = 0;
		}
	}
}

static void screen_putc(char ch)
{
	struct duet_config *c = &duet_config;
	const unsigned scale = 2, cell_w = 6 * scale, cell_h = 9 * scale;
	const uint64_t top = 8 * 12 + 4;

	if (!screen_ready || c->fb_base == 0 || c->fb_bpp != 32 || c->fb_height < top + 2 * cell_h) {
		return;
	}
	unsigned columns = c->fb_width / cell_w, rows = (unsigned)((c->fb_height - top) / cell_h);
	if (!con_started) {
		con_started = 1;
		screen_clear_row(top, 2 * cell_h);
	}
	if (ch == '\r') {
		con_col = 0;
		return;
	}
	if (ch == '\n' || con_col >= columns) {
		con_col = 0;
		con_row = (con_row + 1) % rows;
		screen_clear_row(top + (uint64_t)con_row * cell_h, cell_h);
		screen_clear_row(top + (uint64_t)((con_row + 1) % rows) * cell_h, cell_h);
		if (ch == '\n') {
			return;
		}
	}
	draw_char((uint64_t)con_col * cell_w, top + (uint64_t)con_row * cell_h, scale, ch, 0xc0c0c0);
	con_col++;
}

/* TEXT on the screen below the stripes, white, a line at a time, wrapped at the screen's edge */
static void show_text(const char *text)
{
	struct duet_config *c = &duet_config;

	if (!screen_ready || c->fb_base == 0 || c->fb_bpp != 32) {
		return;
	}
	unsigned scale = c->fb_width / 240 > 2 ? c->fb_width / 240 : 2;
	unsigned columns = c->fb_width / (6 * scale) - 2, column = 0;
	if (text_line == 0) {
		screen_clear_row(8 * 12, c->fb_height - 8 * 12);     /* (the console's lines under it: the reason on black) */
	}
	for (; *text; text++) {
		if (column == columns) {
			column = 0;
			text_line++;
		}
		uint64_t y = 8 * 12 + 4 * scale + text_line * 10 * scale;
		if (y + 7 * scale >= c->fb_height) {
			return;
		}
		draw_char((column + 1) * 6 * scale, y, scale, *text, 0xffffff);
		column++;
	}
	text_line++;
}

static void show_value(const char *what, uint64_t value)
{
	char line[96];
	size_t n = 0;

	while (*what && n < sizeof(line) - 20) {
		line[n++] = *what++;
	}
	line[n++] = ' ';
	line[n++] = '0';
	line[n++] = 'X';
	for (int i = 60; i >= 0; i -= 4) {
		line[n++] = "0123456789ABCDEF"[(value >> i) & 15];
	}
	line[n] = '\0';
	show_text(line);
}

static void fail(const char *why, uint64_t value)
{
	say(why, value);
	for (unsigned n = 0; n < 8; n++) {
		stripe(n, 0xff0000);
	}
	if (text_line == 0) {
		show_text("OPENDUET STOPPED:");
	}
	show_text(why);
	show_value("  VALUE", value);
	for (;;) {
		__asm__ volatile ("wfe");
	}
}

void duet_fault(uint64_t vector, uint64_t esr, uint64_t elr, uint64_t far)
{
	say("fault, vector", vector);
	say("  ESR", esr);
	say("  ELR", elr);
	show_text("OPENDUET STOPPED: A FAULT");
	show_value("VECTOR", vector);
	show_value("ESR", esr);
	show_value("ELR", elr);
	fail("  FAR", far);
}

/* --- the device tree ------------------------------------------------------------------------------------------ */
#define FDT_BEGIN_NODE  1
#define FDT_END_NODE    2
#define FDT_PROP        3
#define FDT_NOP         4
#define FDT_END         9

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint64_t cells(const uint8_t *p, uint32_t n)
{
	uint64_t v = 0;

	for (uint32_t i = 0; i < n; i++) {
		v = v << 32 | be32(p + 4 * i);
	}
	return v;
}

struct range {
	uint64_t base, end;
};

#define MAX_RANGES      256     /* (a Snapdragon 8 Gen 2's tree has some 90 reserved regions) */
static struct range ram[MAX_RANGES], reserved[MAX_RANGES];
static unsigned ram_count, reserved_count;
static int psci_hvc;
static int hyp_watchdog;
static uint64_t usb_dwc3[4];            /* the USB controllers (snps,dwc3) the tree has on: their registers */
static unsigned usb_dwc3_count;
static uint64_t ufs_hc;                 /* the UFS host controller (qcom,ufshc, its first reg), not disabled */           /* the tree has Qualcomm's hypervisor watchdog (qcom,hh-watchdog, qcom,gh-watchdog) */

static void add_range(struct range *list, unsigned *count, uint64_t base, uint64_t size)
{
	if (size == 0 || *count >= MAX_RANGES) {
		return;
	}
	list[*count].base = base;
	list[*count].end = base + size;
	(*count)++;
}

static void read_tree(const uint8_t *dtb)
{
	uint32_t off_struct = be32(dtb + 8), off_strings = be32(dtb + 12), off_rsv = be32(dtb + 16);
	const uint8_t *p = dtb + off_struct, *strings = dtb + off_strings;
	const char *names[16];
	uint32_t addr_cells[16], size_cells[16];
	uint64_t node_reg[16];
	uint8_t node_pl011[16];
	uint8_t node_dwc3[16], node_ufs[16], node_off[16];    /* (a dwc3 node; a node with status "disabled", which its children are too) */
	int depth = -1;

	const uint8_t *end = dtb + be32(dtb + 4);       /* (totalsize: nothing is read past it) */

	if (off_struct >= be32(dtb + 4) || off_strings >= be32(dtb + 4) || off_rsv >= be32(dtb + 4)) {
		fail("the device tree's header points outside it", be32(dtb + 4));
	}
	/* the header's own reservations */
	for (const uint8_t *r = dtb + off_rsv; r + 16 <= end; r += 16) {
		uint64_t base = cells(r, 2), size = cells(r + 8, 2);
		if (base == 0 && size == 0) {
			break;
		}
		add_range(reserved, &reserved_count, base, size);
	}
	addr_cells[0] = 2;
	size_cells[0] = 1;
	for (;;) {
		if (p + 4 > end) {
			fail("the device tree runs past its end", (uint64_t)(p - dtb));
		}
		uint32_t token = be32(p);
		p += 4;
		if (token == FDT_BEGIN_NODE) {
			const char *name = (const char *)p;
			p += (cstrlen(name) + 4) & ~3UL;
			if (++depth >= 15) {
				fail("the tree is too deep", (uint64_t)depth);
			}
			names[depth] = name;
			node_reg[depth] = 0;
			node_pl011[depth] = 0;
			node_dwc3[depth] = 0;
			node_ufs[depth] = 0;
			node_off[depth] = depth > 0 && node_off[depth - 1];
			/* a node's children are read with its own #cells; until it says, the defaults */
			addr_cells[depth + 1] = 2;
			size_cells[depth + 1] = 1;
		} else if (token == FDT_END_NODE) {
			if (depth >= 0 && node_pl011[depth] && duet_config.uart_base == 0) {
				duet_config.uart_base = node_reg[depth];
			}
			if (depth >= 0 && node_dwc3[depth] && !node_off[depth] && node_reg[depth] &&
			    usb_dwc3_count < sizeof(usb_dwc3) / sizeof(usb_dwc3[0])) {
				usb_dwc3[usb_dwc3_count++] = node_reg[depth];
			}
			if (depth >= 0 && node_ufs[depth] && !node_off[depth] && node_reg[depth] && ufs_hc == 0) {
				ufs_hc = node_reg[depth];
			}
			depth--;
		} else if (token == FDT_PROP) {
			uint32_t len = be32(p), nameoff = be32(p + 4);
			const uint8_t *value = p + 8;
			const char *prop = (const char *)strings + nameoff;
			if (value + len > end || strings + nameoff >= end) {
				fail("a device tree property runs past its end", (uint64_t)(p - dtb));
			}
			p += 8 + (((uint64_t)len + 3) & ~3ULL);
			if (depth < 0) {
				continue;
			}
			if (bytes_same(prop, "#address-cells", 15)) {
				addr_cells[depth + 1] = be32(value);
			} else if (bytes_same(prop, "#size-cells", 12)) {
				size_cells[depth + 1] = be32(value);
			} else if (bytes_same(prop, "reg", 4) && depth >= 1) {
				uint32_t ac = addr_cells[depth], sc = size_cells[depth], step = 4 * (ac + sc);
				if (len >= 4 * ac) {
					node_reg[depth] = cells(value, ac);
				}
				int is_memory = depth == 1 && starts(names[1], "memory");
				int is_reserved = depth == 2 && starts(names[1], "reserved-memory");
				for (uint32_t at = 0; step && at + step <= len; at += step) {
					uint64_t base = cells(value + at, ac), size = cells(value + at + 4 * ac, sc);
					if (is_memory) {
						add_range(ram, &ram_count, base, size);
					} else if (is_reserved) {
						add_range(reserved, &reserved_count, base, size);
					}
				}
			} else if (bytes_same(prop, "compatible", 11) && depth >= 1) {
				for (uint32_t at = 0; at < len; at += (uint32_t)cstrlen((const char *)value + at) + 1) {
					if (bytes_same(value + at, "arm,pl011", 10)) {
						node_pl011[depth] = 1;  /* (its reg is taken when the node ends) */
					}
					if (bytes_same(value + at, "qcom,ufshc", 11)) {
						node_ufs[depth] = 1;
					}
					if (bytes_same(value + at, "snps,dwc3", 10)) {
						node_dwc3[depth] = 1;
					}
					if (bytes_same(value + at, "qcom,hh-watchdog", 17) ||
					    bytes_same(value + at, "qcom,gh-watchdog", 17)) {
						hyp_watchdog = 1;
					}
				}
			} else if (bytes_same(prop, "status", 7) && depth >= 0) {
				node_off[depth] |= bytes_same(value, "disabled", 9);
			} else if (bytes_same(prop, "method", 7) && depth == 1 && starts(names[1], "psci")) {
				psci_hvc = bytes_same(value, "hvc", 4);
			}
		} else if (token == FDT_NOP) {
			continue;
		} else {
			break;                  /* FDT_END, or a tree that is not whole */
		}
	}
}

/* --- free memory: the RAM less every reserved region, by pages ------------------------------------------------- */
static struct range usable[MAX_RANGES * 2];
static unsigned usable_count;

static void subtract(uint64_t base, uint64_t end)
{
	base &= ~(PAGE - 1);
	end = (end + PAGE - 1) & ~(PAGE - 1);
	for (unsigned i = 0; i < usable_count; i++) {
		struct range *u = &usable[i];
		if (end <= u->base || base >= u->end) {
			continue;
		}
		if (base <= u->base && end >= u->end) {             /* all of it */
			usable[i--] = usable[--usable_count];
		} else if (base <= u->base) {
			u->base = end;
		} else if (end >= u->end) {
			u->end = base;
		} else if (usable_count < MAX_RANGES * 2) {         /* a hole in the middle */
			usable[usable_count].base = end;
			usable[usable_count++].end = u->end;
			u->end = base;
		}
	}
}

static int is_usable(uint64_t base, uint64_t end)
{
	for (unsigned i = 0; i < usable_count; i++) {
		if (base >= usable[i].base && end <= usable[i].end) {
			return 1;
		}
	}
	return 0;
}

static int touches_ram(uint64_t base, uint64_t end)
{
	for (unsigned i = 0; i < ram_count; i++) {
		if (base < ram[i].end && end > ram[i].base) {
			return 1;
		}
	}
	return 0;
}

static int in_fb(uint64_t base, uint64_t end)
{
	struct duet_config *c = &duet_config;
	uint64_t lo = c->fb_base & ~(PAGE - 1);
	uint64_t hi = c->fb_base + (uint64_t)c->fb_stride * c->fb_height * (c->fb_bpp / 8);

	return c->fb_base && base < hi && end > lo;
}

/* --- the page tables: 39 bits, 4K pages, 1:1 ----------------------------------------------------------------- */
#define ATTR_DEVICE     (3ULL << 2)     /* MAIR index 3: Device-nGnRE */
#define ATTR_WB         (1ULL << 2)     /* index 1: normal, write-back */
#define ATTR_NC         (2ULL << 2)     /* index 2: normal, not cached */
#define PTE_AF          (1ULL << 10)
#define PTE_ISH         (3ULL << 8)
#define PTE_XN          (3ULL << 53)
#define MAX_TABLES      320

static uint64_t tables[MAX_TABLES][512] __attribute__((aligned(4096)));
static unsigned tables_used;

static uint64_t *new_table(void)
{
	if (tables_used >= MAX_TABLES) {
		fail("out of page tables", tables_used);
	}
	return tables[tables_used++];   /* (in the bss: zeros) */
}

static uint64_t page_attrs(uint64_t base, uint64_t end)
{
	if (is_usable(base, end)) {
		return ATTR_WB | PTE_ISH | PTE_AF;
	}
	if (in_fb(base, end)) {
		return ATTR_NC | PTE_ISH | PTE_AF | PTE_XN;
	}
	if (!touches_ram(base, end)) {
		return ATTR_DEVICE | PTE_AF | PTE_XN;
	}
	return 0;                       /* reserved RAM: not mapped at all */
}

static void map_all(void)
{
	uint64_t *l1 = new_table();

	for (uint64_t g = 0; g < 512; g++) {
		uint64_t gb = g * GiB;
		if (!touches_ram(gb, gb + GiB) && !in_fb(gb, gb + GiB)) {
			if (gb < 4 * GiB) {     /* the peripherals' registers: below the RAM on every phone */
				l1[g] = gb | ATTR_DEVICE | PTE_AF | PTE_XN | 1;
			}
			continue;
		}
		uint64_t *l2 = new_table();
		l1[g] = (uint64_t)(uintptr_t)l2 | 3;
		for (uint64_t b = 0; b < 512; b++) {
			uint64_t block = gb + b * 2 * MiB, end = block + 2 * MiB;
			if (is_usable(block, end)) {
				l2[b] = block | ATTR_WB | PTE_ISH | PTE_AF | 1;
			} else if (!touches_ram(block, end) && !in_fb(block, end)) {
				l2[b] = block | ATTR_DEVICE | PTE_AF | PTE_XN | 1;
			} else {
				/* a block partly free, partly reserved, or the screen's: page by page */
				uint64_t *l3 = new_table();
				int any = 0;
				for (uint64_t p = 0; p < 512; p++) {
					uint64_t page = block + p * PAGE, a = page_attrs(page, page + PAGE);
					if (a) {
						l3[p] = page | a | 3;
						any = 1;
					}
				}
				if (any) {
					l2[b] = (uint64_t)(uintptr_t)l3 | 3;
				} else {
					tables_used--;  /* (all reserved: nothing mapped, the table given back) */
				}
			}
		}
	}
	uint64_t pa_range = READ_SYSREG(ID_AA64MMFR0_EL1) & 7;
	if (pa_range > 5) {
		pa_range = 5;
	}
	uint64_t tcr = 25 | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | (0ULL << 14) | (1ULL << 23) | (pa_range << 32);
	uint64_t mair = 0x00ULL | 0xffULL << 8 | 0x44ULL << 16 | 0x04ULL << 24;
	/* what was written with the cache off is in memory; lines left from before ABL handed over are not to be
	 * read in its place once the cache is on */
	for (uint8_t *p = _head; p < _image_end; p += 64) {
		__asm__ volatile ("dc ivac, %0" : : "r"(p) : "memory");
	}
	__asm__ volatile ("dsb sy" : : : "memory");
	duet_mmu_on((uint64_t)(uintptr_t)l1, tcr, mair);
}

/* --- the memory map the loader is given ---------------------------------------------------------------------- */
#define MAX_DESCRIPTORS 256
static efi_memory_descriptor map[MAX_DESCRIPTORS];
static unsigned map_count;
static uint64_t map_key = 1;

static void map_insert(uint64_t base, uint64_t pages, uint32_t type)
{
	unsigned i = map_count;

	if (pages == 0 || map_count >= MAX_DESCRIPTORS) {
		return;
	}
	while (i > 0 && map[i - 1].physical_start > base) {
		map[i] = map[i - 1];
		i--;
	}
	memset(&map[i], 0, sizeof(map[i]));
	map[i].type = type;
	map[i].physical_start = base;
	map[i].virtual_start = base;
	map[i].pages = pages;
	map[i].attribute = EFI_MEMORY_WB;
	map_count++;
	map_key++;
}

/* neighbours of one type and one attribute, end to end, made one descriptor: the map stays short */
static void map_merge(void)
{
	unsigned out = 0;

	for (unsigned i = 0; i < map_count; i++) {
		efi_memory_descriptor *last = out ? &map[out - 1] : NULL;
		if (map[i].pages == 0) {
			continue;
		}
		if (last && last->type == map[i].type && last->attribute == map[i].attribute &&
		    last->physical_start + last->pages * PAGE == map[i].physical_start) {
			last->pages += map[i].pages;
			continue;
		}
		map[out++] = map[i];
	}
	map_count = out;
}

/* [base, base + pages), all inside one descriptor of one of FROM_TYPES (a bit each), given TYPE; 0 if it is not */
static int map_retype(uint64_t base, uint64_t pages, uint32_t from_types, uint32_t type)
{
	uint64_t end = base + pages * PAGE;

	if ((base & (PAGE - 1)) || pages == 0 || end < base) {
		return 0;
	}
	/* (room for the two descriptors a split can add: none is lost when the map is full) */
	if (map_count + 2 > MAX_DESCRIPTORS) {
		return 0;
	}
	for (unsigned i = 0; i < map_count; i++) {
		efi_memory_descriptor *d = &map[i];
		uint64_t d_end = d->physical_start + d->pages * PAGE;
		uint32_t was = d->type;
		if (d->type >= 32 || !(from_types & (1u << d->type)) || base < d->physical_start || end > d_end) {
			continue;
		}
		uint64_t before = (base - d->physical_start) / PAGE, after = (d_end - end) / PAGE;
		d->pages = before;
		if (before == 0) {
			d->type = type;
			d->physical_start = base;
			d->virtual_start = base;
			d->pages = pages;
		} else {
			map_insert(base, pages, type);
		}
		map_insert(end, after, was);
		map_merge();
		map_key++;
		return 1;
	}
	return 0;
}

/* [base, base + pages) out of the free memory it lies in, given TYPE; 0 if it is not all free */
static int map_take(uint64_t base, uint64_t pages, uint32_t type)
{
	return map_retype(base, pages, 1u << EfiConventionalMemory, type);
}

/* the free memory there is, as the map's conventional memory, and what is in use carved from it */
static void map_build(const uint8_t *dtb, uint8_t *base, uint64_t image_bytes)
{
	for (unsigned i = 0; i < usable_count; i++) {
		map_insert(usable[i].base, (usable[i].end - usable[i].base) / PAGE, EfiConventionalMemory);
	}
	uint64_t at = (uint64_t)(uintptr_t)base & ~(PAGE - 1);
	map_take(at, ((uint64_t)(uintptr_t)base + image_bytes - at + PAGE - 1) / PAGE, EfiBootServicesCode);
	at = (uint64_t)(uintptr_t)dtb & ~(PAGE - 1);
	map_take(at, ((uint64_t)(uintptr_t)dtb + be32(dtb + 4) - at + PAGE - 1) / PAGE, EfiBootServicesData);
}

/* --- the boot services ---------------------------------------------------------------------------------------- */
static efi_status bs_allocate_pages(int how, int type, uint64_t pages, uint64_t *memory)
{
	if (memory == NULL || pages == 0) {
		return EFI_INVALID_PARAMETER;
	}
	if (how == AllocateAddress) {
		return map_take(*memory, pages, (uint32_t)type) ? EFI_SUCCESS : EFI_NOT_FOUND;
	}
	uint64_t limit = how == AllocateMaxAddress ? *memory : ~0ULL;
	/* from the top of the highest free range that has room, as EDK2 does */
	for (int i = (int)map_count - 1; i >= 0; i--) {
		efi_memory_descriptor *d = &map[i];
		uint64_t top = d->physical_start + d->pages * PAGE;
		if (d->type != EfiConventionalMemory) {
			continue;
		}
		if (top - 1 > limit) {
			top = (limit + 1) & ~(PAGE - 1);
		}
		if (top < d->physical_start + pages * PAGE) {
			continue;
		}
		uint64_t at = (top - pages * PAGE) & ~(64 * 1024 - 1);  /* (64K: a PE image's sections line up) */
		if (at < d->physical_start) {
			at = top - pages * PAGE;
		}
		if (map_take(at, pages, (uint32_t)type)) {
			*memory = at;
			return EFI_SUCCESS;
		}
	}
	return EFI_OUT_OF_RESOURCES;
}

/* what AllocatePages and AllocatePool hand out: given back, it is free memory again */
#define FREEABLE ((1u << EfiLoaderCode) | (1u << EfiLoaderData) | (1u << EfiBootServicesCode) | \
		  (1u << EfiBootServicesData) | (1u << EfiRuntimeServicesCode) | (1u << EfiRuntimeServicesData))

static efi_status bs_free_pages(uint64_t memory, uint64_t pages)
{
	struct duet_config *c = &duet_config;

	/* (the payload's place is never given back: the loader reads the kernel from it) */
	if (memory < c->payload_base + c->payload_max && memory + pages * PAGE > c->payload_base) {
		return EFI_INVALID_PARAMETER;
	}
	return map_retype(memory, pages, FREEABLE, EfiConventionalMemory) ? EFI_SUCCESS : EFI_NOT_FOUND;
}

static efi_status bs_get_memory_map(uint64_t *size, efi_memory_descriptor *out, uint64_t *key, uint64_t *desc_size,
    uint32_t *version)
{
	uint64_t need = map_count * sizeof(efi_memory_descriptor);

	if (size == NULL) {
		return EFI_INVALID_PARAMETER;
	}
	if (desc_size) {
		*desc_size = sizeof(efi_memory_descriptor);
	}
	if (version) {
		*version = 1;
	}
	if (*size < need) {
		*size = need + 4 * sizeof(efi_memory_descriptor);
		return EFI_BUFFER_TOO_SMALL;
	}
	if (out == NULL) {
		return EFI_INVALID_PARAMETER;
	}
	memcpy(out, map, need);
	*size = need;
	if (key) {
		*key = map_key;
	}
	return EFI_SUCCESS;
}

/* the pool: small allocations carved from 64 KiB chunks, one chunk at a time for each memory type, so that a
 * loader's many small allocations cost neither a page nor a memory map descriptor each; large ones are pages */
#define POOL_CHUNK_PAGES 16
#define POOL_SMALL (4 * PAGE)
static struct {
	uint32_t type;
	uint64_t at, end;
} pools[4];

static efi_status bs_allocate_pool(int type, uint64_t size, void **buffer)
{
	uint64_t need = (size + 16 + 15) & ~15ULL, at;

	if (buffer == NULL || size > (1ULL << 40)) {
		return EFI_INVALID_PARAMETER;
	}
	if (need <= POOL_SMALL) {
		unsigned i, free_slot = 4;
		for (i = 0; i < 4; i++) {
			if (pools[i].end && pools[i].type == (uint32_t)type) {
				break;
			}
			if (!pools[i].end && free_slot == 4) {
				free_slot = i;
			}
		}
		if (i == 4 || pools[i].end - pools[i].at < need) {
			i = i == 4 ? (free_slot == 4 ? 0 : free_slot) : i;
			if (bs_allocate_pages(AllocateAnyPages, type, POOL_CHUNK_PAGES, &at) != EFI_SUCCESS) {
				return EFI_OUT_OF_RESOURCES;
			}
			pools[i].type = (uint32_t)type;
			pools[i].at = at;
			pools[i].end = at + POOL_CHUNK_PAGES * PAGE;
		}
		at = pools[i].at;
		pools[i].at += need;
	} else if (bs_allocate_pages(AllocateAnyPages, type, (need + PAGE - 1) / PAGE, &at) != EFI_SUCCESS) {
		return EFI_OUT_OF_RESOURCES;
	}
	*(uint64_t *)(uintptr_t)at = size;
	*buffer = (void *)(uintptr_t)(at + 16);
	return EFI_SUCCESS;
}

/* a large allocation (its own pages) is given back; a small one stays in its chunk, which is reused only whole */
static efi_status bs_free_pool(void *buffer)
{
	if (buffer == NULL) {
		return EFI_INVALID_PARAMETER;
	}
	uint64_t at = (uint64_t)(uintptr_t)buffer - 16;
	uint64_t need = (*(uint64_t *)(uintptr_t)at + 16 + 15) & ~15ULL;
	if (need > POOL_SMALL && !(at & (PAGE - 1))) {
		bs_free_pages(at, (need + PAGE - 1) / PAGE);
	}
	return EFI_SUCCESS;
}

/* events: signalled by the program itself, or by their timer (SetTimer: relative or periodic, in 100 ns, read from
 * the generic timer when they are checked or waited on; no notify functions are called) */
static struct {
	uint8_t used, signalled;
	uint64_t due, period;                   /* counter ticks; due 0: no timer */
} events[64];
static unsigned events_used;

static efi_status bs_create_event_ex(uint32_t type, uint64_t tpl, void *fn, const void *ctx, const efi_guid *group,
    efi_event *event)
{
	(void)type;
	(void)tpl;
	(void)fn;
	(void)ctx;
	(void)group;
	if (event == NULL) {
		return EFI_INVALID_PARAMETER;
	}
	unsigned i = 0;
	while (i < events_used && events[i].used) {     /* (a closed one's place is taken again) */
		i++;
	}
	if (i >= sizeof(events) / sizeof(events[0])) {
		return EFI_OUT_OF_RESOURCES;
	}
	memset(&events[i], 0, sizeof(events[i]));
	events[i].used = 1;
	if (i == events_used) {
		events_used++;
	}
	*event = &events[i];
	return EFI_SUCCESS;
}

static efi_status bs_create_event(uint32_t type, uint64_t tpl, void *fn, void *ctx, efi_event *event)
{
	return bs_create_event_ex(type, tpl, fn, ctx, NULL, event);
}

static int event_index(efi_event event)
{
	for (unsigned i = 0; i < events_used; i++) {
		if (event == (efi_event)&events[i] && events[i].used) {
			return (int)i;
		}
	}
	return -1;
}

/* whether the event is signalled now: its timer, if it has one and is due, signals it (and a periodic one is set
 * again) */
static int event_ready(unsigned i)
{
	if (events[i].due && READ_SYSREG(CNTVCT_EL0) >= events[i].due) {
		events[i].signalled = 1;
		events[i].due = events[i].period ? READ_SYSREG(CNTVCT_EL0) + events[i].period : 0;
	}
	return events[i].signalled;
}

static efi_status bs_signal_event(efi_event event)
{
	int i = event_index(event);

	if (i < 0) {
		return EFI_INVALID_PARAMETER;
	}
	events[i].signalled = 1;
	return EFI_SUCCESS;
}

static efi_status bs_check_event(efi_event event)
{
	int i = event_index(event);

	if (i < 0) {
		return EFI_INVALID_PARAMETER;
	}
	if (event_ready((unsigned)i)) {
		events[i].signalled = 0;
		return EFI_SUCCESS;
	}
	return EFI_NOT_READY;
}

static efi_status bs_close_event(efi_event event)
{
	int i = event_index(event);

	if (i < 0) {
		return EFI_INVALID_PARAMETER;
	}
	events[i].used = 0;
	return EFI_SUCCESS;
}

enum { TimerCancel, TimerPeriodic, TimerRelative };

static efi_status bs_set_timer(efi_event event, int type, uint64_t time)
{
	int i = event_index(event);
	uint64_t freq = READ_SYSREG(CNTFRQ_EL0);
	/* 100 ns units to counter ticks, at least one */
	uint64_t ticks = freq / 10000000 * time + (freq % 10000000) * time / 10000000;

	if (i < 0 || type < TimerCancel || type > TimerRelative) {
		return EFI_INVALID_PARAMETER;
	}
	if (ticks == 0) {
		ticks = 1;
	}
	events[i].due = type == TimerCancel ? 0 : READ_SYSREG(CNTVCT_EL0) + ticks;
	events[i].period = type == TimerPeriodic ? ticks : 0;
	return EFI_SUCCESS;
}

/* the first of the events that is signalled, waited for; its signal is taken */
static efi_status bs_wait_for_event(uint64_t n, efi_event *list, uint64_t *index)
{
	if (n == 0 || list == NULL || index == NULL) {
		return EFI_INVALID_PARAMETER;
	}
	for (uint64_t k = 0; k < n; k++) {
		if (event_index(list[k]) < 0) {
			*index = k;
			return EFI_INVALID_PARAMETER;
		}
	}
	for (;;) {
		for (uint64_t k = 0; k < n; k++) {
			unsigned i = (unsigned)event_index(list[k]);
			if (event_ready(i)) {
				events[i].signalled = 0;
				*index = k;
				return EFI_SUCCESS;
			}
		}
	}
}

static efi_status bs_stall(uint64_t us)
{
	uint64_t freq = READ_SYSREG(CNTFRQ_EL0), start = READ_SYSREG(CNTVCT_EL0);
	uint64_t ticks = freq / 1000000 * us + (freq % 1000000) * us / 1000000;

	while (READ_SYSREG(CNTVCT_EL0) - start < ticks) {
	}
	return EFI_SUCCESS;
}

static efi_status bs_set_watchdog_timer(uint64_t timeout, uint64_t code, uint64_t size, char16 *data)
{
	(void)timeout;
	(void)code;
	(void)size;
	(void)data;
	return EFI_SUCCESS;             /* (there is no watchdog of UEFI's here to stop) */
}

static efi_status bs_get_next_monotonic_count(uint64_t *count)
{
	static uint64_t n;

	if (count == NULL) {
		return EFI_INVALID_PARAMETER;
	}
	*count = n++;
	return EFI_SUCCESS;
}

static efi_status bs_calculate_crc32(const void *data, uint64_t size, uint32_t *crc)
{
	const uint8_t *p = data;
	uint32_t c = 0xffffffffu;

	if (data == NULL || crc == NULL) {
		return EFI_INVALID_PARAMETER;
	}
	while (size--) {
		c ^= *p++;
		for (int k = 0; k < 8; k++) {
			c = (c >> 1) ^ (0xedb88320u & -(c & 1));
		}
	}
	*crc = ~c;
	return EFI_SUCCESS;
}

static void bs_copy_mem(void *to, const void *from, uint64_t n)
{
	memmove(to, from, n);
}

static void bs_set_mem(void *to, uint64_t n, uint8_t value)
{
	memset(to, value, n);
}

static uint64_t bs_raise_tpl(uint64_t tpl)
{
	(void)tpl;
	return 4;
}

static void bs_restore_tpl(uint64_t tpl)
{
	(void)tpl;
}

/* every service not given above answers that it is not there */
#define NOT_HERE(name, ...) static efi_status name(__VA_ARGS__) { return EFI_UNSUPPORTED; }
NOT_HERE(bs_install_protocol_interface, efi_handle *h, const efi_guid *g, int t, void *i)
NOT_HERE(bs_reinstall_protocol_interface, efi_handle h, const efi_guid *g, void *o, void *n)
NOT_HERE(bs_uninstall_protocol_interface, efi_handle h, const efi_guid *g, void *i)
NOT_HERE(bs_register_protocol_notify, const efi_guid *g, efi_event e, void **r)
NOT_HERE(bs_locate_device_path, const efi_guid *g, void **d, efi_handle *h)
NOT_HERE(bs_load_image, int b, efi_handle p, void *d, void *s, uint64_t n, efi_handle *h)
NOT_HERE(bs_start_image, efi_handle h, uint64_t *n, char16 **d)
NOT_HERE(bs_exit, efi_handle h, efi_status s, uint64_t n, char16 *d)
NOT_HERE(bs_unload_image, efi_handle h)
NOT_HERE(bs_connect_controller, efi_handle c, efi_handle *d, void *r, int x)
NOT_HERE(bs_disconnect_controller, efi_handle c, efi_handle d, efi_handle x)
NOT_HERE(bs_close_protocol, efi_handle h, const efi_guid *g, efi_handle a, efi_handle c)
NOT_HERE(bs_open_protocol_information, efi_handle h, const efi_guid *g, void **e, uint64_t *n)
NOT_HERE(bs_protocols_per_handle, efi_handle h, efi_guid ***g, uint64_t *n)

static efi_status bs_install_configuration_table(const efi_guid *guid, void *table)
{
	(void)guid;
	(void)table;
	return EFI_SUCCESS;
}

/* as the spec has it: a key from a memory map older than the last change is refused, and the caller reads the map
 * again (HackiOS's loader never calls it; another UEFI program, Linux's stub, GRUB, does) */
static efi_status bs_exit_boot_services(efi_handle image, uint64_t key)
{
	(void)image;
	return key == map_key ? EFI_SUCCESS : EFI_INVALID_PARAMETER;
}

/* --- the storage: the UFS controller ABL leaves running, its logical units as Block I/O --------------------------- */
/*
 * ABL leaves the UFS host controller on, its link up and its transfer request list running and idle (on redwood: HCE
 * 1, HCS 0x10f, UTRLRSR 1, the doorbell 0, interrupts off): it has just read the boot partition through it. OpenDuet
 * puts a list of its own in (one slot, command by command, polled), asks each logical unit 0-7 its size, and gives
 * those that answer as Block I/O, a whole unit each, with a device path that says its LUN; the loader reads their GPTs
 * itself. Reads are READ(10), writes WRITE(10), a flush SYNCHRONIZE CACHE(10). The controller is not coherent with
 * the caches (no dma-coherent in the tree): what it reads is cleaned to memory, what it wrote invalidated. Its DMA
 * goes below 4 GB, through a bounce buffer when the caller's is above or not aligned to 4 bytes.
 */
#define UFS_IS          0x20
#define UFS_HCS         0x30
#define UFS_HCE         0x34
#define UFS_UTRLBA      0x50
#define UFS_UTRLBAU     0x54
#define UFS_UTRLDBR     0x58
#define UFS_UTRLRSR     0x60
#define UFS_UTRLCNR     0x64
#define UFS_UCD_RESP    512             /* the response UPIU's place in the command descriptor */
#define UFS_UCD_PRDT    1024            /* the PRD table's */
#define UFS_UCD_BYTES   (4 * PAGE)
#define UFS_PRD_MAX     (256u << 10)
#define UFS_BOUNCE      (4u << 20)
#define UFS_UNITS       8
#define UFS_WRITES      1

enum { UFS_NONE, UFS_IN, UFS_OUT };

struct ufs_unit {
	efi_block_io bio;
	efi_block_io_media media;
	uint8_t path[10];               /* Messaging/UFS (PUN 0, the LUN), then the end */
	uint8_t lun;
};
static struct ufs_unit ufs_units[UFS_UNITS];
static unsigned ufs_unit_count;

/* a GPT partition of a unit: Block I/O inside it, Partition Info (the GPT entry), a device path (the unit's, then a hard
 * drive node) */
#define UFS_PARTS       160
struct ufs_part {
	efi_block_io bio;
	efi_block_io_media media;
	struct ufs_unit *unit;
	uint64_t start;
	uint8_t info[16 + 128];         /* revision, type 2 (GPT), system, reserved; the GPT entry as it is */
	uint8_t path[6 + 42 + 4];
};
static struct ufs_part ufs_parts[UFS_PARTS];
static unsigned ufs_part_count;
static volatile uint32_t *ufs;
static volatile uint32_t *ufs_list;
static uint8_t *ufs_ucd, *ufs_bounce;
static int ufs_dead;
static int ufs_quiet;                   /* (asking units 0-7 which there are: one that is not answers no, not said) */                    /* a command never came back: nothing more is sent */

static uint32_t ufs_rd(uint32_t reg)
{
	return ufs[reg / 4];
}

static void ufs_wr(uint32_t reg, uint32_t value)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	ufs[reg / 4] = value;
}

static void cache_flush(const void *at, uint64_t bytes)
{
	uint64_t a = (uint64_t)(uintptr_t)at & ~63ULL, end = (uint64_t)(uintptr_t)at + bytes;

	for (; a < end; a += 64) {
		__asm__ volatile ("dc civac, %0" :: "r"(a) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static uint64_t ufs_seconds_ticks(uint64_t s)
{
	return s * READ_SYSREG(CNTFRQ_EL0);
}

/* one command in slot 0, waited for: CDB, its direction, BYTES of DATA (DMA-able, below 4 GB) */
static efi_status ufs_command(uint8_t lun, const uint8_t *cdb, unsigned cdb_len, int dir, void *data, uint32_t bytes)
{
	uint8_t *u = ufs_ucd;
	uint32_t n = 0;

	if (ufs_list == NULL || ufs_dead || (ufs_rd(UFS_UTRLRSR) & 1) == 0 || (ufs_rd(UFS_UTRLDBR) & 1)) {
		return EFI_DEVICE_ERROR;
	}
	memset(u, 0, UFS_UCD_PRDT);
	u[0] = 0x01;                                                    /* COMMAND UPIU */
	u[1] = dir == UFS_IN ? 0x40 : dir == UFS_OUT ? 0x20 : 0;        /* read, write; simple task */
	u[2] = lun;
	u[3] = 0;                                                       /* the task tag: slot 0 */
	u[12] = (uint8_t)(bytes >> 24);
	u[13] = (uint8_t)(bytes >> 16);
	u[14] = (uint8_t)(bytes >> 8);
	u[15] = (uint8_t)bytes;
	memcpy(u + 16, cdb, cdb_len);
	for (uint32_t at = 0; at < bytes; at += UFS_PRD_MAX, n++) {
		volatile uint32_t *prd = (volatile uint32_t *)(u + UFS_UCD_PRDT + 16 * n);
		uint64_t pa = (uint64_t)(uintptr_t)data + at;
		uint32_t len = bytes - at < UFS_PRD_MAX ? bytes - at : UFS_PRD_MAX;
		prd[0] = (uint32_t)pa;
		prd[1] = (uint32_t)(pa >> 32);
		prd[2] = 0;
		prd[3] = len - 1;
	}
	uint64_t ucd = (uint64_t)(uintptr_t)u;
	ufs_list[0] = (1u << 28) | (dir == UFS_IN ? 2u << 25 : dir == UFS_OUT ? 1u << 25 : 0);   /* UFS storage, no interrupt */
	ufs_list[1] = 0;
	ufs_list[2] = 0x0f;                                             /* OCS: invalid until it is done */
	ufs_list[3] = 0;
	ufs_list[4] = (uint32_t)ucd;
	ufs_list[5] = (uint32_t)(ucd >> 32);
	ufs_list[6] = (UFS_UCD_RESP / 4) << 16 | (UFS_UCD_RESP / 4);     /* the response: its offset, length in dwords */
	ufs_list[7] = (UFS_UCD_PRDT / 4) << 16 | n;                     /* the PRD table: its offset, entries */
	cache_flush((const void *)ufs_list, 32);
	cache_flush(u, UFS_UCD_PRDT + 16 * n);
	if (bytes) {
		cache_flush(data, bytes);
	}
	ufs_wr(UFS_UTRLDBR, 1);
	uint64_t from = READ_SYSREG(CNTVCT_EL0);
	while (ufs_rd(UFS_UTRLDBR) & 1) {
		if (READ_SYSREG(CNTVCT_EL0) - from > ufs_seconds_ticks(10)) {
			say("UFS: a command not done in 10 s, LUN", lun);
			ufs_dead = 1;
			return EFI_DEVICE_ERROR;
		}
	}
	if (ufs_rd(UFS_UTRLCNR) & 1) {
		ufs_wr(UFS_UTRLCNR, 1);
	}
	cache_flush((const void *)ufs_list, 32);
	cache_flush(u + UFS_UCD_RESP, UFS_UCD_PRDT - UFS_UCD_RESP);
	if (bytes) {
		cache_flush(data, bytes);
	}
	const uint8_t *r = u + UFS_UCD_RESP;
	if ((ufs_list[2] & 0xff) != 0 || (r[0] & 0x3f) != 0x21 || r[6] != 0 || r[7] != 0) {
		if (ufs_quiet) {
			return EFI_DEVICE_ERROR;
		}
		say("UFS: a command failed, LUN", lun);
		say("  opcode", cdb[0]);
		say("  OCS response status", (uint64_t)(ufs_list[2] & 0xff) << 32 | (uint64_t)r[6] << 8 | r[7]);
		say("  sense key asc ascq", (uint64_t)(r[34 + 2] & 0x0f) << 16 | (uint64_t)r[34 + 12] << 8 | r[34 + 13]);
		return EFI_DEVICE_ERROR;
	}
	return EFI_SUCCESS;
}

static void ufs_cdb10(uint8_t *cdb, uint8_t opcode, uint32_t lba, uint16_t blocks)
{
	memset(cdb, 0, 10);
	cdb[0] = opcode;
	cdb[2] = (uint8_t)(lba >> 24);
	cdb[3] = (uint8_t)(lba >> 16);
	cdb[4] = (uint8_t)(lba >> 8);
	cdb[5] = (uint8_t)lba;
	cdb[7] = (uint8_t)(blocks >> 8);
	cdb[8] = (uint8_t)blocks;
}

static efi_status ufs_io(efi_block_io *self, uint32_t media_id, uint64_t lba, uint64_t size, void *buffer, int write)
{
	struct ufs_unit *unit = (struct ufs_unit *)self;
	uint32_t bs = unit->media.block_size;

	if (media_id != unit->media.media_id) {
		return EFI_MEDIA_CHANGED;
	}
	if (buffer == NULL) {
		return EFI_INVALID_PARAMETER;
	}
	if (size % bs) {
		return EFI_BAD_BUFFER_SIZE;
	}
	if (lba > unit->media.last_block || size / bs > unit->media.last_block + 1 - lba ||
	    lba + size / bs > 0x100000000ULL) {
		return EFI_INVALID_PARAMETER;
	}
	uint8_t *at = buffer;
	while (size) {
		uint32_t chunk = size < UFS_BOUNCE ? (uint32_t)size : UFS_BOUNCE;
		uint64_t pa = (uint64_t)(uintptr_t)at;
		int bounce = pa + chunk > 0x100000000ULL || (pa & 3);
		uint8_t *dma = bounce ? ufs_bounce : at, cdb[10];
		if (bounce && write) {
			memcpy(dma, at, chunk);
		}
		ufs_cdb10(cdb, write ? 0x2a : 0x28, (uint32_t)lba, (uint16_t)(chunk / bs));
		efi_status st = ufs_command(unit->lun, cdb, 10, write ? UFS_OUT : UFS_IN, dma, chunk);
		if (st != EFI_SUCCESS) {
			return st;
		}
		if (bounce && !write) {
			memcpy(at, dma, chunk);
		}
		at += chunk;
		lba += chunk / bs;
		size -= chunk;
	}
	return EFI_SUCCESS;
}

static efi_status ufs_read_blocks(efi_block_io *self, uint32_t media_id, uint64_t lba, uint64_t size, void *buffer)
{
	return ufs_io(self, media_id, lba, size, buffer, 0);
}

static efi_status ufs_write_blocks(efi_block_io *self, uint32_t media_id, uint64_t lba, uint64_t size, void *buffer)
{
	if (!UFS_WRITES) {
		return EFI_WRITE_PROTECTED;
	}
	return ufs_io(self, media_id, lba, size, buffer, 1);
}

static efi_status ufs_flush_blocks(efi_block_io *self)
{
	uint8_t cdb[10];

	ufs_cdb10(cdb, 0x35, 0, 0);
	return ufs_command(((struct ufs_unit *)self)->lun, cdb, 10, UFS_NONE, NULL, 0);
}

static efi_status ufs_reset(efi_block_io *self, int extended)
{
	(void)self;
	(void)extended;
	return EFI_SUCCESS;
}

static efi_status ufs_part_io(efi_block_io *self, uint32_t media_id, uint64_t lba, uint64_t size, void *buffer, int write)
{
	struct ufs_part *part = (struct ufs_part *)self;
	uint32_t bs = part->media.block_size;

	if (media_id != part->media.media_id) {
		return EFI_MEDIA_CHANGED;
	}
	if (size % bs) {
		return EFI_BAD_BUFFER_SIZE;
	}
	/* (inside the partition, the sums made so that none wraps) */
	if (lba > part->media.last_block || size / bs > part->media.last_block + 1 - lba) {
		return EFI_INVALID_PARAMETER;
	}
	return write ? ufs_write_blocks(&part->unit->bio, part->unit->media.media_id, part->start + lba, size, buffer)
	    : ufs_read_blocks(&part->unit->bio, part->unit->media.media_id, part->start + lba, size, buffer);
}

static efi_status ufs_part_read(efi_block_io *self, uint32_t media_id, uint64_t lba, uint64_t size, void *buffer)
{
	return ufs_part_io(self, media_id, lba, size, buffer, 0);
}

static efi_status ufs_part_write(efi_block_io *self, uint32_t media_id, uint64_t lba, uint64_t size, void *buffer)
{
	return ufs_part_io(self, media_id, lba, size, buffer, 1);
}

static efi_status ufs_part_flush(efi_block_io *self)
{
	return ufs_flush_blocks(&((struct ufs_part *)self)->unit->bio);
}

static uint32_t crc32_of(const uint8_t *p, uint64_t n)
{
	uint32_t crc = ~0u;

	while (n--) {
		crc ^= *p++;
		for (int k = 0; k < 8; k++) {
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
		}
	}
	return ~crc;
}

static uint32_t le32(const uint8_t *p);
static uint64_t le64(const uint8_t *p);

/* the unit's GPT (the primary one, its header's and its entries' CRCs right) into partitions */
static void ufs_partitions(struct ufs_unit *unit)
{
	uint32_t bs = unit->media.block_size;
	uint8_t *b = ufs_bounce + UFS_BOUNCE / 2;           /* (the half of the bounce buffer reads of it never use) */
	uint8_t header[92];

	if (bs > UFS_BOUNCE / 4 || ufs_read_blocks(&unit->bio, 1, 1, bs, b) != EFI_SUCCESS || !bytes_same(b, "EFI PART", 8)) {
		return;
	}
	uint32_t header_size = le32(b + 12), crc = le32(b + 16);
	if (header_size < 92 || header_size > bs) {
		return;
	}
	memcpy(header, b, sizeof(header));
	b[16] = b[17] = b[18] = b[19] = 0;
	if (crc32_of(b, header_size) != crc) {
		say("  a GPT header's CRC is wrong: its partitions not given, LUN", unit->lun);
		return;
	}
	uint64_t entries = le64(header + 72);
	uint32_t count = le32(header + 80), size = le32(header + 84), entries_crc = le32(header + 88);
	uint64_t bytes = (uint64_t)count * size, read = (bytes + bs - 1) / bs * bs;
	if (size < 128 || size > 4096 || count == 0 || count > 1024 || read > UFS_BOUNCE / 4 ||
	    entries > unit->media.last_block || read / bs > unit->media.last_block + 1 - entries ||
	    ufs_read_blocks(&unit->bio, 1, entries, read, b) != EFI_SUCCESS || crc32_of(b, bytes) != entries_crc) {
		say("  a GPT's entries not read right: its partitions not given, LUN", unit->lun);
		return;
	}
	for (uint32_t i = 0; i < count && ufs_part_count < UFS_PARTS; i++) {
		const uint8_t *e = b + (uint64_t)i * size;
		uint8_t any = 0;
		for (int k = 0; k < 16; k++) {
			any |= e[k];
		}
		uint64_t first = le64(e + 32), last = le64(e + 40);
		if (!any || first > last || last > unit->media.last_block) {
			continue;
		}
		struct ufs_part *part = &ufs_parts[ufs_part_count++];
		part->unit = unit;
		part->start = first;
		part->media = unit->media;
		part->media.logical = 1;
		part->media.last_block = last - first;
		part->bio.revision = 0x00010000;
		part->bio.media = &part->media;
		part->bio.reset = ufs_reset;
		part->bio.read_blocks = ufs_part_read;
		part->bio.write_blocks = ufs_part_write;
		part->bio.flush_blocks = ufs_part_flush;
		memset(part->info, 0, 16);
		part->info[2] = 1;                              /* revision 0x00010000 */
		part->info[4] = 2;                              /* GPT */
		memcpy(part->info + 16, e, 128);
		/* the unit's UFS node, a hard drive node (partition number, start, size, its GUID, GPT, GUID signature), the end */
		uint8_t *d = part->path;
		memcpy(d, unit->path, 6);
		d += 6;
		memset(d, 0, 42);
		d[0] = 4, d[1] = 1, d[2] = 42;
		uint32_t number = i + 1;
		uint64_t blocks = last - first + 1;
		memcpy(d + 4, &number, 4);
		memcpy(d + 8, &first, 8);
		memcpy(d + 16, &blocks, 8);
		memcpy(d + 24, e + 16, 16);
		d[40] = 2, d[41] = 2;
		d += 42;
		d[0] = 0x7f, d[1] = 0xff, d[2] = 4, d[3] = 0;
	}
}

static void ufs_start(void)
{
	uint64_t at;

	if (ufs_hc == 0) {
		return;
	}
	ufs = (volatile uint32_t *)(uintptr_t)ufs_hc;
	uint32_t hce = ufs_rd(UFS_HCE), hcs = ufs_rd(UFS_HCS), rsr = ufs_rd(UFS_UTRLRSR), db = ufs_rd(UFS_UTRLDBR);
	say("UFS controller", ufs_hc);
	if (hce != 1 || (hcs & 0xb) != 0xb || db != 0) {
		say("  not left ready by ABL (HCE, HCS, doorbell): no storage", (uint64_t)hce << 40 | (uint64_t)hcs << 8 | db);
		return;
	}
	/* (below 4 GB: the list, the command descriptor, the bounce buffer) */
	at = 0xffffffffULL;
	if (bs_allocate_pages(AllocateMaxAddress, EfiBootServicesData, 1, &at) != EFI_SUCCESS) {
		return;
	}
	uint64_t list = at;
	at = 0xffffffffULL;
	if (bs_allocate_pages(AllocateMaxAddress, EfiBootServicesData, UFS_UCD_BYTES / PAGE, &at) != EFI_SUCCESS) {
		return;
	}
	ufs_ucd = (uint8_t *)(uintptr_t)at;
	at = 0xffffffffULL;
	if (bs_allocate_pages(AllocateMaxAddress, EfiBootServicesData, UFS_BOUNCE / PAGE, &at) != EFI_SUCCESS) {
		return;
	}
	ufs_bounce = (uint8_t *)(uintptr_t)at;
	memset((void *)(uintptr_t)list, 0, PAGE);
	cache_flush((const void *)(uintptr_t)list, PAGE);
	/* ABL's list out, OpenDuet's in: the list stopped, its address written, started again */
	if (rsr & 1) {
		ufs_wr(UFS_UTRLRSR, 0);
		uint64_t from = READ_SYSREG(CNTVCT_EL0);
		while ((ufs_rd(UFS_UTRLRSR) & 1) && READ_SYSREG(CNTVCT_EL0) - from < ufs_seconds_ticks(1)) {
		}
	}
	ufs_wr(UFS_UTRLBA, (uint32_t)list);
	ufs_wr(UFS_UTRLBAU, (uint32_t)(list >> 32));
	ufs_wr(UFS_UTRLRSR, 1);
	if (ufs_rd(UFS_UTRLBA) != (uint32_t)list || (ufs_rd(UFS_UTRLRSR) & 1) == 0) {
		say("  the controller did not take OpenDuet's list: no storage", ufs_rd(UFS_UTRLBA));
		return;
	}
	ufs_list = (volatile uint32_t *)(uintptr_t)list;
	say("  OpenDuet's list at", list);
	ufs_quiet = 1;
	for (uint8_t lun = 0; lun < UFS_UNITS; lun++) {
		uint8_t cdb[10] = { 0x25 }, *cap = ufs_bounce;          /* READ CAPACITY(10) */
		efi_status st = EFI_DEVICE_ERROR;
		for (int tries = 0; tries < 3 && st != EFI_SUCCESS; tries++) {  /* (a unit attention first, once) */
			memset(cap, 0, 8);
			st = ufs_command(lun, cdb, 10, UFS_IN, cap, 8);
		}
		if (st != EFI_SUCCESS) {
			continue;
		}
		uint32_t last = be32(cap), bs = be32(cap + 4);
		if (bs < 512 || bs > 65536 || last == 0) {
			continue;
		}
		struct ufs_unit *u = &ufs_units[ufs_unit_count++];
		u->lun = lun;
		u->media.media_id = 1;
		u->media.present = 1;
		u->media.read_only = !UFS_WRITES;
		u->media.block_size = bs;
		u->media.io_align = 1;
		u->media.last_block = last;
		u->bio.revision = 0x00010000;
		u->bio.media = &u->media;
		u->bio.reset = ufs_reset;
		u->bio.read_blocks = ufs_read_blocks;
		u->bio.write_blocks = ufs_write_blocks;
		u->bio.flush_blocks = ufs_flush_blocks;
		const uint8_t path[10] = { 3, 0x19, 6, 0, 0, lun, 0x7f, 0xff, 4, 0 };
		memcpy(u->path, path, sizeof(path));
		say("  LUN, blocks", (uint64_t)lun << 48 | ((uint64_t)last + 1));
	}
	ufs_quiet = 0;
	for (unsigned i = 0; i < ufs_unit_count; i++) {
		ufs_partitions(&ufs_units[i]);
	}
	say("  partitions", ufs_part_count);
}

static efi_status bs_locate_handle(int type, const efi_guid *guid, void *key, uint64_t *size, efi_handle *buffer)
{
	(void)type;
	(void)guid;
	(void)key;
	(void)buffer;
	if (size) {
		*size = 0;
	}
	return EFI_NOT_FOUND;
}

static const efi_guid block_io_guid = EFI_BLOCK_IO_GUID, device_path_guid = EFI_DEVICE_PATH_GUID;
static const efi_guid partition_info_guid = EFI_PARTITION_INFO_GUID;
static int guid_is(const efi_guid *a, const efi_guid *b);

static efi_status bs_locate_handle_buffer(int type, const efi_guid *guid, void *key, uint64_t *count,
    efi_handle **buffer)
{
	(void)key;
	int units = guid_is(guid, &block_io_guid) || guid_is(guid, &device_path_guid);
	int parts = units || guid_is(guid, &partition_info_guid);
	unsigned n = (units ? ufs_unit_count : 0) + (parts ? ufs_part_count : 0), k = 0;
	if (count && buffer && type == 2 /* ByProtocol */ && n) {
		if (bs_allocate_pool(EfiBootServicesData, n * sizeof(efi_handle), (void **)buffer) != EFI_SUCCESS) {
			return EFI_OUT_OF_RESOURCES;
		}
		for (unsigned i = 0; units && i < ufs_unit_count; i++) {
			(*buffer)[k++] = &ufs_units[i];
		}
		for (unsigned i = 0; parts && i < ufs_part_count; i++) {
			(*buffer)[k++] = &ufs_parts[i];
		}
		*count = n;
		return EFI_SUCCESS;
	}
	if (count) {
		*count = 0;
	}
	if (buffer) {
		*buffer = NULL;
	}
	return EFI_NOT_FOUND;
}

/* the protocols there are: the screen, and the loaded program's own */
static efi_gop gop;
static efi_gop_mode gop_mode;
static efi_gop_mode_info gop_info;
static efi_loaded_image loaded_image;
static uint8_t image_handle;            /* the loader's handle: its address */
static const efi_guid gop_guid = EFI_GOP_GUID, loaded_image_guid = EFI_LOADED_IMAGE_GUID;

static int guid_is(const efi_guid *a, const efi_guid *b)
{
	return a && bytes_same(a, b, sizeof(*a));
}

static efi_status bs_locate_protocol(const efi_guid *guid, void *registration, void **iface)
{
	(void)registration;
	if (iface == NULL) {
		return EFI_INVALID_PARAMETER;
	}
	if (guid_is(guid, &gop_guid) && gop.mode != NULL) {
		*iface = &gop;
		return EFI_SUCCESS;
	}
	*iface = NULL;
	return EFI_NOT_FOUND;
}

static efi_status bs_handle_protocol(efi_handle handle, const efi_guid *guid, void **iface)
{
	if (iface == NULL) {
		return EFI_INVALID_PARAMETER;
	}
	if (handle == &image_handle && guid_is(guid, &loaded_image_guid)) {
		*iface = &loaded_image;
		return EFI_SUCCESS;
	}
	for (unsigned i = 0; i < ufs_unit_count; i++) {
		if (handle == &ufs_units[i] && guid_is(guid, &block_io_guid)) {
			*iface = &ufs_units[i].bio;
			return EFI_SUCCESS;
		}
		if (handle == &ufs_units[i] && guid_is(guid, &device_path_guid)) {
			*iface = ufs_units[i].path;
			return EFI_SUCCESS;
		}
	}
	for (unsigned i = 0; i < ufs_part_count; i++) {
		if (handle != &ufs_parts[i]) {
			continue;
		}
		if (guid_is(guid, &block_io_guid)) {
			*iface = &ufs_parts[i].bio;
		} else if (guid_is(guid, &partition_info_guid)) {
			*iface = ufs_parts[i].info;
		} else if (guid_is(guid, &device_path_guid)) {
			*iface = ufs_parts[i].path;
		} else {
			break;
		}
		return EFI_SUCCESS;
	}
	*iface = NULL;
	return EFI_UNSUPPORTED;
}

static efi_status bs_open_protocol(efi_handle handle, const efi_guid *guid, void **iface, efi_handle agent,
    efi_handle controller, uint32_t attributes)
{
	(void)agent;
	(void)controller;
	(void)attributes;
	return bs_handle_protocol(handle, guid, iface);
}

static efi_status bs_install_multiple(efi_handle *h, ...)
{
	(void)h;
	return EFI_UNSUPPORTED;
}

static efi_status bs_uninstall_multiple(efi_handle h, ...)
{
	(void)h;
	return EFI_UNSUPPORTED;
}

/* --- the screen as GOP ---------------------------------------------------------------------------------------- */
static efi_status gop_query_mode(efi_gop *self, uint32_t mode, uint64_t *size, efi_gop_mode_info **info)
{
	(void)self;
	if (mode != 0 || size == NULL || info == NULL) {
		return EFI_INVALID_PARAMETER;
	}
	*size = sizeof(gop_info);
	*info = &gop_info;
	return EFI_SUCCESS;
}

static efi_status gop_set_mode(efi_gop *self, uint32_t mode)
{
	(void)self;
	return mode == 0 ? EFI_SUCCESS : EFI_UNSUPPORTED;
}

/* Blt, as the spec has it: the screen's pixels are BGRx, as a Blt buffer's, so it is copying 32-bit words */
enum { BltVideoFill, BltVideoToBuffer, BltBufferToVideo, BltVideoToVideo };

static efi_status gop_blt(efi_gop *self, void *buffer, uint32_t op, uint64_t sx, uint64_t sy, uint64_t dx,
    uint64_t dy, uint64_t w, uint64_t h, uint64_t delta)
{
	struct duet_config *c = &duet_config;
	volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)c->fb_base;
	uint32_t *blt = buffer;
	uint64_t stride = c->fb_stride;

	(void)self;
	if (fb == NULL || w == 0 || h == 0 || op > BltVideoToVideo || (op != BltVideoToVideo && blt == NULL)) {
		return EFI_INVALID_PARAMETER;
	}
	if (delta == 0) {
		delta = w * 4;
	}
	delta /= 4;                                     /* (bytes a Blt buffer line, said in pixels from here) */
	if (op == BltVideoToBuffer || op == BltVideoToVideo) {
		if (sx + w > c->fb_width || sy + h > c->fb_height) {
			return EFI_INVALID_PARAMETER;
		}
	}
	if (op != BltVideoToBuffer && (dx + w > c->fb_width || dy + h > c->fb_height)) {
		return EFI_INVALID_PARAMETER;
	}
	for (uint64_t y = 0; y < h; y++) {
		/* (screen to screen upwards in rows when they overlap downwards) */
		uint64_t row = op == BltVideoToVideo && dy > sy ? h - 1 - y : y;
		for (uint64_t x = 0; x < w; x++) {
			uint64_t col = op == BltVideoToVideo && dy == sy && dx > sx ? w - 1 - x : x;
			switch (op) {
			case BltVideoFill:
				fb[(dy + row) * stride + dx + col] = blt[0];
				break;
			case BltVideoToBuffer:
				blt[(dy + row) * delta + dx + col] = fb[(sy + row) * stride + sx + col];
				break;
			case BltBufferToVideo:
				fb[(dy + row) * stride + dx + col] = blt[(sy + row) * delta + sx + col];
				break;
			default:
				fb[(dy + row) * stride + dx + col] = fb[(sy + row) * stride + sx + col];
				break;
			}
		}
	}
	return EFI_SUCCESS;
}

/* --- text: out to the UART, in from nowhere ------------------------------------------------------------------ */
static struct {
	int32_t max_mode, mode, attribute, cursor_column, cursor_row;
	uint8_t cursor_visible;
} text_mode = { 1, 0, 7, 0, 0, 0 };

static efi_status con_output_string(efi_simple_text_output *self, const char16 *s)
{
	(void)self;
	while (s && *s) {
		putc_(*s < 128 ? (char)*s : '?');
		s++;
	}
	return EFI_SUCCESS;
}

static efi_status con_reset(efi_simple_text_output *self, int extended)
{
	(void)self;
	(void)extended;
	return EFI_SUCCESS;
}

static efi_status con_test_string(efi_simple_text_output *self, const char16 *s)
{
	(void)self;
	(void)s;
	return EFI_SUCCESS;
}

static efi_status con_query_mode(efi_simple_text_output *self, uint64_t mode, uint64_t *columns, uint64_t *rows)
{
	(void)self;
	if (mode != 0) {
		return EFI_UNSUPPORTED;
	}
	if (columns) {
		*columns = 80;
	}
	if (rows) {
		*rows = 25;
	}
	return EFI_SUCCESS;
}

static efi_status con_set_mode(efi_simple_text_output *self, uint64_t mode)
{
	(void)self;
	return mode == 0 ? EFI_SUCCESS : EFI_UNSUPPORTED;
}

static efi_status con_set_attribute(efi_simple_text_output *self, uint64_t attribute)
{
	(void)self;
	text_mode.attribute = (int32_t)attribute;
	return EFI_SUCCESS;
}

static efi_status con_clear_screen(efi_simple_text_output *self)
{
	(void)self;
	return EFI_SUCCESS;
}

static efi_status con_set_cursor_position(efi_simple_text_output *self, uint64_t column, uint64_t row)
{
	(void)self;
	text_mode.cursor_column = (int32_t)column;
	text_mode.cursor_row = (int32_t)row;
	return EFI_SUCCESS;
}

static efi_status con_enable_cursor(efi_simple_text_output *self, int visible)
{
	(void)self;
	text_mode.cursor_visible = (uint8_t)visible;
	return EFI_SUCCESS;
}

static efi_status conin_reset(efi_simple_text_input *self, int extended)
{
	(void)self;
	(void)extended;
	return EFI_SUCCESS;
}

static efi_status conin_read_key_stroke(efi_simple_text_input *self, efi_input_key *key)
{
	(void)self;
	(void)key;
	return EFI_NOT_READY;
}

/* --- the runtime services: reset, through PSCI --------------------------------------------------------------- */
static void rt_reset_system(int type, efi_status status, uint64_t size, const void *data)
{
	(void)status;
	(void)size;
	(void)data;
	uint64_t fn = type == 2 ? 0x84000008 /* SYSTEM_OFF */ : 0x84000009 /* SYSTEM_RESET */;

	puts_(type == 2 ? "OpenDuet: power off asked\n" : "OpenDuet: reset asked\n");
	if (uart == NULL && screen_ready) {
		/* (no serial port: the screen, the loader's last lines on it, kept a minute to be read before it goes) */
		for (unsigned n = 0; n < 8; n++) {
			stripe(n, 0xff00ff);
		}
		uint64_t freq = READ_SYSREG(CNTFRQ_EL0), from = READ_SYSREG(CNTVCT_EL0);
		while (READ_SYSREG(CNTVCT_EL0) - from < 60 * freq) {
		}
	}
	if (psci_hvc) {
		duet_hvc(fn, 0, 0, 0);
	} else {
		duet_smc(fn, 0, 0, 0);
	}
	for (;;) {
		__asm__ volatile ("wfe");
	}
}

NOT_HERE(rt_set_time, void *t)
NOT_HERE(rt_get_wakeup_time, uint8_t *e, uint8_t *p, void *t)
NOT_HERE(rt_set_wakeup_time, uint8_t e, void *t)
NOT_HERE(rt_set_virtual_address_map, uint64_t s, uint64_t d, uint32_t v, efi_memory_descriptor *m)
NOT_HERE(rt_convert_pointer, uint64_t d, void **a)
NOT_HERE(rt_get_next_high_monotonic_count, uint32_t *c)
NOT_HERE(rt_update_capsule, void **c, uint64_t n, uint64_t s)
NOT_HERE(rt_query_capsule_capabilities, void **c, uint64_t n, uint64_t *m, int *r)
NOT_HERE(rt_query_variable_info, uint32_t a, uint64_t *m, uint64_t *r, uint64_t *s)

/* --- the clock: the time OpenCore packed the image, and the counter since OpenDuet started ---------------------
 * A phone gives OpenDuet no clock it can read; `opencore boot` packs the image right before it sends it, so this
 * is the time to within the seconds the sending took. HackiOS's loader hands it to the kernel (boot-epoch). */
static uint64_t started_count;

typedef struct {
	uint16_t year;
	uint8_t month, day, hour, minute, second, pad1;
	uint32_t nanosecond;
	int16_t timezone;
	uint8_t daylight, pad2;
} efi_time;

static efi_status rt_get_time(void *time, void *capabilities)
{
	struct duet_config *c = &duet_config;
	efi_time *t = time;

	(void)capabilities;
	if (t == NULL) {
		return EFI_INVALID_PARAMETER;
	}
	if (c->epoch == 0) {
		return EFI_UNSUPPORTED;
	}
	uint64_t freq = READ_SYSREG(CNTFRQ_EL0), ticks = READ_SYSREG(CNTVCT_EL0) - started_count;
	uint64_t secs = c->epoch + (freq ? ticks / freq : 0);
	/* days since 1970 to a date (Howard Hinnant's civil_from_days) */
	int64_t z = (int64_t)(secs / 86400) + 719468, era = z / 146097;
	uint64_t doe = (uint64_t)(z - era * 146097);
	uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
	uint64_t day = doy - (153 * mp + 2) / 5 + 1, month = mp < 10 ? mp + 3 : mp - 9;
	memset(t, 0, sizeof(*t));
	t->year = (uint16_t)(yoe + era * 400 + (month <= 2));
	t->month = (uint8_t)month;
	t->day = (uint8_t)day;
	t->hour = (uint8_t)(secs % 86400 / 3600);
	t->minute = (uint8_t)(secs % 3600 / 60);
	t->second = (uint8_t)(secs % 60);
	t->timezone = 0x7FF;                    /* (unspecified: the time is UTC) */
	return EFI_SUCCESS;
}

/* --- the variables: kept in RAM for this boot, an NVRAM with no flash behind it ----------------------------------
 * As OpenCore's NVRAM > Add: boot-args, under Apple's GUID, is there from the start (the payload's command line);
 * a program may set its own. Nothing is written anywhere: a restart forgets them all. */
#define VARIABLES 16
#define VARIABLE_NAME 64
#define VARIABLE_DATA 1024
static struct {
	efi_guid guid;
	char16 name[VARIABLE_NAME];
	uint32_t attributes, size;
	uint8_t data[VARIABLE_DATA];
	uint8_t used;
} variables[VARIABLES];
static const efi_guid apple_guid = { 0x7C436110, 0xAB2A, 0x4BBB, { 0xA8, 0x80, 0xFE, 0x41, 0x99, 0x5C, 0x9F, 0x82 } };

static size_t name_length(const char16 *s)
{
	size_t n = 0;

	while (s[n]) {
		n++;
	}
	return n;
}

static int name_same(const char16 *a, const char16 *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static int variable_find(const char16 *name, const efi_guid *guid)
{
	for (int i = 0; i < VARIABLES; i++) {
		if (variables[i].used && bytes_same(&variables[i].guid, guid, sizeof(*guid)) &&
		    name_same(variables[i].name, name)) {
			return i;
		}
	}
	return -1;
}

static efi_status rt_get_variable(const char16 *name, const efi_guid *guid, uint32_t *attributes, uint64_t *size,
    void *data)
{
	if (name == NULL || guid == NULL || size == NULL) {
		return EFI_INVALID_PARAMETER;
	}
	int i = variable_find(name, guid);
	if (i < 0) {
		return EFI_NOT_FOUND;
	}
	if (*size < variables[i].size) {
		*size = variables[i].size;
		return EFI_BUFFER_TOO_SMALL;
	}
	if (data == NULL) {
		return EFI_INVALID_PARAMETER;
	}
	memcpy(data, variables[i].data, variables[i].size);
	*size = variables[i].size;
	if (attributes) {
		*attributes = variables[i].attributes;
	}
	return EFI_SUCCESS;
}

static efi_status rt_set_variable(const char16 *name, const efi_guid *guid, uint32_t attributes, uint64_t size,
    const void *data)
{
	if (name == NULL || guid == NULL || name[0] == 0 || (size && data == NULL)) {
		return EFI_INVALID_PARAMETER;
	}
	int i = variable_find(name, guid);
	if (size == 0 || attributes == 0) {             /* (deleted) */
		if (i < 0) {
			return EFI_NOT_FOUND;
		}
		variables[i].used = 0;
		return EFI_SUCCESS;
	}
	if (size > VARIABLE_DATA || name_length(name) >= VARIABLE_NAME) {
		return EFI_OUT_OF_RESOURCES;
	}
	for (int j = 0; i < 0 && j < VARIABLES; j++) {
		if (!variables[j].used) {
			i = j;
		}
	}
	if (i < 0) {
		return EFI_OUT_OF_RESOURCES;
	}
	memcpy(&variables[i].guid, guid, sizeof(*guid));
	memcpy(variables[i].name, name, (name_length(name) + 1) * sizeof(char16));
	memcpy(variables[i].data, data, size);
	variables[i].size = (uint32_t)size;
	variables[i].attributes = attributes;
	variables[i].used = 1;
	return EFI_SUCCESS;
}

/* the variable after NAME and GUID (the first for an empty NAME), into them */
static efi_status rt_get_next_variable_name(uint64_t *size, char16 *name, efi_guid *guid)
{
	int from = 0;

	if (size == NULL || name == NULL || guid == NULL) {
		return EFI_INVALID_PARAMETER;
	}
	if (name[0]) {
		int at = variable_find(name, guid);
		if (at < 0) {
			return EFI_INVALID_PARAMETER;
		}
		from = at + 1;
	}
	for (int i = from; i < VARIABLES; i++) {
		if (!variables[i].used) {
			continue;
		}
		uint64_t need = (name_length(variables[i].name) + 1) * sizeof(char16);
		if (*size < need) {
			*size = need;
			return EFI_BUFFER_TOO_SMALL;
		}
		memcpy(name, variables[i].name, need);
		memcpy(guid, &variables[i].guid, sizeof(*guid));
		*size = need;
		return EFI_SUCCESS;
	}
	return EFI_NOT_FOUND;
}

/* boot-args from the payload's command line, as OpenCore puts NVRAM > Add's there */
static void variables_from(const char *cmdline, uint32_t size)
{
	static const char16 boot_args[] = u"boot-args";

	while (size && cmdline[size - 1] == '\0') {
		size--;
	}
	if (size) {
		rt_set_variable(boot_args, &apple_guid, 7 /* non-volatile, boot and runtime */, size, cmdline);
	}
}

/* --- the tables ----------------------------------------------------------------------------------------------- */
static efi_boot_services bs;
static efi_runtime_services rt;
static efi_system_table st;
static efi_simple_text_output con_out;
static efi_simple_text_input con_in;
static efi_configuration_table config_tables[1];
static const char16 vendor[] = u"OpenDuet (HackiOS OpenCore)";

static void tables_build(const uint8_t *dtb)
{
	static const efi_guid dtb_guid = EFI_DTB_TABLE_GUID;

	bs.hdr.signature = 0x56524553544f4f42ULL;       /* "BOOTSERV" */
	bs.hdr.revision = (2 << 16) | 70;
	bs.hdr.header_size = sizeof(bs);
	bs.raise_tpl = bs_raise_tpl;
	bs.restore_tpl = bs_restore_tpl;
	bs.allocate_pages = bs_allocate_pages;
	bs.free_pages = bs_free_pages;
	bs.get_memory_map = bs_get_memory_map;
	bs.allocate_pool = bs_allocate_pool;
	bs.free_pool = bs_free_pool;
	bs.create_event = bs_create_event;
	bs.set_timer = bs_set_timer;
	bs.wait_for_event = bs_wait_for_event;
	bs.signal_event = bs_signal_event;
	bs.close_event = bs_close_event;
	bs.check_event = bs_check_event;
	bs.install_protocol_interface = bs_install_protocol_interface;
	bs.reinstall_protocol_interface = bs_reinstall_protocol_interface;
	bs.uninstall_protocol_interface = bs_uninstall_protocol_interface;
	bs.handle_protocol = bs_handle_protocol;
	bs.register_protocol_notify = bs_register_protocol_notify;
	bs.locate_handle = bs_locate_handle;
	bs.locate_device_path = bs_locate_device_path;
	bs.install_configuration_table = bs_install_configuration_table;
	bs.load_image = bs_load_image;
	bs.start_image = bs_start_image;
	bs.exit = bs_exit;
	bs.unload_image = bs_unload_image;
	bs.exit_boot_services = bs_exit_boot_services;
	bs.get_next_monotonic_count = bs_get_next_monotonic_count;
	bs.stall = bs_stall;
	bs.set_watchdog_timer = bs_set_watchdog_timer;
	bs.connect_controller = bs_connect_controller;
	bs.disconnect_controller = bs_disconnect_controller;
	bs.open_protocol = bs_open_protocol;
	bs.close_protocol = bs_close_protocol;
	bs.open_protocol_information = bs_open_protocol_information;
	bs.protocols_per_handle = bs_protocols_per_handle;
	bs.locate_handle_buffer = bs_locate_handle_buffer;
	bs.locate_protocol = bs_locate_protocol;
	bs.install_multiple_protocol_interfaces = bs_install_multiple;
	bs.uninstall_multiple_protocol_interfaces = bs_uninstall_multiple;
	bs.calculate_crc32 = bs_calculate_crc32;
	bs.copy_mem = bs_copy_mem;
	bs.set_mem = bs_set_mem;
	bs.create_event_ex = bs_create_event_ex;
	bs_calculate_crc32(&bs, sizeof(bs), &bs.hdr.crc32);

	rt.hdr.signature = 0x56524553544e5552ULL;       /* "RUNTSERV" */
	rt.hdr.revision = (2 << 16) | 70;
	rt.hdr.header_size = sizeof(rt);
	rt.get_time = rt_get_time;
	rt.set_time = rt_set_time;
	rt.get_wakeup_time = rt_get_wakeup_time;
	rt.set_wakeup_time = rt_set_wakeup_time;
	rt.set_virtual_address_map = rt_set_virtual_address_map;
	rt.convert_pointer = rt_convert_pointer;
	rt.get_variable = rt_get_variable;
	rt.get_next_variable_name = rt_get_next_variable_name;
	rt.set_variable = rt_set_variable;
	rt.get_next_high_monotonic_count = rt_get_next_high_monotonic_count;
	rt.reset_system = rt_reset_system;
	rt.update_capsule = rt_update_capsule;
	rt.query_capsule_capabilities = rt_query_capsule_capabilities;
	rt.query_variable_info = rt_query_variable_info;
	bs_calculate_crc32(&rt, sizeof(rt), &rt.hdr.crc32);

	con_out.reset = con_reset;
	con_out.output_string = con_output_string;
	con_out.test_string = con_test_string;
	con_out.query_mode = con_query_mode;
	con_out.set_mode = con_set_mode;
	con_out.set_attribute = con_set_attribute;
	con_out.clear_screen = con_clear_screen;
	con_out.set_cursor_position = con_set_cursor_position;
	con_out.enable_cursor = con_enable_cursor;
	con_out.mode = (void *)&text_mode;
	con_in.reset = conin_reset;
	con_in.read_key_stroke = conin_read_key_stroke;
	bs_create_event(0, 0, NULL, NULL, &con_in.wait_for_key);

	struct duet_config *c = &duet_config;
	if (c->fb_base && c->fb_bpp == 32) {
		gop_info.version = 0;
		gop_info.width = c->fb_width;
		gop_info.height = c->fb_height;
		gop_info.pixel_format = PixelBlueGreenRedReserved8BitPerColor;
		gop_info.pixels_per_scanline = c->fb_stride;
		gop_mode.max_mode = 1;
		gop_mode.mode = 0;
		gop_mode.info = &gop_info;
		gop_mode.size_of_info = sizeof(gop_info);
		gop_mode.fb_base = c->fb_base;
		gop_mode.fb_size = (uint64_t)c->fb_stride * c->fb_height * 4;
		gop.query_mode = gop_query_mode;
		gop.set_mode = gop_set_mode;
		gop.blt = gop_blt;
		gop.mode = &gop_mode;
	}

	config_tables[0].guid = dtb_guid;
	config_tables[0].table = (void *)(uintptr_t)dtb;

	st.hdr.signature = 0x5453595320494249ULL;       /* "IBI SYST" */
	st.hdr.revision = (2 << 16) | 70;
	st.hdr.header_size = sizeof(st);
	st.firmware_vendor = vendor;
	st.firmware_revision = 0x00010000;
	st.console_in_handle = &con_in;
	st.con_in = &con_in;
	st.console_out_handle = &con_out;
	st.con_out = &con_out;
	st.standard_error_handle = &con_out;
	st.std_err = &con_out;
	st.rt = &rt;
	st.bs = &bs;
	st.nr_tables = 1;
	st.tables = config_tables;
	bs_calculate_crc32(&st, sizeof(st), &st.hdr.crc32);
}

/* --- the payload, and the program in it ------------------------------------------------------------------------ */
#define PAYLOAD_MAGIC   0x50554e58u     /* "XNUP" */

static const uint8_t *payload_entry(const uint8_t *payload, const char *name, uint32_t *size)
{
	uint32_t total = *(const uint32_t *)(payload + 4);
	uint64_t at = 8, end = 8 + (uint64_t)total;

	while (at + 24 <= end) {
		const char *entry = (const char *)payload + at;
		uint32_t length = *(const uint32_t *)(payload + at + 16);
		if (entry[0] == '\0') {
			break;
		}
		at += 24;
		if (length > end - at) {
			return NULL;            /* (an entry that runs past the payload's end: a payload cut short) */
		}
		if (bytes_same(entry, name, cstrlen(name) + 1)) {
			*size = length;
			return payload + at;
		}
		at += ((uint64_t)length + 15) & ~15ULL;
	}
	return NULL;
}

static uint16_t le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t *p)
{
	return le32(p) | (uint64_t)le32(p + 4) << 32;
}

/* a PE32+ program for arm64 laid out in memory and relocated there; its entry, or 0 */
static uint64_t load_pe(const uint8_t *file, uint32_t size)
{
	if (size < 0x40 || file[0] != 'M' || file[1] != 'Z') {
		fail("loader.efi: not a PE file", size);
	}
	const uint8_t *pe = file + le32(file + 0x3c);
	if (pe + 24 > file + size || !bytes_same(pe, "PE\0\0", 4) || le16(pe + 4) != 0xaa64) {
		fail("loader.efi: not a PE32+ program for arm64", le16(pe + 4));
	}
	uint16_t sections = le16(pe + 6), opt_size = le16(pe + 20);
	const uint8_t *opt = pe + 24;
	if (le16(opt) != 0x20b) {
		fail("loader.efi: not PE32+", le16(opt));
	}
	uint32_t entry = le32(opt + 16), image_size = le32(opt + 56), headers = le32(opt + 60);
	uint64_t image_base = le64(opt + 24);
	uint32_t reloc_rva = 0, reloc_size = 0;
	/* (every table read inside the file, every address inside the image: a damaged file stops here, it never has
	 * OpenDuet write outside the memory it was given) */
	if (opt + opt_size + (uint64_t)sections * 40 > file + size || image_size == 0 || entry >= image_size) {
		fail("loader.efi: its headers are damaged", size);
	}
	if (opt_size >= 112 + 6 * 8 && le32(opt + 108) > 5) {
		reloc_rva = le32(opt + 112 + 5 * 8);
		reloc_size = le32(opt + 112 + 5 * 8 + 4);
		if ((uint64_t)reloc_rva + reloc_size > image_size) {
			fail("loader.efi: its relocations are outside the image", reloc_rva);
		}
	}
	uint64_t at;
	if (bs_allocate_pages(AllocateAnyPages, EfiLoaderCode, (image_size + PAGE - 1) / PAGE, &at) != EFI_SUCCESS) {
		fail("loader.efi: no room for it", image_size);
	}
	uint8_t *mem = (uint8_t *)(uintptr_t)at;
	memset(mem, 0, image_size);
	memcpy(mem, file, headers < size ? headers : size);
	const uint8_t *sh = opt + opt_size;
	for (uint16_t i = 0; i < sections; i++, sh += 40) {
		uint32_t vsize = le32(sh + 8), rva = le32(sh + 12), raw = le32(sh + 16), raw_at = le32(sh + 20);
		uint32_t n = raw < vsize || vsize == 0 ? raw : vsize;
		if ((uint64_t)rva + n > image_size || (uint64_t)raw_at + n > size) {
			fail("loader.efi: a section outside the image", i);
		}
		memcpy(mem + rva, file + raw_at, n);
	}
	uint64_t delta = at - image_base;
	for (uint32_t off = 0; reloc_size && off + 8 <= reloc_size; ) {
		const uint8_t *block = mem + reloc_rva + off;
		uint32_t page = le32(block), length = le32(block + 4);
		if (length < 8 || length > reloc_size - off) {
			break;
		}
		for (uint32_t k = 8; k + 2 <= length; k += 2) {
			uint16_t e = le16(block + k);
			if (e >> 12 == 10) {                            /* IMAGE_REL_BASED_DIR64 */
				uint64_t where = (uint64_t)page + (e & 0xfff);
				if (where + 8 > image_size) {
					fail("loader.efi: a relocation outside the image", where);
				}
				uint64_t *p = (uint64_t *)(mem + where);
				*p += delta;
			}
		}
		off += length;
	}
	/* what was written as data is to be fetched as instructions */
	for (uint64_t p = at; p < at + image_size; p += 64) {
		__asm__ volatile ("dc cvau, %0" : : "r"(p) : "memory");
	}
	__asm__ volatile ("dsb ish\n ic iallu\n dsb ish\n isb" : : : "memory");
	loaded_image.revision = 0x1000;
	loaded_image.system_table = &st;
	loaded_image.image_base = mem;
	loaded_image.image_size = image_size;
	loaded_image.image_code_type = EfiLoaderCode;
	loaded_image.image_data_type = EfiLoaderData;
	return at + entry;
}

/* --- the USB controller ABL left running ------------------------------------------------------------------------ */
/* ABL's fastboot leaves its DWC3 controller running, its event buffer and transfers in ABL's memory, which is free RAM
 * here and soon the kernel's: an event on the cable (the host letting go, a bus reset) was written there by the
 * controller and the kernel found a freed zone element changed ("element modified after free"). Halted (DCTL's
 * run/stop off, until DSTS says halted) and its event buffer taken from it; the stock UEFI does the same when its USB
 * driver starts. A controller that does not say it is a DWC3 is left alone. */
#define DWC3_GSNPSID    0xc120
#define DWC3_GEVNTADRLO 0xc400
#define DWC3_GEVNTADRHI 0xc404
#define DWC3_GEVNTSIZ   0xc408
#define DWC3_GCTL       0xc110
#define DWC3_DCTL       0xc704
#define DWC3_DSTS       0xc70c

static void usb_stop(uint64_t base)
{
	volatile uint32_t *r = (volatile uint32_t *)(uintptr_t)base;
	uint32_t id = r[DWC3_GSNPSID / 4], kind = id >> 16;

	say("USB controller", base);
	say("  its id", id);
	if (kind != 0x5533 && kind != 0x3331 && kind != 0x3332) {
		say("  not a DWC3: left alone", 0);
		return;
	}
	if (((r[DWC3_GCTL / 4] >> 12) & 3) == 2) {             /* (device mode: ABL's fastboot) */
		r[DWC3_DCTL / 4] &= ~(1u << 31);
		uint64_t freq = READ_SYSREG(CNTFRQ_EL0), from = READ_SYSREG(CNTVCT_EL0);
		while (!(r[DWC3_DSTS / 4] & (1u << 22)) && READ_SYSREG(CNTVCT_EL0) - from < freq / 10) {
		}
		say("  halted", (r[DWC3_DSTS / 4] >> 22) & 1);
	}
	r[DWC3_GEVNTSIZ / 4] = 1u << 31;                         /* (its interrupt masked, no room) */
	r[DWC3_GEVNTADRLO / 4] = 0;
	r[DWC3_GEVNTADRHI / 4] = 0;
}

/* --- the start ------------------------------------------------------------------------------------------------- */
void duet_main(const uint8_t *dtb, uint8_t *base)
{
	struct duet_config *c = &duet_config;
	uint64_t image_bytes = (uint64_t)(_image_end - _head);
	const uint8_t *payload = NULL;
	uint64_t payload_size = 0;

	started_count = READ_SYSREG(CNTVCT_EL0);
	screen_ready = c->fb_base != 0;          /* (the MMU off: the framebuffer is plain memory to write) */
	stripe(0, 0xffffff);
	if (be32(dtb) != 0xd00dfeed) {
		fail("no device tree in x0", (uint64_t)(uintptr_t)dtb);
	}
	read_tree(dtb);
	uart = (volatile uint32_t *)(uintptr_t)c->uart_base;
	/* Qualcomm's hypervisor (Haven, now Gunyah) keeps a watchdog for the system ABL starts, one Linux feeds
	 * (drivers/virt/haven/hh_virt_wdt.c). Nothing here or in the loader feeds it, and it reset the phone some seconds
	 * after the loader's screen: stopped, as the stock UEFI leaves it. Its control's bit 1 is reserved and set. */
	if (hyp_watchdog) {
		say("hypervisor watchdog stopped", duet_smc(0x86000005, 2, 0, 0));
	}
	for (unsigned i = 0; i < usb_dwc3_count; i++) {
		usb_stop(usb_dwc3[i]);
	}

	say("started at", (uint64_t)(uintptr_t)base);
	say("device tree at", (uint64_t)(uintptr_t)dtb);
	say("EL", READ_SYSREG(CurrentEL) >> 2);
	if (c->payload_offset) {
		payload = base + c->payload_offset;
		if (*(const uint32_t *)payload != PAYLOAD_MAGIC) {
			fail("no payload behind the image, at", (uint64_t)(uintptr_t)payload);
		}
		payload_size = 8 + (uint64_t)*(const uint32_t *)(payload + 4);
		image_bytes = c->payload_offset + payload_size;
	}
	if (ram_count == 0) {
		fail("the tree has no memory node", 0);
	}
	for (unsigned i = 0; i < ram_count; i++) {
		usable[usable_count].base = (ram[i].base + PAGE - 1) & ~(PAGE - 1);
		usable[usable_count++].end = ram[i].end & ~(PAGE - 1);
	}
	for (unsigned i = 0; i < reserved_count; i++) {
		subtract(reserved[i].base, reserved[i].end);
	}
	say("RAM ranges", ram_count);
	say("reserved regions", reserved_count);
	map_all();
	stripe(1, 0x2060ff);
	say("MMU on, page tables", tables_used);

	map_build(dtb, base, image_bytes);
	if (payload) {
		uint64_t to = c->payload_base, to_end = c->payload_base + c->payload_max;
		uint64_t me = (uint64_t)(uintptr_t)base, me_end = me + image_bytes;
		uint64_t tree = (uint64_t)(uintptr_t)dtb, tree_end = tree + be32(dtb + 4);
		if (to < me_end && to_end > me) {
			fail("ABL put OpenDuet where the payload goes, at", me);
		}
		if (to < tree_end && to_end > tree) {
			fail("ABL put the device tree where the payload goes, at", tree);
		}
		if (payload_size > c->payload_max ||
		    !map_take(c->payload_base, c->payload_max / PAGE, EfiLoaderData)) {
			fail("the payload's place is not free RAM on this phone", c->payload_base);
		}
		memmove((void *)(uintptr_t)c->payload_base, payload, payload_size);
		payload = (const uint8_t *)(uintptr_t)c->payload_base;
		say("payload at", c->payload_base);
	}
	stripe(2, 0x20c040);
	tables_build(dtb);
	ufs_start();
	if (payload) {
		uint32_t cmdline_size = 0;
		const uint8_t *cmdline = payload_entry(payload, "cmdline", &cmdline_size);
		if (cmdline) {
			variables_from((const char *)cmdline, cmdline_size);
		}
	}

	uint32_t loader_size = 0;
	const uint8_t *loader = payload ? payload_entry(payload, "loader.efi", &loader_size) : NULL;
	if (loader == NULL) {
		fail("no loader.efi in the payload", 0);
	}
	uint64_t entry = load_pe(loader, loader_size);
	loaded_image.parent_handle = NULL;
	/* the payload's command line as the program's LoadOptions, UTF-16, as a UEFI shell gives a program its
	 * arguments (Linux's stub reads them; HackiOS's loader reads the payload's own) */
	if (payload) {
		static char16 options[1024];
		uint32_t size = 0, n = 0;
		const uint8_t *cmdline = payload_entry(payload, "cmdline", &size);
		while (cmdline && n < size && n < 1023 && cmdline[n]) {
			options[n] = cmdline[n];
			n++;
		}
		if (n) {
			options[n] = 0;
			loaded_image.load_options = options;
			loaded_image.load_options_size = (n + 1) * sizeof(char16);
		}
	}
	say("loader.efi at", (uint64_t)(uintptr_t)loaded_image.image_base);
	stripe(3, 0xf0d020);
	efi_status status = duet_call_image(&image_handle, &st, entry);
	fail("the loader returned", status);
}
