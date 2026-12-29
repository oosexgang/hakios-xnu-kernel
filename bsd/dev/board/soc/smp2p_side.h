/*
 * Our half of an SMP2P conversation (bsd/dev/board/soc/smp2p.h has the items' shape) with one of the SoC's processors that runs a
 * firmware of its own: the audio DSP, the modem, the Wi-Fi DSP. Our item made and filled, theirs read, a restart of theirs
 * acknowledged, and the processor asked to stop before TrustZone takes it down.
 *
 * Protocol: Linux drivers/soc/qcom/smp2p.c; the words' bits: qcom_q6v5.c and the device trees ("slave-kernel" is theirs,
 * "master-kernel" ours). Everything in the shared memory stays until the phone is restarted, so an item of ours may be a
 * kernel's before this one. A change of our words is followed by a ring of their SMP2P doorbell.
 *
 * Nothing here prints: the drivers say what they do in their own words. The file that includes this one has rd() and wr()
 * (board/mmio.h). One caller at a time for each side.
 */
#ifndef DARWIN_SMP2P_SIDE_H
#define DARWIN_SMP2P_SIDE_H

#include "smem.h"
#include "smp2p.h"
#include "cache.h"
#include "ipc.h"
#include "time.h"
#include "text.h"

/* The bits of their word "slave-kernel". */
#define DSP_FATAL               (1u << 0)       /* "err-fatal": it has given up */
#define DSP_READY               (1u << 1)       /* "err-ready": it is up, and would say so if it gave up */
#define DSP_HANDOVER            (1u << 2)       /* "proxy-unvote": it has asked for its own power; ours is no longer needed */
#define DSP_STOP_ACK            (1u << 3)
#define DSP_SHUTDOWN_ACK        (1u << 7)
#define THEIR_WORD_STATE        "slave-kernel"

#define OUR_WORD_STOP           "master-kernel"
#define DSP_STOP                (1u << 0)       /* "qcom,force-stop" */

struct smp2p_side {
	struct darwin_smem area;                /* the shared memory, mapped */
	uint16_t us, them;                      /* the processors' numbers in it */
	uint16_t our_item, their_item;          /* the items' numbers */
	vm_offset_t doorbells;                  /* IPCC, mapped */
	uint32_t client;                        /* ... and whose of them is rung */
	uint32_t ours, theirs;                  /* where the items are in the area; 0: not looked for, or not there */
	bool agreed;                            /* the two items have the same version: what follows applies */
	bool restart_acks;                      /* ... and both sides have the feature */
	bool restart_acked;                     /* their "restart done" as we have last answered it */
};

struct smp2p_word {
	const char *name;
	uint32_t value;
};

static inline void
smp2p_write(const struct smp2p_side *side, uint32_t offset, uint32_t value)
{
	wr((vm_offset_t)side->area.at + offset, value);
}

/* (what was written is there before the bell) */
static inline void
smp2p_ring(const struct smp2p_side *side)
{
	darwin_barrier();
	wr(side->doorbells + IPCC_SEND, side->client << 16 | IPCC_SMP2P);
}

/* Their item as it is now, if there is one. (An item, once allocated, stays where it is: it is looked for until found.) */
static inline bool
smp2p_theirs(struct smp2p_side *side, struct smp2p *words)
{
	if (side->theirs == 0) {
		uint32_t size = 0, at = darwin_smem_item(&side->area, side->us, side->them, side->their_item, &size);

		if (at == 0 || size < sizeof(*words)) {
			return false;
		}
		side->theirs = at;
	}
	return darwin_smem_peek(&side->area, side->theirs, words, sizeof(*words)) && words->magic == SMP2P_MAGIC;
}

/* Our item looked for: where it is, also kept in the side; 0: there is none. */
static inline uint32_t
smp2p_find_ours(struct smp2p_side *side)
{
	uint32_t size = 0, at = darwin_smem_item(&side->area, side->us, side->them, side->our_item, &size);

	side->ours = at != 0 && size >= sizeof(struct smp2p) && (at & 3) == 0 ? at : 0;
	return side->ours;
}

/* Our item, read back. */
static inline bool
smp2p_ours(const struct smp2p_side *side, struct smp2p *words)
{
	return side->ours != 0 && darwin_smem_peek(&side->area, side->ours, words, sizeof(*words)) && words->magic == SMP2P_MAGIC;
}

