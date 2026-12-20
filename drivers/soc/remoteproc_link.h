/*
 * The link to a processor of the SoC with a firmware of its own (board/remoteproc.h), once it runs: GLINK on the shared memory
 * (board/glink.h), QRTR on its channel "IPCRTR" (board/qrtr_router.h), and the one thread that listens to both, and to the processor's
 * SMP2P item, for as long as it is up.
 *
 * For one processor a file, after board/remoteproc.h. The file gives, before this:
 *   enum { CHANNEL_QRTR, ... CHANNELS }, glink_channels[]    the channels we answer when the DSP opens them
 *   LINK_LOCKS              its lock group
 *   LINK_SAY                what says a line of the link's to the log, as a function
 * and if it wants to:
 *   LINK_INPUT(channel, data, length)      what comes on the channels that are not QRTR's, from the link's thread
 *   LINK_LOST()             the DSP has said that it has given up, once
 */
#ifndef DARWIN_REMOTEPROC_LINK_H
#define DARWIN_REMOTEPROC_LINK_H

#include "remoteproc.h"
#include "glink.h"
#include "qrtr_router.h"

#ifndef LINK_INPUT
#define LINK_INPUT(channel, data, length)       ((void)0)
#endif
#ifndef LINK_LOST
#define LINK_LOST()                             ((void)0)
#endif

static LCK_MTX_DECLARE(glink_lock, &LINK_LOCKS);
static struct glink_link glink = {
	.who = BRINGUP_OF, .say = LINK_SAY, .us = SMEM_US, .them = REMOTE_HOST, .client = REMOTE_CLIENT,
	.lock = &glink_lock, .channel = glink_channels, .channels = CHANNELS,
};

static LCK_MTX_DECLARE(qrtr_lock, &LINK_LOCKS);         /* the router's tables */
static LCK_MTX_DECLARE(qrtr_calling, &LINK_LOCKS);      /* held by the link's thread around a callback */
static struct darwin_qrtr_router qrtr = {
	.ops = DARWIN_QRTR_OPS, .link = &glink, .channel = CHANNEL_QRTR, .lock = &qrtr_lock, .calling = &qrtr_calling,
};

static volatile bool link_wanted, link_runs;            /* the thread is to listen; it has not ended */

/* Our two marks to zero, before the DSP starts: it reads our queue from the start when it comes up. */
static void __attribute__((unused))
glink_reset(void)
{
	need(&ipcc);
	glink.area = darwin_soc_smem();
	glink.doorbells = ipcc.base;
	hold(true);
	darwin_glink_reset(&glink);
}

#define LINK_LOOKS_MS           20              /* how long the thread waits for a ring before it looks all the same */

/* Until there may be something new to hear: a ring, if they come by interrupt; else the queue is looked at every millisecond. */
static void
link_wait(void)
{
	if (!doorbell.by_interrupt) {
		sleep_us(1000);
		return;
	}
	assert_wait_timeout((event_t)&doorbell, THREAD_UNINT, LINK_LOOKS_MS, NSEC_PER_MSEC);
	if (__atomic_load_n(&doorbell.rang, __ATOMIC_SEQ_CST)) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	} else {
		thread_block(THREAD_CONTINUE_NULL);
	}
	__atomic_store_n(&doorbell.rang, false, __ATOMIC_SEQ_CST);      /* (before the look: a ring from here on is one more look) */
}

/* Everything the DSP says once it runs: its SMP2P item, its queue, and from that the packets, handed on from here. */
static void
link_thread(__unused void *parameter, __unused wait_result_t result)
{
	struct smp2p words, last;
	struct glink_packet *packet;
	unsigned from = CHANNELS;
	bool gave_up = false;

	bzero(&last, sizeof(last));
	dsp_words(&last);
	while (link_wanted) {
		link_wait();
		doorbells();
		if (dsp_words(&words) && memcmp(&words, &last, sizeof(words)) != 0) {
			last = words;
			dsp_listen(&words);
			if ((smp2p_state(&words) & DSP_FATAL) && !gave_up) {
				gave_up = true;
				/* (whoever sends to it would wait five seconds for an intent it never gives: it fails at once from here) */
				darwin_glink_give_up(&glink);
				tell(BRINGUP_OF ": link: " REMOTE_LOUD " SAYS IT HAS GIVEN UP (\"slave-kernel\" = %#x)\n", smp2p_state(&words));
				show_crash_reason();
				LINK_LOST();
			}
		}
		while ((packet = darwin_glink_receive(&glink, &from)) != NULL) {
			if (from == CHANNEL_QRTR) {
				darwin_qrtr_input(&qrtr, packet->data, packet->length);
			} else {
				LINK_INPUT(from, packet->data, packet->length);
			}
			darwin_glink_free(packet);
		}
		darwin_qrtr_catch_up(&qrtr);
	}
	qrtr.thread = NULL;                             /* (the handle is no longer one once this thread ends) */
	link_runs = false;
	thread_terminate(current_thread());
}

