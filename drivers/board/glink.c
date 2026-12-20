/*
 * GLINK between us and one of the SoC's processors: the engine under QRTR, the audio services, the battery
 * manager's channel and FastRPC (board/glink.h says what it is, and in which order its calls come). It was three engines once, in
 * the audio DSP's, the modem's and the Wi-Fi DSP's drivers, each with corrections the others had not.
 *
 * What the other side writes is not trusted: its marks, its messages' lengths, the numbers it gives channels and intents,
 * the names it opens. A message that cannot be one ends the reading of its queue ("broken") and nothing else.
 */
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include "kernel.h"
#include "cache.h"
#include "ipc.h"
#include "glink.h"
#include "text.h"
#include "time.h"

/* (plain single loads and stores, as in the three drivers this came from: board/mmio.h) */
#define DARWIN_MMIO_EXACT
#include "mmio.h"

#define GLINK_INTENT_REUSE      1u              /* the one feature Linux offers over this transport */
#define GLINK_INTENT_MOST       0x10000u        /* the largest buffer promised on request */
#define GLINK_TRACE             60              /* messages written to the log from the start of a link */

#define countof(array)          (sizeof(array) / sizeof((array)[0]))

/* ---- the queues ---------------------------------------------------------------------------------------- */

/* A word of the shared memory; one outside it reads as zero. */
static uint32_t
glink_word(const struct glink_link *link, uint32_t offset)
{
	if (link->area.at == NULL || link->area.size < 4 || offset > link->area.size - 4) {
		return 0;
	}
	return rd((vm_offset_t)link->area.at + offset);
}

static uint32_t
glink_mark(const struct glink_link *link, uint32_t mark)
{
	return glink_word(link, link->descriptor + mark);
}

static void
glink_mark_set(const struct glink_link *link, uint32_t mark, uint32_t value)
{
	wr((vm_offset_t)link->area.at + link->descriptor + mark, value);
}

static void
glink_ring(const struct glink_link *link)
{
	darwin_barrier();                       /* (what it is rung for has reached the shared memory) */
	wr(link->doorbells + IPCC_SEND, link->client << 16 | IPCC_GLINK);
}

static bool
glink_inside(const struct glink_link *link, uint32_t at, uint32_t size)
{
	return at != 0 && (at & 3) == 0 && (uint64_t)at + size <= link->area.size;
}

static bool
glink_find_descriptor(struct glink_link *link)
{
	uint32_t size = 0;

	link->descriptor = darwin_smem_item(&link->area, link->us, link->them, GLINK_ITEM_DESCRIPTOR, &size);
	if (size != GLINK_DESCRIPTOR_SIZE || !glink_inside(link, link->descriptor, size)) {
		link->descriptor = 0;
	}
	return link->descriptor != 0;
}

bool
darwin_glink_find(struct glink_link *link)
{
	if (!glink_find_descriptor(link)) {
		return false;
	}
	link->ours = darwin_smem_item(&link->area, link->us, link->them, GLINK_ITEM_OUR_QUEUE, &link->ours_size);
	link->theirs = darwin_smem_item(&link->area, link->us, link->them, GLINK_ITEM_THEIR_QUEUE, &link->theirs_size);
	return glink_inside(link, link->ours, link->ours_size) && glink_inside(link, link->theirs, link->theirs_size) &&
	       glink_queues_usable(link->ours_size, link->theirs_size);
}

