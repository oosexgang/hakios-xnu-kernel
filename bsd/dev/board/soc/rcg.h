/*
 * What rate a root clock generator of the global clock controller gives a serial engine, from its registers (Linux: drivers/clk/qcom/
 * clk-rcg2.c, calc_rate(); the sources are gcc_parent_map_0 of gcc-sc7280.c and its like). For the drivers on those engines: the touch
 * controllers' SPI (bsd/dev/board/soc/geni_spi.h) and the Bluetooth's UART (bsd/dev/board/bluetooth/bt_wcn6750.c).
 */
#ifndef DARWIN_RCG_H
#define DARWIN_RCG_H

#include <stdint.h>

#define XO_HZ                   19200000u       /* the crystal */

/*
 * In Hz; from the configuration -- its source ([10:8]: the crystal, GPLL0, GPLL0 halved), its half-integer divider ([4:0]) and its M/N mode
 * ([13:12]) -- and the M and NOT(N - M) registers. 0: a source that is none of the three.
 */
static inline uint32_t
rcg_rate(uint32_t cfg, uint32_t m, uint32_t not_n_minus_m)
{
	static const uint32_t parent[8] = { XO_HZ, 600000000, 0, 0, 0, 0, 300000000, 0 };
	uint64_t hz = parent[cfg >> 8 & 7];
	uint32_t divider = cfg & 0x1f, mode = cfg >> 12 & 3;

	if (divider) {
		hz = hz * 2 / (divider + 1);
	}
	if (mode) {
		uint32_t n = (~not_n_minus_m & 0xffff) + (m & 0xffff);

		if (n) {
			hz = hz * (m & 0xffff) / n;
		}
	}
	return (uint32_t)hz;
}

#endif /* DARWIN_RCG_H */
