/*
 * A model of a Qualcomm clock controller (bsd/dev/board/soc/qcom_cc.h): its registers by offset, each of
 * one kind, behaving as the hardware does when nothing is wrong, and wrong on request.
 *
 *   branch     bit 31 reads 1 while bit 0 is 0 (or while the branch's vote is not cast)
 *   vote       a register of votes; a branch named voted by one of its bits runs while that bit is set
 *   rcg        CMD_RCGR's update bit reads 0 after it is written (at once, or never if stuck)
 *   gdsc       bit 31 reads 1 while bit 0 is 0
 *
 * A write to an offset nobody declared is counted (cc_model.elsewhere): a sequence that touches what
 * it was not told to is a fault the tests look for.
 */
#ifndef CC_MODEL_H
#define CC_MODEL_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define CC_MODEL_BASE           0x00100000u
#define CC_MODEL_REGS           64

enum { CCM_PLAIN, CCM_BRANCH, CCM_VOTE, CCM_RCG, CCM_GDSC };

static struct {
	struct {
		uint32_t offset, value;
		int kind;
		bool stuck;             /* a branch that never runs, an RCG that never updates, a GDSC without power */
		int vote_reg;           /* a branch: the index of its vote register, -1 for none */
		uint32_t vote_bit;
		unsigned writes;
	} reg[CC_MODEL_REGS];
	unsigned count, writes, reads, elsewhere, updates;
} cc_model;

static inline void
cc_model_reset(void)
{
	memset(&cc_model, 0, sizeof(cc_model));
}

static inline int
cc_model_add(uint32_t offset, int kind, uint32_t value)
{
	int i = (int)cc_model.count++;

	cc_model.reg[i].offset = offset;
	cc_model.reg[i].kind = kind;
	cc_model.reg[i].value = value;
	cc_model.reg[i].vote_reg = -1;
	/* an RCG brings its CFG, M, N, D along */
	if (kind == CCM_RCG) {
		for (uint32_t r = 4; r <= 0x10; r += 4) {
			cc_model_add(offset + r, CCM_PLAIN, 0);
		}
	}
	return i;
}

static inline int
cc_model_find(uint32_t offset)
{
	for (unsigned i = 0; i < cc_model.count; i++) {
		if (cc_model.reg[i].offset == offset) {
			return (int)i;
		}
	}
	return -1;
}

static inline uint32_t
cc_model_value(uint32_t offset)
{
	int i = cc_model_find(offset);

	return i < 0 ? 0xdeadbeef : cc_model.reg[i].value;
}

static inline void
cc_model_vote_for(uint32_t branch, uint32_t vote, unsigned bit)
{
	int b = cc_model_find(branch), v = cc_model_find(vote);

	cc_model.reg[b].vote_reg = v;
	cc_model.reg[b].vote_bit = 1u << bit;
}

static inline void
cc_model_stick(uint32_t offset)
{
	cc_model.reg[cc_model_find(offset)].stuck = true;
}

static inline uint32_t
cc_model_rd(vm_offset_t address)
{
	int i = cc_model_find((uint32_t)(address - CC_MODEL_BASE));
	uint32_t v;
	bool running;

	cc_model.reads++;
	if (i < 0) {
		cc_model.elsewhere++;
		return 0;
	}
	v = cc_model.reg[i].value;
	switch (cc_model.reg[i].kind) {
	case CCM_BRANCH:
		running = (v & 1) != 0;
		if (cc_model.reg[i].vote_reg >= 0) {
			running = running || (cc_model.reg[cc_model.reg[i].vote_reg].value & cc_model.reg[i].vote_bit) != 0;
		}
		running = running && !cc_model.reg[i].stuck;
		v = running ? v & ~(1u << 31) : v | 1u << 31;
		break;
	case CCM_GDSC:
		v = !(v & 1) && !cc_model.reg[i].stuck ? v | 1u << 31 : v & ~(1u << 31);
		break;
	case CCM_RCG:
		if (!cc_model.reg[i].stuck) {
			v &= ~1u;
			cc_model.reg[i].value = v;
		}
		break;
	}
	return v;
}

static inline void
cc_model_wr(vm_offset_t address, uint32_t value)
{
	int i = cc_model_find((uint32_t)(address - CC_MODEL_BASE));

	cc_model.writes++;
	if (i < 0) {
		cc_model.elsewhere++;
		return;
	}
	cc_model.reg[i].writes++;
	if (cc_model.reg[i].kind == CCM_RCG && (value & 1)) {
		cc_model.updates++;
	}
	/* the status bits are the hardware's: what is written there is not kept */
	if (cc_model.reg[i].kind == CCM_BRANCH || cc_model.reg[i].kind == CCM_GDSC) {
		value &= ~(1u << 31);
	}
	cc_model.reg[i].value = value;
}

#endif /* CC_MODEL_H */
