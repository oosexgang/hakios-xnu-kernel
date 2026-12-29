/*
 * The planes of a Snapdragon's display controller: see DisplayPlanes.h. The registers and what each chip has are from Linux's
 * drivers/gpu/drm/msm/disp/dpu1 (its catalogue, dpu_hw_sspp.c, dpu_hw_ctl.c, dpu_hw_lm.c).
 */
#include "DisplayPlanes.h"

/* the pipe's registers */
#define SRC_SIZE        0x000
#define SRC_XY          0x008
#define OUT_SIZE        0x00c
#define OUT_XY          0x010
#define SRC_ADDR(n)     (0x014 + 4 * (n))
#define SRC_YSTRIDE(n)  (0x024 + 4 * (n))
#define SRC_FORMAT      0x030
#define SRC_UNPACK      0x034
#define SRC_OP_MODE     0x038
#define DANGER_LUT      0x060
#define SAFE_LUT        0x064
#define QOS_CTRL        0x06c
#define CREQ_LUT(n)     (0x074 + 4 * (n))
#define PIX_EXT(c)      (0x100 + 0x10 * (c))    /* left and right, top and bottom, pixels asked for */
#define MULTIRECT       0x170
#define CLOCK           0x330                   /* (DPU 9 on) */
#define QSEED_OP_MODE   0xa04

/* 32 bits a pixel, blue in the lowest byte, alpha in the highest: all of a component's 8 bits, packed, linear in memory */
#define FORMAT_BGRA     (0xffu | 1u << 8 | 3u << 9 | 3u << 12 | 1u << 17)
#define UNPACK_BGRA     (3u << 24 | 2u << 16 | 0u << 8 | 1u)
#define PE_OVERRIDE     (1u << 31)              /* the pixels asked for are the registers' (PIX_EXT) */

/* the control path's */
#define FETCH_ACTIVE    0x0fc                   /* (DPU 7 on) */
#define BORDER_OUT      (1u << 24)
#define FLUSH_CTL       (1u << 17)

/* the mixer's: a stage's operation, and the two constant alphas after it */
#define BLEND(stage)    (0x20 + 0x18 * (stage))
#define BLEND_ALPHA     0x04
/* the picture as it is, over what is below times one minus the picture's alpha */
#define BLEND_PREMULTIPLIED (2u << 8 | 1u << 10)
#define ALPHA_ONE       (0xffu << 16)

#define VIG(n)          ((1u << (n)) - 1)                       /* the first n of them */
#define DMA(n)          (((1u << (n)) - 1) << PIPE_DMA0)

static const struct plane_chip chips[] = {
	{ 5, 0, VIG(4) | DMA(4) },      /* SM8150 */
	{ 5, 1, VIG(4) | DMA(4) },      /* SC8180X */
	{ 5, 2, VIG(2) | DMA(3) },      /* SM7150 */
	{ 5, 3, VIG(1) | DMA(4) },      /* SM6150 */
	{ 5, 4, VIG(1) | DMA(2) },      /* SM6125 */
	{ 6, 0, VIG(4) | DMA(4) },      /* SM8250 */
	{ 6, 2, VIG(1) | DMA(3) },      /* SC7180 */
	{ 6, 3, VIG(1) | DMA(1) },      /* SM6115 */
	{ 6, 4, VIG(1) | DMA(3) },      /* SM6350 */
	{ 6, 5, VIG(1) | DMA(1) },      /* QCM2290 */
	{ 6, 9, VIG(1) | DMA(1) },      /* SM6375 */
	{ 7, 0, VIG(4) | DMA(4) },      /* SM8350 */
	{ 7, 2, VIG(1) | DMA(3) },      /* SC7280, SM7325 */
	{ 8, 0, VIG(4) | DMA(4) },      /* SC8280XP */
	{ 8, 1, VIG(4) | DMA(4) },      /* SM8450 */
	{ 8, 4, VIG(4) | DMA(4) },      /* SA8775P */
	{ 9, 0, VIG(4) | DMA(6) },      /* SM8550 */
	{ 9, 1, VIG(4) | DMA(6) },      /* SAR2130P */
	{ 9, 2, VIG(4) | DMA(6) },      /* X1E80100 */
	{ 10, 0, VIG(4) | DMA(6) },     /* SM8650 */
};

