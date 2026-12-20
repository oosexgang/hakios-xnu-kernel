/*
 * The camera's PHY ("qcom,csiphy-v1.2.1": Android's cam_csiphy_1_2_1_hwreg.h, cam_csiphy_core.c), which receives a sensor's D-PHY lanes
 * or C-PHY trios: its reset, the common registers with the lanes to enable (from the module file's lane assignment: the macro's data
 * lane 0 and the clock lane; the wide one's three trios), then the two-phase (D-PHY) settings of every lane position or the three-phase
 * (C-PHY) ones of every trio with the row of the data rate's table that covers the rate, the settle count among them, and its
 * interrupts
 * (status only, nothing handled). The settle count is the module file's for the mode (the macro's 20, the wide one's 34, in periods of
 * the 300 MHz timer). Boot-arg cam_settle=N sets it instead.
 */
#include "camera.h"

static bool csiphy_running;

/* The common part of cam_csiphy_config_dev(): the lanes to enable, then the registers of the PHY's kind. */
static bool
csiphy_common(uint32_t lane_enable, bool cphy)
{
	if (!camera_put(camera_csiphy, "CSIPHY", 0x814, lane_enable, true) || !camera_put(camera_csiphy, "CSIPHY", 0x818, 0x01, true) ||
	    !camera_put(camera_csiphy, "CSIPHY", 0x81c, cphy ? 0x52 : 0x02, true)) {
		return false;
	}
	wr(camera_csiphy + 0x800, 0x03);
	spin_us(1);
	wr(camera_csiphy + 0x800, cphy ? 0x0e : 0x02);
	return true;
}

/*
 * What is written to each lane or trio, in this order: where in its two blocks (the first's registers are the lane's, the second's the
 * receiver's), and what. SETTLE and SETTLE_HIGH are the settle count's two bytes, which the sensor's module file gives.
 */
enum { LANE, RECEIVER, COMMON };                /* the block: the lane's, its receiver's, the whole PHY's */
enum { SETTLE = 0x100, SETTLE_HIGH = 0x101 };   /* (no register's value: those are bytes) */
struct csiphy_write {
	uint8_t         block;
	uint16_t        offset, value;
};

static bool
csiphy_write(const struct csiphy_write *w, unsigned count, uint32_t lane, uint32_t receiver, unsigned settle)
{
	for (; count != 0; count--, w++) {
		uint32_t base = w->block == LANE ? lane : w->block == RECEIVER ? receiver : 0;
		uint32_t value = w->value == SETTLE ? settle & 0xff : w->value == SETTLE_HIGH ? (settle >> 8) & 0xff : w->value;

		if (!camera_put(camera_csiphy, "CSIPHY", base + w->offset, value, true)) {
			return false;
		}
	}
	return true;
}

/* D-PHY: csiphy_2ph_v1_2_1_reg, every lane position (data lanes 0..3 and the clock lane) */
static bool
csiphy_dphy(unsigned settle)
{
	/* each lane position's two blocks: data lane 0, the clock lane, data lanes 1, 2, 3 */
	static const uint32_t lanes[5][2] = {
		{ 0x000, 0x900 }, { 0x700, 0xc80 }, { 0x200, 0xa00 }, { 0x400, 0xb00 }, { 0x600, 0xc00 },
	};
	static const struct csiphy_write data[] = {
		{ LANE, 0x30, 0x00 }, { RECEIVER, 0x00, 0x05 }, { RECEIVER, 0x08, 0x10 }, { RECEIVER, 0x04, 0x00 },
		{ RECEIVER, 0x04, 0x07 }, { LANE, 0x04, 0x0c }, { LANE, 0x2c, 0x01 }, { LANE, 0x34, 0x07 },
		{ LANE, 0x10, 0x02 }, { LANE, 0x1c, 0x08 }, { LANE, 0x3c, 0xb8 }, { LANE, 0x08, SETTLE },
		{ LANE, 0x00, 0x8d }, { LANE, 0x38, 0xfe }, { LANE, 0x14, 0x60 }, { COMMON, 0x800, 0x02 },
		{ COMMON, 0x884, 0x01 },
	}, clock[] = {
		{ LANE, 0x30, 0x00 }, { RECEIVER, 0x00, 0x05 }, { RECEIVER, 0x08, 0x10 }, { RECEIVER, 0x04, 0x00 },
		{ RECEIVER, 0x04, 0x07 }, { LANE, 0x04, 0x0c }, { LANE, 0x2c, 0x01 }, { LANE, 0x34, 0x07 },
		{ LANE, 0x10, 0x02 }, { LANE, 0x1c, 0x08 }, { LANE, 0x3c, 0xb8 }, { LANE, 0x08, SETTLE },
		{ LANE, 0x00, 0x80 }, { LANE, 0x0c, 0xa5 }, { LANE, 0x38, 0x1f }, { LANE, 0x14, 0x60 },
		{ LANE, 0x28, 0x04 }, { COMMON, 0x800, 0x02 }, { COMMON, 0x884, 0x01 },
	};

	for (unsigned l = 0; l < countof(lanes); l++) {
		bool is_clock = l == 1;

		if (!csiphy_write(is_clock ? clock : data, is_clock ? countof(clock) : countof(data), lanes[l][0], lanes[l][1],
		    settle)) {
			return false;
		}
	}
	return true;
}

