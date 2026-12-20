/*
 * A processor of the SoC that runs a firmware of its own (the audio DSP, the modem, the Wi-Fi DSP), as the kernel starts, hears and
 * stops it: its items in the shared memory, its doorbells, the conversation of single words with it (SMP2P), the messages to the
 * always-on processor and the calls to TrustZone its start is made of. Each said in the log in the same words, whichever processor it
 * is. The three drivers had it written out, the modem's after the audio DSP's after the Wi-Fi's.
 *
 * After Linux's drivers/remoteproc/qcom_q6v5.c and qcom_q6v5_pas.c. The image is board/mdt_loader.h's, the link board/glink.h's.
 *
 * For one processor a file: what is here is that file's own (static). It gives, before this:
 *   BRINGUP_OF, printf ...  what board/bringup.h wants, and that file included
 *   tell                    printf for a line that is to be seen also in a session that keeps quiet
 *   leaving                 true on the way back to the loader, where nobody is waited for
 *   REMOTE, REMOTE_LOUD     "the modem", "THE MODEM"
 *   REMOTE_HOST             its number in the shared memory (the device tree's qcom,remote-pid)
 *   REMOTE_CLIENT           its number at the doorbells (board/ipc.h)
 *   REMOTE_IMAGE            its image's name to the always-on processor ("modem")
 *   REMOTE_GLINK_BELL       true if nobody listens for its ring for GLINK yet (the boot chain does for the Wi-Fi DSP's)
 *   ITEM_SMP2P_OURS, ITEM_SMP2P_THEIRS, ITEM_CRASH_REASON   its items there (qcom,smem, qcom,smem-id)
 */
#ifndef DARWIN_REMOTEPROC_H
#define DARWIN_REMOTEPROC_H

#include <kern/sched_prim.h>
#include "bringup.h"
#include "board.h"
#include "ipc.h"
#include "ipcc.h"
#include "mdt_loader.h"
#include "scm.h"
#include "soc.h"
#include "smp2p_side.h"
#include "text.h"

#define SMEM_US                 0               /* the application processors' number in the shared memory */
#define SMEM_PHYS               (darwin_board()->ipc.smem)      /* where that is: the SoC file's ipc { } */

static bool dsp_started;                /* TrustZone has let it out of reset, and has not shut it down since */
static bool stopped_by_its_word;        /* the shutdown last asked for was of a DSP that had acknowledged a stop */

/* ---- its items in the shared memory ---------------------------------------------------------------- */

static uint32_t __attribute__((unused))
smem_item(uint32_t item, uint32_t *size)
{
	const struct darwin_smem area = darwin_soc_smem();

	return darwin_smem_item(&area, SMEM_US, REMOTE_HOST, item, size);
}

/* A partition of the shared memory, which two processors share, and what is in it: twelve items a line. */
static void __attribute__((unused))
show_partition_of(const char *whose, uint16_t one, uint16_t other)
{
	static struct smem_item found[256];
	struct smem_partition header;
	uint32_t cacheline = 0, size = 0, partition = darwin_soc_smem_partition(one, other, &cacheline, &size);
	unsigned count;
	char line[320];

	if (partition == 0 || !darwin_soc_smem_peek(partition, &header, sizeof(header))) {
		printf(BRINGUP_OF ": %u: there is no partition for %s (%u and %u)\n", step, whose, one, other);
		return;
	}
	count = darwin_soc_smem_items(partition, cacheline, found, countof(found));
	printf(BRINGUP_OF ": %u: the partition for %s (%u and %u): at %#x, %#x bytes, of which %#x free; %u items\n", step, whose, one,
	    other, SMEM_PHYS + partition, size, header.free_cached - header.free_uncached, count);
	for (unsigned i = 0; i < count && i < countof(found);) {
		int at = 0;

		for (unsigned n = 0; n < 12 && i < count && i < countof(found); n++, i++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %u (%u)", found[i].item, found[i].size);
		}
		printf(BRINGUP_OF ": %u:   items (bytes):%s\n", step, line);
	}
}

