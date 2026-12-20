/*
 * The modem of the POCO X5 Pro (redwood), started, and asked about the network: step 1 of
 * cellular. Every address below belongs to this phone, and nothing here is touched unless a
 * boot-arg asks for it.
 *
 * The modem ("MPSS", Android's "modem") is a Hexagon of its own inside the SoC, exactly as the
 * Wi-Fi's and the audio's are (board/wifi.c, board/adsp.c): it stays in reset until somebody
 * loads its signed image -- modem.mdt and modem.b00 to modem.b29 from /vendor/firmware_mnt/image
 * of its Android, 85 MB, in the system image under /fw (MODEM=1 SYSTEM=1 userland/build.sh, from
 * fw-modem/) -- into the 246 MB reserved for it and asks TrustZone to authenticate and start it.
 * From there everything is conversation through the shared memory: SMP2P for "up", "given up",
 * "stopped"; GLINK for channels; QRTR on the channel "IPCRTR" for the modem's services, which
 * speak QMI (bsd/dev/board/qmi.c knows the protocol; here only two of its messages are made by
 * hand): the device management service is asked to put the modem online, and the network access
 * service what network it is on and how strong the signal is (board/nas.c). What this
 * learns goes to sysctl kern.darwin.cellular_* for the rest of the system; calls, SMS and data
 * are for the steps after this one.
 *
 * The way is the modem's, which is the Wi-Fi DSP's: board/adsp.c's comments say why each
 * thing is done so; this file is that one with the modem's numbers (dt: qcom,mss@4080000,
 * qcom,smp2p-modem, qcom,glink/modem, reserved-memory mpss@8b800000):
 *   - processor 1 in the shared memory; its SMP2P items 435 (its) and 428 (ours); its last words
 *     in item 421; GLINK's three items in our partition with it
 *   - its doorbells are IPCC client 2 (MPSS): signal 0 GLINK, signal 2 SMP2P
 *   - TrustZone knows it as image 4; its memory (modem { } of the board file) is 246 MB at 0x8b800000, of which the image takes
 *     the first 85 (TrustZone is told of all of it: the modem uses the rest)
 *   - its rails are CX and MSS (cx.lvl and mss.lvl), asked for at level 384 while it boots
 *   - the always-on processor is told of it as "modem"
 *   - the channel is IPCRTR only; the modem's others (DS, DATA*, glink_ssr) are left unanswered
 *   - the ports of QRTR are the Wi-Fi driver's (sys/board/qrtr.h): what the NAS client needs
 * The modem and the Wi-Fi DSP may run at the same time: the mailbox to the always-on
 * processor and the lock for allocating in the shared memory are shared, each behind a lock.
 *
 * Boot-arg modem_step=N performs steps 1 to N and stops; modem=1 is all of them, on a thread
 * beside the system's start, and the modem stays on, its network state asked every two seconds.
 *
 *   1  reads   the shared memory: our partition with the modem, its items, whether it has run
 *   2  reads   the firmware on the root (or in the small image): is it whole, does it fit
 *   3  writes  the always-on processor's mailbox open, unless it is
 *   4  asks    TrustZone to take the image's header (image 4) and where the image will be; a
 *              modem that a kernel before this one left running is asked to stop and shut down first
 *   5  writes  the image into the modem's memory, and reads it back
 *   6  writes  our SMP2P item (428) into the shared memory, and our two marks of GLINK to zero
 *   7  asks    RPMh for the modem's rails, writes "modem: on" to the always-on processor, asks
 *              TrustZone to authenticate and start the modem, and watches for its first words
 *   8  reads   GLINK's queues
 *   9  writes  our side of GLINK: the versions, the channel "IPCRTR" opened both ways, our intents;
 *              from here a thread of ours listens to the modem
 *  10  talks   QRTR on that channel: hello both ways, and the services the modem tells of
 *  11  talks   QMI: the modem put online, its SIM seen to, the network and the signal asked after until it
 *              is registered, and the data session brought up (board/cellular.c)
 *
 * What is started is stopped: when the steps are over (unless modem_keep=1, and then when the run
 * ends), and on a panic's way back to the loader. More boot-args: modem_new=K, modem_pause=MS,
 * modem_wait=S (step 7's watch, default 10), modem_listen=S (step 10, default 3), modem_again=1,
 * modem_return=1, as the modem's.
 *
 * For looking for a fault, one thing at a time left out or done otherwise:
 *
 *   modem_share_off=1          that buffer not given to the modem at all
 *   modem_no_tftp=1            none of the services beside its file systems: no TFTP, no registry, no IPA handshake
 *   modem_ipa_fw=0             the IPA not made ready: its firmware not loaded (board/ipa_firmware.c, with its own switches)
 *
 * Nothing here writes a clock or changes a pin. One request goes to RPMh (the two rails), as
 * Linux's remoteproc makes it; the SIM is not touched, no call is made, no data session opened.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */
#include <sys/board/input.h>
#include "kernel.h"
#include "board.h"
#include "log.h"
#include "option.h"
#include "mpss.h"
#include "time.h"
#include "text.h"
#include "cache.h"
#include <sys/board/ipa.h>
#include <sys/board/qrtr.h>
#include <sys/sysctl.h>

/* What the Wi-Fi's DSP and this one both use (board/wifi.c). */

static LCK_GRP_DECLARE(mpss_lock_group, "darwin-mpss");

static bool ipa_loaded;                 /* the IPA's firmware runs (board/ipa_firmware.c) */

#define STEPS                   11

static uint32_t last_step, listen_seconds = 3;
static bool leaving;                    /* on the way back to the loader after a panic: no lock is taken, nothing sleeps */

/*
 * What the steps say goes to both logs (board/log.h), and with modem=1 to the kernel's own alone: for the loader's, which an
 * ordinary session is read from, are then the few lines that say how it went (tell()).
 */
static bool quiet;
DARWIN_DEFINE_SHARED_LOG(darwin_mpss_say, leaving ? DARWIN_LOG_LOADER : quiet ? DARWIN_LOG_KERNEL : DARWIN_LOG_BOTH)
DARWIN_DEFINE_SHARED_LOG(darwin_mpss_tell, leaving ? DARWIN_LOG_LOADER : DARWIN_LOG_BOTH)
#define tell(...)       darwin_mpss_tell(__VA_ARGS__)
#define printf          darwin_mpss_say

/* ---- register access (as in board/wifi.c) ------------------------------------------------------- */

/* One access is one plain "ldr" or "str" in a function of its own (board/mmio.h; a host test puts its model behind them) */
#define DARWIN_MMIO_EXACT
#include "mmio.h"
#define BRINGUP_OF              "mpss"
#define BRINGUP_LEAVING         leaving
#include "bringup.h"                 /* the steps, and registers read and written in them */

/* ---- the shared memory (board/wifi.c, step 1) --------------------------------------------------- */

#include "soc.h"                     /* what the SoC's drivers share: that memory, the mailbox, RPMh */

#define SMEM_PHYS               (darwin_board()->ipc.smem)              /* the SoC file's ipc { } */
#define SMEM_SIZE               (darwin_board()->ipc.smem_size)
#define SMEM_US                 0
#define SMEM_MPSS               1               /* dt: qcom,remote-pid of qcom,smp2p-modem and qcom,glink/modem */

/*
 * The DSP's items (dt: qcom,smem of qcom,smp2p-modem, <435 428>: the item the DSP writes first, then
 * ours -- the Wi-Fi's <617 616> are in the same order; taken the other way round, the DSP made
 * our item its own and never said "up" --, and qcom,smem-id of qcom,mss@4080000).
 */
#define ITEM_SMP2P_OURS         428
#define ITEM_SMP2P_THEIRS       435
#define ITEM_CRASH_REASON       421

static uint32_t
smem_item(uint32_t item, uint32_t *size)
{
	const struct darwin_smem area = darwin_soc_smem();

	return darwin_smem_item(&area, SMEM_US, SMEM_MPSS, item, size);
}

