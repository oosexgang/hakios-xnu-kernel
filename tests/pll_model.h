/*
 * A model of Qualcomm's alpha PLLs (bsd/dev/board/soc/qcom_pll.h) inside the model of a clock controller
 * (cc_model.h): each PLL's registers are the controller's, and its MODE register says what the
 * hardware would say of the rest.
 *
 *   locked     MODE bit 31, while the PLL is out of reset (and, of the default kind and the Zonda, out
 *              of bypass) and, of the kinds that have one, in its run mode; or, in the voting mode, while
 *              its vote is cast. A Zonda in CFA (TEST_CTL bit 16) sets bit 29 instead.
 *   active     MODE bit 30, a PLL in the voting mode while its vote is cast (not of Lucid 5LPE, EVO and OLE,
 *              which are voted for in USER_CTL and which Linux waits for by their lock)
 *
 * A PLL can be made to never lock. The model notices what the hardware would not forgive: the output
 * turned on before the PLL locked, and a register other than MODE, the run mode and USER_CTL written
 * while the PLL runs. Every write to a PLL is kept in order (pll_model.log), for the tests of a sequence.
 *
 * The register layouts are written here again from Linux's clk-alpha-pll.c (clk_alpha_pll_regs[]),
 * not taken from the library, so that a wrong offset there is an access to nothing here.
 */
#ifndef PLL_MODEL_H
#define PLL_MODEL_H

#include "cc_model.h"

enum { PLLM_DEFAULT, PLLM_FABIA, PLLM_TRION, PLLM_LUCID, PLLM_LUCID_5LPE, PLLM_LUCID_EVO, PLLM_LUCID_OLE, PLLM_ZONDA, PLLM_KINDS };

static const struct {
	uint32_t opmode, user, test;            /* 0: none */
	uint32_t regs[16];                      /* every register but MODE, ended by 0 */
} pll_model_kind[PLLM_KINDS] = {
	[PLLM_DEFAULT] = { 0, 0x10, 0x1c, { 0x04, 0x08, 0x0c, 0x10, 0x14, 0x18, 0x1c, 0x20, 0x24 } },
	[PLLM_FABIA] = { 0x2c, 0x0c, 0x1c, { 0x04, 0x0c, 0x10, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x2c, 0x38 } },
	[PLLM_TRION] = { 0x38, 0x0c, 0x24, { 0x04, 0x08, 0x0c, 0x10, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x28, 0x2c, 0x30, 0x38, 0x40 } },
	[PLLM_LUCID] = { 0x38, 0x0c, 0x24, { 0x04, 0x08, 0x0c, 0x10, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x28, 0x2c, 0x30, 0x38, 0x40 } },
	[PLLM_LUCID_5LPE] = { 0x38, 0x0c, 0x24, { 0x04, 0x08, 0x0c, 0x10, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x28, 0x2c, 0x30, 0x38, 0x40 } },
	[PLLM_LUCID_EVO] = { 0x04, 0x18, 0x2c, { 0x04, 0x0c, 0x10, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x28, 0x2c, 0x30, 0x34 } },
	[PLLM_LUCID_OLE] = { 0x04, 0x18, 0x2c, { 0x04, 0x08, 0x0c, 0x10, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x28, 0x2c, 0x30, 0x34, 0x38 } },
	[PLLM_ZONDA] = { 0x28, 0x0c, 0x1c, { 0x04, 0x08, 0x0c, 0x10, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x28, 0x38 } },
};

#define PLL_MODEL_MAX           4
#define PLL_MODEL_LOG           128
#define PLLM_STATUS_BITS        (1u << 29 | 1u << 30 | 1u << 31)

static struct {
	struct {
		uint32_t offset;
		int kind;
		bool stuck;                     /* never locks */
		uint32_t vote, vote_bit;        /* the controller's vote register and the PLL's bit there (voting mode) */
	} pll[PLL_MODEL_MAX];
	unsigned count;
	unsigned output_before_lock;    /* MODE's output bit set while the PLL had not locked */
	unsigned written_while_running; /* its configuration written while it ran */
	struct { uint32_t offset, value; } log[PLL_MODEL_LOG];
	unsigned logged;
} pll_model;

static void
pll_model_reset(void)
{
	cc_model_reset();
	memset(&pll_model, 0, sizeof(pll_model));
}

/* a PLL of that kind at `offset' of the controller, its registers 0 but MODE's `mode' */
static int
pll_model_add(uint32_t offset, int kind, uint32_t mode)
{
	int i = (int)pll_model.count++;

	pll_model.pll[i].offset = offset;
	pll_model.pll[i].kind = kind;
	cc_model_add(offset, CCM_PLAIN, mode);
	for (unsigned r = 0; pll_model_kind[kind].regs[r] != 0; r++) {
		cc_model_add(offset + pll_model_kind[kind].regs[r], CCM_PLAIN, 0);
	}
	return i;
}

static void
pll_model_set(uint32_t offset, uint32_t value)
{
	cc_model.reg[cc_model_find(offset)].value = value;
}