static void __attribute__((unused))
show_partition(void)
{
	show_partition_of("us and " REMOTE, SMEM_US, REMOTE_HOST);
}

/* What is at the bottom of our partition, entry by entry, as it is now. */
static void __attribute__((unused))
show_partition_bottom(void)
{
	uint32_t cacheline = 0, size = 0, partition = darwin_soc_smem_partition(SMEM_US, REMOTE_HOST, &cacheline, &size);
	struct smem_partition header;
	struct smem_entry entry;

	if (partition == 0 || !darwin_soc_smem_peek(partition, &header, sizeof(header))) {
		return;
	}
	printf(BRINGUP_OF ": %u: the partition's header: hosts %u and %u, size %#x, free from the bottom at +%#x, from the top at +%#x; "
	    "the table's line size %u\n", step, header.host0, header.host1, header.size, header.free_uncached, header.free_cached, cacheline);
	for (uint32_t at = sizeof(header), n = 0; at + sizeof(entry) <= header.size && n < 8; n++) {
		if (!darwin_soc_smem_peek(partition + at, &entry, sizeof(entry))) {
			break;
		}
		printf(BRINGUP_OF ": %u:   +%#x: canary %#x item %u size %u padding %u/%u\n", step, at, entry.canary, entry.item, entry.size,
		    entry.padding_data, entry.padding_header);
		if (entry.canary != SMEM_CANARY) {
			break;
		}
		at += sizeof(entry) + entry.padding_header + entry.size;
	}
}

/*
 * Its last words, if it has left any: its firmware makes the item when it starts, empty, and writes a line into it when it gives up.
 * (Another processor's bytes: what is not text of them is not put into the log.)
 */
static void __attribute__((unused))
show_crash_reason(void)
{
	char text[257];
	uint32_t size = 0, at = smem_item(ITEM_CRASH_REASON, &size);

	if (at == 0 || size == 0) {
		tell(BRINGUP_OF ": %u: item %u, the DSP's last words: not there\n", step, ITEM_CRASH_REASON);
		return;
	}
	bzero(text, sizeof(text));
	darwin_soc_smem_peek(at, text, size < sizeof(text) - 1 ? size : sizeof(text) - 1);
	darwin_printable(text, sizeof(text), text, sizeof(text));
	if (text[0] == 0) {
		tell(BRINGUP_OF ": %u: item %u, the DSP's last words (%u bytes): none\n", step, ITEM_CRASH_REASON, size);
	} else {
		tell(BRINGUP_OF ": %u: " REMOTE_LOUD "'S LAST WORDS (item %u, %u bytes): \"%s\"\n", step, ITEM_CRASH_REASON, size, text);
	}
}

/* An item of ours made in the partition, in zeroes. */
static bool __attribute__((unused))
our_item_make(uint32_t partition, uint32_t item, uint32_t bytes)
{
	uint32_t holder;
	const char *problem;

	printf(BRINGUP_OF ": %u: about to take the shared memory's lock, make item %u of %u bytes in the partition, and release it\n", step,
	    item, bytes);
	snprintf(last_write, sizeof(last_write), "step %u took the shared memory's lock", step);
	hold(true);
	problem = darwin_soc_smem_make(partition, item, bytes, &holder);
	if (problem != NULL) {
		printf(BRINGUP_OF ": %u: %s (the lock was processor %u's): nothing is written\n", step, problem, holder);
	}
	return problem == NULL;
}

/* ---- the doorbells ----------------------------------------------------------------------------------- */

static struct block ipcc = { "ipcc", 0, 0x1000 };                /* where: the SoC file's ipc { }, which the driver puts here first */