static void
show_partition(void)
{
	static struct smem_item found[256];
	struct smem_partition header;
	uint32_t cacheline = 0, size = 0, partition = darwin_soc_smem_partition(SMEM_US, SMEM_MPSS, &cacheline, &size);
	unsigned count;
	char line[320];

	if (partition == 0 || !darwin_soc_smem_peek(partition, &header, sizeof(header))) {
		printf("mpss: %u: there is no partition for us and the modem (0 and 1)\n", step);
		return;
	}
	count = darwin_soc_smem_items(partition, cacheline, found, 256);
	printf("mpss: %u: the partition for us and the modem (0 and 1): at %#x, %#x bytes, of which %#x free; %u items\n", step,
	    SMEM_PHYS + partition, size, header.free_cached - header.free_uncached, count);
	for (unsigned i = 0; i < count && i < 256;) {
		int at = 0;

		for (unsigned n = 0; n < 12 && i < count && i < 256; n++, i++) {
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %u (%u)", found[i].item, found[i].size);
		}
		printf("mpss: %u:   items (bytes):%s\n", step, line);
	}
}

/* ---- SMP2P ---------------------------------------------------------------------------------------- */

#include "smp2p_side.h"              /* our half of the conversation with it: its words, and ours */

/* Our half of the conversation with the modem (board/smp2p_side.h). Its doorbell is ours to ring once ipcc is mapped. */
static struct smp2p_side dsp = {
	.us = SMEM_US, .them = SMEM_MPSS, .our_item = ITEM_SMP2P_OURS, .their_item = ITEM_SMP2P_THEIRS, .client = IPCC_MPSS,
};

/* Its SMP2P item as it is now, if there is one. */
static bool
dsp_words(struct smp2p *words)
{
	dsp.area = darwin_soc_smem();
	return smp2p_theirs(&dsp, words);
}

static void
show_words(const char *prefix, const struct smp2p *words)
{
	char line[400];

	printf("mpss: %u: %s: %s\n", step, prefix, smp2p_text(words, line, sizeof(line)));
}

static void
show_crash_reason(void)
{
	char text[257];
	uint32_t size = 0, at = smem_item(ITEM_CRASH_REASON, &size);

	if (at == 0 || size == 0) {
		printf("mpss: %u: item %u, the DSP's last words: not there\n", step, ITEM_CRASH_REASON);
		return;
	}
	bzero(text, sizeof(text));
	darwin_soc_smem_peek(at, text, size < sizeof(text) - 1 ? size : sizeof(text) - 1);
	darwin_printable(text, sizeof(text), text, sizeof(text));
	if (text[0] == 0) {
		printf("mpss: %u: item %u, the DSP's last words (%u bytes): none\n", step, ITEM_CRASH_REASON, size);
	} else {
		printf("mpss: %u: THE MODEM'S LAST WORDS (item %u, %u bytes): \"%s\"\n", step, ITEM_CRASH_REASON, size, text);
	}
}

/* ---- the doorbells, and the mailbox to the always-on processor (board/wifi.c, steps 2 and 7) ------ */

#include "ipc.h"                     /* the doorbells' registers */

static struct block ipcc = { "ipcc", 0, 0x1000 };

static struct {
	uint32_t glink, smp2p, said;
	uint64_t since;
} doorbell;

/*
 * The modem's rings, counted and cleared. Another's ring (the Wi-Fi DSP's, the always-on
 * processor's) is left for whoever listens for it: IPCC names the same one until it is cleared,
 * so the look ends there.
 */
static void
doorbells(void)
{
	for (unsigned i = 0; i < 8; i++) {
		uint32_t who = rd(ipcc.base + IPCC_RECEIVED);

		if (who == IPCC_NOBODY || who >> 16 != IPCC_MPSS) {
			return;
		}
		wr(ipcc.base + IPCC_CLEAR, who);
		doorbell.glink += (who & 0xffff) == IPCC_GLINK;
		doorbell.smp2p += (who & 0xffff) == IPCC_SMP2P;
		if (doorbell.said < 24) {
			uint64_t now = now_us() - doorbell.since;

			doorbell.said++;
			printf("mpss: doorbell: +%llu.%03llu ms: signal %u of the modem; heard and cleared\n", now / 1000, now % 1000,
			    who & 0xffff);
		}
	}
}

/* A message to the always-on processor (board/soc.c). */
static bool
mailbox_send(const char *text)
{
	const char *problem;

	printf("mpss: %u: about to tell the always-on processor \"%s\"\n", step, text);
	snprintf(last_write, sizeof(last_write), "step %u sent the always-on processor a message", step);
	problem = darwin_soc_aop_send(text, leaving);
	printf("mpss: %u: %s\n", step, problem == NULL ? "the always-on processor has taken it" : problem);
	return problem == NULL;
}

/* ---- RPMh: the DSP's two rails, asked for while it boots ------------------------------------------------ */

/*
 * The modem's logic runs from the chip's CX rail and its own MSS (the RPMh resources cx.lvl and mss.lvl), which the
 * boot loader leaves at retention (16). Linux and Android ask for level 384 while a DSP boots, until it says it has
 * asked for its own (bit 2, "proxy-unvote"); the audio DSP, started without it, rang once and left "SFR Init: wdog or
 * kernel error suspected." in its last words (board/adsp.c).
 *
 * A rail asked for by level is asked by position in the list of its levels that the boot loader's command database keeps, the
 * first position at or above the level wanted (board/soc.c).
 */

/* The level position RPMh takes for that rail and level; -1: not found. */
static int
rail_position(const char *name, uint32_t level, uint32_t *address)
{
	const int position = darwin_soc_rail(name, level, address);

	if (*address == 0) {
		printf("mpss: %u: RPMh has no \"%s\"\n", step, name);
	} else {
		printf("mpss: %u: RPMh has %s at %#x; level %u is position %d of its list\n", step, name, *address, level, position);
	}
	return position;
}

/*
 * Those resources to RPMh, and its answer waited for. On the way back to the loader no lock is taken for it, as no driver takes one
 * there: whoever holds it will not let it go, and rails left asked for stay on in the loader. True: RPMh has said done.
 */
static bool
rpmh_ask(const char *what, const uint32_t *addresses, const uint32_t *values, unsigned count)
{
	const char *problem;
	uint64_t began;

	snprintf(last_write, sizeof(last_write), "step %u asked RPMh for %s", step, what);
	hold(false);
	began = now_us();
	problem = darwin_soc_rpmh_ask(addresses, values, count, leaving);
	printf("mpss: %u: RPMh %s after %llu us for %s%s%s\n", step, problem == NULL ? "HAS DONE IT" : "HAS NOT DONE IT",
	    now_us() - began, what, problem == NULL ? "" : ": ", problem == NULL ? "" : problem);
	return problem == NULL;
}

/* The two rails at that level (Linux's proxy request), or given back (level 0). True: RPMh has said done. */
static bool
rails(uint32_t level)
{
	static const char *const names[2] = { "cx.lvl", "mss.lvl" };
	uint32_t addresses[2] = { 0, 0 }, values[2] = { 0, 0 };
	char what[48];

	for (unsigned r = 0; r < 2; r++) {
		int position = rail_position(names[r], level, &addresses[r]);

		if (position < 0 || addresses[r] == 0) {
			printf("mpss: %u: no position for %s at level %u: the rails are not asked\n", step, names[r], level);
			return false;
		}
		values[r] = level == 0 ? 0 : (uint32_t)position;
	}
	printf("mpss: %u: about to ask RPMh for cx.lvl (%#x) = %u and mss.lvl (%#x) = %u (level %u%s)\n", step, addresses[0],
	    values[0], addresses[1], values[1], level, level == 0 ? ": given back" : "");
	snprintf(what, sizeof(what), "the modem's rails at level %u", level);
	return rpmh_ask(what, addresses, values, 2);
}

/* ---- step 1: the shared memory --------------------------------------------------------------------- */

static bool
step_survey(void)
{
	struct smp2p words;
	uint32_t size = 0;

	announce("read our partition with the modem in the shared memory, and its items");
	show_partition();
	if (dsp_words(&words)) {
		show_words("the DSP's item (435) is there: it has run since the phone was started", &words);
	} else {
		printf("mpss: %u: the DSP's SMP2P item (435) is not there: it has not run since the phone was started\n", step);
	}
	printf("mpss: %u: our SMP2P item (428): %s; GLINK's descriptor (478): %s, our queue (479): %s, the DSP's (480): %s\n", step,
	    smem_item(ITEM_SMP2P_OURS, &size) ? "there" : "not there", smem_item(478, &size) ? "there" : "NOT THERE",
	    smem_item(479, &size) ? "there" : "NOT THERE", smem_item(480, &size) ? "there" : "not there (the DSP makes it)");
	show_crash_reason();
	need(&ipcc);
	printf("mpss: %u: the doorbells say %#x\n", step, rd(ipcc.base + IPCC_RECEIVED));
	return darwin_soc_smem_partition(SMEM_US, SMEM_MPSS, &size, &size) != 0;
}