bool
darwin_glink_reset(struct glink_link *link)
{
	if (!glink_find_descriptor(link)) {
		link->say("%s: glink: the descriptor (item %u) is not there: nothing to reset\n", link->who, GLINK_ITEM_DESCRIPTOR);
		return false;
	}
	link->say("%s: glink: the descriptor at +%#x: our queue read to %#x and written to %#x, theirs read to %#x and written to %#x\n",
	    link->who, link->descriptor, glink_mark(link, GLINK_OUR_TAIL), glink_mark(link, GLINK_OUR_HEAD),
	    glink_mark(link, GLINK_THEIR_TAIL), glink_mark(link, GLINK_THEIR_HEAD));
	if (glink_mark(link, GLINK_OUR_HEAD) != 0 || glink_mark(link, GLINK_THEIR_TAIL) != 0) {
		glink_mark_set(link, GLINK_OUR_HEAD, 0);
		glink_mark_set(link, GLINK_THEIR_TAIL, 0);
		darwin_barrier();
		link->say("%s: glink: our two marks there (+4, +8) are zero now\n", link->who);
	}
	return true;
}

/* How much of their queue is unread. */
static uint32_t
glink_waiting(const struct glink_link *link)
{
	const uint32_t unread = glink_queue_unread(glink_mark(link, GLINK_THEIR_HEAD), glink_mark(link, GLINK_THEIR_TAIL),
	    link->theirs_size);

	darwin_barrier();                       /* (the head read before the bytes it says are there: they were written before it) */
	return unread;
}

static void
glink_peek(const struct glink_link *link, void *to, uint32_t offset, uint32_t count)
{
	glink_queue_peek(link->area.at + link->theirs, link->theirs_size, glink_mark(link, GLINK_THEIR_TAIL), offset, to, count);
}

static void
glink_advance(const struct glink_link *link, uint32_t count)
{
	darwin_barrier();                       /* (every byte of them read before the tail gives their room back) */
	glink_mark_set(link, GLINK_THEIR_TAIL, glink_queue_after(glink_mark(link, GLINK_THEIR_TAIL), count, link->theirs_size));
}

uint32_t
darwin_glink_room(struct glink_link *link)
{
	return link->up ? glink_queue_room(glink_mark(link, GLINK_OUR_HEAD), glink_mark(link, GLINK_OUR_TAIL), link->ours_size) : 0;
}

/* A message into our queue, in two pieces, padded to eight bytes; then our mark, and their doorbell. False: no room for it. */
static bool
glink_put(struct glink_link *link, const void *first, uint32_t first_length, const void *second, uint32_t second_length)
{
	const uint32_t head = glink_mark(link, GLINK_OUR_HEAD), padded = (first_length + second_length + 7) & ~7u;

	if (!link->up || darwin_glink_room(link) < padded) {
		return false;
	}
	(void)glink_queue_put((volatile uint8_t *)(uintptr_t)link->area.at + link->ours, link->ours_size, head, first, first_length,
	    second, second_length);
	darwin_barrier();
	glink_mark_set(link, GLINK_OUR_HEAD, glink_queue_after(head, padded, link->ours_size));
	glink_ring(link);
	link->said++;
	return true;
}

/* ---- what we say ---------------------------------------------------------------------------------------- */

static const char *
glink_name(unsigned command)
{
	static const char *const names[] = {
		"version", "version-ack", "open", "close", "open-ack", "intent", "done", "intent-request", "intent-request-ack",
		"data", "10", "close-ack", "data-more", "read-notify", "done-reuse", "signals"
	};

	return command < countof(names) ? names[command] : "?";
}

/* The control messages that waited for room, sent in order while there is room for them. */
static void
glink_say_pending(struct glink_link *link)
{
	while (link->pending_count != 0) {
		const uint32_t at = link->pending_first % countof(link->pending);

		if (!glink_put(link, &link->pending[at].message, sizeof(link->pending[at].message), link->pending[at].more,
		    link->pending[at].more_length)) {
			return;
		}
		link->pending_first++;
		link->pending_count--;
	}
}