/*
 * C-PHY: csiphy_3ph_v1_2_1_reg, every trio position (three), then cam_csiphy_cphy_data_rate_config()'s
 * deltas of data_rate_delta_table_1_2_1 for the first rate that covers this one (its rows go up to
 * 2.5, 3.5 and 4.5 Gsym/s a trio, 2.28 bits a symbol).
 */
static bool
csiphy_cphy(unsigned settle, uint64_t bits_per_trio)
{
	static const uint32_t trios[3][2] = { { 0x100, 0x980 }, { 0x300, 0xa80 }, { 0x500, 0xb80 } };
	static const struct csiphy_write receiver[] = {
		{ RECEIVER, 0x10, 0x00 }, { RECEIVER, 0x14, 0x00 }, { RECEIVER, 0x18, 0x00 },
		{ RECEIVER, 0x10, 0x08 }, { RECEIVER, 0x14, 0x08 }, { RECEIVER, 0x18, 0x1a },
		{ RECEIVER, 0x0c, 0xaf },
	}, trio[] = {
		{ LANE, 0x5c, 0x46 }, { LANE, 0x68, 0xa0 }, { LANE, 0x04, 0x06 }, { LANE, 0x0c, SETTLE },
		{ LANE, 0x08, SETTLE_HIGH }, { LANE, 0x14, 0x20 }, { LANE, 0x50, 0x00 }, { LANE, 0x88, 0x00 },
		{ LANE, 0x8c, 0x7f }, { LANE, 0x90, 0x7f }, { LANE, 0x18, 0x3e }, { LANE, 0x1c, 0x41 },
		{ LANE, 0x20, 0x41 }, { LANE, 0x24, 0x7f }, { LANE, 0x28, 0x00 }, { LANE, 0x2c, 0x00 },
		{ LANE, 0x60, 0x02 }, { LANE, 0xcc, 0x41 }, { LANE, 0xdc, 0x50 }, { RECEIVER, 0x04, 0x20 },
		{ RECEIVER, 0x08, 0x05 }, { RECEIVER, 0x00, 0x60 }, { RECEIVER, 0x2c, 0x35 },
		{ RECEIVER, 0x30, 0x01 }, { COMMON, 0x800, 0x0e }, { COMMON, 0x884, 0x01 },
	};
	static const struct {
		uint64_t        bandwidth;
		uint8_t         r144, r164, r16c, rb4;  /* (rb4: 0 for none) */
	} rates[3] = {
		{ 5700000000ull, 0x32, 0x0b, 0x25, 0 },
		{ 7980000000ull, 0xb2, 0x33, 0x1d, 0x03 },
		{ 10260000000ull, 0xb2, 0x33, 0x25, 0x02 },
	};
	unsigned r = 0;

	for (unsigned t = 0; t < countof(trios); t++) {
		if (!csiphy_write(receiver, countof(receiver), trios[t][0], trios[t][1], settle)) {
			return false;
		}
		spin_us(1);
		if (!csiphy_write(trio, countof(trio), trios[t][0], trios[t][1], settle)) {
			return false;
		}
	}
	while (r < 2 && bits_per_trio > rates[r].bandwidth) {
		r++;
	}
	for (unsigned t = 0; t < 3; t++) {
		uint32_t b = trios[t][0], m = trios[t][1];

		if (!camera_put(camera_csiphy, "CSIPHY", b + 0x44, rates[r].r144, true) ||
		    !camera_put(camera_csiphy, "CSIPHY", b + 0x64, rates[r].r164, true) ||
		    !camera_put(camera_csiphy, "CSIPHY", b + 0x6c, rates[r].r16c, true) ||
		    (rates[r].rb4 != 0 && !camera_put(camera_csiphy, "CSIPHY", m + 0x34, rates[r].rb4, true))) {
			return false;
		}
		if (rates[r].rb4 != 0) {
			spin_us(1);
		}
	}
	say("camera: CSIPHY %u: C-PHY rate row %u (up to %llu bit/s a trio) for %llu\n", camera_hw->csiphy, r, rates[r].bandwidth,
	    bits_per_trio);
	return true;
}