/* ---- step 2: the firmware -------------------------------------------------------------------------- */

#define MPSS_MEMORY             (darwin_board()->modem.memory)          /* the board file's modem { } */
#define MPSS_MEMORY_SIZE        (darwin_board()->modem.memory_size)
#define PAS_MPSS                4               /* TrustZone's number for a modem's image, on every SoC (dt: qcom,pas-id) */

/*
 * A file of /fw on the root file system, read whole into memory of ours: the system image, where
 * userland/build.sh puts fw-modem/ when it makes that image. It is compressed there, which the file
 * system undoes and the reading of the small image's memory below does not; and it is there only
 * once the root is mounted, so only modem=1, which waits for that on its own thread, finds it so.
 */
uint8_t *
darwin_mpss_file(const char *name, uint64_t *size)
{
	char path[256];
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	struct vnode_attr attributes;
	uint8_t *data;
	int left = 0, error;

	if (rootvnode == NULLVP) {
		return NULL;
	}
	snprintf(path, sizeof(path), "/fw/%s", name);
	if (vnode_lookup(path, 0, &vnode, context) != 0) {
		return NULL;
	}
	VATTR_INIT(&attributes);
	VATTR_WANTED(&attributes, va_data_size);
	if (vnode_getattr(vnode, &attributes, context) != 0 || attributes.va_data_size == 0 ||
	    attributes.va_data_size > MPSS_MEMORY_SIZE) {
		vnode_put(vnode);
		return NULL;
	}
	data = kalloc_data(attributes.va_data_size, Z_WAITOK);
	if (data == NULL) {
		vnode_put(vnode);
		return NULL;
	}
	error = vn_rdwr(UIO_READ, vnode, (caddr_t)data, (int)attributes.va_data_size, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(context), &left, vfs_context_proc(context));
	vnode_put(vnode);
	if (error != 0 || left != 0) {
		printf("mpss: %u: %s: read error %d, %d bytes left\n", step, path, error, left);
		kfree_data(data, attributes.va_data_size);
		return NULL;
	}
	*size = attributes.va_data_size;
	return data;
}

/*
 * A file of fw/ in the small image (MODEM=1 userland/build.sh puts fw-modem/ there), else of /fw on the root (above).
 * *ours: the size of the memory to give back once the file is written, the file's own (darwin_mpss_file()); 0 for one of the
 * small image, which is image.c's to keep. Each file says it of itself: the files of one image may come from both.
 */
extern const uint8_t *darwin_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
static const uint8_t *
image_file(const char *name, uint64_t *size, uint64_t *ours)
{
	*ours = 0;
	{
		const uint8_t *data = darwin_image_file("fw", name, size, NULL);  /* (board/image.c) */

		if (data != NULL) {
			return data;
		}
	}
	{
		const uint8_t *data = darwin_mpss_file(name, size);

		if (data != NULL) {
			*ours = *size;
			return data;
		}
	}
	printf("mpss: %u: no fw/%s in the small image nor on the root: put the phone's /vendor/firmware_mnt/image/%s into "
	    "fw-modem/ and run SYSTEM=1 userland/build.sh (or MODEM=1, for the small image)\n", step, name, name);
	return NULL;
}

#include "mdt.h"                     /* the header file and its segments, checked */
#define MAX_SEGMENTS            48

static struct {
	const uint8_t *header;
	uint64_t header_size, header_ours;      /* ours: what image_file() said of it */
	struct {
		struct mdt_piece piece;
		uint64_t ours;                  /* the bytes of darwin_mpss_file()'s to give back, which a file of the wrong size has too */
	} segment[MAX_SEGMENTS];
	unsigned segments;
	uint32_t size;
} image;

/* The image's files given back, those that were read into memory of ours, each with the size it was read with. */
static void
image_forget(void)
{
	if (image.header != NULL && image.header_ours != 0) {
		void *data = (void *)(uintptr_t)image.header;

		kfree_data(data, image.header_ours);
	}
	for (unsigned s = 0; s < image.segments; s++) {
		if (image.segment[s].piece.file != NULL && image.segment[s].ours != 0) {
			void *data = (void *)(uintptr_t)image.segment[s].piece.file;

			kfree_data(data, image.segment[s].ours);
		}
	}
	bzero(&image, sizeof(image));
}


static bool
step_firmware(void)
{
	struct elf_segment segment;
	const uint8_t *header;
	uint64_t size = 0, files = 0, ours = 0;
	uint32_t count, hashes = 0, lowest = ~0u, highest = 0;

	announce("find the modem's image in the small image or on the root, and check it against its own header");
	image_forget();
	image.segments = 0;
	header = image_file("modem.mdt", &size, &ours);
	if (header == NULL) {
		return false;
	}
	image.header = header;
	image.header_size = size;
	image.header_ours = ours;
	count = mdt_segment_count(header, size, MAX_SEGMENTS, PAGE_SIZE);
	if (count == 0) {
		/* say which check it failed, where the file itself says */
		printf("mpss: %u: modem.mdt is not such a header (%llu bytes, %u segments in its table, at most %u taken)\n", step,
		    size, size >= 46 && memcmp(header, "\177ELF", 4) == 0 ? header[44] | header[45] << 8 : 0, MAX_SEGMENTS);
		goto fail;
	}
	for (uint32_t i = 0; i < count; i++) {
		char name[16];

		mdt_segment(header, i, &segment);
		if (!mdt_loaded(&segment)) {
			continue;
		}
		if (!mdt_within(&segment, MPSS_MEMORY, MPSS_MEMORY_SIZE)) {
			printf("mpss: %u: segment %u (%#x, %#x bytes) is not within the modem's memory\n", step, i, segment.paddr,
			    segment.memory_size);
			goto fail;
		}
		for (uint32_t j = 0; j < image.segments; j++) {
			if (!mdt_apart(segment.paddr - MPSS_MEMORY, segment.memory_size, image.segment[j].piece.at, image.segment[j].piece.memory_size)) {
				printf("mpss: %u: segment %u (%#x, %#x bytes) is loaded over one before it\n", step, i, segment.paddr,
				    segment.memory_size);
				goto fail;
			}
		}
		image.segment[image.segments].piece.at = segment.paddr - MPSS_MEMORY;
		image.segment[image.segments].piece.file_size = segment.file_size;
		image.segment[image.segments].piece.memory_size = segment.memory_size;
		image.segment[image.segments].piece.file = NULL;
		image.segment[image.segments].ours = 0;
		if (segment.file_size != 0) {
			uint64_t file_size = 0;

			snprintf(name, sizeof(name), "modem.b%02u", i);
			image.segment[image.segments].piece.file = image_file(name, &file_size, &image.segment[image.segments].ours);
			if (image.segment[image.segments].piece.file == NULL) {
				goto fail;
			}
			if (file_size != segment.file_size) {
				printf("mpss: %u: fw/%s has %llu bytes, the header says %u\n", step, name, file_size, segment.file_size);
				image.segments++;               /* (for its file to be given back) */
				goto fail;
			}
			files += file_size;
		}
		lowest = segment.paddr < lowest ? segment.paddr : lowest;
		highest = segment.paddr + segment.memory_size > highest ? segment.paddr + segment.memory_size : highest;
		image.segments++;
	}
	if (image.segments == 0 || lowest != MPSS_MEMORY || !mdt_header_whole(header, count, size, &hashes)) {
		printf("mpss: %u: not what TrustZone takes: %u segments to load, the lowest at %#x; the header file has %llu bytes, "
		    "the header %u and the hashes %u\n", step, image.segments, lowest, size, 52 + 32 * count, hashes);
		goto fail;
	}
	image.header = header;
	image.header_size = size;
	image.size = ((highest + 0xfff) & ~0xfffu) - MPSS_MEMORY;
	printf("mpss: %u: the image is whole (%s): a header of %llu bytes (%u of hashes), %u segments, %llu bytes of files, %#x "
	    "bytes of the DSP's %#x from %#x\n", step, image.header_ours != 0 ? "from /fw on the root" : "from the small image", size, hashes,
	    image.segments, files, image.size, MPSS_MEMORY_SIZE, MPSS_MEMORY);
	announce("read the modem's four file systems from the phone's storage into memory of ours (rmtfs below)");
	{
		unsigned loaded = darwin_rmtfs_load();

		printf("mpss: %u: %u of the modem's 4 file systems are here%s\n", step, loaded, loaded == 4 ? "" :
		    ": WITHOUT THEM ALL THE MODEM OFFERS NO SERVICES BUT ITS OWN (DMS, NAS... stay away)");
		darwin_servreg_load();
	}
	return true;
fail:
	image_forget();
	image.segments = 0;
	return false;
}