/* A control message, now or as soon as there is room. */
static void
glink_say(struct glink_link *link, unsigned command, uint32_t param1, uint32_t param2, const void *more, uint32_t more_length)
{
	const struct glink_message message = { .command = (uint16_t)command, .param1 = (uint16_t)param1, .param2 = param2 };
	const char *how = "";

	glink_say_pending(link);
	if (link->pending_count != 0 || !glink_put(link, &message, sizeof(message), more, more_length)) {
		if (link->up && link->pending_count < countof(link->pending) && more_length <= sizeof(link->pending[0].more)) {
			const uint32_t at = (link->pending_first + link->pending_count++) % countof(link->pending);

			link->pending[at].message = message;
			link->pending[at].more_length = more_length;
			if (more_length != 0) {
				memcpy(link->pending[at].more, more, more_length);
			}
			how = ": no room in our queue yet, sent once there is";
		} else {
			link->pending_lost++;
			link->say("%s: glink: > %s %u %#x: NO ROOM IN OUR QUEUE, not sent\n", link->who, glink_name(command), param1, param2);
			return;
		}
	}
	if (link->trace > 0) {
		link->trace--;
		link->say("%s: glink: > %s %u %#x%s\n", link->who, glink_name(command), param1, param2, how);
	}
}

/* An intent of ours of that size on a channel: a buffer, kept for good, and the other side told of it. False: there are no more. */
static bool
glink_offer(struct glink_link *link, struct glink_channel *channel, uint32_t size)
{
	const uint32_t i = channel->our_intent_count, words[2] = { size, i + 1 };

	if (i >= countof(channel->our_intents) || size == 0 || size > GLINK_INTENT_MOST) {
		return false;
	}
	if (channel->our_intents[i].data != NULL && channel->our_intents[i].size != size) {
		/* (from an earlier session, and of another size: given back, not dropped -- the other side decides the sizes) */
		kfree_data(channel->our_intents[i].data, channel->our_intents[i].size);
		channel->our_intents[i].data = NULL;
	}
	if (channel->our_intents[i].data == NULL) {
		channel->our_intents[i].data = kalloc_data(size, Z_WAITOK | Z_ZERO);
	}
	if (channel->our_intents[i].data == NULL) {
		return false;
	}
	channel->our_intents[i].size = size;
	channel->our_intents[i].fill = 0;
	channel->our_intents[i].dropping = false;
	channel->our_intent_count++;
	glink_say(link, GLINK_INTENT, channel->ours, 1, words, sizeof(words));
	return true;
}

/* ---- what they say: one function for each message that calls for something ------------------------------ */

/* The channel they call by that number of theirs, as they do in everything they send. */
static struct glink_channel *
glink_theirs(struct glink_link *link, uint32_t theirs)
{
	for (unsigned c = 0; c < link->channels; c++) {
		if (link->channel[c].theirs != 0 && link->channel[c].theirs == theirs) {
			return &link->channel[c];
		}
	}
	return NULL;
}

static void
glink_heard_version(struct glink_link *link, const struct glink_message *message)
{
	if (message->param1 == GLINK_VERSION_1) {
		link->features &= message->param2;
	}
	glink_say(link, GLINK_VERSION_ACK, GLINK_VERSION_1, link->features, NULL, 0);
}

/* (they may take fewer features than we named: named again, fewer, until they agree) */
static void
glink_heard_version_ack(struct glink_link *link, const struct glink_message *message)
{
	if (message->param1 == GLINK_VERSION_1 && message->param2 == link->features) {
		link->agreed = true;
	} else if (message->param1 != 0) {
		link->features &= message->param2;
		glink_say(link, GLINK_VERSION, GLINK_VERSION_1, link->features, NULL, 0);
	}
}