/*
 * The link taken up with a DSP that runs, and five seconds given to it to open QRTR's channel. True: it has. The thread listens either way,
 * until link_end().
 */
static bool __attribute__((unused))
link_take_up(void)
{
	thread_t thread;
	uint64_t began;

	if (!dsp_started || glink.descriptor == 0) {
		return false;
	}
	if (link_runs) {
		/* (link_end() went on without it: a second thread would read the same queue as the first) */
		printf(BRINGUP_OF ": %u: the link's thread from before has not ended: GLINK is not taken up again\n", step);
		return false;
	}
	announce("take up GLINK with " REMOTE ": our version into our queue and its doorbell, then whatever its messages call for (writes: our "
	    "queue, our two marks in the descriptor, the doorbell); a thread of ours listens from here on");
	snprintf(last_write, sizeof(last_write), "step %u took up GLINK", step);
	darwin_qrtr_start(&qrtr);
	doorbell.since = began = now_us();
	darwin_glink_start(&glink);
	link_wanted = link_runs = true;
	if (kernel_thread_start(link_thread, NULL, &thread) != KERN_SUCCESS) {
		link_wanted = link_runs = false;
		printf(BRINGUP_OF ": %u: no thread\n", step);
		return false;
	}
	thread_deallocate(thread);
	for (unsigned ms = 0; ms < 5000 && !glink.channel[CHANNEL_QRTR].open && !glink.broken; ms++) {
		sleep_ms(1);
	}
	sleep_ms(50);                                   /* (for the intents each side tells the other of, to be in the log) */
	printf(BRINGUP_OF ": %u: %llu ms after our version: versions %s (features %#x); the channel \"IPCRTR\" is %s; the DSP also opened \"%s\" "
	    "\"%s\" \"%s\" \"%s\"\n", step, (now_us() - began) / 1000, glink.agreed ? "agreed" : "NOT AGREED", glink.features,
	    glink.channel[CHANNEL_QRTR].open ? "OPEN" : "NOT OPEN", glink.others[0], glink.others[1], glink.others[2], glink.others[3]);
	return glink.channel[CHANNEL_QRTR].open;
}

/*
 * The link given up, before the DSP is stopped: Linux too takes GLINK down first and tells the DSP nothing of it. True: there was one.
 */
static bool __attribute__((unused))
link_end(void)
{
	const bool ran = link_runs;

	/* (first: a send that waits for an intent of the DSP's returns at once, and the thread finds nothing more to read) */
	link_wanted = false;
	darwin_glink_down(&glink);
	if (ran) {
		__atomic_store_n(&doorbell.rang, true, __ATOMIC_SEQ_CST);
		thread_wakeup((event_t)&doorbell);
		/*
		 * (longer than the longest wait in the thread, darwin_glink_send()'s five seconds for an intent: a callback that is sending when
		 * the link is taken down returns before the link's memory goes. With the link down it returns at once, and the thread ends
		 * within a few milliseconds)
		 */
		for (unsigned ms = 0; ms < 6000 && link_runs; ms++) {
			sleep_ms(1);
		}
		printf(BRINGUP_OF ": link: %s; GLINK said %u and heard %u messages, QRTR sent %u and received %u datagrams; its doorbells heard: "
		    "GLINK %u, SMP2P %u\n", link_runs ? "THE THREAD DOES NOT END" : "down", glink.said, glink.heard, qrtr.out, qrtr.in,
		    doorbell.glink, doorbell.smp2p);
	}
	darwin_qrtr_down(&qrtr);
	return ran;
}

/* A step: the link's descriptor and queues found, and what the DSP has put into its own shown; nothing is taken out. */
static bool __attribute__((unused))
step_queues(void)
{
	announce("find GLINK's descriptor and the two queues in the shared memory, and read what " REMOTE " has put into its own (nothing is "
	    "taken out)");
	if (!darwin_glink_find(&glink)) {
		printf(BRINGUP_OF ": %u: GLINK's items are not all there, or not of a shape this knows (descriptor %#x, ours %#x of %u bytes, "
		    "the DSP's %#x of %u)\n", step, glink.descriptor, glink.ours, glink.ours_size, glink.theirs, glink.theirs_size);
		return false;
	}
	darwin_glink_show(&glink);
	return true;
}

#endif /* DARWIN_REMOTEPROC_LINK_H */