/* ---- step 3: the mailbox --------------------------------------------------------------------------- */

static bool
step_mailbox(void)
{
	const char *problem;
	bool was_open;

	announce("open the mailbox to the always-on processor, unless it is open: words of its message memory, and its doorbell");
	need(&ipcc);
	problem = darwin_soc_aop_open(&was_open);
	printf("mpss: %u: %s%s\n", step, problem == NULL ? "THE MAILBOX TO THE ALWAYS-ON PROCESSOR IS OPEN" : problem,
	    problem == NULL && was_open ? ", and was already" : "");
	return problem == NULL;
}

/* ---- TrustZone, and stopping the DSP --------------------------------------------------------------- */

#include "scm.h"                     /* a call to TrustZone, made again while it is preempted or busy */

static LCK_MTX_DECLARE(dsp_lock, &mpss_lock_group);     /* the DSP being started or stopped */
static bool rails_asked;                /* our request for its rails stands (until it asks for its own, or is shut down) */
static bool dsp_started;
static bool stopped_by_its_word;
static volatile bool ending;            /* darwin_mpss_stop() has begun: no link is taken up any more */

static int32_t
scm(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t fourth,
    uint64_t *answer)
{
	int result;

	function |= SCM_64 | SCM_SIP;
	printf("mpss: %u: about to ask TrustZone %s: smc %#llx, arguments %#llx, %#llx, %#llx\n", step, what, function, first,
	    second, third);
	snprintf(last_write, sizeof(last_write), "step %u asked TrustZone %#llx(%#llx, %#llx)", step, function, first, second);
	result = darwin_scm_call4(function, arguments, first, second, third, fourth, answer);
	if (result == SCM_GAVE_UP) {
		printf("mpss: %u: TrustZone keeps saying the call was interrupted\n", step);
		return -1;
	}
	printf("mpss: %u: TrustZone returns %d, answer %#llx\n", step, result, *answer);
	return result;
}

/* ... for the parts of the driver that are files of their own: waited before, if the step is a new one (board/bringup.h) */
int32_t
darwin_mpss_trustzone(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third,
    uint64_t fourth, uint64_t *answer)
{
	hold(false);
	return scm(what, function, arguments, first, second, third, fourth, answer);
}

/* What its item asks of us, done, whenever it is seen to have changed: the features agreed on once, and a restart answered. */
static void
dsp_listen(const struct smp2p *theirs)
{
	unsigned did;

	dsp.doorbells = ipcc.base;
	did = smp2p_listen(&dsp, theirs);
	if (did & SMP2P_DID_AGREE) {
		printf("mpss: %u: the modem and we agree on SMP2P: restarts are %s\n", step, dsp.restart_acks ? "acknowledged" : "not acknowledged");
	}
	if (did & SMP2P_DID_ACK_RESTART) {
		printf("mpss: %u: the modem's flags say it has restarted (%#x): answered in ours (bit 1 = %u), and its doorbell rung\n", step,
		    theirs->flags, dsp.restart_acked);
	}
}

/*
 * It is asked to stop in our word "master-kernel" before TrustZone takes it down, as Linux's qcom_q6v5_request_stop() does:
 * through whatever item of ours is there, this kernel's or the one before's, whose DSP may still be running. True: it has
 * stopped by its own word, now or before.
 */
static bool
dsp_ask_to_stop(uint32_t bound_ms)
{
	enum smp2p_stop how;
	uint32_t state;
	uint64_t took;

	need(&ipcc);
	dsp.area = darwin_soc_smem();
	dsp.doorbells = ipcc.base;
	printf("mpss: %u: about to ask the modem to stop, in our word \"%s\", and to ring its SMP2P doorbell\n", step, OUR_WORD_STOP);
	snprintf(last_write, sizeof(last_write), "step %u asked the modem to stop", step);
	how = smp2p_ask_to_stop(&dsp, bound_ms, &state, &took);
	printf("mpss: %u: THE MODEM %s (after %llu.%03llu ms; its word \"%s\" is %#x)\n", step, smp2p_stop_text(how), took / 1000, took % 1000,
	    THEIR_WORD_STATE, state);
	return smp2p_stopped(how);
}

static void link_stop(void);

/* Asked to stop, then shut down by TrustZone, then the always-on processor told that the image is gone. */
static bool
dsp_shutdown(const char *why)
{
	uint64_t answer = ~0ull;
	int32_t result;

	printf("mpss: %u: %s: the modem is asked to stop, then TrustZone to shut it down\n", step, why);
	if (!leaving) {
		link_stop();
	}
	stopped_by_its_word = dsp_ask_to_stop(leaving ? 2000 : 5000);
	result = scm("to shut the modem down", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_MPSS, 0, 0, 0, &answer);
	if (result != 0 || answer != 0) {
		printf("mpss: %u: TRUSTZONE DOES NOT SHUT THE MODEM DOWN: the call returns %d, its answer is %#llx\n", step, result,
		    answer);
		return false;
	}
	printf("mpss: %u: THE MODEM IS SHUT DOWN\n", step);
	if (ipa_loaded) {
		darwin_ipa_firmware_stop(leaving);
		ipa_loaded = false;
	}
	if (!leaving) {
		darwin_rmtfs_share(false);
	}
	need(&ipcc);
	wr(ipcc.base + IPCC_DISABLE, IPCC_MPSS << 16 | IPCC_SMP2P);
	doorbells();
	dsp_started = false;
	mailbox_send("{class: image, res: load_state, name: modem, val: off}");
	if (rails_asked) {
		rails(0);
		rails_asked = false;
	}
	return true;
}

/* ---- step 4: TrustZone takes the header ------------------------------------------------------------ */

static bool
step_header(void)
{
	struct smp2p words;
	vm_offset_t page = 0;
	uint64_t answer = ~0ull;
	int32_t result;

	if (image.segments == 0) {
		return false;
	}
	if (dsp_words(&words)) {
		show_words("the DSP has left words in the shared memory", &words);
		announce("ask TrustZone to shut down an modem that a kernel before this one may have left running");
		if (!dsp_shutdown("it may be running")) {
			return false;
		}
		if (!stopped_by_its_word && !darwin_boot_option("modem_again")) {
			printf("mpss: %u: THE MODEM IS NOT STARTED AGAIN: it was shut down without having acknowledged a stop, and "
			    "with the Wi-Fi's DSP a start after that reset the phone (modem_again=1 to try all the same)\n", step);
			return false;
		}
	} else {
		printf("mpss: %u: the DSP has left nothing in the shared memory: it has not run since the phone was started\n", step);
	}

	announce("hand the image's header to TrustZone to check its signature (image 4), in a page of ours");
	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("mpss: %u: no memory\n", step);
		return false;
	}
	memcpy((void *)page, image.header, image.header_size);
	darwin_cache_flush(page, page + PAGE_SIZE);
	darwin_barrier();
	result = scm("to take the modem's header", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_MPSS, kvtophys(page), 0, 0, &answer);
	if (result != 0 || answer != 0) {
		printf("mpss: %u: TRUSTZONE DOES NOT TAKE THE HEADER: the call returns %d, its answer is %#llx\n", step, result, answer);
		return false;
	}
	printf("mpss: %u: TRUSTZONE ACCEPTS THE MODEM'S SIGNATURE FROM THIS KERNEL\n", step);

	announce("tell TrustZone where the image will be: the whole of the modem's memory, as Linux does");
	result = scm("where the image will be", SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, PAS_MPSS, MPSS_MEMORY, MPSS_MEMORY_SIZE, 0, &answer);
	if (result != 0 || answer != 0) {
		printf("mpss: %u: TRUSTZONE DOES NOT TAKE THE PLACE: the call returns %d, its answer is %#llx\n", step, result, answer);
		return false;
	}
	printf("mpss: %u: TrustZone takes the place: %#x bytes at %#x (the image takes %#x of them)\n", step, MPSS_MEMORY_SIZE, MPSS_MEMORY,
	    image.size);
	return true;
}