static void
glink_heard_open(struct glink_link *link, const struct glink_message *message, char name[GLINK_NAME_MAX + 1])
{
	struct glink_channel *channel = NULL;

	for (unsigned c = 0; c < link->channels; c++) {
		if (strncmp(name, link->channel[c].name, GLINK_NAME_MAX + 1) == 0) {
			channel = &link->channel[c];
		}
	}
	darwin_printable(name, GLINK_NAME_MAX + 1, name, GLINK_NAME_MAX + 1);
	if (channel == NULL) {
		link->say("%s: glink: they open \"%s\" as their channel %u: left unanswered, nobody here speaks it\n", link->who, name,
		    message->param1);
		for (unsigned i = 0; i < countof(link->others); i++) {
			if (link->others[i][0] == 0) {
				strlcpy(link->others[i], name, sizeof(link->others[i]));
				break;
			}
		}
		return;
	}
	link->say("%s: glink: they open \"%s\" as their channel %u: acknowledged, and opened from our side as channel %u\n", link->who,
	    name, message->param1, channel->ours);
	channel->theirs = message->param1;
	glink_say(link, GLINK_OPEN_ACK, channel->theirs, 0, NULL, 0);
	if (!channel->asked) {
		const uint32_t size = (uint32_t)strlen(channel->name) + 1;
		char ours[GLINK_NAME_MAX + 8] = { 0 };

		strlcpy(ours, channel->name, GLINK_NAME_MAX + 1);
		glink_say(link, GLINK_OPEN, channel->ours, size, ours, (size + 7) & ~7u);
		channel->asked = true;
	}
}

/* (this one names the channel by our number: it answers our open) */
static void
glink_heard_open_ack(struct glink_link *link, const struct glink_message *message)
{
	for (unsigned c = 0; c < link->channels; c++) {
		if (message->param1 == link->channel[c].ours) {
			link->channel[c].acknowledged = true;
		}
	}
}

/*
 * One intent of theirs. One we know of, told again, goes into its place, which is looked for among all of them before a free
 * one is taken: a free place in front of it, of an intent taken back, would have it twice, the old size kept beside the new,
 * and a packet sent into it at the old.
 */
static void
glink_heard_intent(struct glink_channel *channel, uint32_t size, uint32_t id)
{
	unsigned place = countof(channel->their_intents);

	for (unsigned n = 0; n < countof(channel->their_intents); n++) {
		if (channel->their_intents[n].there && channel->their_intents[n].id == id) {
			place = n;
			break;
		}
		if (!channel->their_intents[n].there && place == countof(channel->their_intents)) {
			place = n;
		}
	}
	if (place < countof(channel->their_intents)) {
		channel->their_intents[place].there = true;
		channel->their_intents[place].in_use = false;
		channel->their_intents[place].size = size;
		channel->their_intents[place].id = id;
	}
}

static void
glink_heard_done(struct glink_channel *channel, uint32_t id, bool again)
{
	for (unsigned n = 0; n < countof(channel->their_intents); n++) {
		if (channel->their_intents[n].there && channel->their_intents[n].id == id) {
			channel->their_intents[n].in_use = false;
			channel->their_intents[n].there = again;
		}
	}
}

/* A packet whole: kept for the driver. (No memory for it: it is lost, and said; the intent goes back all the same.) */
static void
glink_keep(struct glink_link *link, struct glink_channel *channel, const uint8_t *data, uint32_t length)
{
	struct glink_packet *packet = kalloc_data(sizeof(*packet) + length, Z_WAITOK);

	if (packet == NULL) {
		link->say("%s: glink: NO MEMORY for a packet of %u bytes on \"%s\": lost\n", link->who, length, channel->name);
		return;
	}
	packet->next = NULL;
	packet->length = length;
	memcpy(packet->data, data, length);
	if (channel->last != NULL) {
		channel->last->next = packet;
	} else {
		channel->first = packet;
	}
	channel->last = packet;
}