static struct {
	uint32_t glink, smp2p;                  /* its rings heard, by kind */
	uint32_t said;                          /* how many have been written to the log */
	uint64_t since;
	bool rang;                              /* since the link's thread last looked; by interrupt only */
	bool by_interrupt;                      /* its rings come to remote_rang(), and nobody here looks for them (board/ipcc.h) */
} doorbell;

/* It has rung: the link's thread is woken (board/remoteproc_link.h). From the interrupt. */
static void
remote_rang(uint32_t signal)
{
	doorbell.glink += signal == IPCC_GLINK;
	doorbell.smp2p += signal == IPCC_SMP2P;
	__atomic_store_n(&doorbell.rang, true, __ATOMIC_SEQ_CST);
	thread_wakeup((event_t)&doorbell);
}

/*
 * Who has rung us: each pending ring of this processor's is read and told that it has been heard, which is what an interrupt handler
 * would do before anything else. Another's is left for whoever listens for it: IPCC names the same one until it is cleared, so the
 * look ends there. The first few are written to the log.
 */
static void __attribute__((unused))
doorbells(void)
{
	if (doorbell.by_interrupt && !leaving) {
		return;                         /* (on the way back to the loader no interrupt comes any more) */
	}
	for (unsigned i = 0; i < 8; i++) {
		uint32_t who = rd(ipcc.base + IPCC_RECEIVED);

		if (who == IPCC_NOBODY || who >> 16 != REMOTE_CLIENT) {
			return;
		}
		wr(ipcc.base + IPCC_CLEAR, who);
		doorbell.glink += (who & 0xffff) == IPCC_GLINK;
		doorbell.smp2p += (who & 0xffff) == IPCC_SMP2P;
		if (doorbell.said < 24) {
			uint64_t now = now_us() - doorbell.since;

			doorbell.said++;
			printf(BRINGUP_OF ": doorbell: +%llu.%03llu ms: signal %u of " REMOTE "; heard and cleared\n", now / 1000, now % 1000,
			    who & 0xffff);
		}
	}
}

/* ---- the conversation of single words (SMP2P) ---------------------------------------------------------- */

/* Our half of it (board/smp2p_side.h). Its doorbell is ours to ring once ipcc is mapped. */
static struct smp2p_side dsp = {
	.us = SMEM_US, .them = REMOTE_HOST, .our_item = ITEM_SMP2P_OURS, .their_item = ITEM_SMP2P_THEIRS, .client = REMOTE_CLIENT,
};

/* Its item as it is now, if there is one. */
static bool __attribute__((unused))
dsp_words(struct smp2p *words)
{
	dsp.area = darwin_soc_smem();
	return smp2p_theirs(&dsp, words);
}

static void __attribute__((unused))
show_words(const char *prefix, const struct smp2p *words)
{
	char line[400];

	printf(BRINGUP_OF ": %u: %s: %s\n", step, prefix, smp2p_text(words, line, sizeof(line)));
}

/* What its item asks of us, done, whenever it is seen to have changed: the features agreed on once, and a restart answered. */
static void __attribute__((unused))
dsp_listen(const struct smp2p *theirs)
{
	unsigned did;

	dsp.doorbells = ipcc.base;
	did = smp2p_listen(&dsp, theirs);
	if (did & SMP2P_DID_AGREE) {
		printf(BRINGUP_OF ": %u: " REMOTE " and we agree on SMP2P: restarts are %s\n", step,
		    dsp.restart_acks ? "acknowledged" : "not acknowledged");
	}
	if (did & SMP2P_DID_ACK_RESTART) {
		printf(BRINGUP_OF ": %u: " REMOTE "'s flags say it has restarted (%#x): answered in ours (bit 1 = %u), and its doorbell rung\n",
		    step, theirs->flags, dsp.restart_acked);
	}
}

/*
 * It is asked to stop in our word "master-kernel" before TrustZone takes it down, as Linux's qcom_q6v5_request_stop() does: through
 * whatever item of ours is there, this kernel's or the one before's, whose DSP may still be running. True: it has stopped by its own
 * word, now or before.
 */