/* ---- step 5: the image, in the DSP's memory --------------------------------------------------------- */

static bool image_written;

static bool
step_image(void)
{
	volatile uint8_t *dsp_memory;
	uint64_t written = 0, cleared = 0, wrong = 0, began;

	if (image.segments == 0) {
		return false;
	}
	announce("put the image's segments into the modem's memory (the board file's modem { }: memory of nobody's until TrustZone starts "
	    "the modem), with zeroes where a segment is longer than its file, and read them back");
	dsp_memory = (volatile uint8_t *)ml_io_map_unmappable(MPSS_MEMORY, image.size, VM_WIMG_WCOMB);
	if (dsp_memory == NULL) {
		printf("mpss: %u: the modem's memory cannot be mapped (%#x bytes)\n", step, image.size);
		return false;
	}
	snprintf(last_write, sizeof(last_write), "step %u wrote the image at %#x", step, MPSS_MEMORY);
	began = now_us();
	for (unsigned s = 0; s < image.segments; s++) {
		mdt_piece_put(dsp_memory, &image.segment[s].piece);
		written += image.segment[s].piece.file_size;
		cleared += image.segment[s].piece.memory_size - image.segment[s].piece.file_size;
	}
	darwin_barrier();
	for (unsigned s = 0; s < image.segments; s++) {
		wrong += mdt_piece_differs(dsp_memory, &image.segment[s].piece);
	}
	printf("mpss: %u: %u segments, %llu bytes written and %llu cleared in %llu ms; read back, %llu words or bytes differ\n", step,
	    image.segments, written, cleared, (now_us() - began) / 1000, wrong);
	darwin_barrier();
	darwin_io_unmap((vm_offset_t)dsp_memory, image.size);
	image_written = wrong == 0;
	image_forget();                         /* (it is in the modem's memory now: what was read of the root, given back) */
	return image_written;
}

/* ---- step 6: our SMP2P item ------------------------------------------------------------------------ */

/* An item of ours made in the partition, in zeroes. */
static bool
our_item_make(uint32_t partition, uint32_t item, uint32_t bytes)
{
	uint32_t holder;
	const char *problem;

	printf("mpss: %u: about to take the shared memory's lock, make item %u of %u bytes in the partition, and release it\n", step, item,
	    bytes);
	snprintf(last_write, sizeof(last_write), "step %u took the shared memory's lock", step);
	problem = darwin_soc_smem_make(partition, item, bytes, &holder);
	if (problem != NULL) {
		printf("mpss: %u: %s (the lock was processor %u's): nothing is written\n", step, problem, holder);
	}
	return problem == NULL;
}

static void glink_reset(void);

static bool
step_our_item(void)
{
	struct smem_partition header;
	struct smp2p ours;
	uint32_t cacheline = 0, size = 0, partition, ipa = 3;

	announce("look for an SMP2P item of ours (428) in our partition with the modem, make it if there is none, and fill it in");
	partition = darwin_soc_smem_partition(SMEM_US, SMEM_MPSS, &cacheline, &size);
	if (partition == 0 || !darwin_soc_smem_peek(partition, &header, sizeof(header))) {
		printf("mpss: %u: there is no such partition\n", step);
		return false;
	}
	dsp.area = darwin_soc_smem();
	if (smp2p_find_ours(&dsp) != 0) {
		printf("mpss: %u: item %u is there, at %#x: a kernel before this one made it, and it is used again\n", step,
		    ITEM_SMP2P_OURS, SMEM_PHYS + dsp.ours);
	} else {
		if (!our_item_make(partition, ITEM_SMP2P_OURS, sizeof(struct smp2p))) {
			return false;
		}
		if (smp2p_find_ours(&dsp) == 0) {
			printf("mpss: %u: THE ITEM IS NOT FOUND where it was just made\n", step);
			return false;
		}
		printf("mpss: %u: item %u made, at %#x\n", step, ITEM_SMP2P_OURS, SMEM_PHYS + dsp.ours);
	}
	snprintf(last_write, sizeof(last_write), "step %u filled in our SMP2P item", step);
	need(&ipcc);
	dsp.doorbells = ipcc.base;
	/*
	 * A second word, "ipa" (dt: qcom,smp2p-ipa-1-out of qcom,smp2p-modem): the IPA driver's answer to the modem's question
	 * whether the IPA's clock is on, as Linux's ipa_smp2p.c gives it: bit 0 "the answer is valid", bit 1 "the clock is on".
	 * The modem's IPA driver waits for this word to exist (see the IPA's handshake). modem_ipa=0: no such word.
	 */
	PE_parse_boot_argn("modem_ipa", &ipa, sizeof(ipa));
	printf("mpss: %u: our word \"ipa\": %#x%s\n", step, ipa, ipa != 0 ? "" : ", so none");
	if (!smp2p_fill(&dsp, (const struct smp2p_word[]){ { OUR_WORD_STOP, 0 }, { "ipa", ipa } }, ipa != 0 ? 2 : 1) ||
	    !smp2p_ours(&dsp, &ours)) {
		printf("mpss: %u: OUR ITEM DOES NOT READ BACK AS WRITTEN\n", step);
		return false;
	}
	show_words("our item reads back", &ours);
	/*
	 * The IPA's item: SMEM_IPA_FILTER_TABLE (497), 0x9000 bytes (dt: qcom,ipa-q6-smem-size of ipa_smmu_ap), which
	 * Android's IPA driver allocates in this partition at its probe (techpack/dataipa, ipa_smmu_ap_cb_probe():
	 * qcom_smem_alloc(SMEM_MODEM, SMEM_IPA_FILTER_TABLE, size)) and maps into the IPA's SMMU context as it is:
	 * the modem puts its filter tables there for the IPA to read. The modem looks for it when its IPA driver
	 * initializes; before the IPA ran here (22 October) an item of 0x2000 made the modem give up before any
	 * service, since it then went on to the unclocked IPA. Now that the IPA runs, made by default, zeroed
	 * (modem_ipa_item=0: not; our SMMU context maps all of DDR, so the item needs no mapping of its own).
	 */
	{
		uint32_t ipa_item = 497, ipa_size = 0;

		PE_parse_boot_argn("modem_ipa_item", &ipa_item, sizeof(ipa_item));
		if (ipa_item != 0) {
			if (smem_item(ipa_item, &ipa_size) != 0) {
				printf("mpss: %u: the IPA's item %u is there already (%u bytes)\n", step, ipa_item, ipa_size);
			} else if (our_item_make(partition, ipa_item, 0x9000)) {
				tell("mpss: %u: THE IPA'S ITEM %u MADE, 0x9000 bytes, zeroed (the modem's filter tables go there)\n", step, ipa_item);
			} else {
				printf("mpss: %u: the IPA's item %u could not be made\n", step, ipa_item);
			}
		}
	}
	glink_reset();
	return true;
}

/* ---- step 7: the DSP, started ---------------------------------------------------------------------- */

/*
 * Android's kernel (this phone, dmesg): the IPA's firmware first, then modem.mdt and its segments
 * into 0x8b800000..0x9ae00000, "Power/Clock ready", and QRTR's "ready" after that. Here the modem
 * is watched for as the audio DSP is (board/adsp.c, step 7): its SMP2P item, its doorbells, its
 * "slave-kernel" word, and its last words in item 421 if it gives up.
 */