/* `piece' bytes of a packet, sixteen bytes into the queue, taken into the intent of ours it names. False: there is none. */
static bool
glink_take_data(struct glink_link *link, struct glink_channel *channel, const struct glink_message *message, uint32_t piece)
{
	const uint32_t i = message->param2 - 1;

	if (channel == NULL || i >= channel->our_intent_count) {
		link->say("%s: glink: < data of %u bytes on channel %u for intent %u: NOT OURS, dropped\n", link->who, piece, message->param1,
		    message->param2);
		return false;
	}
	if (!channel->our_intents[i].dropping && piece > channel->our_intents[i].size - channel->our_intents[i].fill) {
		link->say("%s: glink: < data of %u bytes on channel %u for intent %u: TOO MUCH, the packet dropped\n", link->who, piece,
		    message->param1, message->param2);
		channel->our_intents[i].dropping = true;
	}
	if (!channel->our_intents[i].dropping) {
		glink_peek(link, channel->our_intents[i].data + channel->our_intents[i].fill, 16, piece);
		channel->our_intents[i].fill += piece;
	}
	return true;
}

/*
 * A packet's last piece is in: it is kept for the driver, and the intent given back. A packet too long for its intent is let
 * go of whole, the pieces still to come with it, and the intent given back at its end: not kept by them as used for good, nor
 * half filled for the next packet, nor the last piece, which fits, handed on as a packet of its own.
 */
static void
glink_heard_last(struct glink_link *link, struct glink_channel *channel, uint32_t intent)
{
	const uint32_t i = intent - 1;

	if (!channel->our_intents[i].dropping) {
		glink_keep(link, channel, channel->our_intents[i].data, channel->our_intents[i].fill);
	}
	channel->our_intents[i].fill = 0;
	channel->our_intents[i].dropping = false;
	glink_say(link, GLINK_DONE_REUSE, channel->ours, intent, NULL, 0);
}

/*
 * A channel closed by them: from our side too, as Linux's qcom_glink_rx_close() does, and nothing of the session kept. Its
 * intents are not the next one's, and an open that is not sent again is never acknowledged again. (Our buffers stay, to be
 * offered again once it is open again.)
 */
static void
glink_heard_close(struct glink_link *link, const struct glink_message *message)
{
	struct glink_channel *channel = glink_theirs(link, message->param1);

	glink_say(link, GLINK_CLOSE_ACK, message->param1, 0, NULL, 0);
	if (channel == NULL) {
		return;
	}
	link->say("%s: glink: THEY CLOSE \"%s\": closed from our side too, to be opened afresh if they open it again\n", link->who,
	    channel->name);
	if (channel->asked) {
		glink_say(link, GLINK_CLOSE, channel->ours, 0, NULL, 0);
	}
	channel->open = channel->asked = channel->acknowledged = false;
	channel->request_answered = channel->request_granted = false;
	channel->theirs = channel->our_intent_count = 0;
	bzero(channel->their_intents, sizeof(channel->their_intents));
	for (unsigned n = 0; n < countof(channel->our_intents); n++) {
		channel->our_intents[n].fill = 0;
		channel->our_intents[n].dropping = false;
	}
}

/* Channels that have just become open both ways: the buffers the driver wants there promised. */
static void
glink_opened(struct glink_link *link)
{
	for (unsigned c = 0; c < link->channels; c++) {
		struct glink_channel *channel = &link->channel[c];

		if (channel->open || channel->theirs == 0 || !channel->acknowledged) {
			continue;
		}
		channel->open = true;
		channel->openings++;
		link->say("%s: glink: THE CHANNEL \"%s\" IS OPEN both ways (ours %u, theirs %u); telling them our intents\n", link->who,
		    channel->name, channel->ours, channel->theirs);
		for (unsigned i = 0; i < countof(channel->intents); i++) {
			for (uint32_t n = 0; n < channel->intents[i].count; n++) {
				glink_offer(link, channel, channel->intents[i].size);
			}
		}
	}
}