static bool __attribute__((unused))
dsp_ask_to_stop(uint32_t bound_ms)
{
	enum smp2p_stop how;
	uint32_t state;
	uint64_t took;

	need(&ipcc);
	dsp.area = darwin_soc_smem();
	dsp.doorbells = ipcc.base;
	printf(BRINGUP_OF ": %u: about to ask " REMOTE " to stop, in our word \"%s\", and to ring its SMP2P doorbell\n", step, OUR_WORD_STOP);
	snprintf(last_write, sizeof(last_write), "step %u asked " REMOTE " to stop", step);
	hold(true);
	how = smp2p_ask_to_stop(&dsp, bound_ms, &state, &took);
	printf(BRINGUP_OF ": %u: " REMOTE_LOUD " %s (after %llu.%03llu ms; its word \"%s\" is %#x)\n", step, smp2p_stop_text(how),
	    took / 1000, took % 1000, THEIR_WORD_STATE, state);
	return smp2p_stopped(how);
}

/*
 * Our item there, made in our partition if no kernel before this one has (everything in the shared memory stays until the phone is
 * restarted), and filled in with these words.
 */
static bool __attribute__((unused))
our_words_ready(const struct smp2p_word *words, uint32_t count)
{
	uint32_t cacheline = 0, size = 0, partition = darwin_soc_smem_partition(SMEM_US, REMOTE_HOST, &cacheline, &size);
	struct smp2p ours;

	if (partition == 0) {
		printf(BRINGUP_OF ": %u: there is no such partition\n", step);
		return false;
	}
	dsp.area = darwin_soc_smem();
	if (smp2p_find_ours(&dsp) != 0) {
		printf(BRINGUP_OF ": %u: item %u is there, at %#x: a kernel before this one made it, and it is used again\n", step,
		    ITEM_SMP2P_OURS, SMEM_PHYS + dsp.ours);
	} else {
		if (!our_item_make(partition, ITEM_SMP2P_OURS, sizeof(struct smp2p))) {
			return false;
		}
		if (smp2p_find_ours(&dsp) == 0) {
			printf(BRINGUP_OF ": %u: THE ITEM IS NOT FOUND where it was just made\n", step);
			return false;
		}
		printf(BRINGUP_OF ": %u: item %u made, at %#x\n", step, ITEM_SMP2P_OURS, SMEM_PHYS + dsp.ours);
	}
	snprintf(last_write, sizeof(last_write), "step %u filled in our SMP2P item", step);
	hold(true);
	need(&ipcc);
	dsp.doorbells = ipcc.base;
	if (!smp2p_fill(&dsp, words, count) || !smp2p_ours(&dsp, &ours)) {
		printf(BRINGUP_OF ": %u: OUR ITEM DOES NOT READ BACK AS WRITTEN\n", step);
		return false;
	}
	show_words("our item reads back", &ours);
	return true;
}

/* ---- the always-on processor, and TrustZone -------------------------------------------------------------- */

/* A message to the always-on processor (board/soc.c), which has to hear of an image before it is started. */
static bool __attribute__((unused))
mailbox_send(const char *text)
{
	const char *problem;

	printf(BRINGUP_OF ": %u: about to tell the always-on processor \"%s\"\n", step, text);
	snprintf(last_write, sizeof(last_write), "step %u sent the always-on processor a message", step);
	hold(true);
	problem = darwin_soc_aop_send(text, leaving);
	printf(BRINGUP_OF ": %u: %s\n", step, problem == NULL ? "the always-on processor has taken it" : problem);
	return problem == NULL;
}

/*
 * The position RPMh takes for a rail asked for by level: the first at or above it in the list of the rail's levels, which the boot
 * loader's command database keeps (board/soc.c). -1: not found.
 */