/* cam_csiphy_reset(), then the configuration for `lanes' lanes (trios) of the lane assignment, and the interrupt masks. */
bool
camera_csiphy_up(unsigned lanes, bool cphy, uint32_t lane_assign, unsigned settle, uint64_t bits_per_lane)
{
	static const uint8_t irq_masks[11] = { 0xff, 0xff, 0xfb, 0xff, 0x7f, 0xff, 0xff, 0xef, 0xff, 0xff, 0xff };
	uint32_t lane_enable = 0;

	/* cam_csiphy_get_lane_enable(): D-PHY data lane n at bit 2n, the clock lane at 7; C-PHY trio n at bit 2n + 1 */
	for (unsigned l = 0; l < lanes; l++, lane_assign >>= 4) {
		unsigned n = lane_assign & 0xf;

		if (n > (cphy ? 2u : 3u)) {
			camera_give_up("a lane assignment not known here");
			return false;
		}
		lane_enable |= cphy ? 1u << (2 * n + 1) : 1u << (2 * n) | 0x80u;
	}
	wr(camera_csiphy + 0x814, 0x00);
	spin_us(5);
	wr(camera_csiphy + 0x818, 0x00);
	wr(camera_csiphy + 0x81c, 0x00);
	wr(camera_csiphy + 0x800, 0x01);
	spin_us(1);
	wr(camera_csiphy + 0x800, 0x00);
	csiphy_running = true;
	if (!csiphy_common(lane_enable, cphy) || !(cphy ? csiphy_cphy(settle, bits_per_lane) : csiphy_dphy(settle))) {
		return false;
	}
	for (unsigned i = 0; i < 11; i++) {
		wr(camera_csiphy + 0x82c + 4 * i, irq_masks[i]);
		wr(camera_csiphy + 0x858 + 4 * i, 0xff);
	}
	wr(camera_csiphy + 0x828, 0x1);
	wr(camera_csiphy + 0x828, 0x0);
	say("camera: CSIPHY %u configured: %u %s (lanes enabled %#x), settle count %u\n", camera_hw->csiphy, lanes,
	    cphy ? "trio(s), C-PHY" :
	    "lane(s), D-PHY", lane_enable, settle);
	return true;
}

void
camera_show_csiphy(const char *when)
{
	char line[200];
	int at = snprintf(line, sizeof(line), "camera: CSIPHY %u %s, interrupt status:", camera_hw->csiphy, when);

	for (unsigned i = 0; i < 11 && at < (int)sizeof(line) - 6; i++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, " %02x", rd(camera_csiphy + 0x8b0 + 4 * i) & 0xff);
	}
	say("%s\n", line);
}

void
camera_csiphy_down(void)
{
	if (!csiphy_running) {
		return;
	}
	wr(camera_csiphy + 0x814, 0x00);
	spin_us(5);
	wr(camera_csiphy + 0x818, 0x00);
	wr(camera_csiphy + 0x81c, 0x00);
	wr(camera_csiphy + 0x800, 0x01);
	spin_us(1);
	wr(camera_csiphy + 0x800, 0x00);
	csiphy_running = false;
}