/*
 * Our item filled in with `count' words, sixteen at most: zeroes, then everything but the version, and last the version,
 * which makes it valid; and their doorbell. What was agreed with an earlier run of theirs is forgotten. True: it reads back.
 */
static inline bool
smp2p_fill(struct smp2p_side *side, const struct smp2p_word *words, uint32_t count)
{
	const uint32_t at = side->ours;
	struct smp2p back;

	if (at == 0 || count > 16) {
		return false;
	}
	smp2p_write(side, at + SMP2P_AT_VERSION, 0);    /* (one of an earlier kernel's: not valid while it is changed) */
	darwin_barrier();
	for (uint32_t i = 0; i < sizeof(struct smp2p); i += 4) {
		smp2p_write(side, at + i, 0);
	}
	darwin_barrier();
	smp2p_write(side, at, SMP2P_MAGIC);
	smp2p_write(side, at + SMP2P_AT_PROCESSORS, side->us | (uint32_t)side->them << 16);
	for (uint32_t i = 0; i < count; i++) {
		uint32_t name[4] = { 0 };

		strlcpy((char *)name, words[i].name, sizeof(name));
		for (uint32_t j = 0; j < 4; j++) {
			smp2p_write(side, at + SMP2P_AT_NAME(i) + 4 * j, name[j]);
		}
		smp2p_write(side, at + SMP2P_AT_VALUE(i), words[i].value);
	}
	smp2p_write(side, at + SMP2P_AT_COUNTS, 16 | count << 16);
	smp2p_write(side, at + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8);
	darwin_barrier();
	smp2p_write(side, at + SMP2P_AT_VERSION, SMP2P_RESTART_ACKS << 8 | SMP2P_VERSION);
	side->agreed = side->restart_acks = side->restart_acked = false;
	smp2p_ring(side);
	return smp2p_ours(side, &back) && back.valid == count && (back.version & 0xff) == SMP2P_VERSION;
}

/*
 * What Linux does when they ring for SMP2P (qcom_smp2p_intr()), done whenever their item is seen to have changed: the
 * features agreed on once, and a restart answered. What of the two was done is the answer.
 */
#define SMP2P_DID_AGREE         1u              /* ... on the features in our version word */
#define SMP2P_DID_ACK_RESTART   2u

static inline unsigned
smp2p_listen(struct smp2p_side *side, const struct smp2p *theirs)
{
	struct smp2p ours;
	unsigned did = 0;

	if (!smp2p_ours(side, &ours)) {
		return 0;
	}
	if (!side->agreed) {
		const uint32_t features = (ours.version >> 8) & (theirs->version >> 8);

		if ((theirs->version & 0xff) != (ours.version & 0xff)) {
			return 0;
		}
		if (features != ours.version >> 8) {
			smp2p_write(side, side->ours + SMP2P_AT_VERSION, features << 8 | (ours.version & 0xff));
		}
		side->restart_acks = (features & SMP2P_RESTART_ACKS) != 0;
		side->agreed = true;
		did |= SMP2P_DID_AGREE;
	}
	if (side->restart_acks && ((theirs->flags & SMP2P_RESTART_DONE) != 0) != side->restart_acked) {
		side->restart_acked = !side->restart_acked;
		smp2p_write(side, side->ours + SMP2P_AT_FLAGS,
		    (ours.flags & ~SMP2P_RESTART_ACK) | (side->restart_acked ? SMP2P_RESTART_ACK : 0));
		smp2p_ring(side);
		did |= SMP2P_DID_ACK_RESTART;
	}
	return did;
}

/* Their word "slave-kernel"; 0 if there is none. */
static inline uint32_t
smp2p_state(const struct smp2p *theirs)
{
	const int entry = smp2p_entry(theirs, THEIR_WORD_STATE);

	return entry < 0 ? 0 : theirs->entry[entry].value;
}

/*
 * They are asked to stop, in our word "master-kernel", and `bound_ms' is what they get to acknowledge it. The bit is taken
 * back after, as Linux does, before TrustZone is asked. *state: their word "slave-kernel" at the end; *took_us: how long.
 */