static int __attribute__((unused))
rail_position(const char *name, uint32_t level, uint32_t *address)
{
	const int position = darwin_soc_rail(name, level, address);

	if (*address == 0) {
		printf(BRINGUP_OF ": %u: RPMh has no \"%s\"\n", step, name);
	} else {
		printf(BRINGUP_OF ": %u: RPMh has %s at %#x; level %u is position %d of its list\n", step, name, *address, level, position);
	}
	return position;
}

/*
 * Resources asked of RPMh, and its answer waited for. On the way back to the loader no lock is taken for it, as no driver takes one
 * there: whoever holds it will not let it go, and rails left asked for stay on in the loader. True: RPMh has said done.
 */
static bool __attribute__((unused))
rpmh_ask(const char *what, const uint32_t *addresses, const uint32_t *values, unsigned count)
{
	const char *problem;
	uint64_t began;

	snprintf(last_write, sizeof(last_write), "step %u asked RPMh for %s", step, what);
	hold(false);
	began = now_us();
	problem = darwin_soc_rpmh_ask(addresses, values, count, leaving);
	printf(BRINGUP_OF ": %u: RPMh %s after %llu us for %s%s%s\n", step, problem == NULL ? "HAS DONE IT" : "HAS NOT DONE IT",
	    now_us() - began, what, problem == NULL ? "" : ": ", problem == NULL ? "" : problem);
	return problem == NULL;
}

/*
 * The processor's two rails at that level (Linux's proxy request: what it runs from until it asks for its own), or given back (level 0).
 * True: RPMh has said done. A rail RPMh does not know: none is asked.
 */
static bool __attribute__((unused))
rails_ask(const char *const names[2], uint32_t level)
{
	uint32_t addresses[2] = { 0, 0 }, values[2] = { 0, 0 };
	char what[48];

	for (unsigned r = 0; r < 2; r++) {
		const int position = rail_position(names[r], level, &addresses[r]);

		if (position < 0 || addresses[r] == 0) {
			printf(BRINGUP_OF ": %u: no position for %s at level %u: the rails are not asked\n", step, names[r], level);
			return false;
		}
		values[r] = level == 0 ? 0 : (uint32_t)position;
	}
	printf(BRINGUP_OF ": %u: about to ask RPMh for %s (%#x) = %u and %s (%#x) = %u (level %u%s)\n", step, names[0], addresses[0],
	    values[0], names[1], addresses[1], values[1], level, level == 0 ? ": given back" : "");
	snprintf(what, sizeof(what), REMOTE "'s rails at level %u", level);
	return rpmh_ask(what, addresses, values, 2);
}

/*
 * One call, as Linux makes these: one that may be preempted (board/scm.h). What TrustZone returns, 0 or an error of its own, and a word
 * of answer.
 */
static int32_t __attribute__((unused))
scm4(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t fourth,
    uint64_t *answer)
{
	int result;

	function |= SCM_64 | SCM_SIP;
	printf(BRINGUP_OF ": %u: about to ask TrustZone %s: smc %#llx, arguments %#llx, %#llx, %#llx\n", step, what, function, first, second,
	    third);
	snprintf(last_write, sizeof(last_write), "step %u asked TrustZone %#llx(%#llx, %#llx)", step, function, first, second);
	hold(true);
	result = darwin_scm_call4(function, arguments, first, second, third, fourth, answer);
	if (result == SCM_GAVE_UP) {
		printf(BRINGUP_OF ": %u: TrustZone keeps saying the call was interrupted\n", step);
		return -1;
	}
	printf(BRINGUP_OF ": %u: TrustZone returns %d, answer %#llx\n", step, result, *answer);
	return result;
}

/* ... of at most three arguments, as the image's loader makes them (struct darwin_mdt_image) */
static int32_t __attribute__((unused))
scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t *answer)
{
	return scm4(what, function, arguments, first, second, third, 0, answer);
}