/* One message, whole in their queue, `length' bytes: acted on, and its bytes given back. False: not one this knows. */
static bool
glink_heard(struct glink_link *link, const struct glink_message *message, uint32_t length, const uint32_t piece[2])
{
	struct glink_channel *channel = glink_theirs(link, message->param1);
	char name[GLINK_NAME_MAX + 1] = { 0 };
	uint32_t words[2];
	bool taken = false;

	/* what follows a message is read before its bytes are given back; whatever answers it is said after */
	switch (message->command) {
	case GLINK_OPEN:
		glink_peek(link, name, sizeof(*message), message->param2 < GLINK_NAME_MAX ? message->param2 : GLINK_NAME_MAX);
		break;
	case GLINK_INTENT:
		for (uint32_t i = 0; channel != NULL && i < message->param2; i++) {
			glink_peek(link, words, 8 + 8 * i, sizeof(words));
			glink_heard_intent(channel, words[0], words[1]);
		}
		break;
	case GLINK_DATA:
	case GLINK_DATA_MORE:
		taken = glink_take_data(link, channel, message, piece[0]);
		break;
	default:
		break;
	}
	glink_advance(link, length);

	switch (message->command) {
	case GLINK_VERSION:
		glink_heard_version(link, message);
		break;
	case GLINK_VERSION_ACK:
		glink_heard_version_ack(link, message);
		break;
	case GLINK_OPEN:
		glink_heard_open(link, message, name);
		break;
	case GLINK_OPEN_ACK:
		glink_heard_open_ack(link, message);
		break;
	case GLINK_DONE:
	case GLINK_DONE_REUSE:
		if (channel != NULL) {
			glink_heard_done(channel, message->param2, message->command == GLINK_DONE_REUSE);
		}
		break;
	case GLINK_INTENT_REQUEST:
		if (channel != NULL) {
			const bool granted = glink_offer(link, channel, message->param2);

			glink_say(link, GLINK_INTENT_REQUEST_ACK, channel->ours, granted, NULL, 0);
		}
		break;
	case GLINK_INTENT_REQUEST_ACK:
		/*
		 * (they answer with their own number for the channel -- Linux's qcom_glink_handle_intent_req_ack() looks it up
		 * among the remote's --, and their numbers and ours are counted apart: a refusal on their channel 1 is not the
		 * answer to what our channel 1 waits for)
		 */
		if (channel != NULL) {
			channel->request_answered = true;
			channel->request_granted = message->param2 != 0;
		}
		break;
	case GLINK_READ_NOTIFY:
		glink_ring(link);
		break;
	case GLINK_CLOSE:
		glink_heard_close(link, message);
		break;
	case GLINK_DATA:
	case GLINK_DATA_MORE:
		if (taken && piece[1] == 0) {
			glink_heard_last(link, channel, message->param2);
		}
		break;
	case GLINK_INTENT:
	case GLINK_CLOSE_ACK:
	case GLINK_SIGNALS:
		break;
	default:
		return false;
	}
	return true;
}

/* Everything they have put into their queue, taken out and acted on (Linux's qcom_glink_native_rx()). With the link's lock held. */
static void
glink_pump(struct glink_link *link)
{
	glink_say_pending(link);
	while (link->up && !link->broken) {
		const uint32_t waiting = glink_waiting(link);
		struct glink_message message;
		uint32_t piece[2] = { 0, 0 };           /* of data: its size, and what is still to come */
		uint64_t whole;
		bool data;

		if (waiting < sizeof(message)) {
			return;
		}
		glink_peek(link, &message, 0, sizeof(message));
		data = message.command == GLINK_DATA || message.command == GLINK_DATA_MORE;
		if (data) {
			if (waiting < 16) {
				return;
			}
			glink_peek(link, piece, 8, sizeof(piece));
		}
		/*
		 * (64 bits: the counts are theirs, and in 32 an OPEN of 0xfffffff8 bytes was 0 -- handled for ever, the lock held,
		 * the run's end waiting behind it -- and 2^29 intents a message of eight)
		 */
		whole = glink_message_length(&message, piece[0]);
		if (whole > link->theirs_size - 8) {
			link->say("%s: glink: A MESSAGE OF %llu BYTES (%s %u %#x): not believed, and nothing more is read\n", link->who,
			    (unsigned long long)whole, glink_name(message.command), message.param1, message.param2);
			link->broken = true;
			return;
		}
		if (waiting < whole) {
			return;                         /* (the rest of it is on its way) */
		}
		link->heard++;
		if (link->trace > 0 && !data && message.command != GLINK_INTENT && message.command != GLINK_DONE_REUSE) {
			link->trace--;
			link->say("%s: glink: < %s %u %#x\n", link->who, glink_name(message.command), message.param1, message.param2);
		}
		if (!glink_heard(link, &message, (uint32_t)whole, piece)) {
			link->say("%s: glink: A MESSAGE THIS DOES NOT KNOW (%u, %u, %#x): nothing more is read\n", link->who, message.command,
			    message.param1, message.param2);
			link->broken = true;
			return;
		}
		glink_opened(link);
	}
}

