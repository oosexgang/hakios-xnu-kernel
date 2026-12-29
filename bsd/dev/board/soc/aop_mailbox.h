/*
 * A message to the always-on processor: its mailbox opened and a line of text put into it ("{class: image, res:
 * load_state, name: modem, val: on}"). Every driver that starts a processor of the SoC has to say so there before
 * TrustZone lets it out of reset; three of them had this written out.
 *
 * Protocol: Linux drivers/soc/qcom/qcom_aoss.c (qmp_open(), qmp_send()). Each side has a link and a channel, each with
 * the other's acknowledgement; a message goes into our box behind its length, the doorbell is rung, and it has been
 * taken when the length reads zero. The always-on processor is restarted only with the phone: what a kernel before this
 * one, or another driver, has opened is found open and left so.
 *
 * The mailbox is one for all: whoever opens it or sends holds darwin_aop_mailbox_lock (bsd/dev/board/soc/soc.c), but not on the way
 * back to the loader, when the other cores are stopped. The file that includes this one has rd() and wr() (board/mmio.h);
 * the message memory takes accesses of 32 bits only.
 */
#ifndef DARWIN_AOP_MAILBOX_H
#define DARWIN_AOP_MAILBOX_H

#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include "ipc.h"
#include "time.h"

#define AOP_WAIT_MS             1000            /* for each acknowledgement, as Linux waits */

#define AOP_SAYS_UNKNOWN        "not a mailbox this knows"
#define AOP_SAYS_NO_ROOM        "our mailbox is not where a message fits"
#define AOP_SAYS_NO_LINK        "THE ALWAYS-ON PROCESSOR DOES NOT ACKNOWLEDGE OUR LINK within a second"
#define AOP_SAYS_NO_CHANNEL     "THE ALWAYS-ON PROCESSOR DOES NOT OPEN ITS CHANNEL within a second"
#define AOP_SAYS_CHANNEL_UNSEEN "THE ALWAYS-ON PROCESSOR DOES NOT ACKNOWLEDGE OUR CHANNEL within a second"
#define AOP_SAYS_NOT_OPEN       "the mailbox is not open"
#define AOP_SAYS_FULL           "our mailbox still holds a message"
#define AOP_SAYS_NOT_TAKEN      "THE ALWAYS-ON PROCESSOR DOES NOT TAKE THE MESSAGE within a second"

struct aop_mailbox {
	vm_offset_t at;                         /* the message memory, mapped */
	uint32_t size;
	vm_offset_t doorbells;                  /* IPCC, mapped */
	uint32_t box;                           /* where in the memory our box is; 0: not open */
};

static inline void
aop_ring(const struct aop_mailbox *mailbox)
{
	wr(mailbox->doorbells + IPCC_SEND, IPCC_AOP << 16 | 0);
}

static inline bool
aop_wait(const struct aop_mailbox *mailbox, uint32_t offset, uint32_t value)
{
	for (uint32_t i = 0; i < AOP_WAIT_MS * 10; i++) {
		if (rd(mailbox->at + offset) == value) {
			return true;
		}
		sleep_us(100);
	}
	return rd(mailbox->at + offset) == value;
}

/*
 * The mailbox opened, unless it is. NULL: it is open, and *was_open says whether it was before; else what went wrong,
 * with what we had raised taken down again.
 */
static inline const char *
aop_open(struct aop_mailbox *mailbox, bool *was_open)
{
	const vm_offset_t at = mailbox->at;
	uint32_t box, size;
	const char *problem;

	*was_open = false;
	if (rd(at + QMP_MAGIC) != QMP_MAGIC_VALUE || rd(at + QMP_VERSION) != 1) {
		return AOP_SAYS_UNKNOWN;
	}
	box = rd(at + QMP_OUR_BOX);
	size = rd(at + QMP_OUR_BOX_SIZE);
	if (!qmp_box_usable(box, size, mailbox->size)) {
		return AOP_SAYS_NO_ROOM;
	}
	if (rd(at + QMP_OUR_LINK) == QMP_UP && rd(at + QMP_OUR_LINK_ACK) == QMP_UP && rd(at + QMP_OUR_CHANNEL) == QMP_UP &&
	    rd(at + QMP_THEIR_CHANNEL) == QMP_UP && rd(at + QMP_OUR_CHANNEL_ACK) == QMP_UP) {
		*was_open = true;
		mailbox->box = box;
		return NULL;
	}
	wr(at + QMP_THEIR_LINK_ACK, rd(at + QMP_THEIR_LINK));
	wr(at + QMP_OUR_LINK, QMP_UP);
	aop_ring(mailbox);
	problem = AOP_SAYS_NO_LINK;
	if (!aop_wait(mailbox, QMP_OUR_LINK_ACK, QMP_UP)) {
		goto down;
	}
	wr(at + QMP_OUR_CHANNEL, QMP_UP);
	aop_ring(mailbox);
	problem = AOP_SAYS_NO_CHANNEL;
	if (!aop_wait(mailbox, QMP_THEIR_CHANNEL, QMP_UP)) {
		goto channel_down;
	}
	wr(at + QMP_THEIR_CHANNEL_ACK, QMP_UP);
	aop_ring(mailbox);
	problem = AOP_SAYS_CHANNEL_UNSEEN;
	if (!aop_wait(mailbox, QMP_OUR_CHANNEL_ACK, QMP_UP)) {
		goto channel_down;
	}
	mailbox->box = box;
	return NULL;
channel_down:
	wr(at + QMP_OUR_CHANNEL, QMP_DOWN);
down:
	wr(at + QMP_OUR_LINK, QMP_DOWN);
	aop_ring(mailbox);
	return problem;
}

/* `text' sent, and taken: NULL. Else what went wrong; a message nobody took is taken back. Text past a message's end is cut. */
static inline const char *
aop_send(const struct aop_mailbox *mailbox, const char *text)
{
	const vm_offset_t box = mailbox->at + mailbox->box;
	uint32_t words[QMP_MESSAGE / 4] = { 0 };

	if (mailbox->box == 0) {
		return AOP_SAYS_NOT_OPEN;
	}
	if (rd(box) != 0) {
		return AOP_SAYS_FULL;
	}
	strlcpy((char *)words, text, sizeof(words));
	for (unsigned i = 0; i < QMP_MESSAGE / 4; i++) {
		wr(box + 4 + 4 * i, words[i]);
	}
	wr(box, QMP_MESSAGE);
	(void)rd(box);                          /* (the length has arrived before the doorbell is rung, as in Linux) */
	aop_ring(mailbox);
	if (!aop_wait(mailbox, mailbox->box, 0)) {
		wr(box, 0);
		return AOP_SAYS_NOT_TAKEN;
	}
	return NULL;
}

#endif /* DARWIN_AOP_MAILBOX_H */