/* the PLL a register is of, and which of its registers (-1: none) */
static int
pll_model_of(uint32_t offset, uint32_t *reg)
{
	for (unsigned i = 0; i < pll_model.count; i++) {
		if (offset >= pll_model.pll[i].offset && offset < pll_model.pll[i].offset + 0x40 + 4) {
			*reg = offset - pll_model.pll[i].offset;
			return (int)i;
		}
	}
	return -1;
}

static bool
pll_model_voting(unsigned i)
{
	int kind = pll_model.pll[i].kind;
	uint32_t at = pll_model.pll[i].offset;

	if (kind == PLLM_LUCID_5LPE) {
		return (cc_model_value(at + pll_model_kind[kind].user) & 1u << 21) != 0;
	}
	if (kind == PLLM_LUCID_EVO || kind == PLLM_LUCID_OLE) {
		return (cc_model_value(at + pll_model_kind[kind].user) & 1u << 25) != 0;
	}
	return (cc_model_value(at) & 1u << 20) != 0;
}

static bool
pll_model_voted(unsigned i)
{
	return pll_model.pll[i].vote != 0 && (cc_model_value(pll_model.pll[i].vote) & 1u << pll_model.pll[i].vote_bit) != 0;
}

/* whether it has locked (in phase, or in frequency for a Zonda in CFA) */
static bool
pll_model_locked(unsigned i)
{
	int kind = pll_model.pll[i].kind;
	uint32_t at = pll_model.pll[i].offset, mode = cc_model_value(at);
	bool run = pll_model_kind[kind].opmode == 0 || (cc_model_value(at + pll_model_kind[kind].opmode) & 1) != 0;
	bool bypass_off = (kind != PLLM_DEFAULT && kind != PLLM_ZONDA) || (mode & 2) != 0;

	if (pll_model.pll[i].stuck) {
		return false;
	}
	if (pll_model_voting(i)) {
		return pll_model_voted(i);
	}
	return (mode & 4) && run && bypass_off;
}

static bool
pll_model_in_cfa(unsigned i)
{
	return pll_model.pll[i].kind == PLLM_ZONDA &&
	       (cc_model_value(pll_model.pll[i].offset + pll_model_kind[PLLM_ZONDA].test) & 1u << 16) != 0;
}

static uint32_t
pll_model_rd(vm_offset_t address)
{
	uint32_t v = cc_model_rd(address), reg;
	int i = pll_model_of((uint32_t)(address - CC_MODEL_BASE), &reg);

	if (i < 0 || reg != 0) {
		return v;
	}
	v &= ~PLLM_STATUS_BITS;
	if (pll_model_locked((unsigned)i)) {
		v |= pll_model_in_cfa((unsigned)i) ? 1u << 29 : 1u << 31;
	}
	/* (Lucid 5LPE, EVO and OLE are waited for by their lock: Linux does not look at their active flag) */
	if (pll_model_voting((unsigned)i) && pll_model_voted((unsigned)i) && !pll_model.pll[i].stuck &&
	    pll_model.pll[i].kind != PLLM_LUCID_5LPE && pll_model.pll[i].kind != PLLM_LUCID_EVO && pll_model.pll[i].kind != PLLM_LUCID_OLE) {
		v |= 1u << 30;
	}
	return v;
}

static void
pll_model_wr(vm_offset_t address, uint32_t value)
{
	uint32_t reg, offset = (uint32_t)(address - CC_MODEL_BASE);
	int i = pll_model_of(offset, &reg);

	if (i >= 0) {
		int kind = pll_model.pll[i].kind;
		uint32_t mode = cc_model_value(pll_model.pll[i].offset);
		bool running = (mode & 1) && pll_model_locked((unsigned)i);

		if (pll_model.logged < PLL_MODEL_LOG) {
			pll_model.log[pll_model.logged].offset = offset;
			pll_model.log[pll_model.logged++].value = value;
		}
		if (reg == 0) {
			value &= ~PLLM_STATUS_BITS;
			if ((value & 1) && !(mode & 1) && !pll_model_locked((unsigned)i)) {
				pll_model.output_before_lock++;
				fprintf(stderr, "MODEL: PLL at %#x: its output on before it locked\n", pll_model.pll[i].offset);
			}
		} else if (running && reg != pll_model_kind[kind].opmode && reg != pll_model_kind[kind].user) {
			pll_model.written_while_running++;
			fprintf(stderr, "MODEL: PLL at %#x: register %#x written while it runs\n", pll_model.pll[i].offset, reg);
		}
	}
	cc_model_wr(address, value);
}

/* where in the log the first write of `value' under `mask' to that register is (-1: none) */
static int
pll_model_logged(uint32_t offset, uint32_t mask, uint32_t value)
{
	for (unsigned k = 0; k < pll_model.logged; k++) {
		if (pll_model.log[k].offset == offset && (pll_model.log[k].value & mask) == value) {
			return (int)k;
		}
	}
	return -1;
}

#endif /* PLL_MODEL_H */