/* ---- for the drivers ------------------------------------------------------------------------------------ */

void
darwin_glink_start(struct glink_link *link)
{
	lck_mtx_lock(link->lock);
	link->features = GLINK_INTENT_REUSE;
	link->agreed = link->broken = link->stopping = false;
	link->said = link->heard = 0;
	link->pending_first = link->pending_count = link->pending_lost = 0;     /* (nothing of the last link's said on this one) */
	bzero(link->others, sizeof(link->others));
	for (unsigned c = 0; c < link->channels; c++) {
		struct glink_channel *channel = &link->channel[c];

		channel->asked = channel->acknowledged = channel->open = false;
		channel->request_answered = channel->request_granted = false;
		channel->theirs = channel->our_intent_count = channel->openings = 0;
		bzero(channel->their_intents, sizeof(channel->their_intents));
	}
	link->trace = GLINK_TRACE;
	link->up = true;
	glink_say(link, GLINK_VERSION, GLINK_VERSION_1, link->features, NULL, 0);
	lck_mtx_unlock(link->lock);
}

struct glink_packet *
darwin_glink_receive(struct glink_link *link, unsigned *channel)
{
	struct glink_packet *packet = NULL;

	lck_mtx_lock(link->lock);
	glink_pump(link);
	for (unsigned c = 0; c < link->channels && packet == NULL; c++) {
		struct glink_channel *from = &link->channel[c];

		if ((packet = from->first) != NULL) {
			from->first = packet->next;
			from->last = from->first == NULL ? NULL : from->last;
			*channel = c;
		}
	}
	lck_mtx_unlock(link->lock);
	return packet;
}

void
darwin_glink_free(struct glink_packet *packet)
{
	kfree_data(packet, sizeof(*packet) + packet->length);
}

/* The smallest of their intents free now that the packet fits; -1: none. *fits: one would, free or not. */
static int
glink_intent_for(const struct glink_channel *channel, uint32_t length, bool *fits)
{
	int found = -1;

	*fits = false;
	for (unsigned n = 0; n < countof(channel->their_intents); n++) {
		if (!channel->their_intents[n].there || channel->their_intents[n].size < length) {
			continue;
		}
		*fits = true;
		if (!channel->their_intents[n].in_use &&
		    (found < 0 || channel->their_intents[n].size < channel->their_intents[found].size)) {
			found = (int)n;
		}
	}
	return found;
}

/*
 * One whole packet, in one piece. It waits for an intent of theirs that it fits, GLINK_SEND_WAIT_MS at most, and not at all
 * once the link has been given up: a processor that has died gives no intent back, and whoever tells it something on the way
 * down, one port after another, would wait that long apiece.
 */