static bool
step_start(void)
{
	struct smp2p words, last;
	uint64_t answer = ~0ull, started, now, ready_at = 0, limit;
	uint32_t state = 0, rang, changes = 0, wait_seconds = 10;
	int32_t result;
	bool have, spoke = false, handed_over = false;

	if (!image_written) {
		printf("mpss: %u: the image is not in place\n", step);
		return false;
	}
	PE_parse_boot_argn("modem_wait", &wait_seconds, sizeof(wait_seconds));
	bzero(&last, sizeof(last));
	have = dsp_words(&last);
	announce("listen for the modem's doorbells, ask RPMh for its rails, tell the always-on processor that its image is "
	    "loaded, and ask TrustZone to authenticate the image and let the DSP out of reset");
	need(&ipcc);
	for (unsigned i = 0; i < 8 && (rang = rd(ipcc.base + IPCC_RECEIVED)) != IPCC_NOBODY && rang >> 16 == IPCC_MPSS; i++) {
		put(&ipcc, "heard", IPCC_CLEAR, rang);
	}
	put(&ipcc, "listened for", IPCC_ENABLE, IPCC_MPSS << 16 | IPCC_SMP2P);
	put(&ipcc, "listened for", IPCC_ENABLE, IPCC_MPSS << 16 | IPCC_GLINK);
	bzero(&doorbell, sizeof(doorbell));
	lck_mtx_lock(&dsp_lock);
	{
		uint32_t ipa_fw = 1;

		PE_parse_boot_argn("modem_ipa_fw", &ipa_fw, sizeof(ipa_fw));
		ipa_loaded = ipa_fw != 0 && darwin_ipa_firmware_load();
	}
	if (darwin_boot_option("modem_share_off")) {
		printf("mpss: %u: the buffer is not shared with the modem (modem_share_off)\n", step);
	} else if (!darwin_rmtfs_share(true)) {
		printf("mpss: %u: THE MODEM GETS NO BUFFER FOR ITS FILES: it is started all the same, and will offer little\n", step);
	}
	if (!rails(384)) {
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	rails_asked = true;
	if (!mailbox_send("{class: image, res: load_state, name: modem, val: on}")) {
		rails(0);
		rails_asked = false;
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	result = scm("to authenticate the modem's image and start it", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, PAS_MPSS, 0, 0, 0,
	    &answer);
	doorbell.since = started = now_us();
	image_written = false;
	if (result != 0 || answer != 0) {
		printf("mpss: %u: TRUSTZONE DOES NOT START THE MODEM: the call returns %d, its answer is %#llx\n", step, result,
		    answer);
		mailbox_send("{class: image, res: load_state, name: modem, val: off}");
		rails(0);
		rails_asked = false;
		lck_mtx_unlock(&dsp_lock);
		return false;
	}
	dsp_started = true;
	lck_mtx_unlock(&dsp_lock);
	printf("mpss: %u: TRUSTZONE HAS AUTHENTICATED THE IMAGE AND LET THE MODEM OUT OF RESET; watching for %u s\n", step,
	    wait_seconds);
	limit = started + wait_seconds * 1000000ull;
	for (;;) {
		now = now_us();
		if (now >= limit || !dsp_started) {
			break;
		}
		doorbells();
		spoke = spoke || doorbell.glink + doorbell.smp2p != 0;
		if (dsp_words(&words) && (!have || memcmp(&words, &last, sizeof(words)) != 0)) {
			char when[64];

			snprintf(when, sizeof(when), "+%llu.%03llu ms: the DSP's item %s", (now - started) / 1000, (now - started) % 1000,
			    have ? "changes" : "APPEARS");
			if (changes++ < 40) {
				show_words(when, &words);
			}
			last = words;
			have = spoke = true;
			dsp_listen(&words);
			state = smp2p_state(&words);
			if ((state & DSP_READY) && ready_at == 0) {
				ready_at = now;
				limit = now + 3000000ull;
				printf("mpss: %u: THE MODEM SAYS IT IS UP: \"slave-kernel\" says %#x, %llu.%03llu ms after TrustZone started "
				    "it\n", step, state, (now - started) / 1000, (now - started) % 1000);
			}
			if ((state & DSP_HANDOVER) && !handed_over) {
				handed_over = true;
				printf("mpss: %u: the DSP says it has asked for its own power (bit 2), %llu.%03llu ms after the start: ours is "
				    "given back\n", step, (now - started) / 1000, (now - started) % 1000);
				lck_mtx_lock(&dsp_lock);
				if (rails_asked) {
					rails(0);
					rails_asked = false;
				}
				lck_mtx_unlock(&dsp_lock);
			}
			if (state & DSP_FATAL) {
				printf("mpss: %u: THE MODEM SAYS IT HAS GIVEN UP\n", step);
				show_crash_reason();
				break;
			}
		}
		sleep_us(200);
	}
	printf("mpss: %u: the watch is over after %llu ms; its doorbells heard: GLINK %u, SMP2P %u\n", step,
	    (now_us() - started) / 1000, doorbell.glink, doorbell.smp2p);
	show_partition();
	if (smp2p_ours(&dsp, &words)) {
		show_words("our item (428) now", &words);
	}
	{
		/* (what is at the bottom of our partition, entry by entry, as it is now) */
		uint32_t cacheline = 0, size = 0, partition = darwin_soc_smem_partition(SMEM_US, SMEM_MPSS, &cacheline, &size);
		struct smem_partition header;
		struct smem_entry entry;

		if (partition != 0 && darwin_soc_smem_peek(partition, &header, sizeof(header))) {
			printf("mpss: %u: the partition's header: hosts %u and %u, size %#x, free from the bottom at +%#x, from the top at "
			    "+%#x; the table's line size %u\n", step, header.host0, header.host1, header.size, header.free_uncached,
			    header.free_cached, cacheline);
			for (uint32_t at = sizeof(header), n = 0; at + sizeof(entry) <= header.size && n < 8; n++) {
				darwin_soc_smem_peek(partition + at, &entry, sizeof(entry));
				printf("mpss: %u:   +%#x: canary %#x item %u size %u padding %u/%u\n", step, at, entry.canary, entry.item,
				    entry.size, entry.padding_data, entry.padding_header);
				if (entry.canary != SMEM_CANARY) {
					break;
				}
				at += sizeof(entry) + entry.padding_header + entry.size;
			}
		}
	}
	if (state & DSP_FATAL) {
		return false;
	}
	if (ready_at == 0) {
		printf("mpss: %u: %s\n", step, spoke ? "THE MODEM RUNS BUT HAS NOT SAID \"UP\"" : "NOT A WORD FROM THE MODEM");
		show_crash_reason();
	}
	return ready_at != 0;
}

/* ---- GLINK ----------------------------------------------------------------------------------------------- */

#include "glink.h"                  /* the engine: queues, channels, intents */

/* The one channel we answer when the modem opens it: IPCRTR, which carries QRTR (dt: qcom,intents of qcom,modem_qrtr). */
enum { CHANNEL_QRTR, CHANNELS };

static struct glink_channel glink_channels[CHANNELS] = {
	[CHANNEL_QRTR] = { .name = "IPCRTR", .ours = 1, .intents = { { 0x800, 5 }, { 0x2000, 3 }, { 0x4400, 2 } } },
};

static LCK_MTX_DECLARE(glink_lock, &mpss_lock_group);
static struct glink_link glink = {
	.who = "mpss", .say = darwin_mpss_say, .us = SMEM_US, .them = SMEM_MPSS, .client = IPCC_MPSS,
	.lock = &glink_lock, .channel = glink_channels, .channels = CHANNELS,
};

/* Our two marks to zero, before the modem starts: it reads our queue from the start when it comes up. */
static void
glink_reset(void)
{
	need(&ipcc);
	glink.area = darwin_soc_smem();
	glink.doorbells = ipcc.base;
	darwin_glink_reset(&glink);
}

/* ---- QRTR: the modem's services, and ports of ours on its router ------------------------------------- */

/*
 * The router is board/qrtr_router.c's; here is which link it is on. Of the modem's services the rest of the kernel takes NAS
 * and location (board/nas.c, board/loc.c) and what QMI helpers look up (board/qmi.c), through sys/board/qrtr.h. What we offer
 * the modem is below: its file systems, its files over TFTP, the service registry, the IPA's host side.
 */
#include "qrtr_router.h"

static LCK_MTX_DECLARE(qrtr_lock, &mpss_lock_group);    /* the router's tables */
static LCK_MTX_DECLARE(qrtr_calling, &mpss_lock_group); /* held by the link's thread around a callback */
static struct darwin_qrtr_router qrtr = {
	.ops = DARWIN_QRTR_OPS, .link = &glink, .channel = CHANNEL_QRTR, .lock = &qrtr_lock, .calling = &qrtr_calling,
};

/* The modem's QRTR for the rest of the kernel: NULL until the link is up (sys/board/qrtr.h). */
const struct darwin_qrtr_ops *
darwin_mpss_qrtr(void)
{
	return glink.channel[CHANNEL_QRTR].open ? &qrtr.ops : NULL;
}

/* ---- the link's thread ----------------------------------------------------------------------------- */

static volatile bool link_wanted, link_runs;

/* Everything the modem says once it runs: its SMP2P item, its queue, and from that the datagrams, handed on from here. */
static void
link_thread(__unused void *parameter, __unused wait_result_t result)
{
	struct smp2p words, last;
	struct glink_packet *packet;
	unsigned from;
	bool gave_up = false;

	bzero(&last, sizeof(last));
	dsp_words(&last);
	while (link_wanted) {
		sleep_us(1000);
		doorbells();
		if (dsp_words(&words) && memcmp(&words, &last, sizeof(words)) != 0) {
			last = words;
			dsp_listen(&words);
			if ((smp2p_state(&words) & DSP_FATAL) && !gave_up) {
				gave_up = true;
				darwin_glink_give_up(&glink);   /* (whoever waits for an intent of its would wait for nothing) */
				printf("mpss: link: THE MODEM SAYS IT HAS GIVEN UP (\"slave-kernel\" = %#x)\n", smp2p_state(&words));
				show_crash_reason();
			}
		}
		while ((packet = darwin_glink_receive(&glink, &from)) != NULL) {
			darwin_qrtr_input(&qrtr, packet->data, packet->length);
			darwin_glink_free(packet);
		}
		darwin_qrtr_catch_up(&qrtr);
	}
	qrtr.thread = NULL;                             /* (the handle is no longer one once this thread ends) */
	link_runs = false;
	thread_terminate(current_thread());
}

/* The link given up, before the modem is stopped: Linux too takes GLINK down first and tells the modem nothing of it. */
static void
link_stop(void)
{
	if (link_runs) {
		link_wanted = false;
		const struct darwin_rmtfs_counts files = darwin_rmtfs_counts();
		const struct darwin_tqftp_counts tftp = darwin_tqftp_counts();

		/*
		 * (longer than darwin_glink_send() waits for an intent: a callback that is sending when the link is taken down
		 * returns before the link's memory and the modem's buffer go. At the run's end nothing waits for an
		 * intent, and the thread ends within a few milliseconds)
		 */
		for (unsigned ms = 0; ms < 6000 && link_runs; ms++) {
			sleep_ms(1);
		}
		printf("mpss: link: %s; GLINK said %u and heard %u messages, QRTR sent %u and received %u datagrams; its doorbells heard: "
		    "GLINK %u, SMP2P %u; rmtfs: %u requests, %u reads (%u sectors), %u writes (%u sectors), %u refused\n", link_runs ?
		    "THE THREAD DOES NOT END" : "down", glink.said, glink.heard, qrtr.out, qrtr.in, doorbell.glink, doorbell.smp2p,
		    files.requests, files.reads, files.sectors_read, files.writes, files.sectors_written, files.refused);
		printf("mpss: link: tftp: %u requests, %u served whole, %u refused; the registry: %u questions\n", tftp.requests,
		    tftp.served, tftp.refused, darwin_servreg_questions());
	}
	darwin_glink_down(&glink);
	darwin_qrtr_down(&qrtr);
}

/* ---- what the modem asks of us: its services, each a file of its own (board/mpss.h) ------------------------- */

/* All of them offered; the partitions and the registry's table are read in step 2, the buffer shared in step 7. */
static bool
services_start(void)
{
	darwin_qrtr_withdraw_all(&qrtr);                /* (the link may be taken up a second time) */
	if (!darwin_rmtfs_start(&qrtr)) {
		return false;
	}
	if (!darwin_boot_option("modem_no_tftp")) {
		(void)darwin_tqftp_start(&qrtr);
		(void)darwin_servreg_start(&qrtr);
		(void)darwin_ipa_qmi_start(&qrtr, darwin_ipa_memory_at());
	}
	return true;
}

static void
services_stop(void)
{
	darwin_qrtr_withdraw_all(&qrtr);
	darwin_rmtfs_stop();
	darwin_tqftp_stop();
	darwin_servreg_stop();
	darwin_ipa_qmi_stop();
}

/* ---- step 8: GLINK's queues, looked at -------------------------------------------------------------- */

static bool
step_queues(void)
{
	announce("find GLINK's descriptor and the two queues, and read what the modem has put into its own");
	if (!darwin_glink_find(&glink)) {
		printf("mpss: %u: GLINK's items are not all there, or not of a shape this knows (descriptor %#x, ours %#x of %u bytes, "
		    "the DSP's %#x of %u)\n", step, glink.descriptor, glink.ours, glink.ours_size, glink.theirs, glink.theirs_size);
		return false;
	}
	darwin_glink_show(&glink);
	return true;
}

/* ---- step 9: GLINK, spoken -------------------------------------------------------------------------- */

static bool
step_link(void)
{
	thread_t thread;
	uint64_t began;

	if (!dsp_started || glink.descriptor == 0 || ending) {
		return false;
	}
	announce("take up GLINK with the modem: our version, then whatever its messages call for; a thread of ours listens "
	    "from here on, every millisecond");
	snprintf(last_write, sizeof(last_write), "step %u took up GLINK", step);
	if (!services_start()) {
		printf("mpss: %u: no port for the modem's file systems\n", step);
	}
	darwin_qrtr_start(&qrtr);
	doorbell.since = began = now_us();
	darwin_glink_start(&glink);
	link_wanted = link_runs = true;
	if (kernel_thread_start(link_thread, NULL, &thread) != KERN_SUCCESS) {
		link_wanted = link_runs = false;
		printf("mpss: %u: no thread\n", step);
		return false;
	}
	thread_deallocate(thread);
	for (unsigned ms = 0; ms < 5000 && !glink.channel[CHANNEL_QRTR].open && !glink.broken; ms++) {
		sleep_ms(1);
	}
	sleep_ms(50);
	printf("mpss: %u: %llu ms after our version: versions %s (features %#x); the channel \"IPCRTR\" is %s; the modem also "
	    "opened \"%s\" \"%s\" \"%s\" \"%s\"\n", step, (now_us() - began) / 1000, glink.agreed ? "agreed" : "NOT AGREED", glink.features,
	    glink.channel[CHANNEL_QRTR].open ? "OPEN" : "NOT OPEN", glink.others[0], glink.others[1], glink.others[2], glink.others[3]);
	return glink.channel[CHANNEL_QRTR].open;
}

/* ---- step 10: QRTR ---------------------------------------------------------------------------------- */

static bool
step_qrtr(void)
{
	unsigned services;

	if (!glink.channel[CHANNEL_QRTR].open) {
		return false;
	}
	PE_parse_boot_argn("modem_listen", &listen_seconds, sizeof(listen_seconds));
	announce("listen to QRTR on the channel: the DSP's hello (answered from the link's thread), and the services it tells of");
	for (unsigned ms = 0; ms < listen_seconds * 1000; ms++) {
		sleep_ms(1);
	}
	services = darwin_qrtr_services(&qrtr);
	printf("mpss: %u: after %u s: %s; the DSP is node %u and has told of %u services; it looked for %u of ours; QRTR received %u "
	    "and sent %u datagrams\n", step, listen_seconds, qrtr.hellos ? "HELLO BOTH WAYS" : "NO HELLO FROM THE DSP", qrtr.peer,
	    services, qrtr.lookups, qrtr.in, qrtr.out);
	return qrtr.hellos != 0;
}

/* ---- step 11: the modem on its network (board/cellular.c) -------------------------------------------- */

static bool keep;                       /* the DSP and the link stay up while the system runs (modem_keep, modem=1) */

static bool
step_cellular(void)
{
	struct smp2p words;
	bool there;

	if (!glink.channel[CHANNEL_QRTR].open) {
		return false;
	}
	announce("look the modem's services up as they come (they take some 30 s): the modem asked to go online as soon as it can be "
	    "(modem_online=0: not), the network and the signal asked after every second, until the phone is registered with a signal read "
	    "or modem_nas_wait seconds (default 90) are over");
	snprintf(last_write, sizeof(last_write), "step %u asked the modem to go online", step);
	hold(false);
	there = darwin_cellular_start(&qrtr, keep);
	if (ipa_loaded) {
		darwin_ipa_firmware_tell("at the end of step 11");
	}
	if (dsp_words(&words)) {
		show_words("the modem's item now", &words);
	}
	return there;
}

/* The questions end before the link does. */
static void
questions_stop(void)
{
	darwin_cellular_stop();
	services_stop();
}

/* ---- the steps, and their end ----------------------------------------------------------------------- */

static bool (*const steps[STEPS])(void) = {
	step_survey, step_firmware, step_mailbox, step_header, step_image, step_our_item, step_start, step_queues, step_link,
	step_qrtr, step_cellular,
};

static void
steps_over(uint32_t done)
{
	lck_mtx_lock(&dsp_lock);
	if (dsp_started && done == last_step && keep) {
		printf("mpss: THE MODEM STAYS ON while the system runs%s\n", link_runs ? ", and the link with it" : "");
	} else if (dsp_started) {
		dsp_shutdown("the steps are over");
	}
	lck_mtx_unlock(&dsp_lock);
}

/* When the run ends in order: a DSP that runs is shut down, for the next kernel to start again. */
void
darwin_mpss_stop(void)
{
	char network[100];

	/* (nothing sent from here on waits for the modem, which may have died: the run's end is not held up by it) */
	ending = true;
	darwin_glink_give_up(&glink);
	(void)darwin_cellular_words(network, sizeof(network));
	questions_stop();                       /* the questions first, then the ports (the modem is told nothing of them) */
	lck_mtx_lock(&dsp_lock);
	if (dsp_started) {
		const uint32_t node = qrtr.peer;
		bool down;

		down = dsp_shutdown("the run is about to end");
		/* (said again at the end: a long run's log keeps its beginning and its end, and the middle may be gone) */
		tell("mpss: the modem is off: it had been up%s (node %u; %s), it %s, and TrustZone %s\n", node ? " and linked" : ", NOT LINKED",
		    node, network, stopped_by_its_word ? "stopped when asked" : "DID NOT SAY IT HAD STOPPED", down ? "has shut it down" :
		    "DID NOT SHUT IT DOWN");
	}
	lck_mtx_unlock(&dsp_lock);
}

/* The same on a panic's way back to the loader: one processor, interrupts off, no lock, no sleep. */
void
darwin_mpss_quiesce(void)
{
	if (!dsp_started) {
		return;
	}
	leaving = true;
	new_from = ~0u;
	dsp_shutdown("the kernel is on its way back to the loader");
}

static void
run_steps(void)
{
	uint32_t failed;
	const uint32_t done = bringup_run(steps, last_step, 0, &failed);

	steps_over(done);
	printf("mpss: over after step %u; %s\n", done, last_write);
}

/*
 * Until the modem's image can be found: in the small image, or on the root. With the iOS volume on the flash as
 * the root (root_apfs=) there is a root before that one, the loader's resident image, from the kernel's start
 * until init has moved to the flash: a look then found no /fw/modem.mdt and step 2 failed, or not, by how the boot
 * went (logs/025909-run.log in hakios-sm7325 against 012423). Two minutes at most.
 */
static void
wait_for_image(void)
{
	vfs_context_t context = vfs_context_kernel();
	uint64_t size;

	for (unsigned waited = 0; waited < 600; waited++) {
		vnode_t vnode = NULLVP;

		if (darwin_image_file("fw", "modem.mdt", &size, NULL) != NULL) {
			return;
		}
		if (rootvnode != NULLVP && vnode_lookup("/fw/modem.mdt", 0, &vnode, context) == 0) {
			vnode_put(vnode);
			return;
		}
		sleep_ms(200);
	}
}

/* modem_step=N: the steps once the root is there, then back to the loader if modem_return=1 says so. */
static void
steps_thread(__unused void *parameter, __unused wait_result_t result)
{
	for (unsigned waited = 0; waited < 300 && rootvnode == NULLVP; waited++) {
		sleep_ms(200);
	}
	wait_for_image();
	if (rootvnode == NULLVP) {
		printf("mpss: no root file system within a minute: the steps are not performed\n");
	} else {
		run_steps();
	}
	if (darwin_boot_option("modem_return")) {
		printf("mpss: back to the loader (modem_return)\n");
		loader_return();
	}
	thread_terminate(current_thread());
}

static void
whole_thread(__unused void *parameter, __unused wait_result_t result)
{
	const uint64_t began = now_us();
	char network[100];

	/* (the firmware may be on the root file system, which is not mounted yet when this begins: a minute at most) */
	for (unsigned waited = 0; waited < 300 && rootvnode == NULLVP; waited++) {
		sleep_ms(200);
	}
	wait_for_image();
	run_steps();
	if (step == STEPS && dsp_started) {
		tell("mpss: THE MODEM IS UP AND LINKED, %llu ms after the kernel began on it (the root's waited for included): node %u, %u "
		    "services; %s; it stays on, asked every two seconds\n", (now_us() - began) / 1000, qrtr.peer, darwin_qrtr_services(&qrtr),
		    darwin_cellular_words(network, sizeof(network)));
		darwin_cellular_watch();
	} else {
		tell("mpss: THE MODEM DID NOT COME UP: step %u failed (%s); see the kernel's own log for the steps\n", step + 1,
		    last_write);
	}
	thread_terminate(current_thread());
}

/* Where the blocks are, from the SoC file. False: it, or the board file, leaves out what the modem needs. */
static bool
blocks_from_board(void)
{
	const struct darwin_board *b = darwin_board();

	if (b->ipc.aoss == 0 || b->rpmh.rsc == 0 || b->ipa.registers == 0 || b->modem.memory == 0) {
		return false;
	}
	ipcc.phys = b->ipc.ipcc;
	return true;
}

/* Called while the system starts (bsd/dev/board/input.c), after the Wi-Fi's start has been set going. */
void
darwin_mpss_init(void)
{
	uint32_t on = 0;
	thread_t thread;

	PE_parse_boot_argn("modem_step", &last_step, sizeof(last_step));
	if (last_step == 0 && (!PE_parse_boot_argn("modem", &on, sizeof(on)) || on != 1)) {
		return;
	}
	if (!darwin_board_has(DARWIN_HAS_MODEM_SM7325)) {
		printf("mpss: modem=1 and modem_step=N are for a phone whose board.dts lists \"modem-sm7325\", and this is not one\n");
		return;
	}
	if (!blocks_from_board()) {
		printf("mpss: the SoC file does not say where its processors, RPMh and the IPA are (ipc { }, rpmh { }, ipa { }), or the board "
		    "file where the modem's memory is (modem { }): the modem is not brought up\n");
		return;
	}
	if (last_step == 0) {
		/* all of it, on a thread of its own, and left up */
		last_step = STEPS;
		keep = true;
		quiet = true;
		pause_ms = 0;
		listen_seconds = 1;
		new_from = STEPS + 1;
		if (kernel_thread_start(whole_thread, NULL, &thread) != KERN_SUCCESS) {
			printf("mpss: no thread: the modem is not brought up\n");
			return;
		}
		thread_deallocate(thread);
		tell("mpss: the modem is being brought up beside the system's start (modem=1)\n");
		return;
	}
	if (last_step > STEPS) {
		last_step = STEPS;
	}
	keep = darwin_boot_option("modem_keep");
	new_from = last_step;
	PE_parse_boot_argn("modem_new", &new_from, sizeof(new_from));
	PE_parse_boot_argn("modem_pause", &pause_ms, sizeof(pause_ms));
	printf("mpss: steps up to %u; those from %u on are new and wait %u ms after each announcement\n", last_step, new_from,
	    pause_ms);
	/*
	 * The image is on the root (85 MB: too much for the small image), which is not mounted yet: the
	 * steps wait for it on a thread of their own, while the system goes on starting (sb_delay=N
	 * keeps SpringBoard out of the way meanwhile).
	 */
	if (kernel_thread_start(steps_thread, NULL, &thread) != KERN_SUCCESS) {
		printf("mpss: no thread: the steps are not performed\n");
		return;
	}
	thread_deallocate(thread);
	printf("mpss: the steps wait for the root file system, and the system goes on starting\n");
}