enum smp2p_stop {
	SMP2P_STOP_NO_ITEM,                     /* not asked: there is no item of ours, or no such word in it */
	SMP2P_STOP_NO_STATE,                    /* not asked: they have no word to answer in */
	SMP2P_STOP_WAS,                         /* not asked: they had stopped when asked before */
	SMP2P_STOP_NOT_UP,                      /* not asked: they are not up, or have given up */
	SMP2P_STOP_ACKNOWLEDGED,
	SMP2P_STOP_SILENT,                      /* asked, and not acknowledged */
};

/* ... what it comes to, in words; the driver puts the processor's name before it */
static inline const char *
smp2p_stop_text(enum smp2p_stop how)
{
	switch (how) {
	case SMP2P_STOP_NO_ITEM: return "is not asked to stop first: there is no SMP2P item of ours to ask it with";
	case SMP2P_STOP_NO_STATE: return "is not asked to stop first: its item has no word to answer in";
	case SMP2P_STOP_WAS: return "is not asked to stop: it has stopped when asked before";
	case SMP2P_STOP_NOT_UP: return "is not asked to stop first: it is not up";
	case SMP2P_STOP_ACKNOWLEDGED: return "ACKNOWLEDGES THE STOP";
	case SMP2P_STOP_SILENT: return "DOES NOT ACKNOWLEDGE THE STOP";
	}
	return "?";
}

static inline bool
smp2p_stopped(enum smp2p_stop how)
{
	return how == SMP2P_STOP_WAS || how == SMP2P_STOP_ACKNOWLEDGED;
}

static inline enum smp2p_stop
smp2p_ask_to_stop(struct smp2p_side *side, uint32_t bound_ms, uint32_t *state, uint64_t *took_us)
{
	struct smp2p ours, theirs;
	uint64_t asked, now;
	uint32_t value_at;
	int entry;

	*state = 0;
	*took_us = 0;
	if (smp2p_find_ours(side) == 0 || !smp2p_ours(side, &ours) || (ours.version & 0xff) != SMP2P_VERSION ||
	    (entry = smp2p_entry(&ours, OUR_WORD_STOP)) < 0) {
		return SMP2P_STOP_NO_ITEM;
	}
	if (!smp2p_theirs(side, &theirs) || smp2p_entry(&theirs, THEIR_WORD_STATE) < 0) {
		return SMP2P_STOP_NO_STATE;
	}
	*state = smp2p_state(&theirs);
	if (*state & DSP_STOP_ACK) {
		return SMP2P_STOP_WAS;
	}
	if (!(*state & DSP_READY) || (*state & DSP_FATAL)) {
		return SMP2P_STOP_NOT_UP;
	}
	value_at = side->ours + SMP2P_AT_VALUE((uint32_t)entry);
	smp2p_write(side, value_at, ours.entry[entry].value | DSP_STOP);
	smp2p_ring(side);
	asked = now = now_us();
	while (now - asked < bound_ms * 1000ull) {
		if (smp2p_theirs(side, &theirs) && (smp2p_state(&theirs) & (DSP_STOP_ACK | DSP_FATAL))) {
			break;
		}
		sleep_us(200);
		now = now_us();
	}
	*state = smp2p_theirs(side, &theirs) ? smp2p_state(&theirs) : 0;
	*took_us = now - asked;
	smp2p_write(side, value_at, ours.entry[entry].value & ~DSP_STOP);
	smp2p_ring(side);
	return *state & DSP_STOP_ACK ? SMP2P_STOP_ACKNOWLEDGED : SMP2P_STOP_SILENT;
}

/* An item in a line for the log: its version, flags and words. What the other side wrote as names is printed as text only. */
static inline const char *
smp2p_text(const struct smp2p *words, char *line, size_t size)
{
	int at = snprintf(line, size, "SMP2P version %u, features %#x, from processor %u to %u, flags %#x, %u of %u entries:",
	    words->version & 0xff, words->version >> 8, words->local, words->remote, words->flags, words->valid, words->total);

	for (unsigned i = 0; i < words->valid && i < 16 && at >= 0 && (size_t)at < size; i++) {
		char name[sizeof(words->entry[i].name) + 1];

		at += snprintf(line + at, size - (size_t)at, " %s = %#x;", darwin_printable(name, sizeof(name), words->entry[i].name,
		    sizeof(words->entry[i].name)), words->entry[i].value);
	}
	return line;
}

#endif /* DARWIN_SMP2P_SIDE_H */