/* ---- the start, and what is seen of it -------------------------------------------------------------------- */

/*
 * Before the start: its rings from before this kernel are told that they have been heard (nobody answered them, and a ring after the
 * start is to be this DSP's; another processor's is its own driver's), and its rings are listened for from here on. (The boot chain
 * listens for the Wi-Fi DSP's GLINK ring and for no other: without this a ring leaves no trace.)
 */
static void __attribute__((unused))
remote_listen(void)
{
	uint32_t rang;

	need(&ipcc);
	for (unsigned i = 0; i < 8 && (rang = rd(ipcc.base + IPCC_RECEIVED)) != IPCC_NOBODY && rang >> 16 == REMOTE_CLIENT; i++) {
		put(&ipcc, "heard", IPCC_CLEAR, rang);
	}
	put(&ipcc, "listened for", IPCC_ENABLE, REMOTE_CLIENT << 16 | IPCC_SMP2P);
	if (REMOTE_GLINK_BELL) {
		put(&ipcc, "listened for", IPCC_ENABLE, REMOTE_CLIENT << 16 | IPCC_GLINK);
	}
	doorbell.glink = doorbell.smp2p = doorbell.said = 0;
	doorbell.by_interrupt = doorbell.by_interrupt || darwin_ipcc_listen(REMOTE_CLIENT, remote_rang) == 0;    /* (it may never have been let go of) */
}

/*
 * The always-on processor told that the image is there, and TrustZone asked to authenticate it and to let the DSP out of reset. When that
 * was: *started. Under the driver's lock, with whatever power and memory the DSP needs given before. Linux's order (qcom_q6v5_pas.c).
 */
static bool __attribute__((unused))
remote_start(struct darwin_mdt_image *image, uint64_t *started)
{
	if (!mailbox_send("{class: image, res: load_state, name: " REMOTE_IMAGE ", val: on}")) {
		return false;
	}
	dsp_started = darwin_mdt_start(image);
	doorbell.since = *started = now_us();
	if (!dsp_started) {
		mailbox_send("{class: image, res: load_state, name: " REMOTE_IMAGE ", val: off}");
	}
	return dsp_started;
}

/*
 * The DSP asked to stop, if it can be; then, whatever it says, TrustZone is to shut it down (it takes the image's memory back, cleared), and
 * the always-on processor to know that the image is gone: it was told of one by us, or by the kernel that left the DSP running. False:
 * TrustZone has not, and it may still run.
 */
static bool __attribute__((unused))
remote_stop(struct darwin_mdt_image *image)
{
	stopped_by_its_word = dsp_ask_to_stop(leaving ? 2000 : 5000);
	if (!darwin_mdt_stop(image)) {
		return false;
	}
	printf(BRINGUP_OF ": %u: " REMOTE_LOUD " IS SHUT DOWN\n", step);
	need(&ipcc);
	wr(ipcc.base + IPCC_DISABLE, REMOTE_CLIENT << 16 | IPCC_SMP2P);
	if (REMOTE_GLINK_BELL) {
		wr(ipcc.base + IPCC_DISABLE, REMOTE_CLIENT << 16 | IPCC_GLINK);
	}
	if (doorbell.by_interrupt && !leaving) {
		darwin_ipcc_unlisten(REMOTE_CLIENT);
		doorbell.by_interrupt = false;
	}
	doorbells();
	dsp_started = false;
	mailbox_send("{class: image, res: load_state, name: " REMOTE_IMAGE ", val: off}");
	return true;
}

/*
 * The shared memory and our doorbell watched after a start, every 200 microseconds, for `seconds' and, once the DSP has said that it is up,
 * for `seconds_up' more: for its item to appear, for every change in it, for a ring; and what SMP2P's rules have us answer is answered
 * (dsp_listen()). `before': its item as it was before the start, or NULL; it is believed again once it changes. own_power(), or NULL, is
 * called once, when the DSP says that it has asked for its own power. True: it has said that it is up, and has not given up since;
 * *spoke: there was a ring or a word of its at all.
 */
