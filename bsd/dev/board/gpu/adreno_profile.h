/*
 * What differs between the Adrenos this driver starts, as the driver wants it. The values are the
 * board's (gpu { } of pexpert/boards/NAME/board.dts, through board/board.h); they come from the phone's device
 * tree (the SoC's -gpu.dtsi), Linux's adreno-gpulist.h and adreno_a6xx_gmu.c. A board has a profile
 * only if it lists the feature "gpu-a660" and has a gpu { } section.
 */
#ifndef DARWIN_ADRENO_PROFILE_H
#define DARWIN_ADRENO_PROFILE_H

#include "board.h"

struct adreno_speed { uint32_t khz, level; };
struct adreno_board_profile {
	const char *board, *model, *firmware_directory;
	const char *alt_model;                  /* what the speed bins alt_bins are sold as (NULL: none) */
	uint32_t alt_bins[2];
	uint32_t chip_id, gmem_bytes, primitive_fifo, hang_cycles;
	uint32_t uche_cmdq_config;              /* 0: not written */
	uint32_t speed_fuse, gaming_fuse, highest_bank_bit;
	uint32_t gcc_debug_gpucc;
	uint64_t zap_memory;                    /* the memory the phone keeps for the zap shader; 0: not known, the GPU is not started */
	bool zap_must_authenticate;             /* stop when TrustZone does not confirm the zap shader */
	uint32_t speed_count, default_speed;    /* speeds[0] is "off": the board's speeds follow from 1 */
	struct adreno_speed speeds[7];
	uint32_t speed_bin_count;               /* 0: the board does not tell its parts apart, and runs at default_speed */
	struct { uint32_t bin, speeds; } speed_bins[8];
};

/*
 * The speed a part of speed bin BIN runs at, an index into speeds: the fastest its bin was sorted for (the vendor's
 * qcom,gpu-pwrlevel-bins, one list of speeds a bin). A bin the board does not know gets what every known one may have: above
 * a part's own speeds nobody has tried it.
 */
static inline uint32_t
adreno_speed_for_bin(const struct adreno_board_profile *p, uint32_t bin)
{
	uint32_t least = p->speed_count - 1;

	for (uint32_t i = 0; i < p->speed_bin_count; i++) {
		if (p->speed_bins[i].bin == bin) {
			return p->speed_bins[i].speeds;
		}
		least = p->speed_bins[i].speeds < least ? p->speed_bins[i].speeds : least;
	}
	return p->speed_bin_count != 0 ? least : p->default_speed;
}

/* A642's patch high nibble encodes target, not patch: GMU expects it in [31:28]. */
static inline uint32_t
adreno642_gmu_chip_id(uint32_t chip)
{
	return (chip & 0xffff0000) | ((chip >> 8 & 0xff) << 12) |
	       ((chip & 0xf) << 8) | ((chip >> 4 & 0xf) << 28);
}

/*
 * Where the zap shader goes: the reserved region the phone's own tree has for it (reserved-memory, what the GPU's zap-shader
 * node points at). It differs from chip to chip and from phone to phone, and at a wrong address the shader would go into memory
 * that is in use. A board file from before there was a key for it gets the SM7325's and SM7350's, the two it was tried on.
 */
static inline uint64_t
adreno_zap_memory(const struct darwin_board *board)
{
	if (board->gpu.zap_memory != 0) {
		return board->gpu.zap_memory;
	}
	return board->soc != NULL && (strcmp(board->soc, "sm7325") == 0 || strcmp(board->soc, "sm7350") == 0) ? 0x8b71a000ull : 0;
}

/* The profile of the board this kernel runs on; NULL when it has no GPU this driver knows. */
static inline const struct adreno_board_profile *
adreno_profile_for_board(void)
{
	static struct adreno_board_profile adreno_of_board;
	const struct darwin_board *board = darwin_board();
	struct adreno_board_profile *p = &adreno_of_board;

	if (!darwin_board_has(DARWIN_HAS_GPU_A660) || board->gpu.chip_id == 0 || board->gpu.speed_count == 0 ||
	    board->gpu.speed_count > 6 || board->gpu.speed_bin_count > 8) {
		return NULL;
	}
	p->board = board->name;
	p->model = board->gpu.model;
	p->firmware_directory = board->gpu.firmware;
	p->alt_model = board->gpu.alt_model;
	p->alt_bins[0] = board->gpu.alt_bins[0];
	p->alt_bins[1] = board->gpu.alt_bins[1];
	p->chip_id = board->gpu.chip_id;
	p->gmem_bytes = board->gpu.gmem_bytes;
	p->primitive_fifo = board->gpu.primitive_fifo;
	p->hang_cycles = board->gpu.hang_cycles;
	p->uche_cmdq_config = board->gpu.uche_cmdq_config;
	p->speed_fuse = board->gpu.speed_fuse;
	p->gaming_fuse = board->gpu.gaming_fuse;
	p->highest_bank_bit = board->gpu.highest_bank_bit;
	p->gcc_debug_gpucc = board->gpu.gcc_debug_gpucc;
	p->zap_memory = adreno_zap_memory(board);
	p->zap_must_authenticate = board->gpu.zap_must_authenticate != 0;
	p->speed_count = board->gpu.speed_count + 1u;
	p->default_speed = board->gpu.default_speed;
	p->speeds[0] = (struct adreno_speed){ 0, 0 };
	for (unsigned i = 0; i < board->gpu.speed_count; i++) {
		p->speeds[i + 1] = (struct adreno_speed){ board->gpu.speeds_khz[i], board->gpu.speed_levels[i] };
	}
	p->speed_bin_count = board->gpu.speed_bin_count;
	for (unsigned i = 0; i < board->gpu.speed_bin_count; i++) {
		p->speed_bins[i].bin = board->gpu.speed_bins[i].bin;
		p->speed_bins[i].speeds = board->gpu.speed_bins[i].speeds;
	}
	return p;
}
#endif