int
darwin_glink_send(struct glink_link *link, unsigned which, const void *data, uint32_t length)
{
	struct glink_channel *channel = &link->channel[which];
	struct {
		struct glink_message message;
		uint32_t size, left;
	} header = { { GLINK_DATA, (uint16_t)channel->ours, 0 }, length, 0 };
	const uint64_t whole = ((uint64_t)length + sizeof(header) + 7) & ~7ull;
	bool asked = false, fits;
	int found = -1, error = 0;

	lck_mtx_lock(link->lock);
	if (link->up && whole > link->ours_size - GLINK_RESERVE - 8) {
		lck_mtx_unlock(link->lock);
		return EMSGSIZE;
	}
	for (unsigned waited = 0;; waited++) {
		glink_pump(link);
		if (!link->up || !channel->open || link->broken || link->stopping) {
			error = ENOTCONN;
			break;
		}
		found = glink_intent_for(channel, length, &fits);
		if (found >= 0 && link->pending_count == 0 && darwin_glink_room(link) >= whole) {
			break;                          /* (after the control messages that wait: they go first) */
		}
		if (!fits && !asked) {
			channel->request_answered = false;
			glink_say(link, GLINK_INTENT_REQUEST, channel->ours, length, NULL, 0);
			asked = true;
		}
		if (waited >= GLINK_SEND_WAIT_MS || (!fits && asked && channel->request_answered && !channel->request_granted)) {
			error = found < 0 ? ENOBUFS : EAGAIN;
			break;
		}
		lck_mtx_unlock(link->lock);
		sleep_ms(1);
		lck_mtx_lock(link->lock);
	}
	if (error == 0) {
		channel->their_intents[found].in_use = true;
		header.message.param2 = channel->their_intents[found].id;
		glink_put(link, &header, sizeof(header), data, length);
	}
	lck_mtx_unlock(link->lock);
	return error;
}

void
darwin_glink_give_up(struct glink_link *link)
{
	lck_mtx_lock(link->lock);
	link->stopping = true;
	lck_mtx_unlock(link->lock);
}

void
darwin_glink_down(struct glink_link *link)
{
	struct glink_packet *packet;

	lck_mtx_lock(link->lock);
	link->stopping = true;
	link->up = false;
	for (unsigned c = 0; c < link->channels; c++) {
		struct glink_channel *channel = &link->channel[c];

		channel->open = false;
		while ((packet = channel->first) != NULL) {
			channel->first = packet->next;
			darwin_glink_free(packet);
		}
		channel->last = NULL;
	}
	lck_mtx_unlock(link->lock);
}

/* The queues as they are, and the first messages of one nobody has read yet: what a processor that has just started says. */
void
darwin_glink_show(struct glink_link *link)
{
	const uint32_t head = glink_mark(link, GLINK_THEIR_HEAD), tail = glink_mark(link, GLINK_THEIR_TAIL);
	struct glink_message message;

	link->say("%s: glink: our queue has %u bytes at +%#x, written to %#x and read by them to %#x; theirs %u at +%#x, written to %#x, "
	    "read by us to %#x\n", link->who, link->ours_size, link->ours, glink_mark(link, GLINK_OUR_HEAD),
	    glink_mark(link, GLINK_OUR_TAIL), link->theirs_size, link->theirs, head, tail);
	if (tail != 0 || head >= link->theirs_size) {
		return;
	}
	for (uint32_t at = 0, shown = 0; at + sizeof(message) <= head && shown < 8; shown++) {
		char name[GLINK_NAME_MAX + 1] = { 0 };
		uint32_t piece = 0;
		uint64_t whole;

		glink_peek(link, &message, at, sizeof(message));
		if (message.command == GLINK_OPEN) {
			glink_peek(link, name, at + 8, message.param2 < GLINK_NAME_MAX ? message.param2 : GLINK_NAME_MAX);
			darwin_printable(name, sizeof(name), name, sizeof(name));
		} else if (message.command == GLINK_DATA || message.command == GLINK_DATA_MORE) {
			glink_peek(link, &piece, at + 8, sizeof(piece));
		}
		link->say("%s: glink:   in their queue at %#x: %s %u %#x %s\n", link->who, at, glink_name(message.command), message.param1,
		    message.param2, name);
		whole = glink_message_length(&message, piece);
		if (whole > head - at) {
			return;
		}
		at += (uint32_t)whole;
	}
}