static bool __attribute__((unused))
remote_watch(const struct smp2p *before, uint64_t started, uint32_t seconds, uint32_t seconds_up, void (*own_power)(void), bool *spoke)
{
	struct smp2p words, last;
	uint64_t now, limit = started + seconds * 1000000ull;
	uint32_t state = 0, changes = 0;
	bool have = before != NULL, up = false, handed_over = false;

	*spoke = false;
	bzero(&last, sizeof(last));
	if (have) {
		last = *before;
	}
	while ((now = now_us()) < limit && dsp_started) {
		doorbells();
		*spoke = *spoke || doorbell.glink + doorbell.smp2p != 0;
		if (!dsp_words(&words) || (have && memcmp(&words, &last, sizeof(words)) == 0)) {
			sleep_us(200);
			continue;
		}
		if (changes++ < 40) {
			char when[64];

			snprintf(when, sizeof(when), "+%llu.%03llu ms: the DSP's item %s", (now - started) / 1000, (now - started) % 1000,
			    have ? "changes" : "APPEARS");
			show_words(when, &words);
		}
		last = words;
		have = *spoke = true;
		dsp_listen(&words);
		state = smp2p_state(&words);
		if ((state & DSP_READY) && !up) {
			up = true;
			limit = now + seconds_up * 1000000ull;
			printf(BRINGUP_OF ": %u: " REMOTE_LOUD " SAYS IT IS UP: \"slave-kernel\" says %#x, %llu.%03llu ms after TrustZone started it\n",
			    step, state, (now - started) / 1000, (now - started) % 1000);
		}
		if ((state & DSP_HANDOVER) && !handed_over) {
			handed_over = true;
			printf(BRINGUP_OF ": %u: the DSP says it has asked for its own power (bit 2), %llu.%03llu ms after the start%s\n", step,
			    (now - started) / 1000, (now - started) % 1000, own_power != NULL ? ": ours is given back" : "");
			if (own_power != NULL) {
				own_power();
			}
		}
		if (state & DSP_FATAL) {
			printf(BRINGUP_OF ": %u: " REMOTE_LOUD " SAYS IT HAS GIVEN UP (bit 0 of \"slave-kernel\")\n", step);
			show_crash_reason();
			break;
		}
		sleep_us(200);
	}
	printf(BRINGUP_OF ": %u: the watch is over after %llu ms; its doorbells heard: GLINK %u, SMP2P %u\n", step, (now_us() - started) / 1000,
	    doorbell.glink, doorbell.smp2p);
	if (have) {
		show_words("at the end of the watch the DSP's item says", &last);
	}
	if (smp2p_ours(&dsp, &words)) {
		show_words("and ours", &words);
	}
	if (state & DSP_FATAL) {
		return false;
	}
	if (!up) {
		printf(BRINGUP_OF ": %u: %s\n", step, *spoke ? REMOTE_LOUD " RUNS BUT HAS NOT SAID \"UP\"" : "NOT A WORD FROM " REMOTE_LOUD);
		show_crash_reason();
	}
	return up;
}

/* A step of the audio DSP's and the modem's: the mailbox open, whoever opened it. */
static bool __attribute__((unused))
step_mailbox_ready(void)
{
	const char *problem;
	bool was_open;

	announce("open the mailbox to the always-on processor, unless it is open: words of its message memory, and its doorbell");
	need(&ipcc);
	problem = darwin_soc_aop_open(&was_open);
	printf(BRINGUP_OF ": %u: %s%s\n", step, problem == NULL ? "THE MAILBOX TO THE ALWAYS-ON PROCESSOR IS OPEN" : problem,
	    problem == NULL && was_open ? ", and was already" : "");
	return problem == NULL;
}

#endif /* DARWIN_REMOTEPROC_H */
