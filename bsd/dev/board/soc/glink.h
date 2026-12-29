/*
 * GLINK: named channels of packets between us and one of the SoC's processors that runs a firmware of its own (the audio
 * DSP, the modem, the Wi-Fi DSP), over two queues in the shared memory. One engine, bsd/dev/board/soc/glink.c, for the drivers that
 * had one each; a driver describes its link and its channels, and calls what is declared here.
 *
 * Protocol: Linux drivers/rpmsg/qcom_glink_native.c and qcom_glink_smem.c. What goes through the queues are messages of
 * eight bytes -- a command and two parameters --, some with more behind them, padded to eight: the two sides' versions,
 * then channels by name, each side giving a channel a number of its own. To send on a channel a side needs an "intent" of
 * the other's: the promise of a buffer of some size, with a number. A packet names the intent it uses; its receiver says
 * when it is done with it and whether it may be used again. A side without a fitting intent asks for one.
 *
 * The life of a link:
 *   darwin_glink_reset()       before the processor starts: our two marks to zero, since it reads our queue from the start
 *   darwin_glink_find()        once it runs and has made its queue (darwin_glink_show(): what is in the queues, for the log)
 *   darwin_glink_start()       our version; from here a thread of the driver's calls
 *   darwin_glink_receive()     every millisecond or so, until it returns NULL: that is what moves everything
 *   darwin_glink_send()        from any thread that may sleep
 *   darwin_glink_give_up()     the other side has died, or the run ends: whoever waits in a send returns at once
 *   darwin_glink_down()        nothing more either way, what was received and not taken is given back
 */
#ifndef DARWIN_GLINK_H
#define DARWIN_GLINK_H

#include <kern/locks.h>
#include <mach/mach_types.h>
#include <sys/cdefs.h>
#include "glink_queue.h"
#include "smem.h"

#define GLINK_ITEM_DESCRIPTOR   478             /* the shared memory's items: four marks in 32 bytes */
#define GLINK_ITEM_OUR_QUEUE    479             /* ... made, as the descriptor is, by the boot chain */
#define GLINK_ITEM_THEIR_QUEUE  480             /* ... and this one by the other side when it starts */

#define GLINK_NAME_MAX          32
#define GLINK_SEND_WAIT_MS      5000            /* for an intent of the other side's that the packet fits */

/* A whole packet of the other side's, waiting for the driver. Given back with darwin_glink_free(). */
struct glink_packet {
	struct glink_packet *next;
	uint32_t length;
	uint8_t data[];
};

struct glink_channel {
	/* the driver's, set before the link is used */
	const char *name;                       /* what the other side opens it as; we open ours in answer */
	uint32_t ours;                          /* our number for it, from 1 */
	struct {
		uint32_t size, count;
	} intents[3];                           /* the buffers we promise once it is open: what a device tree calls qcom,intents */

	/* bsd/dev/board/soc/glink.c's, under the link's lock */
	uint32_t theirs;                        /* the other side's number for it; 0: it has not opened it */
	bool asked, acknowledged, open;         /* our open sent; acknowledged; both ways done and our intents told */
	bool request_answered, request_granted; /* our last request for an intent */
	struct {
		uint32_t id, size;
		bool there, in_use;
	} their_intents[64];                    /* what we may send into */
	struct {
		uint32_t size, fill;
		uint8_t *data;
		bool dropping;                  /* a packet too long for it is being let go of, piece by piece, to its end */
	} our_intents[24];                      /* what they may send into; an intent's number is its place here + 1 */
	uint32_t our_intent_count;
	uint32_t openings;                      /* how many times it has been open both ways since darwin_glink_start() */
	struct glink_packet *first, *last;      /* received, in order */
};

struct glink_link {
	/* the driver's, set before the link is used */
	const char *who;                        /* for the log: "adsp" */
	int (*say)(const char *format, ...) __printflike(1, 2);         /* ... and the driver's way to it */
	uint16_t us, them;                      /* the processors' numbers in the shared memory */
	uint32_t client;                        /* ... and whose doorbell is rung (bsd/dev/board/soc/ipc.h) */
	lck_mtx_t *lock;                        /* the queues' marks and everything below; the driver's, of its own lock group */
	struct glink_channel *channel;          /* those we answer; any other is left unanswered, as Linux leaves one */
	unsigned channels;
	struct darwin_smem area;                /* the shared memory, mapped */
	vm_offset_t doorbells;                  /* IPCC, mapped */

	/* bsd/dev/board/soc/glink.c's */
	uint32_t descriptor, ours, ours_size, theirs, theirs_size;      /* where in the shared memory */
	bool up;                                /* the queues are found and ours to use */
	bool broken;                            /* something in their queue was not understood: nothing more is read */
	bool stopping;                          /* nothing more is sent, nor waited for */
	bool agreed;                            /* the versions are settled, with these features */
	uint32_t features;
	uint32_t said, heard;                   /* messages each way */
	uint32_t trace;                         /* how many more of them are written to the log */
	char others[4][GLINK_NAME_MAX + 1];     /* channels the other side opened that nobody here speaks (for the log) */
	/*
	 * Control messages of ours that found no room in our queue (done-reuse, open-ack, ...), sent in order before anything
	 * else once there is room, as Linux's qcom_glink_tx() waits for room for them: one dropped would leave the other side
	 * waiting for an intent back, or an acknowledgement, for good.
	 */
	struct {
		struct glink_message message;
		uint32_t more_length;
		uint8_t more[48];
	} pending[32];
	uint32_t pending_first, pending_count, pending_lost;
};

extern bool darwin_glink_reset(struct glink_link *link);        /* false: there is no descriptor to reset */
extern bool darwin_glink_find(struct glink_link *link);         /* false: an item is missing, or not of a shape this knows */
extern void darwin_glink_show(struct glink_link *link);
extern void darwin_glink_start(struct glink_link *link);
extern struct glink_packet *darwin_glink_receive(struct glink_link *link, unsigned *channel);
extern void darwin_glink_free(struct glink_packet *packet);
/* 0; ENOTCONN: the channel is not open, or the link has been given up; EMSGSIZE: it can never fit; ENOBUFS: the other side
 * has no intent for it; EAGAIN: no room in our queue in all that time */
extern int darwin_glink_send(struct glink_link *link, unsigned channel, const void *data, uint32_t length);
extern uint32_t darwin_glink_room(struct glink_link *link);     /* what our queue takes now, in bytes */
extern void darwin_glink_give_up(struct glink_link *link);
extern void darwin_glink_down(struct glink_link *link);

#endif /* DARWIN_GLINK_H */