/* a pipe's bit in CTL_FLUSH and in CTL_FETCH_PIPE_ACTIVE; where its stage is said: which of the control path's registers for a
 * mixer, at which bit, how many bits there, and (the first register's fields have three) the fourth's place in the second */
static const struct {
	uint8_t         flush, fetch, layer, shift, wide, more;
} pipe_bits[PIPES] = {
	{ 0, 16, 0, 0, 3, 0 }, { 1, 17, 0, 3, 3, 2 }, { 2, 18, 0, 6, 3, 4 }, { 18, 19, 0, 26, 3, 6 },   /* VIG0 to 3 */
	{ 11, 0, 0, 18, 3, 16 }, { 12, 1, 0, 21, 3, 18 }, { 24, 2, 2, 0, 4, 0 }, { 25, 3, 2, 4, 4, 0 }, /* DMA0 to 3 */
	{ 13, 4, 4, 0, 4, 0 }, { 14, 5, 4, 4, 4, 0 },                                                   /* DMA4 and 5 */
};

static void
add(struct plane_writes * out, uint32_t block, uint32_t at, uint32_t value, const char * name)
{
	if (out->count == PLANE_WRITES) {
		out->over = true;
		return;
	}
	out->list[out->count++] = { name, block, at, value };
}

uint32_t
planePipeAt(unsigned pipe)
{
	return pipe < PIPE_DMA0 ? 0x4000 + 0x2000 * pipe : 0x24000 + 0x2000 * (pipe - PIPE_DMA0);
}

unsigned
planePipeOf(uint32_t at)
{
	unsigned pipe = 0;

	while (pipe < PIPES && planePipeAt(pipe) != at) {
		pipe++;
	}
	return pipe;
}

uint32_t
planeMixerAt(unsigned mixer)
{
	return 0x44000 + 0x1000 * mixer;
}

uint32_t
planeLayerAt(unsigned mixer, unsigned layer)
{
	static const uint32_t first[PLANE_LAYERS] = { 0x00, 0x40, 0x70, 0xa0, 0xb8 };

	return layer == 0 && mixer == 5 ? 0x24 : first[layer] + 4 * mixer;
}

bool
planeChip(uint32_t version, struct plane_chip * chip)
{
	for (unsigned i = 0; i < sizeof(chips) / sizeof(chips[0]); i++) {
		if (chips[i].major == version >> 28 && chips[i].minor == (version >> 16 & 0xfff)) {
			*chip = chips[i];
			return true;
		}
	}
	return false;
}

void
planeClock(const struct plane_chip * chip, unsigned pipe, uint32_t * block, uint32_t * at, uint32_t * bit)
{
	if (chip->major >= 9) {
		*block = PLANE_PIPE + pipe;
		*at = CLOCK;
		*bit = 0;
		return;
	}
	const unsigned n = pipe < PIPE_DMA0 ? pipe : pipe - PIPE_DMA0;
	/* (three chips have the third DMA pipe's where the fourth's is on the others) */
	const bool moved = pipe == PIPE_DMA2 && ((chip->major == 6 && (chip->minor == 2 || chip->minor == 4)) ||
	    (chip->major == 7 && chip->minor == 2));

	*block = PLANE_TOP;
	*at = 0x2ac + 8 * (moved ? 3 : n);
	*bit = pipe < PIPE_DMA0 ? 0 : 8;
}

unsigned
planeFree(const struct plane_chip * chip, uint32_t taken)
{
	for (unsigned i = 0; i < PIPES; i++) {
		const unsigned pipe = (i + PIPE_DMA0) % PIPES;

		if (chip->pipes & ~taken & 1u << pipe) {
			return pipe;
		}
	}
	return PIPE_NONE;
}

uint32_t
planeStaged(const uint32_t layers[PLANE_LAYERS])
{
	uint32_t pipes = 0;

	for (unsigned pipe = 0; pipe < PIPES; pipe++) {
		const uint32_t mask = (1u << pipe_bits[pipe].wide) - 1;
		uint32_t stage = layers[pipe_bits[pipe].layer] >> pipe_bits[pipe].shift & mask;

		if (pipe_bits[pipe].layer == 0) {
			stage |= (layers[1] >> pipe_bits[pipe].more & 1) << 3;
		}
		pipes |= stage != 0 ? 1u << pipe : 0;
	}
	return pipes;
}

uint32_t
planeFlush(uint32_t pipes)
{
	uint32_t bits = 0;

	for (unsigned pipe = 0; pipe < PIPES; pipe++) {
		bits |= pipes & 1u << pipe ? 1u << pipe_bits[pipe].flush : 0;
	}
	return bits;
}

uint32_t
planeMixerFlush(unsigned mixer)
{
	return FLUSH_CTL | 1u << (mixer == 5 ? 20 : 6 + mixer);
}

void
planeShow(struct plane_writes * out, unsigned pipe, const struct plane_picture * picture, const struct plane_urgency * urgency)
{
	const uint32_t block = PLANE_PIPE + pipe, size = picture->height << 16 | picture->width, place = picture->y << 16 | picture->x;

	add(out, block, SRC_SIZE, size, "a plane's source size");
	add(out, block, SRC_XY, place, "a plane's source xy");
	add(out, block, OUT_SIZE, size, "a plane's size on the panel");
	add(out, block, OUT_XY, place, "a plane's place on the panel");
	add(out, block, SRC_ADDR(0), picture->address, "a plane's address");
	for (unsigned i = 1; i < 4; i++) {
		add(out, block, SRC_ADDR(i), 0, "a plane's other addresses");
	}
	add(out, block, SRC_YSTRIDE(0), picture->stride, "a plane's stride");
	add(out, block, SRC_YSTRIDE(1), 0, "a plane's other strides");
	planeAlpha(out, pipe);
	add(out, block, SRC_OP_MODE, PE_OVERRIDE, "a plane's op mode");
	for (unsigned c = 0; c < 3; c++) {
		add(out, block, PIX_EXT(c), 0, "a plane's pixel extension");
		add(out, block, PIX_EXT(c) + 4, 0, "a plane's pixel extension");
		add(out, block, PIX_EXT(c) + 8, size, "a plane's pixels asked for");
	}
	add(out, block, MULTIRECT, 0, "a plane's second rectangle");
	if (pipe < PIPE_DMA0) {
		add(out, block, QSEED_OP_MODE, 0, "a plane's scaler");
	}
	add(out, block, DANGER_LUT, urgency->danger, "a plane's danger lut");
	add(out, block, SAFE_LUT, urgency->safe, "a plane's safe lut");
	add(out, block, CREQ_LUT(0), urgency->creq[0], "a plane's creq lut");
	add(out, block, CREQ_LUT(1), urgency->creq[1], "a plane's creq lut");
	add(out, block, QOS_CTRL, urgency->control, "a plane's qos control");
}

void
planeAlpha(struct plane_writes * out, unsigned pipe)
{
	add(out, PLANE_PIPE + pipe, SRC_FORMAT, FORMAT_BGRA, "a plane's format");
	add(out, PLANE_PIPE + pipe, SRC_UNPACK, UNPACK_BGRA, "a plane's order of components");
}

void
planeStack(struct plane_writes * out, const struct plane_chip * chip, unsigned mixer, const unsigned * pipes, unsigned count)
{
	uint32_t layers[PLANE_LAYERS] = { BORDER_OUT, 0, 0, 0, 0 }, fetched = 0;

	if (count > PLANE_STAGES) {
		out->over = true;
		return;
	}
	for (unsigned i = 0; i < count; i++) {
		/* (0: not staged, 1: the base, under all blending, left to the border's black; 2: the first stage) */
		const uint32_t stage = i + 2;
		const unsigned pipe = pipes[i];

		layers[pipe_bits[pipe].layer] |= stage << pipe_bits[pipe].shift;
		fetched |= 1u << pipe_bits[pipe].fetch;
		add(out, PLANE_MIXER, BLEND(i) + BLEND_ALPHA, ALPHA_ONE, "a stage's alphas");
		add(out, PLANE_MIXER, BLEND(i), BLEND_PREMULTIPLIED, "a stage's blending");
	}
	for (unsigned i = 0; i < (chip->major >= 9 ? PLANE_LAYERS : PLANE_LAYERS - 1); i++) {
		add(out, PLANE_CTL, planeLayerAt(mixer, i), layers[i], "the control path's layers");
	}
	if (chip->major >= 7) {
		add(out, PLANE_CTL, FETCH_ACTIVE, fetched, "the pipes that fetch");
	}
}
