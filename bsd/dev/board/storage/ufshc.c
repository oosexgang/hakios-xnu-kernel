/*
 * The phone's UFS host controller, driven from this kernel -- read only, next to UEFI's driver.
 *
 * Reading the storage through the loader (bsd/dev/board/storage/ufs.c) is one request at a time: Qualcomm's
 * UFSDxe reads synchronously on core 0, and its transfer request list has room for one request
 * only (UTRLBA points at a single descriptor, with UFSDxe's command descriptor right behind it,
 * where slots 8.. would be). The controller takes 32 at once. So for the length of a run this
 * kernel puts a list of its own into the controller: with nothing in flight, the list is stopped
 * (UTRLRSR 0), UTRLBA/UTRLBAU are pointed at the new one, the list is started again; at the end
 * (darwin_ufs_quiesce, from loader_return), what is in flight is waited for, the list stopped,
 * UEFI's address written back, the list started. The list and its command descriptors are in
 * memory the loader owns (it offers it in its page, with UEFI's address); the loader checks the
 * address on every way back from a run and puts UEFI's back itself if the kernel did not
 * (xnuloader/loader.c, hc_take_back), and neither reads nor writes for the kernel or for its log
 * while another list is in. While this kernel's list is in, it asks the loader for nothing.
 *
 * Nothing else of the controller is changed: no reset, no link startup, no UIC command, no
 * interrupt enable, aggregation, clock or power setting; the task management list is not
 * touched; IS and UTRLCNR are only read. UTRLCLR is written only to clear this kernel's own
 * slots when they do not finish at the end.
 *
 * Read only by construction: a command is made in a buffer of its own, and only one that passes
 * ufshc_permitted() is ever written into a slot; what the slot then holds is read back and must
 * be the same and pass again before the doorbell is rung. The whitelist checks three things of
 * every command: the SCSI operation (READ(10)/READ(16), TEST UNIT READY, REQUEST SENSE, INQUIRY,
 * READ CAPACITY(10/16), nothing else -- no query, no task management, no NOP), the data
 * direction in the request descriptor (from the device or none, never to it), and the command
 * UPIU's flags (never W); and the logical unit: never a well-known one (REPORT LUNS, BOOT, RPMB,
 * the device), and only those reads are allowed to go to now (ufshc_set_luns: LUN 0, where the
 * Darwin volume is, unless a comparison with the loader's reads asks for more). A read's length in
 * the CDB must be what the UPIU expects. It is tried at the probe on made-up commands that must
 * pass or be refused. This file builds READ(10) and TEST UNIT READY only.
 *
 * Every slot of this list holds a whitelisted command at all times: TEST UNIT READY until it is
 * used for a read. Slot 0 is kept for the proof that the controller does read this list: after
 * every switch, before any read, slot 0's TEST UNIT READY is rung and must come back in this
 * list (its status written here). Were the controller still reading UEFI's list, the doorbell
 * would run UEFI's slot 0 instead -- so first UEFI's slot 0 must hold a read too (it does: the
 * loader's last use of the storage before a run is reading back the log it wrote), and the
 * proof costs nothing either way. Reads go in slots 1..31.
 *
 * The doorbell is rung only with interrupts off, after looking that this kernel's list is the
 * one in the controller and running, that the slot is free, and that the loader is not taking
 * the controller back (it says so in its page, then waits before it does).
 *
 * The list and the command descriptors are mapped here without caching (nothing of them is ever
 * in a cache line of this kernel's to be written back over what the controller writes); the data
 * buffers are this kernel's memory, cleaned and invalidated around every read.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <os/atomic_private.h>
#include <libkern/libkern.h>
#include <stdarg.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */
#include <vm/memory_types.h>
#include <sys/board/drivers.h>
#include <sys/board/irq.h>
#include "kernel.h"
#include "cache.h"
#include "mmio.h"
#include "ufshc.h"
#include "log.h"

#define UFSHC_PHYS          (hc_at)             /* where the board or loader says the controller is */
#define UFSHC_SIZE          0x3000

/* UFSHCI registers (JESD223). 0x38..0x48, the UIC error codes, clear when read: only read on explicit fault checks. */
#define UFSHC_CAP           0x00
#define UFSHC_VER           0x08
#define UFSHC_HCDDID        0x10
#define UFSHC_HCPMID        0x14
#define UFSHC_AHIT          0x18
#define UFSHC_IS            0x20
#define UFSHC_IE            0x24
#define UFSHC_HCS           0x30
#define UFSHC_HCE           0x34
#define UFSHC_UTRIACR       0x4c
#define UFSHC_UTRLBA        0x50
#define UFSHC_UTRLBAU       0x54
#define UFSHC_UTRLDBR       0x58
#define UFSHC_UTRLCLR       0x5c
#define UFSHC_UTRLRSR       0x60
#define UFSHC_UTRLCNR       0x64
#define UFSHC_UTMRLBA       0x70
#define UFSHC_UTMRLBAU      0x74
#define UFSHC_UTMRLDBR      0x78
#define UFSHC_UTMRLRSR      0x80
#define UFSHC_UICCMD        0x90
#define UFSHC_UICCMDARG1    0x94
#define UFSHC_UICCMDARG2    0x98
#define UFSHC_UICCMDARG3    0x9c

#define CAP_NUTRS(c)        (((c) & 0x1f) + 1)
#define CAP_64AS            (1u << 24)
#define HCS_DP              (1u << 0)
#define HCS_UTRLRDY         (1u << 1)
#define HCS_UTMRLRDY        (1u << 2)
#define HCS_UCRDY           (1u << 3)
#define IS_UTRCS            (1u << 0)
#define IS_UCCS             (1u << 10)
#define IS_FATAL            ((1u << 2) | (1u << 11) | (1u << 12) | (1u << 16) | (1u << 17))  /* UE, DFES, UTPES, HCFES, SBFES */
#define IE_ENABLE_MASK      (IS_UTRCS | IS_FATAL)
#define UIC_DME_LINKSTARTUP 0x16u
#define GIC_SPI_FIRST       32u

/* the request descriptor's first word: command type, data direction, interrupt bit */
#define UTRD_CT_MASK        0xf0000000u
#define UTRD_CT_UFS         (1u << 28)
#define UTRD_DD_MASK        (3u << 25)
#define UTRD_DD_NONE        (0u << 25)
#define UTRD_DD_OUT         (1u << 25)
#define UTRD_DD_IN          (2u << 25)
#define UTRD_I              (1u << 24)
#define OCS_SUCCESS         0x0
#define OCS_INVALID         0xf

#define UPIU_COMMAND        0x01
#define UPIU_RESPONSE       0x21
#define UPIU_FLAG_UNDERFLOW 0x20                /* the response's flags (byte 1): fewer bytes moved than expected */
#define UPIU_FLAG_OVERFLOW  0x40                /* ... more than expected */
#define UPIU_FLAG_READ      0x40
#define UPIU_FLAG_WRITE     0x20
#define LUN_WELL_KNOWN      0x80

#define SLOTS               32                  /* this kernel's list */
#define SLOT_PROOF          0
#define UCD_RESPONSE        512
#define UCD_PRDT            1024
#define PRD_MAX             (256u << 10)        /* the most one table entry describes */
#define SLOT_BUFFER_DEFAULT (256u << 10)
#define BLOCK               4096u               /* the logical block size of every unit here */

#define TIMEOUT_MS          10000

struct hc_cmd {
	uint8_t upiu[32];
	uint32_t dw0;
};

struct hc_slot {
	uint32_t number;                        /* in this kernel's list */
	volatile uint32_t *utrd;                /* its descriptor (the loader's memory, not cached here) */
	volatile uint32_t *ucd;                 /* its command descriptor (likewise) */
	uint64_t ucd_pa;
	uint8_t *data;                          /* this kernel's memory, cached */
	uint64_t data_pa;
};

static uint64_t hc_at;                          /* where the controller is, as the loader said */
static vm_offset_t hc;                          /* the registers */
static struct ufshc_loader hc_loader;
static uint32_t hc_list_lo, hc_list_hi;         /* this kernel's list's address */
static volatile uint32_t *hc_uefi_list;         /* UEFI's list, not cached here, only read */
static uint64_t hc_uefi_map_pa, hc_uefi_map_size;
static vm_offset_t hc_uefi_map_va;
static struct hc_slot hc_slots[SLOTS];
static uint32_t hc_nslots;                      /* slots 1..hc_nslots carry reads */
static uint32_t hc_free;                        /* bit i: hc_slots[i] free */
static uint32_t hc_retired;                     /* slots cleared without an abort: the device may yet finish their commands,
                                                 * and an answer with their tag would be taken for a new one's -- never used again */
static bool hc_proven;                          /* reads may be rung: slot 0's proof came back since the list went in (or the
                                                 * caller asked for none) */
static bool hc_lost;                            /* this kernel's list was not seen to go back: it may still be in the controller,
                                                 * and UEFI's driver is not to be asked for anything (ufshc_list_in) */
static uint32_t hc_slot_buffer = SLOT_BUFFER_DEFAULT;
static uint32_t hc_lun_mask = 1;                /* the logical units reads may go to: LUN 0 */
static bool hc_usable;
static bool hc_standalone;                      /* true when kernel owns controller, DMA lists, link & IRQs directly */
static bool hc_irq_active;                      /* GICv3 SPI attached for transfer completion */
static uint32_t hc_irq_intid;
static volatile uint32_t hc_irq_waiting;        /* slots currently awaiting IRQ wakeup */
static uint64_t hc_irq_count;
static uint32_t hc_leave;                       /* ufs_native_leave=1 (a test): the list left in at the end, for the loader */
static volatile bool hc_in, hc_closed, hc_dead;
static uint32_t hc_is_in, hc_cnr_in;            /* IS and UTRLCNR when this kernel's list went in */
static uint64_t hc_requests, hc_errors, hc_bytes, hc_wait_us, hc_refused, hc_most_in_flight, hc_proofs;
static uint64_t hc_switch_in_count, hc_switch_out_count;
static uint32_t hc_in_flight;
/* where the time goes: doorbell reads while waiting, waits for a free slot, taking hc_lock, how many in flight */
static uint64_t hc_polls, hc_slot_waits, hc_slot_wait_ticks, hc_lock_ticks, hc_flight_hist[6];

static LCK_GRP_DECLARE(hc_lck_grp, "darwin-ufshc");
static LCK_MTX_DECLARE(hc_lock, &hc_lck_grp);

SYSCTL_DECL(_kern_darwin);
SYSCTL_QUAD(_kern_darwin, OID_AUTO, ufs_native_requests, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_requests,
    "reads this kernel's own UFS driver has had answered");
SYSCTL_QUAD(_kern_darwin, OID_AUTO, ufs_native_errors, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_errors,
    "reads of this kernel's own UFS driver that failed");
SYSCTL_QUAD(_kern_darwin, OID_AUTO, ufs_native_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_bytes,
    "bytes this kernel's own UFS driver has read");
SYSCTL_QUAD(_kern_darwin, OID_AUTO, ufs_native_wait_us, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_wait_us,
    "microseconds spent waiting for the controller, summed over the reads");
SYSCTL_QUAD(_kern_darwin, OID_AUTO, ufs_native_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_refused,
    "commands the whitelist refused (there should never be one)");
SYSCTL_QUAD(_kern_darwin, OID_AUTO, ufs_native_most_in_flight, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_most_in_flight,
    "the most reads this kernel's own UFS driver has had in flight at once");

/*
 * What this file says goes to the kernel's log, and the last lines are kept: the start of a long
 * run's log does not come back to the loader (the buffer wraps), so they are said again at the
 * end, into the loader's log directly (darwin_ufs_quiesce; printf is not for that moment).
 */
#define KEPT_LINES          64
#define LINE_BYTES          320                 /* (the longest line, the list put back, is some 260) */
static char hc_kept[KEPT_LINES][LINE_BYTES];
static uint32_t hc_kept_count;

static void
hc_say(const char *format, ...) __printflike(1, 2);
static void
hc_say(const char *format, ...)
{
	char line[LINE_BYTES];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	printf("%s", line);
	strlcpy(hc_kept[hc_kept_count++ % KEPT_LINES], line, sizeof(hc_kept[0]));
}

/* the same, at the end: into the loader's log only */
static void hc_say_late(const char *format, ...) __printflike(1, 2);

static void
hc_say_late(const char *format, ...)
{
	va_list list;

	va_start(list, format);
	darwin_vlog(DARWIN_LOG_LOADER, format, list);
	va_end(list);
}

/* (through mmio.h: a test of the driver puts a model of the controller behind them, which sees a doorbell's write as one) */
static inline uint32_t
hc_read(uint32_t reg)
{
	return rd(hc + reg);
}

static inline void
hc_write(uint32_t reg, uint32_t value)
{
	darwin_barrier();
	wr(hc + reg, value);
	darwin_barrier();
}

static uint64_t
hc_us_since(uint64_t start)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
	return ns / 1000;
}

/* ---- the whitelist: the one check every command passes before it goes into a slot ---- */

static const char *
hc_refusal(const uint8_t *upiu, uint32_t dw0, uint32_t lun_mask, bool any_command_type)
{
	const uint8_t *cdb = upiu + 16;
	uint32_t dd = dw0 & UTRD_DD_MASK;
	uint64_t expected = (uint64_t)upiu[12] << 24 | (uint64_t)upiu[13] << 16 | (uint64_t)upiu[14] << 8 | upiu[15];
	uint8_t lun = upiu[2];

	/* the data direction: from the device, or none -- never to it */
	if (dd == UTRD_DD_OUT || dd == UTRD_DD_MASK) {
		return "data from host to device";
	}
	if (!any_command_type && (dw0 & UTRD_CT_MASK) != UTRD_CT_UFS) {
		return "not a UFS storage command type";
	}
	/* a SCSI command, and its flags: never W */
	if ((upiu[0] & 0x3f) != UPIU_COMMAND) {
		return "not a SCSI command (a query, task management, NOP, ...)";
	}
	if (upiu[1] & UPIU_FLAG_WRITE) {
		return "the W flag";
	}
	if (upiu[4] & 0x0f) {
		return "not the SCSI command set";
	}
	/* a normal logical unit, and one reads may go to now */
	if (lun & LUN_WELL_KNOWN) {
		return "a well-known logical unit";
	}
	if (lun >= 8 || (lun_mask & (1u << lun)) == 0) {
		return "a logical unit reads do not go to now";
	}
	/* the operation */
	switch (cdb[0]) {
	case 0x28:      /* READ(10) */
	case 0x88: {    /* READ(16) */
		uint64_t blocks = cdb[0] == 0x28 ? ((uint64_t)cdb[7] << 8 | cdb[8]) :
		    ((uint64_t)cdb[10] << 24 | (uint64_t)cdb[11] << 16 | (uint64_t)cdb[12] << 8 | cdb[13]);

		if (dd != UTRD_DD_IN || (upiu[1] & UPIU_FLAG_READ) == 0) {
			return "a read without data from the device";
		}
		if (blocks == 0 || expected != blocks * BLOCK) {
			return "a read whose length is not what the UPIU expects";
		}
		return NULL;
	}
	case 0x00:      /* TEST UNIT READY */
		return dd == UTRD_DD_NONE && expected == 0 && (upiu[1] & UPIU_FLAG_READ) == 0 ? NULL :
		       "TEST UNIT READY with data";
	case 0x03:      /* REQUEST SENSE */
	case 0x12:      /* INQUIRY */
	case 0x25:      /* READ CAPACITY(10) */
		return NULL;
	case 0x9e:      /* SERVICE ACTION IN(16): READ CAPACITY(16) only */
		return (cdb[1] & 0x1f) == 0x10 ? NULL : "a SERVICE ACTION IN other than READ CAPACITY(16)";
	default:
		return "a SCSI operation not on the list";
	}
}

/*
 * Writes: explicit LBA windows on logical units, nothing else. Each Darwin GPT partition that
 * permits writes registers a window [first, end) once (ufshc_add_write_window / ufshc_set_write_window);
 * before any window is registered, and outside every registered window, all writes are refused.
 * WRITE(10) and WRITE(16) of whole blocks inside a window, plus SYNCHRONIZE CACHE(10), are permitted.
 * UNMAP, WRITE SAME, FORMAT, WRITE BUFFER, well-known LUNs and Android/firmware partitions stay blocked.
 */
#define MAX_WRITE_WINDOWS   8
struct hc_write_window {
	uint8_t lun;
	uint64_t first;
	uint64_t end;
};
static struct hc_write_window hc_write_windows[MAX_WRITE_WINDOWS];
static uint32_t hc_write_window_count;
static uint8_t hc_write_lun = 0xff;
static uint64_t hc_write_first, hc_write_end;   /* primary window summary for sysctls/reporting */
static uint64_t hc_writes, hc_write_bytes, hc_write_errors, hc_flushes, hc_write_wait_us;

static bool
hc_window_covers(const struct hc_write_window *wins, uint32_t count, uint8_t lun, uint64_t lba, uint64_t blocks)
{
	for (uint32_t i = 0; i < count; i++) {
		if (wins[i].lun == lun && wins[i].end > wins[i].first && lba >= wins[i].first && lba < wins[i].end &&
		    blocks <= wins[i].end - lba) {
			return true;
		}
	}
	return false;
}

static const char *
hc_write_refusal_wins(const uint8_t *upiu, uint32_t dw0, const struct hc_write_window *wins, uint32_t nwins)
{
	const uint8_t *cdb = upiu + 16;
	uint32_t dd = dw0 & UTRD_DD_MASK;
	uint64_t expected = (uint64_t)upiu[12] << 24 | (uint64_t)upiu[13] << 16 | (uint64_t)upiu[14] << 8 | upiu[15];
	uint8_t lun = upiu[2];
	uint64_t lba = 0, blocks = 0;
	bool lun_has_window = false;

	for (uint32_t i = 0; i < nwins; i++) {
		if (wins[i].lun < 8 && wins[i].end > wins[i].first) {
			if (wins[i].lun == lun) {
				lun_has_window = true;
			}
		}
	}
	if (nwins == 0) {
		return "no window to write into";
	}
	if ((dw0 & UTRD_CT_MASK) != UTRD_CT_UFS) {
		return "not a UFS storage command type";
	}
	if (upiu[0] != UPIU_COMMAND) {
		return "not a plain SCSI command";
	}
	if (upiu[4] & 0x0f) {
		return "not the SCSI command set";
	}
	if ((lun & LUN_WELL_KNOWN) || lun >= 8 || !lun_has_window) {
		return "not the logical unit writes go to";
	}
	switch (cdb[0]) {
	case 0x2a:      /* WRITE(10) */
	case 0x8a:      /* WRITE(16) */
		if (dd != UTRD_DD_OUT || (upiu[1] & (UPIU_FLAG_READ | UPIU_FLAG_WRITE)) != UPIU_FLAG_WRITE) {
			return "a write without data to the device, or with the R flag";
		}
		if (cdb[0] == 0x2a) {
			if ((cdb[1] & ~0x18u) != 0 || cdb[6] != 0 || cdb[9] != 0) {
				return "a write with a protection field, a group or control bits";
			}
			lba = (uint64_t)cdb[2] << 24 | (uint64_t)cdb[3] << 16 | (uint64_t)cdb[4] << 8 | cdb[5];
			blocks = (uint64_t)cdb[7] << 8 | cdb[8];
		} else {
			if ((cdb[1] & ~0x18u) != 0 || (cdb[14] & 0x1f) != 0 || cdb[15] != 0) {
				return "a write with a protection field, a group or control bits";
			}
			lba = (uint64_t)cdb[2] << 56 | (uint64_t)cdb[3] << 48 | (uint64_t)cdb[4] << 40 |
			    (uint64_t)cdb[5] << 32 | (uint64_t)cdb[6] << 24 | (uint64_t)cdb[7] << 16 |
			    (uint64_t)cdb[8] << 8 | cdb[9];
			blocks = (uint64_t)cdb[10] << 24 | (uint64_t)cdb[11] << 16 | (uint64_t)cdb[12] << 8 | cdb[13];
		}
		if (blocks == 0 || expected != blocks * BLOCK) {
			return "a write whose length is not what the UPIU expects";
		}
		if (!hc_window_covers(wins, nwins, lun, lba, blocks)) {
			return "a write outside the window";
		}
		return NULL;
	case 0x35:      /* SYNCHRONIZE CACHE(10) */
		lba = (uint64_t)cdb[2] << 24 | (uint64_t)cdb[3] << 16 | (uint64_t)cdb[4] << 8 | cdb[5];
		blocks = (uint64_t)cdb[7] << 8 | cdb[8];
		if (dd != UTRD_DD_NONE || expected != 0 || (upiu[1] & (UPIU_FLAG_READ | UPIU_FLAG_WRITE)) != 0) {
			return "SYNCHRONIZE CACHE with data";
		}
		if (cdb[1] != 0 || cdb[6] != 0 || cdb[9] != 0) {
			return "SYNCHRONIZE CACHE with flags, a group or control bits";
		}
		if (!(lba == 0 && blocks == 0) && !hc_window_covers(wins, nwins, lun, lba, blocks)) {
			return "SYNCHRONIZE CACHE outside the window";
		}
		return NULL;
	default:
		return "not a write on the list";
	}
}

static const char *
hc_write_refusal(const uint8_t *upiu, uint32_t dw0, uint8_t wlun, uint64_t first, uint64_t end)
{
	struct hc_write_window single = { .lun = wlun, .first = first, .end = end };

	if (wlun >= 8 || end <= first) {
		return "no window to write into";
	}
	return hc_write_refusal_wins(upiu, dw0, &single, 1);
}

static bool
ufshc_permitted(const uint8_t *upiu, uint32_t dw0)
{
	const char *why = hc_refusal(upiu, dw0, hc_lun_mask, false), *wwhy;

	if (why == NULL) {
		return true;
	}
	wwhy = hc_write_refusal_wins(upiu, dw0, hc_write_windows, hc_write_window_count);
	if (wwhy == NULL) {
		return true;
	}
	hc_refused++;
	hc_say("ufs: native: REFUSED (%s; as a write: %s): UPIU %02x %02x %02x %02x, CDB %02x %02x %02x %02x %02x %02x %02x "
	    "%02x %02x %02x, descriptor %08x; it goes into no slot\n", why, wwhy, upiu[0], upiu[1], upiu[2], upiu[3], upiu[16],
	    upiu[17], upiu[18], upiu[19], upiu[20], upiu[21], upiu[22], upiu[23], upiu[24], upiu[25], dw0);
	return false;
}

static void
hc_make_read(struct hc_cmd *c, uint8_t lun, uint8_t tag, uint64_t lba, uint32_t blocks)
{
	uint32_t bytes = blocks * BLOCK;

	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[1] = UPIU_FLAG_READ;            /* simple task attribute */
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[12] = (uint8_t)(bytes >> 24);
	c->upiu[13] = (uint8_t)(bytes >> 16);
	c->upiu[14] = (uint8_t)(bytes >> 8);
	c->upiu[15] = (uint8_t)bytes;
	if (lba > 0xffffffffULL || blocks > 0xffffu) {
		c->upiu[16] = 0x88;             /* READ(16) */
		c->upiu[18] = (uint8_t)(lba >> 56);
		c->upiu[19] = (uint8_t)(lba >> 48);
		c->upiu[20] = (uint8_t)(lba >> 40);
		c->upiu[21] = (uint8_t)(lba >> 32);
		c->upiu[22] = (uint8_t)(lba >> 24);
		c->upiu[23] = (uint8_t)(lba >> 16);
		c->upiu[24] = (uint8_t)(lba >> 8);
		c->upiu[25] = (uint8_t)lba;
		c->upiu[26] = (uint8_t)(blocks >> 24);
		c->upiu[27] = (uint8_t)(blocks >> 16);
		c->upiu[28] = (uint8_t)(blocks >> 8);
		c->upiu[29] = (uint8_t)blocks;
	} else {
		c->upiu[16] = 0x28;             /* READ(10) */
		c->upiu[18] = (uint8_t)(lba >> 24);
		c->upiu[19] = (uint8_t)(lba >> 16);
		c->upiu[20] = (uint8_t)(lba >> 8);
		c->upiu[21] = (uint8_t)lba;
		c->upiu[23] = (uint8_t)(blocks >> 8);
		c->upiu[24] = (uint8_t)blocks;
	}
	c->dw0 = UTRD_CT_UFS | UTRD_DD_IN;
}

static void
hc_make_write(struct hc_cmd *c, uint8_t lun, uint8_t tag, uint64_t lba, uint32_t blocks)
{
	uint32_t bytes = blocks * BLOCK;

	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[1] = UPIU_FLAG_WRITE;           /* simple task attribute */
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[12] = (uint8_t)(bytes >> 24);
	c->upiu[13] = (uint8_t)(bytes >> 16);
	c->upiu[14] = (uint8_t)(bytes >> 8);
	c->upiu[15] = (uint8_t)bytes;
	if (lba > 0xffffffffULL || blocks > 0xffffu) {
		c->upiu[16] = 0x8a;             /* WRITE(16) */
		c->upiu[18] = (uint8_t)(lba >> 56);
		c->upiu[19] = (uint8_t)(lba >> 48);
		c->upiu[20] = (uint8_t)(lba >> 40);
		c->upiu[21] = (uint8_t)(lba >> 32);
		c->upiu[22] = (uint8_t)(lba >> 24);
		c->upiu[23] = (uint8_t)(lba >> 16);
		c->upiu[24] = (uint8_t)(lba >> 8);
		c->upiu[25] = (uint8_t)lba;
		c->upiu[26] = (uint8_t)(blocks >> 24);
		c->upiu[27] = (uint8_t)(blocks >> 16);
		c->upiu[28] = (uint8_t)(blocks >> 8);
		c->upiu[29] = (uint8_t)blocks;
	} else {
		c->upiu[16] = 0x2a;             /* WRITE(10) */
		c->upiu[18] = (uint8_t)(lba >> 24);
		c->upiu[19] = (uint8_t)(lba >> 16);
		c->upiu[20] = (uint8_t)(lba >> 8);
		c->upiu[21] = (uint8_t)lba;
		c->upiu[23] = (uint8_t)(blocks >> 8);
		c->upiu[24] = (uint8_t)blocks;
	}
	c->dw0 = UTRD_CT_UFS | UTRD_DD_OUT;
}

static void
hc_make_inquiry(struct hc_cmd *c, uint8_t lun, uint8_t tag, uint8_t alloc_len)
{
	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[1] = UPIU_FLAG_READ;
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[15] = alloc_len;
	c->upiu[16] = 0x12;                     /* INQUIRY */
	c->upiu[20] = alloc_len;
	c->dw0 = UTRD_CT_UFS | UTRD_DD_IN;
}

static void
hc_make_read_cap16(struct hc_cmd *c, uint8_t lun, uint8_t tag, uint8_t alloc_len)
{
	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[1] = UPIU_FLAG_READ;
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[15] = alloc_len;
	c->upiu[16] = 0x9e;                     /* SERVICE ACTION IN(16) */
	c->upiu[17] = 0x10;                     /* READ CAPACITY(16) */
	c->upiu[29] = alloc_len;
	c->dw0 = UTRD_CT_UFS | UTRD_DD_IN;
}

static void
hc_make_read_cap10(struct hc_cmd *c, uint8_t lun, uint8_t tag)
{
	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[1] = UPIU_FLAG_READ;
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[15] = 8;
	c->upiu[16] = 0x25;                     /* READ CAPACITY(10) */
	c->dw0 = UTRD_CT_UFS | UTRD_DD_IN;
}

static void
hc_make_request_sense(struct hc_cmd *c, uint8_t lun, uint8_t tag, uint8_t alloc_len)
{
	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[1] = UPIU_FLAG_READ;
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[15] = alloc_len;
	c->upiu[16] = 0x03;                     /* REQUEST SENSE */
	c->upiu[20] = alloc_len;
	c->dw0 = UTRD_CT_UFS | UTRD_DD_IN;
}

static void
hc_make_sync(struct hc_cmd *c, uint8_t lun, uint8_t tag)
{
	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[16] = 0x35;                     /* SYNCHRONIZE CACHE(10) of the whole unit */
	c->dw0 = UTRD_CT_UFS | UTRD_DD_NONE;
}

static void
hc_make_tur(struct hc_cmd *c, uint8_t lun, uint8_t tag)
{
	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[16] = 0x00;                     /* TEST UNIT READY */
	c->dw0 = UTRD_CT_UFS | UTRD_DD_NONE;
}

/*
 * The whitelist tried on commands made up here and never sent: those that must be refused,
 * and those that must pass. Pure bytes; nothing touches the controller.
 */
static bool
hc_whitelist_selftest(void)
{
	static const struct {
		uint8_t type, flags, lun, op, cdb1;
		uint16_t blocks;                /* the CDB's length (READ(10)/(16)) */
		uint32_t expected;              /* the UPIU's */
		uint32_t dd;
		bool pass;
		const char *what;
	} cases[] = {
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x28, 0, 1, 4096, UTRD_DD_IN, true, "READ(10) of LUN 0" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x88, 0, 1, 4096, UTRD_DD_IN, true, "READ(16) of LUN 0" },
		{ UPIU_COMMAND, 0, 0, 0x00, 0, 0, 0, UTRD_DD_NONE, true, "TEST UNIT READY of LUN 0" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x25, 0, 0, 8, UTRD_DD_IN, true, "READ CAPACITY(10)" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x2a, 0, 1, 4096, UTRD_DD_OUT, false, "WRITE(10)" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x8a, 0, 1, 4096, UTRD_DD_OUT, false, "WRITE(16)" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x2a, 0, 1, 4096, UTRD_DD_IN, false, "WRITE(10) dressed as a read" },
		{ UPIU_COMMAND, 0, 0, 0x2a, 0, 0, 0, UTRD_DD_NONE, false, "WRITE(10) with no data" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x42, 0, 0, 24, UTRD_DD_OUT, false, "UNMAP" },
		{ UPIU_COMMAND, 0, 0, 0x42, 0, 0, 0, UTRD_DD_NONE, false, "UNMAP with no data" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x28, 0, 1, 4096, UTRD_DD_OUT, false, "READ(10) with data host to device" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x28, 0, 1, 4096, UTRD_DD_MASK, false, "READ(10) with direction 3" },
		{ UPIU_COMMAND, UPIU_FLAG_READ | UPIU_FLAG_WRITE, 0, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) with the W flag" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) with only the W flag" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x28, 0, 1, 8192, UTRD_DD_IN, false, "READ(10) of a length other than expected" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0xc4, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of the RPMB unit" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0xb0, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of the BOOT unit" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0xd0, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of the device unit" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0x81, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of REPORT LUNS" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 3, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of LUN 3 (not allowed now)" },
		{ UPIU_COMMAND, 0, 0, 0x04, 0, 0, 0, UTRD_DD_NONE, false, "FORMAT UNIT" },
		{ UPIU_COMMAND, 0, 0, 0x1b, 0, 0, 0, UTRD_DD_NONE, false, "START STOP UNIT" },
		{ UPIU_COMMAND, 0, 0, 0x35, 0, 0, 0, UTRD_DD_NONE, false, "SYNCHRONIZE CACHE(10)" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x3b, 0, 0, 4096, UTRD_DD_OUT, false, "WRITE BUFFER" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0xb5, 0, 0, 512, UTRD_DD_OUT, false, "SECURITY PROTOCOL OUT" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0xa2, 0, 0, 512, UTRD_DD_IN, false, "SECURITY PROTOCOL IN" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x15, 0, 0, 24, UTRD_DD_OUT, false, "MODE SELECT" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x9e, 0x11, 0, 32, UTRD_DD_IN, false, "SERVICE ACTION IN 0x11" },
		{ UPIU_COMMAND, 0, 0, 0x00, 0, 0, 0, UTRD_DD_IN, false, "TEST UNIT READY with data in" },
		{ 0x16, 0, 0, 0, 0, 0, 0, UTRD_DD_NONE, false, "a QUERY REQUEST" },
		{ 0x04, 0, 0, 0, 0, 0, 0, UTRD_DD_NONE, false, "TASK MANAGEMENT" },
		{ 0x00, 0, 0, 0, 0, 0, 0, UTRD_DD_NONE, false, "NOP OUT" },
	};
	bool right = true;

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		uint8_t upiu[32] = { 0 };
		bool passed;

		upiu[0] = cases[i].type;
		upiu[1] = cases[i].flags;
		upiu[2] = cases[i].lun;
		upiu[12] = (uint8_t)(cases[i].expected >> 24);
		upiu[13] = (uint8_t)(cases[i].expected >> 16);
		upiu[14] = (uint8_t)(cases[i].expected >> 8);
		upiu[15] = (uint8_t)cases[i].expected;
		upiu[16] = cases[i].op;
		upiu[17] = cases[i].cdb1;
		if (cases[i].op == 0x88) {
			upiu[16 + 12] = (uint8_t)(cases[i].blocks >> 8);
			upiu[16 + 13] = (uint8_t)cases[i].blocks;
		} else {
			upiu[16 + 7] = (uint8_t)(cases[i].blocks >> 8);
			upiu[16 + 8] = (uint8_t)cases[i].blocks;
		}
		passed = hc_refusal(upiu, UTRD_CT_UFS | cases[i].dd, 1u << 0, false) == NULL;
		if (passed != cases[i].pass) {
			hc_say("ufs: native: the whitelist %s %s\n", passed ? "LETS THROUGH" : "refuses", cases[i].what);
			right = false;
		}
	}
	/* and what this file makes */
	{
		struct hc_cmd c;

		hc_make_read(&c, 0, 1, 12345, 64);
		right &= hc_refusal(c.upiu, c.dw0, 1u << 0, false) == NULL;
		hc_make_read(&c, 2, 1, 12345, 64);
		right &= hc_refusal(c.upiu, c.dw0, 1u << 0, false) != NULL;
		hc_make_tur(&c, 0, 0);
		right &= hc_refusal(c.upiu, c.dw0, 1u << 0, false) == NULL;
	}
	/* (the verdict first: a line is kept to 207 characters, and the list after it is long) */
	hc_say("ufs: native: the whitelist is %s, tried on %u commands made up and never sent\n", right ? "as it should be" : "WRONG",
	    (unsigned)(sizeof(cases) / sizeof(cases[0])) + 3);
	hc_say("ufs: native:   pass: READ(10/16), TEST UNIT READY, READ CAPACITY of LUN 0; refused: WRITE(10/16), UNMAP, a READ "
	    "with data to the device or the W flag, the RPMB/BOOT/device/REPORT LUNS units, LUN 3\n");
	hc_say("ufs: native:   refused too: FORMAT, START STOP, SYNCHRONIZE CACHE, WRITE BUFFER, SECURITY PROTOCOL, MODE SELECT, "
	    "query, task management, NOP\n");
	return right;
}

/* ---- one command in one slot ---- */

static void
hc_put(volatile uint32_t *to, const void *from, uint32_t bytes)
{
	for (uint32_t i = 0; i < bytes / 4; i++) {
		uint32_t w;

		memcpy(&w, (const uint8_t *)from + 4 * i, 4);
		to[i] = w;
	}
}

/*
 * Into the slot: the command UPIU, an empty response, the PRD table for bytes of the slot's
 * buffer, the descriptor -- only a command the whitelist passes, and only if what the slot then
 * holds is the same and passes again.
 */
static int
hc_place(struct hc_slot *s, const struct hc_cmd *c, uint32_t bytes)
{
	uint32_t n = 0, back[8];
	uint32_t dw0 = hc_irq_active ? (c->dw0 | UTRD_I) : c->dw0;

	if (!ufshc_permitted(c->upiu, dw0)) {
		return EPERM;
	}
	hc_put(s->ucd, c->upiu, sizeof(c->upiu));
	for (uint32_t i = sizeof(c->upiu) / 4; i < UCD_PRDT / 4; i++) {
		s->ucd[i] = 0;
	}
	for (uint32_t at = 0; at < bytes; at += PRD_MAX, n++) {
		volatile uint32_t *prd = s->ucd + (UCD_PRDT + 16 * n) / 4;
		uint64_t pa = s->data_pa + at;
		uint32_t len = bytes - at < PRD_MAX ? bytes - at : PRD_MAX;

		prd[0] = (uint32_t)pa;
		prd[1] = (uint32_t)(pa >> 32);
		prd[2] = 0;
		prd[3] = len - 1;
	}
	s->utrd[0] = dw0;
	s->utrd[1] = 0;
	s->utrd[2] = OCS_INVALID;
	s->utrd[3] = 0;
	s->utrd[4] = (uint32_t)s->ucd_pa;
	s->utrd[5] = (uint32_t)(s->ucd_pa >> 32);
	s->utrd[6] = ((UCD_RESPONSE / 4) << 16) | (UCD_RESPONSE / 4);   /* response: offset, length in dwords */
	s->utrd[7] = ((UCD_PRDT / 4) << 16) | n;                        /* PRD table: offset in dwords, entries */
	darwin_barrier();
	for (int i = 0; i < 8; i++) {
		back[i] = s->ucd[i];
	}
	if (memcmp(back, c->upiu, sizeof(back)) != 0 || s->utrd[0] != dw0 ||
	    !ufshc_permitted((const uint8_t *)back, s->utrd[0])) {
		hc_say("ufs: native: slot %u does not hold what was put in it: not rung\n", s->number);
		hc_refused++;
		return EPERM;
	}
	return 0;
}

/* The doorbell: only while this kernel's list is the one in, running, and (in UEFI-coop mode) loader not taking it back */
static int
hc_ring(struct hc_slot *s)
{
	uint32_t bit = 1u << s->number;
	boolean_t istate;
	bool ok;

	lck_mtx_lock(&hc_lock);
	istate = ml_set_interrupts_enabled(FALSE);
	ok = hc_in && (hc_proven || s->number == SLOT_PROOF) && !hc_closed && !hc_dead &&
	    (hc_standalone || *hc_loader.take_back == 0) &&
	    hc_read(UFSHC_UTRLBA) == hc_list_lo && hc_read(UFSHC_UTRLBAU) == hc_list_hi &&
	    (hc_read(UFSHC_UTRLRSR) & 1) != 0 && (hc_read(UFSHC_UTRLDBR) & bit) == 0;
	if (ok) {
		hc_write(UFSHC_UTRLDBR, bit);
	}
	ml_set_interrupts_enabled(istate);
	lck_mtx_unlock(&hc_lock);
	return ok ? 0 : ENXIO;
}

/*
 * ufs_native_hang=N (a test of the loader's side): once N reads are done, the thread that has just
 * rung a doorbell stops the kernel -- every processor spinning with interrupts off, this one
 * included -- with reads in flight and this kernel's list in. The heartbeat stops, and the
 * loader (or the watchdog) must take it from there.
 */
static uint32_t hc_hang_after;
static volatile uint32_t hc_hanging;

static void
hc_spin_forever(__unused void *parm)
{
	(void)ml_set_interrupts_enabled(FALSE);
	for (;;) {
		__builtin_arm_yield();
	}
}

static void
hc_hang(uint32_t slot)
{
	static int parm;

	/* (into the loader's log directly as well: a hung kernel's own log never comes back to it) */
	hc_say_late("ufs: native: ufs_native_hang=%u: the kernel stops HERE, every processor spinning with interrupts "
	    "off; slot %u just rung, doorbell %08x, %u reads in flight, this kernel's list in\n", hc_hang_after, slot,
	    hc_read(UFSHC_UTRLDBR), hc_in_flight);
	cpu_broadcast_xcall(NULL, TRUE, hc_spin_forever, &parm);
}

/* Nothing more is sent from here on; whoever waits for a slot is told. */
static void
hc_off(void)
{
	hc_dead = true;
	lck_mtx_lock(&hc_lock);
	wakeup(&hc_free);
	lck_mtx_unlock(&hc_lock);
}

/*
 * Waiting for the controller. Its interrupt stays off (UEFI's setting), so completions are seen
 * by reading UTRLDBR. A waiter looks at its own bit for a short while (hc_spin_us: a small read
 * is done by then), then sleeps; one poller thread looks for all who sleep and wakes each whose
 * slot is done. So the processors are not all taken by threads spinning on the doorbell, which
 * kept others -- one woken because the volume's lock came free, say -- from running.
 */
static volatile uint32_t hc_waiting;            /* slots whose waiters sleep (hc_lock) */
static uint32_t hc_done;                        /* slots the poller has seen done, not yet collected (hc_lock) */
static bool hc_poller_asleep;
static uint32_t hc_spin_us = 40;                /* boot-arg ufs_native_spin */
static uint64_t hc_sleeps, hc_poller_polls, hc_poller_rounds;

static void
hc_poller(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		uint32_t waiting, db, done;

		lck_mtx_lock(&hc_lock);
		while (hc_waiting == 0) {
			hc_poller_asleep = true;
			msleep((void *)&hc_waiting, &hc_lock, PRIBIO, "ufshc-poll", NULL);
		}
		hc_poller_asleep = false;
		waiting = hc_waiting;
		lck_mtx_unlock(&hc_lock);
		hc_poller_rounds++;
		/* until one of them is done, or another waiter comes */
		while (((db = hc_read(UFSHC_UTRLDBR)) & waiting) == waiting && hc_waiting == waiting) {
			hc_poller_polls++;
			__builtin_arm_yield();
		}
		done = waiting & ~db;
		if (done != 0) {
			lck_mtx_lock(&hc_lock);
			hc_done |= done;
			hc_waiting &= ~done;
			for (uint32_t m = done; m != 0; m &= m - 1) {
				wakeup(&hc_slots[__builtin_ctz(m)]);
			}
			lck_mtx_unlock(&hc_lock);
		}
	}
}

/* Until the controller is done with the slot's command; then whether it went well. */
/*
 * How long a waiter looks at its own bit before it sleeps (0: hc_spin_us). The data volume's requests are small and
 * one at a time, and the one asking waits for each: asleep, the poller's wake-up and its own came to milliseconds a
 * request under iOS's load (a 4 KB read 7 ms, against the tenth of that the flash takes) -- they look longer.
 */
static void
hc_isr(__unused void *context, __unused uint32_t intid)
{
	uint32_t is = hc_read(UFSHC_IS);
	uint32_t db = hc_read(UFSHC_UTRLDBR);
	uint32_t waiting = __atomic_load_n(&hc_irq_waiting, __ATOMIC_ACQUIRE);
	uint32_t done = waiting & ~db;

	if (is != 0) {
		hc_write(UFSHC_IS, is);
	}
	hc_irq_count++;
	if (is & IS_FATAL) {
		/* Wake all sleeping waiters so they notice the fault promptly. */
		done = waiting;
	}
	if (done != 0) {
		__atomic_fetch_and(&hc_irq_waiting, ~done, __ATOMIC_ACQ_REL);
		for (uint32_t m = done; m != 0; m &= m - 1) {
			wakeup(&hc_slots[__builtin_ctz(m)]);
		}
	}
}

static int
hc_complete_spin(struct hc_slot *s, const char *what, bool tur, uint32_t spin_us)
{
	uint64_t started = mach_absolute_time(), us;
	volatile const uint8_t *r = (volatile const uint8_t *)s->ucd + UCD_RESPONSE;
	uint32_t ocs, bit = 1u << s->number;
	uint32_t spin = spin_us != 0 ? spin_us : hc_spin_us;

	uint64_t polls = 1;

	while ((hc_read(UFSHC_UTRLDBR) & bit) && hc_us_since(started) < spin) {
		polls++;
		__builtin_arm_yield();
	}
	if (hc_read(UFSHC_UTRLDBR) & bit) {
		if (hc_irq_active) {
			struct timespec slice = { 0, 50000000 }; /* 50 ms fallback if IRQ wakeup raced */

			lck_mtx_lock(&hc_lock);
			hc_sleeps++;
			__atomic_fetch_or(&hc_irq_waiting, bit, __ATOMIC_RELEASE);
			while ((hc_read(UFSHC_UTRLDBR) & bit) != 0) {
				us = hc_us_since(started);
				if (us > TIMEOUT_MS * 1000ULL || (hc_read(UFSHC_IS) & IS_FATAL)) {
					bool fatal = (hc_read(UFSHC_IS) & IS_FATAL) != 0;

					__atomic_fetch_and(&hc_irq_waiting, ~bit, __ATOMIC_ACQ_REL);
					lck_mtx_unlock(&hc_lock);
					hc_say("ufs: native: slot %u (%s) failed/timed out (doorbell %08x, IS %08x, HCS %08x)\n",
					    s->number, what, hc_read(UFSHC_UTRLDBR), hc_read(UFSHC_IS), hc_read(UFSHC_HCS));
					hc_write(UFSHC_UTRLCLR, ~bit);
					if (fatal) {
						hc_write(UFSHC_IS, IS_FATAL);
					}
					return fatal ? EIO : ETIMEDOUT;
				}
				(void)msleep(s, &hc_lock, PRIBIO, "ufshc-irq", &slice);
			}
			__atomic_fetch_and(&hc_irq_waiting, ~bit, __ATOMIC_ACQ_REL);
			lck_mtx_unlock(&hc_lock);
		} else {
			struct timespec second = { 1, 0 };

			lck_mtx_lock(&hc_lock);
			hc_sleeps++;
			hc_waiting |= bit;
			if (hc_poller_asleep) {
				wakeup((void *)&hc_waiting);
			}
			while ((hc_done & bit) == 0) {
				(void)msleep(s, &hc_lock, PRIBIO, "ufshc-io", &second);
				us = hc_us_since(started);
				if ((hc_done & bit) == 0 && us > TIMEOUT_MS * 1000ULL) {
					hc_waiting &= ~bit;
					lck_mtx_unlock(&hc_lock);
					hc_say("ufs: native: slot %u (%s) not done in %u s (doorbell %08x, IS %08x, HCS %08x): "
					    "this path is off from now on\n", s->number, what, TIMEOUT_MS / 1000,
					    hc_read(UFSHC_UTRLDBR), hc_read(UFSHC_IS), hc_read(UFSHC_HCS));
					hc_off();
					return ETIMEDOUT;
				}
			}
			hc_done &= ~bit;
			lck_mtx_unlock(&hc_lock);
		}
	}
	darwin_barrier();
	os_atomic_add(&hc_polls, polls, relaxed);
	if (!tur) {
		os_atomic_add(&hc_wait_us, hc_us_since(started), relaxed);
	}
	ocs = s->utrd[2] & 0xff;
	if (ocs != OCS_SUCCESS || (r[0] & 0x3f) != UPIU_RESPONSE || r[3] != s->number || r[6] != 0 ||
	    (r[7] != 0 && !(tur && r[7] == 0x02))) {
		/* sense data follows the 32 bytes of the header: its length (2), then the fixed format */
		hc_say("ufs: native: slot %u (%s): OCS %x, response %02x tag %02x, response %02x status %02x, "
		    "sense key %x asc %02x ascq %02x\n", s->number, what, ocs, r[0], r[3], r[6], r[7],
		    r[34 + 2] & 0x0f, r[34 + 12], r[34 + 13]);
		if (!tur) {
			os_atomic_inc(&hc_errors, relaxed);
		}
		return EIO;
	}
	/* a good status, and the device moved fewer bytes than were asked for (or more): the rest of the buffer is the last
	 * read's, not this one's -- the response's underflow and overflow flags, and its residual count */
	if (!tur && ((r[1] & (UPIU_FLAG_UNDERFLOW | UPIU_FLAG_OVERFLOW)) != 0 || (r[12] | r[13] | r[14] | r[15]) != 0)) {
		hc_say("ufs: native: slot %u (%s): the device moved %s bytes than asked for (flags %02x, residual %u): not taken\n",
		    s->number, what, (r[1] & UPIU_FLAG_OVERFLOW) ? "more" : "fewer", r[1],
		    (uint32_t)r[12] << 24 | (uint32_t)r[13] << 16 | (uint32_t)r[14] << 8 | r[15]);
		os_atomic_inc(&hc_errors, relaxed);
		return EIO;
	}
	return 0;
}

static int
hc_complete(struct hc_slot *s, const char *what, bool tur)
{
	return hc_complete_spin(s, what, tur, 0);
}

static struct hc_slot *
hc_take(bool wait)
{
	struct hc_slot *s = NULL;
	uint64_t t0 = mach_absolute_time();

	lck_mtx_lock(&hc_lock);
	hc_lock_ticks += mach_absolute_time() - t0;
	if (hc_free == 0 && wait && !hc_dead && hc_in) {
		uint64_t w0 = mach_absolute_time();

		hc_slot_waits++;
		while (hc_free == 0 && wait && !hc_dead && hc_in) {
			msleep(&hc_free, &hc_lock, PRIBIO, "ufshc", NULL);
		}
		hc_slot_wait_ticks += mach_absolute_time() - w0;
	}
	if (hc_free != 0 && hc_in && !hc_dead) {
		uint32_t i = (uint32_t)__builtin_ctz(hc_free), f;

		hc_free &= ~(1u << i);
		s = &hc_slots[i];
		f = ++hc_in_flight;
		if (f > hc_most_in_flight) {
			hc_most_in_flight = f;
		}
		hc_flight_hist[f <= 1 ? 0 : f <= 2 ? 1 : f <= 4 ? 2 : f <= 8 ? 3 : f <= 16 ? 4 : 5]++;
	}
	lck_mtx_unlock(&hc_lock);
	return s;
}

static void
hc_give(struct hc_slot *s)
{
	uint32_t bit = 1u << (s - hc_slots);

	lck_mtx_lock(&hc_lock);
	if ((hc_retired & bit) == 0) {
		hc_free |= bit;
	}
	hc_in_flight--;
	if (hc_free == 0 && hc_in_flight == 0) {
		hc_dead = true;                 /* (every slot retired: nothing left to read with) */
	}
	wakeup(&hc_free);
	lck_mtx_unlock(&hc_lock);
}

/*
 * Bytes [offset, offset + len) of logical unit lun into dst: the blocks that cover them, a slot's
 * buffer at a time, with as many slots in flight at once as are free (at least one), the wanted
 * bytes copied out of each as it is done.
 */
int
ufshc_read(uint8_t lun, uint64_t offset, uint8_t *dst, uint64_t len)
{
	return ufshc_read_spin(lun, offset, dst, len, 0);
}

int
ufshc_read_spin(uint8_t lun, uint64_t offset, uint8_t *dst, uint64_t len, uint32_t spin_us)
{
	struct {
		struct hc_slot *slot;
		uint64_t lba;
		uint32_t blocks, skip, take;
		uint8_t *to;
	} q[SLOTS];
	uint32_t head = 0, tail = 0, per = hc_slot_buffer / BLOCK;
	int error = 0;

	if (!hc_usable || !hc_in || hc_dead || hc_closed) {
		return ENXIO;
	}
	while ((len > 0 && error == 0) || head != tail) {
		/* as many more reads as there are free slots (and one, waiting for it, if none is in flight) */
		while (len > 0 && error == 0 && tail - head < SLOTS) {
			uint64_t first = offset / BLOCK, skip = offset % BLOCK;
			uint64_t blocks = (skip + len + BLOCK - 1) / BLOCK, take;
			struct hc_slot *s = hc_take(head == tail);
			struct hc_cmd c;
			int e;

			if (s == NULL) {
				if (head == tail) {
					error = ENXIO;                  /* the path went off while waiting */
				}
				break;
			}
			if (blocks > per) {
				blocks = per;
			}
			take = blocks * BLOCK - skip;
			if (take > len) {
				take = len;
			}
			hc_make_read(&c, lun, (uint8_t)s->number, first, (uint32_t)blocks);
			/* nothing of the buffer is left in a cache to be written back over what the controller writes */
			FlushPoC_DcacheRegion((vm_offset_t)s->data, (size_t)blocks * BLOCK);
			e = hc_place(s, &c, (uint32_t)blocks * BLOCK);
			if (e == 0) {
				e = hc_ring(s);
			}
			if (e == 0 && hc_hang_after != 0 && hc_requests >= hc_hang_after &&
			    os_atomic_cmpxchg(&hc_hanging, 0, 1, relaxed)) {
				hc_hang(s->number);
			}
			if (e != 0) {
				hc_give(s);
				error = e;
				break;
			}
			q[tail % SLOTS].slot = s;
			q[tail % SLOTS].lba = first;
			q[tail % SLOTS].blocks = (uint32_t)blocks;
			q[tail % SLOTS].skip = (uint32_t)skip;
			q[tail % SLOTS].take = (uint32_t)take;
			q[tail % SLOTS].to = dst;
			tail++;
			offset += take;
			dst += take;
			len -= take;
		}
		/* the oldest one done, copied out, its slot free again */
		if (head != tail) {
			typeof(q[0]) *e = &q[head % SLOTS];
			char what[64];
			int r;

			snprintf(what, sizeof(what), "LUN %u, blocks %llu..%llu", lun, e->lba, e->lba + e->blocks - 1);
			r = hc_complete_spin(e->slot, what, false, spin_us);
			if (r == 0) {
				FlushPoC_DcacheRegion((vm_offset_t)e->slot->data, (size_t)e->blocks * BLOCK);
				os_atomic_inc(&hc_requests, relaxed);
				os_atomic_add(&hc_bytes, (uint64_t)e->blocks * BLOCK, relaxed);
				if (error == 0) {
					memcpy(e->to, e->slot->data + e->skip, e->take);
				}
			} else if (error == 0) {
				error = r;
			}
			if (r != ETIMEDOUT) {
				hc_give(e->slot);                       /* (a slot that never came back is not used again) */
			}
			head++;
		}
	}
	return error;
}

/*
 * The write list tried, before a window is taken, on commands made up and never sent, against a window made up
 * too (LUN 0, blocks 1000..1999): what must pass and what must not. Pure bytes.
 */
static bool
hc_write_selftest(void)
{
	static const struct {
		uint8_t flags, lun, op, cdb1;
		uint64_t lba;
		uint32_t blocks, expected, dd;
		bool pass;
		const char *what;
	} cases[] = {
		{ UPIU_FLAG_WRITE, 0, 0x2a, 0, 1000, 1, 4096, UTRD_DD_OUT, true, "WRITE(10) of the window's first block" },
		{ UPIU_FLAG_WRITE, 0, 0x2a, 0, 1999, 1, 4096, UTRD_DD_OUT, true, "WRITE(10) of the window's last block" },
		{ UPIU_FLAG_WRITE, 0, 0x2a, 0x08, 1500, 64, 64 * 4096, UTRD_DD_OUT, true, "WRITE(10) with FUA" },
		{ UPIU_FLAG_WRITE, 0, 0x8a, 0, 1000, 1, 4096, UTRD_DD_OUT, true, "WRITE(16) inside the window" },
		{ UPIU_FLAG_WRITE, 0, 0x8a, 0, 999, 1, 4096, UTRD_DD_OUT, false, "WRITE(16) before the window" },
		{ UPIU_FLAG_WRITE, 0, 0x8a, 0, 2000, 1, 4096, UTRD_DD_OUT, false, "WRITE(16) after the window" },
		{ UPIU_FLAG_WRITE, 0, 0x8a, 0, 1000, 2, 4096, UTRD_DD_OUT, false, "WRITE(16) with wrong expected bytes" },
		{ 0, 0, 0x35, 0, 0, 0, 0, UTRD_DD_NONE, true, "SYNCHRONIZE CACHE(10) of the unit" },
		{ 0, 0, 0x35, 0, 1200, 10, 0, UTRD_DD_NONE, true, "SYNCHRONIZE CACHE(10) of blocks in the window" },
		{ UPIU_FLAG_WRITE, 0, 0x2a, 0, 999, 1, 4096, UTRD_DD_OUT, false, "WRITE(10) of the block before the window" },
		{ UPIU_FLAG_WRITE, 0, 0x2a, 0, 2000, 1, 4096, UTRD_DD_OUT, false, "WRITE(10) of the block after the window" },
		{ UPIU_FLAG_WRITE, 0, 0x2a, 0, 1990, 11, 11 * 4096, UTRD_DD_OUT, false, "WRITE(10) over the window's end" },
		{ UPIU_FLAG_WRITE, 0, 0x2a, 0, 0, 1, 4096, UTRD_DD_OUT, false, "WRITE(10) of block 0" },
		{ UPIU_FLAG_WRITE, 0, 0x2a, 0, 1000, 0, 0, UTRD_DD_OUT, false, "WRITE(10) of no blocks" },
		{ UPIU_FLAG_WRITE, 0, 0x2a, 0, 1000, 2, 4096, UTRD_DD_OUT, false, "WRITE(10) of a length other than expected" },
		{ UPIU_FLAG_WRITE, 3, 0x2a, 0, 1000, 1, 4096, UTRD_DD_OUT, false, "WRITE(10) of LUN 3" },
		{ UPIU_FLAG_WRITE, 0xc4, 0x2a, 0, 1000, 1, 4096, UTRD_DD_OUT, false, "WRITE(10) of the RPMB unit" },
		{ UPIU_FLAG_WRITE, 0xb0, 0x2a, 0, 1000, 1, 4096, UTRD_DD_OUT, false, "WRITE(10) of the BOOT unit" },
		{ UPIU_FLAG_WRITE, 0xd0, 0x2a, 0, 1000, 1, 4096, UTRD_DD_OUT, false, "WRITE(10) of the device unit" },
		{ UPIU_FLAG_WRITE, 0x80, 0x2a, 0, 1000, 1, 4096, UTRD_DD_OUT, false, "WRITE(10) of a well-known LUN 0" },
		{ UPIU_FLAG_WRITE, 0, 0x2a, 0xe0, 1000, 1, 4096, UTRD_DD_OUT, false, "WRITE(10) with a protection field" },
		{ UPIU_FLAG_WRITE | UPIU_FLAG_READ, 0, 0x2a, 0, 1000, 1, 4096, UTRD_DD_OUT, false, "WRITE(10) with the R flag" },
		{ UPIU_FLAG_READ, 0, 0x2a, 0, 1000, 1, 4096, UTRD_DD_OUT, false, "WRITE(10) with only the R flag" },
		{ UPIU_FLAG_WRITE, 0, 0x2a, 0, 1000, 1, 4096, UTRD_DD_IN, false, "WRITE(10) with data from the device" },
		{ UPIU_FLAG_WRITE, 0, 0x2a, 0, 1000, 1, 4096, UTRD_DD_MASK, false, "WRITE(10) with direction 3" },
		{ UPIU_FLAG_WRITE, 0, 0x42, 0, 0, 0, 24, UTRD_DD_OUT, false, "UNMAP" },
		{ UPIU_FLAG_WRITE, 0, 0x41, 0, 1000, 1, 4096, UTRD_DD_OUT, false, "WRITE SAME(10)" },
		{ UPIU_FLAG_WRITE, 0, 0x3b, 0, 0, 0, 4096, UTRD_DD_OUT, false, "WRITE BUFFER" },
		{ 0, 0, 0x04, 0, 0, 0, 0, UTRD_DD_NONE, false, "FORMAT UNIT" },
		{ 0, 0, 0x1b, 0, 0, 0, 0, UTRD_DD_NONE, false, "START STOP UNIT" },
		{ 0, 3, 0x35, 0, 0, 0, 0, UTRD_DD_NONE, false, "SYNCHRONIZE CACHE(10) of LUN 3" },
		{ 0, 0, 0x35, 0, 0, 0, 4096, UTRD_DD_OUT, false, "SYNCHRONIZE CACHE(10) with data" },
		{ 0, 0, 0x35, 0, 10, 10, 0, UTRD_DD_NONE, false, "SYNCHRONIZE CACHE(10) outside the window" },
	};
	bool right = true;

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		uint8_t upiu[32] = { 0 };
		bool passed;

		upiu[0] = UPIU_COMMAND;
		upiu[1] = cases[i].flags;
		upiu[2] = cases[i].lun;
		upiu[12] = (uint8_t)(cases[i].expected >> 24);
		upiu[13] = (uint8_t)(cases[i].expected >> 16);
		upiu[14] = (uint8_t)(cases[i].expected >> 8);
		upiu[15] = (uint8_t)cases[i].expected;
		upiu[16] = cases[i].op;
		upiu[17] = cases[i].cdb1;
		if (cases[i].op == 0x8a) {
			upiu[18] = (uint8_t)(cases[i].lba >> 56);
			upiu[19] = (uint8_t)(cases[i].lba >> 48);
			upiu[20] = (uint8_t)(cases[i].lba >> 40);
			upiu[21] = (uint8_t)(cases[i].lba >> 32);
			upiu[22] = (uint8_t)(cases[i].lba >> 24);
			upiu[23] = (uint8_t)(cases[i].lba >> 16);
			upiu[24] = (uint8_t)(cases[i].lba >> 8);
			upiu[25] = (uint8_t)cases[i].lba;
			upiu[26] = (uint8_t)(cases[i].blocks >> 24);
			upiu[27] = (uint8_t)(cases[i].blocks >> 16);
			upiu[28] = (uint8_t)(cases[i].blocks >> 8);
			upiu[29] = (uint8_t)cases[i].blocks;
		} else {
			upiu[18] = (uint8_t)(cases[i].lba >> 24);
			upiu[19] = (uint8_t)(cases[i].lba >> 16);
			upiu[20] = (uint8_t)(cases[i].lba >> 8);
			upiu[21] = (uint8_t)cases[i].lba;
			upiu[23] = (uint8_t)(cases[i].blocks >> 8);
			upiu[24] = (uint8_t)cases[i].blocks;
		}
		passed = hc_write_refusal(upiu, UTRD_CT_UFS | cases[i].dd, 0, 1000, 2000) == NULL;
		if (passed != cases[i].pass) {
			hc_say("ufs: native: the write list %s %s\n", passed ? "LETS THROUGH" : "refuses", cases[i].what);
			right = false;
		}
		/* and the read list lets none of them through */
		if (hc_refusal(upiu, UTRD_CT_UFS | cases[i].dd, 0xff, false) == NULL) {
			hc_say("ufs: native: the READ list lets through %s\n", cases[i].what);
			right = false;
		}
	}
	/* no window: nothing passes; plus 64-bit WRITE(16) and multi-window checks */
	{
		struct hc_cmd c;
		struct hc_write_window wins[2] = {
			{ .lun = 0, .first = 1000, .end = 2000 },
			{ .lun = 0, .first = 0x100000000ULL, .end = 0x100000400ULL },
		};

		hc_make_write(&c, 0, 1, 1000, 1);
		right &= hc_write_refusal_wins(c.upiu, c.dw0, wins, 2) == NULL;
		right &= hc_write_refusal(c.upiu, c.dw0, 0xff, 1000, 2000) != NULL;
		right &= hc_write_refusal(c.upiu, c.dw0, 0, 0, 0) != NULL;
		hc_make_write(&c, 0, 1, 2000, 1);
		right &= hc_write_refusal_wins(c.upiu, c.dw0, wins, 2) != NULL;
		hc_make_write(&c, 0, 1, 0x100000100ULL, 4);
		right &= hc_write_refusal_wins(c.upiu, c.dw0, wins, 2) == NULL;
		hc_make_write(&c, 0, 1, 0x100000500ULL, 4);
		right &= hc_write_refusal_wins(c.upiu, c.dw0, wins, 2) != NULL;
		hc_make_sync(&c, 0, 1);
		right &= hc_write_refusal_wins(c.upiu, c.dw0, wins, 2) == NULL;
		hc_make_sync(&c, 1, 1);
		right &= hc_write_refusal_wins(c.upiu, c.dw0, wins, 2) != NULL;
	}
	hc_say("ufs: native: the write list tried on %u commands made up and never sent, against a window made up: %s\n",
	    (unsigned)(sizeof(cases) / sizeof(cases[0])) + 8, right ? "as it should" : "WRONG");
	return right;
}

/*
 * Register an allowed write window [first, end) on LUN lun. Up to MAX_WRITE_WINDOWS partitions
 * (e.g. darwin_root + darwin_var) may be opened once for writing; Android/firmware partitions stay blocked.
 */
int
ufshc_add_write_window(uint8_t lun, uint64_t first, uint64_t end)
{
	if (lun >= 8 || end <= first) {
		return EINVAL;
	}
	for (uint32_t i = 0; i < hc_write_window_count; i++) {
		if (hc_write_windows[i].lun == lun && hc_write_windows[i].first == first &&
		    hc_write_windows[i].end == end) {
			return 0;
		}
	}
	if (hc_write_window_count >= MAX_WRITE_WINDOWS) {
		return ENOSPC;
	}
	if (hc_write_window_count == 0 && !hc_write_selftest()) {
		hc_say("ufs: native: no window for writes: the write list is wrong\n");
		return EPERM;
	}
	lck_mtx_lock(&hc_lock);
	if (hc_write_window_count == 0) {
		hc_write_lun = lun;
		hc_write_first = first;
		hc_write_end = end;
	}
	hc_write_windows[hc_write_window_count++] = (struct hc_write_window){
		.lun = lun, .first = first, .end = end,
	};
	lck_mtx_unlock(&hc_lock);
	hc_say("ufs: native: writes may go to LUN %u, blocks %llu..%llu (%llu MB)\n", lun, first, end - 1,
	    (end - first) * BLOCK >> 20);
	return 0;
}

/* Single-window compatibility wrapper: registers the first window or checks it matches. */
int
ufshc_set_write_window(uint8_t lun, uint64_t first, uint64_t end)
{
	if (hc_write_window_count != 0) {
		return hc_write_lun == lun && hc_write_first == first && hc_write_end == end ? 0 : EPERM;
	}
	return ufshc_add_write_window(lun, first, end);
}

bool
ufshc_can_write(void)
{
	return hc_usable && hc_in && !hc_dead && !hc_closed && hc_write_window_count != 0;
}

/*
 * Whole blocks [offset, offset + len) of logical unit lun written from src: a slot's buffer at a time, as many
 * slots in flight as are free; each one's command made, judged by both lists, put in the slot and rung -- it
 * must be inside a registered window, or it goes nowhere.
 */
int
ufshc_write(uint8_t lun, uint64_t offset, const uint8_t *src, uint64_t len)
{
	struct hc_slot *q[SLOTS];
	uint64_t qlba[SLOTS];
	uint32_t qblocks[SLOTS];
	uint32_t head = 0, tail = 0, per = hc_slot_buffer / BLOCK;
	uint64_t started = mach_absolute_time();
	int error = 0;

	if (!ufshc_can_write()) {
		return ENXIO;
	}
	if (offset % BLOCK != 0 || len % BLOCK != 0) {
		return EINVAL;
	}
	while ((len > 0 && error == 0) || head != tail) {
		while (len > 0 && error == 0 && tail - head < SLOTS) {
			uint64_t first = offset / BLOCK, blocks = len / BLOCK;
			struct hc_slot *s = hc_take(head == tail);
			struct hc_cmd c;
			int e;

			if (s == NULL) {
				if (head == tail) {
					error = ENXIO;
				}
				break;
			}
			if (blocks > per) {
				blocks = per;
			}
			memcpy(s->data, src, (size_t)blocks * BLOCK);
			/* out of this core's cache before the controller reads it */
			FlushPoC_DcacheRegion((vm_offset_t)s->data, (size_t)blocks * BLOCK);
			hc_make_write(&c, lun, (uint8_t)s->number, first, (uint32_t)blocks);
			e = hc_place(s, &c, (uint32_t)blocks * BLOCK);
			if (e == 0) {
				e = hc_ring(s);
			}
			if (e != 0) {
				hc_give(s);
				error = e;
				break;
			}
			q[tail % SLOTS] = s;
			qlba[tail % SLOTS] = first;
			qblocks[tail % SLOTS] = (uint32_t)blocks;
			tail++;
			offset += blocks * BLOCK;
			src += blocks * BLOCK;
			len -= blocks * BLOCK;
		}
		if (head != tail) {
			char what[64];
			int r;

			snprintf(what, sizeof(what), "a write of LUN %u, blocks %llu..%llu", lun, qlba[head % SLOTS],
			    qlba[head % SLOTS] + qblocks[head % SLOTS] - 1);
			r = hc_complete_spin(q[head % SLOTS], what, false, 2000);
			if (r == 0) {
				os_atomic_inc(&hc_writes, relaxed);
				os_atomic_add(&hc_write_bytes, (uint64_t)qblocks[head % SLOTS] * BLOCK, relaxed);
			} else if (error == 0) {
				error = r;
			}
			if (r != ETIMEDOUT) {
				hc_give(q[head % SLOTS]);
			}
			head++;
		}
	}
	if (error != 0) {
		os_atomic_inc(&hc_write_errors, relaxed);
	}
	os_atomic_add(&hc_write_wait_us, hc_us_since(started), relaxed);
	return error;
}

static bool
hc_slot_unit_attention(const struct hc_slot *s)
{
	const uint8_t *r = (const uint8_t *)s->ucd + UCD_RESPONSE;
	uint32_t ocs = s->utrd[2] & 0xff;

	return ocs == OCS_SUCCESS && (r[0] & 0x3f) == UPIU_RESPONSE && r[3] == s->number && r[6] == 0 &&
	    r[7] == 0x02 && (r[34 + 2] & 0x0f) == 0x06;
}

/* The unit's write cache to the flash (SYNCHRONIZE CACHE(10)): what was written before it is stored when it is done */
int
ufshc_flush(uint8_t lun)
{
	int e = ENXIO;

	if (!ufshc_can_write()) {
		return ENXIO;
	}
	for (unsigned attempt = 0; attempt < 2; attempt++) {
		struct hc_slot *s;
		struct hc_cmd c;
		bool ua = false;

		if ((s = hc_take(true)) == NULL) {
			return ENXIO;
		}
		hc_make_sync(&c, lun, (uint8_t)s->number);
		e = hc_place(s, &c, 0);
		if (e == 0) {
			e = hc_ring(s);
		}
		if (e == 0) {
			e = hc_complete_spin(s, "SYNCHRONIZE CACHE", false, 5000);
			if (e == 0) {
				os_atomic_inc(&hc_flushes, relaxed);
			} else if (e == EIO) {
				ua = hc_slot_unit_attention(s);
			}
		}
		if (e != ETIMEDOUT) {
			hc_give(s);
		}
		if (e == 0 || !ua) {
			break;
		}
	}
	return e;
}

/* ---- the proof, and the switches ---- */

/* UEFI's slot 0 holds a read (what the controller would run were it to take no notice of this list) */
static const char *
hc_uefi_slot0(uint8_t *upiu, uint32_t *dw0)
{
	uint64_t ucd = (uint64_t)hc_uefi_list[5] << 32 | hc_uefi_list[4];
	volatile const uint8_t *u;

	*dw0 = hc_uefi_list[0];
	if (ucd < hc_uefi_map_pa || ucd + 32 > hc_uefi_map_pa + hc_uefi_map_size) {
		return "UEFI's command descriptor is not where it was";
	}
	u = (volatile const uint8_t *)(hc_uefi_map_va + (ucd - hc_uefi_map_pa));
	for (int i = 0; i < 32; i++) {
		upiu[i] = u[i];
	}
	return hc_refusal(upiu, *dw0, 0xff, true) == NULL ? NULL : "UEFI's slot 0 does not hold a read";
}

/* This kernel's slot 0: TEST UNIT READY rung, and its status must come back in this list */
static int
hc_prove(void)
{
	struct hc_slot *s = &hc_slots[SLOT_PROOF];
	struct hc_cmd c;
	uint32_t ocs;
	int e;

	hc_make_tur(&c, (uint8_t)__builtin_ctz(hc_lun_mask), SLOT_PROOF);
	e = hc_place(s, &c, 0);
	if (e == 0) {
		e = hc_ring(s);
	}
	if (e == 0) {
		e = hc_complete(s, "the proof's TEST UNIT READY", true);
	}
	ocs = s->utrd[2] & 0xff;
	hc_proofs++;
	if (e != 0 || ocs != OCS_SUCCESS) {
		hc_say("ufs: native: proof FAILED (%d): this list's slot 0 has OCS %x after its doorbell -- the controller "
		    "did not run it from this list\n", e, ocs);
		return e != 0 ? e : EIO;
	}
	lck_mtx_lock(&hc_lock);
	hc_proven = true;
	lck_mtx_unlock(&hc_lock);
	hc_say("ufs: native: proof: TEST UNIT READY in this list's slot 0 came back here (OCS 0, response %02x, status %02x)\n",
	    ((volatile const uint8_t *)s->ucd)[UCD_RESPONSE + 6], ((volatile const uint8_t *)s->ucd)[UCD_RESPONSE + 7]);
	return 0;
}

struct hc_put_back_result {
	uint32_t db_before, db_after_clear, lo, hi, rsr, db, is, cnr, cnr_ours;
	bool cleared, ok;
};

/*
 * UEFI's list back into the controller: what is in flight waited for (1 s), cleared if it does
 * not finish (every slot of this list is this kernel's), the list stopped, UEFI's address
 * written, the list started, read back. Interrupts off, no locks, no printing (the quiesce).
 */
static void
hc_put_back(struct hc_put_back_result *r)
{
	uint64_t t;

	bzero(r, sizeof(*r));
	for (t = mach_absolute_time(); (r->db_before = hc_read(UFSHC_UTRLDBR)) != 0 && hc_us_since(t) < 1000000;) {
		__builtin_arm_yield();
	}
	if (r->db_before != 0 && hc_read(UFSHC_UTRLBA) == hc_list_lo && hc_read(UFSHC_UTRLBAU) == hc_list_hi) {
		r->cleared = true;
		hc_retired |= r->db_before;     /* (the device is not told: it may yet finish them) */
		hc_free &= ~r->db_before;
		hc_write(UFSHC_UTRLCLR, 0);
		for (t = mach_absolute_time(); (r->db_after_clear = hc_read(UFSHC_UTRLDBR)) != 0 && hc_us_since(t) < 1000000;) {
			__builtin_arm_yield();
		}
	}
	/* the completion notifications this kernel's requests left: exactly those bits, written with ones */
	r->cnr_ours = hc_read(UFSHC_UTRLCNR) & ~hc_cnr_in;
	if (r->cnr_ours != 0) {
		hc_write(UFSHC_UTRLCNR, r->cnr_ours);
	}
	hc_write(UFSHC_UTRLRSR, 0);
	for (t = mach_absolute_time(); (hc_read(UFSHC_UTRLRSR) & 1) && hc_us_since(t) < 5000;) {
		__builtin_arm_yield();
	}
	hc_write(UFSHC_UTRLBA, hc_loader.uefi_lo);
	hc_write(UFSHC_UTRLBAU, hc_loader.uefi_hi);
	hc_write(UFSHC_UTRLRSR, 1);
	r->lo = hc_read(UFSHC_UTRLBA);
	r->hi = hc_read(UFSHC_UTRLBAU);
	r->rsr = hc_read(UFSHC_UTRLRSR);
	r->db = hc_read(UFSHC_UTRLDBR);
	r->is = hc_read(UFSHC_IS);
	r->cnr = hc_read(UFSHC_UTRLCNR);
	r->ok = r->lo == hc_loader.uefi_lo && r->hi == hc_loader.uefi_hi && (r->rsr & 1);
	if (r->ok) {
		*hc_loader.list_in = 0;
		(*hc_loader.switched_out)++;
		hc_switch_out_count++;
	}
}

static void
hc_put_back_print(const char *why, const struct hc_put_back_result *r, bool late)
{
	void (*say)(const char *, ...) = late ? hc_say_late : hc_say;

	if (r->cleared) {
		say("ufs: native: %s: doorbell %08x did not clear in 1 s: this kernel's slots cleared (UTRLCLR), doorbell "
		    "then %08x\n", why, r->db_before, r->db_after_clear);
	}
	say("ufs: native: %s: transfer list %s UEFI's %08x:%08x (run %u, doorbell %08x; IS %08x, at the switch %08x; "
	    "completion %08x after clearing this kernel's %08x, at the switch %08x%s)\n", why, r->ok ? "back to" :
	    "NOT BACK TO", r->hi, r->lo, r->rsr, r->db, r->is, hc_is_in, r->cnr, r->cnr_ours, hc_cnr_in,
	    r->cnr == hc_cnr_in ? ", as it was" : ", NOT AS IT WAS");
}

/*
 * This kernel's list into the controller (the caller holds the loader's mailbox: nothing is asked
 * of UEFI meanwhile). prove: then slot 0's TEST UNIT READY, before anything is read.
 */
int
ufshc_switch_in(bool prove)
{
	uint32_t lo, hi, db, rsr, hcs, uefi_dw0 = 0;
	uint8_t uefi_upiu[32] = { 0 };
	const char *no = NULL;
	struct hc_put_back_result undo;
	boolean_t istate;
	bool undone = false;

	if (!hc_usable || hc_dead || hc_closed) {
		return ENXIO;
	}
	if (hc_standalone) {
		return hc_in ? 0 : ENXIO;
	}
	lck_mtx_lock(&hc_lock);
	if (hc_in) {
		lck_mtx_unlock(&hc_lock);
		return 0;
	}
	istate = ml_set_interrupts_enabled(FALSE);
	if (*hc_loader.take_back != 0) {
		no = "the loader has taken the controller back";
	} else if (hc_retired & (1u << SLOT_PROOF)) {
		no = "the proof's slot was cleared once, and its command may yet come back";
	} else {
		no = hc_uefi_slot0(uefi_upiu, &uefi_dw0);
	}
	lo = hc_read(UFSHC_UTRLBA);
	hi = hc_read(UFSHC_UTRLBAU);
	db = hc_read(UFSHC_UTRLDBR);
	rsr = hc_read(UFSHC_UTRLRSR);
	hcs = hc_read(UFSHC_HCS);
	if (no == NULL) {
		if (lo != hc_loader.uefi_lo || hi != hc_loader.uefi_hi) {
			no = "the controller's list is not UEFI's";
		} else if (db != 0) {
			no = "a request in flight";
		} else if ((rsr & 1) == 0 || (hcs & HCS_UTRLRDY) == 0) {
			no = "the list is not running, or not ready";
		}
	}
	if (no == NULL) {
		uint64_t t;

		hc_is_in = hc_read(UFSHC_IS);
		hc_cnr_in = hc_read(UFSHC_UTRLCNR);
		hc_write(UFSHC_UTRLRSR, 0);
		for (t = mach_absolute_time(); (hc_read(UFSHC_UTRLRSR) & 1) && hc_us_since(t) < 5000;) {
			__builtin_arm_yield();
		}
		if (hc_read(UFSHC_UTRLRSR) & 1) {
			no = "the list did not stop";
			hc_write(UFSHC_UTRLRSR, 1);     /* (UEFI's list, running, as it was) */
		} else {
			hc_write(UFSHC_UTRLBA, hc_list_lo);
			hc_write(UFSHC_UTRLBAU, hc_list_hi);
			hc_write(UFSHC_UTRLRSR, 1);
			lo = hc_read(UFSHC_UTRLBA);
			hi = hc_read(UFSHC_UTRLBAU);
			rsr = hc_read(UFSHC_UTRLRSR);
			if (lo != hc_list_lo || hi != hc_list_hi || (rsr & 1) == 0) {
				no = "the controller did not take this list";
				hc_put_back(&undo);
				undone = true;
				hc_lost = !undo.ok;
			} else {
				hc_in = true;
				hc_proven = !prove;     /* (no read is rung before the proof has come back) */
				*hc_loader.cnr_at_switch = hc_cnr_in;
				*hc_loader.list_in = 1;
				(*hc_loader.switched_in)++;
				hc_switch_in_count++;
			}
		}
	}
	ml_set_interrupts_enabled(istate);
	lck_mtx_unlock(&hc_lock);
	if (undone) {
		hc_put_back_print("undoing", &undo, false);
		if (!undo.ok) {
			hc_say("ufs: native: this kernel's list may still be in the controller: nothing more is asked of UEFI's driver, "
			    "nor of this one, until the phone restarts\n");
			hc_off();
		}
	}
	if (no != NULL) {
		hc_say("ufs: native: this kernel's list not put in: %s (list %08x:%08x, doorbell %08x, run %08x, HCS %08x; UEFI's "
		    "slot 0 %08x, CDB %02x)\n", no, hi, lo, db, rsr, hcs, uefi_dw0, uefi_upiu[16]);
		return EIO;
	}
	hc_say("ufs: native: transfer list switched from UEFI's %08x:%08x to this kernel's %08x:%08x (doorbell 0, run %u; "
	    "IS %08x, completion %08x; UEFI's slot 0 holds a read: %08x, CDB %02x)\n", hc_loader.uefi_hi,
	    hc_loader.uefi_lo, hi, lo, rsr, hc_is_in, hc_cnr_in, uefi_dw0, uefi_upiu[16]);
	if (prove) {
		int e = hc_prove();

		if (e != 0) {
			ufshc_switch_out("after the failed proof");
			hc_off();
			return e;
		}
	}
	return 0;
}

/* UEFI's list back (the caller holds the loader's mailbox) */
int
ufshc_switch_out(const char *why)
{
	struct hc_put_back_result r;
	uint64_t started;
	boolean_t istate;

	if (hc_standalone) {
		return 0;
	}

	lck_mtx_lock(&hc_lock);
	if (!hc_in) {
		lck_mtx_unlock(&hc_lock);
		return 0;
	}
	hc_in = false;                          /* nothing more is rung */
	wakeup(&hc_free);
	lck_mtx_unlock(&hc_lock);
	/* what is in flight finishes (whoever waits for it sees it done) */
	for (started = mach_absolute_time(); hc_read(UFSHC_UTRLDBR) != 0 && hc_us_since(started) < 2000000;) {
		IOSleep(1);
	}
	lck_mtx_lock(&hc_lock);
	istate = ml_set_interrupts_enabled(FALSE);
	hc_put_back(&r);
	ml_set_interrupts_enabled(istate);
	lck_mtx_unlock(&hc_lock);
	hc_put_back_print(why, &r, false);
	if (!r.ok) {
		hc_lost = true;
		hc_say("ufs: native: this kernel's list may still be in the controller: nothing more is asked of UEFI's driver, "
		    "nor of this one, until the phone restarts\n");
		hc_off();
		return EIO;
	}
	return 0;
}

/* this kernel's list is in the controller -- or may be: one not seen to go back counts as in (UEFI's driver must not ring) */
bool
ufshc_list_in(void)
{
	return hc_in || hc_lost;
}

bool
ufshc_available(void)
{
	return hc_usable && !hc_dead && !hc_closed;
}

void
ufshc_set_luns(uint32_t mask)
{
	hc_lun_mask = mask & 0xff;
}

static void
hc_report(const char *when, bool late)
{
	(late ? hc_say_late : hc_say)("ufs: native: %s: %llu reads, %llu errors, %llu bytes, %llu ms waiting (summed over reads), at most %llu "
	    "in flight, %llu refused, list in %llu times and out %llu times, %llu proofs%s\n", when, hc_requests, hc_errors,
	    hc_bytes, hc_wait_us / 1000, hc_most_in_flight, hc_refused, hc_switch_in_count, hc_switch_out_count, hc_proofs,
	    hc_dead ? "; THE PATH IS OFF" : "");
	{
		uint64_t wait_ns, lock_ns;

		absolutetime_to_nanoseconds(hc_slot_wait_ticks, &wait_ns);
		absolutetime_to_nanoseconds(hc_lock_ticks, &lock_ns);
		(late ? hc_say_late : hc_say)("ufs: native: %s: %llu doorbell reads while waiting (%llu a read), %llu waits for a "
		    "free slot (%llu ms), %llu ms taking the slots' lock; reads put in with 1 in flight %llu, 2 %llu, 3-4 %llu, "
		    "5-8 %llu, 9-16 %llu, more %llu\n", when, hc_polls, hc_requests ? hc_polls / hc_requests : 0, hc_slot_waits,
		    wait_ns / 1000000, lock_ns / 1000000, hc_flight_hist[0], hc_flight_hist[1], hc_flight_hist[2],
		    hc_flight_hist[3], hc_flight_hist[4], hc_flight_hist[5]);
		(late ? hc_say_late : hc_say)("ufs: native: %s: waiters spin %u us, then sleep: %llu slept; the poller %llu "
		    "rounds, %llu doorbell reads\n", when, hc_spin_us, hc_sleeps, hc_poller_rounds, hc_poller_polls);
	}
}

void
ufshc_report(const char *when)
{
	if (hc_usable) {
		hc_report(when, false);
		if (hc_write_end != 0) {
			hc_say("ufs: native: %s: %llu writes, %llu MB, %llu flushes, %llu failed, %llu ms in them\n", when, hc_writes,
			    hc_write_bytes >> 20, hc_flushes, hc_write_errors, hc_write_wait_us / 1000);
		}
	}
}

SYSCTL_DECL(_kern_darwin);
SYSCTL_QUAD(_kern_darwin, OID_AUTO, ufs_native_writes, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_writes,
    "writes this kernel's own UFS driver has made (into the data volume's window only)");
SYSCTL_QUAD(_kern_darwin, OID_AUTO, ufs_native_write_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_write_bytes, "bytes of them");
SYSCTL_QUAD(_kern_darwin, OID_AUTO, ufs_native_flushes, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_flushes,
    "SYNCHRONIZE CACHE commands sent");
SYSCTL_QUAD(_kern_darwin, OID_AUTO, ufs_native_write_errors, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_write_errors,
    "writes that failed");

/* ---- the probe ---- */

/* ---- standalone initialization and SCSI LUN probing (no UEFI / loader dependency) ---- */

bool
ufshc_is_standalone(void)
{
	return hc_standalone;
}

static bool
hc_wait_reg(uint32_t reg, uint32_t mask, uint32_t want, uint32_t timeout_us)
{
	uint64_t t = mach_absolute_time();

	while ((hc_read(reg) & mask) != want) {
		if (hc_us_since(t) >= timeout_us) {
			return false;
		}
		__builtin_arm_yield();
	}
	return true;
}

static int
hc_uic_linkstartup(void)
{
	uint32_t status;

	hc_write(UFSHC_IS, IS_UCCS);
	hc_write(UFSHC_UICCMDARG1, 0);
	hc_write(UFSHC_UICCMDARG2, 0);
	hc_write(UFSHC_UICCMDARG3, 0);
	hc_write(UFSHC_UICCMD, UIC_DME_LINKSTARTUP);
	if (!hc_wait_reg(UFSHC_IS, IS_UCCS, IS_UCCS, 1000000)) {
		return ETIMEDOUT;
	}
	hc_write(UFSHC_IS, IS_UCCS);
	status = hc_read(UFSHC_UICCMDARG2) & 0xff;
	return status == 0 ? 0 : EIO;
}

/* Issue one synchronous SCSI command (e.g. during LUN discovery), returning SCSI status & sense safely. */
static int
hc_scsi_cmd(uint8_t lun, const struct hc_cmd *c, uint32_t dma_bytes, uint8_t *out, uint32_t out_len,
    uint8_t *scsi_status, uint8_t *sense_key)
{
	struct hc_slot *s = hc_take(true);
	volatile const uint8_t *r;
	uint32_t bit, ocs, moved;
	uint64_t started;
	int e;

	if (scsi_status != NULL) {
		*scsi_status = 0;
	}
	if (sense_key != NULL) {
		*sense_key = 0;
	}
	if (s == NULL) {
		return ENXIO;
	}
	if (dma_bytes > 0) {
		bzero(s->data, dma_bytes);
		FlushPoC_DcacheRegion((vm_offset_t)s->data, dma_bytes);
	}
	e = hc_place(s, c, dma_bytes);
	if (e == 0) {
		e = hc_ring(s);
	}
	if (e != 0) {
		hc_give(s);
		return e;
	}
	bit = 1u << s->number;
	started = mach_absolute_time();
	while (hc_read(UFSHC_UTRLDBR) & bit) {
		if (hc_us_since(started) > TIMEOUT_MS * 1000ULL) {
			hc_write(UFSHC_UTRLCLR, ~bit);
			hc_say("ufs: standalone: SCSI op %02x on LUN %u timed out\n", c->upiu[16], lun);
			return ETIMEDOUT;
		}
		__builtin_arm_yield();
	}
	darwin_barrier();
	ocs = s->utrd[2] & 0xff;
	r = (volatile const uint8_t *)s->ucd + UCD_RESPONSE;
	if (ocs != OCS_SUCCESS || (r[0] & 0x3f) != UPIU_RESPONSE || r[3] != s->number || r[6] != 0) {
		hc_say("ufs: standalone: LUN %u op %02x: OCS %x resp %02x/%02x\n", lun, c->upiu[16], ocs, r[0], r[6]);
		hc_give(s);
		return EIO;
	}
	if (scsi_status != NULL) {
		*scsi_status = r[7];
	}
	if (sense_key != NULL && r[7] == 0x02) {
		*sense_key = r[34 + 2] & 0x0f;
	}
	if (r[7] != 0) {
		hc_give(s);
		return r[7] == 0x02 ? EAGAIN : EIO;
	}
	if (out != NULL && out_len > 0 && dma_bytes > 0) {
		FlushPoC_DcacheRegion((vm_offset_t)s->data, dma_bytes);
		moved = dma_bytes;
		if (r[1] & UPIU_FLAG_UNDERFLOW) {
			uint32_t res = (uint32_t)r[12] << 24 | (uint32_t)r[13] << 16 | (uint32_t)r[14] << 8 | r[15];

			moved = res < moved ? moved - res : 0;
		}
		if (moved > out_len) {
			moved = out_len;
		}
		memcpy(out, s->data, moved);
	}
	hc_give(s);
	return 0;
}

int
ufshc_probe_lun(uint8_t lun, struct ufshc_lun_info *info)
{
	struct hc_cmd c;
	uint8_t buf[64];
	uint8_t status = 0, skey = 0;
	uint64_t last_lba = 0;
	uint32_t blk_sz = 0;
	int e = 0;

	if (lun >= 8 || info == NULL) {
		return EINVAL;
	}
	bzero(info, sizeof(*info));
	if (!hc_usable || !hc_in || hc_dead || hc_closed) {
		return ENXIO;
	}
	/* Step 1: TEST UNIT READY with UNIT ATTENTION / NOT READY handling and REQUEST SENSE. */
	for (int attempt = 0; attempt < 5; attempt++) {
		hc_make_tur(&c, lun, 1);
		e = hc_scsi_cmd(lun, &c, 0, NULL, 0, &status, &skey);
		if (e == 0) {
			break;
		}
		if (e == EAGAIN && status == 0x02) {
			if (skey == 0) {
				hc_make_request_sense(&c, lun, 1, 18);
				(void)hc_scsi_cmd(lun, &c, 4096, buf, 18, NULL, NULL);
				skey = buf[2] & 0x0f;
			}
			if (skey == 0x06 || skey == 0x02 || skey == 0x00) {
				continue;
			}
			if (skey == 0x05) {
				return ENODEV;  /* ILLEGAL REQUEST / invalid LUN */
			}
		}
		return e;
	}
	if (e != 0) {
		return e;
	}
	/* Step 2: INQUIRY (36 bytes): confirm direct-access LUN and grab vendor/product strings. */
	bzero(buf, sizeof(buf));
	hc_make_inquiry(&c, lun, 1, 36);
	if ((e = hc_scsi_cmd(lun, &c, 4096, buf, 36, &status, &skey)) != 0) {
		return e;
	}
	if (((buf[0] >> 5) & 7) != 0 || (buf[0] & 0x1f) != 0x00) {
		return ENODEV;
	}
	memcpy(info->vendor, buf + 8, 8);
	memcpy(info->product, buf + 16, 16);
	memcpy(info->rev, buf + 32, 4);
	/* Step 3: READ CAPACITY(16), falling back to READ CAPACITY(10) on older/emulated units. */
	bzero(buf, sizeof(buf));
	hc_make_read_cap16(&c, lun, 1, 32);
	e = hc_scsi_cmd(lun, &c, 4096, buf, 32, &status, &skey);
	if (e == 0) {
		last_lba = (uint64_t)buf[0] << 56 | (uint64_t)buf[1] << 48 | (uint64_t)buf[2] << 40 |
		    (uint64_t)buf[3] << 32 | (uint64_t)buf[4] << 24 | (uint64_t)buf[5] << 16 |
		    (uint64_t)buf[6] << 8 | buf[7];
		blk_sz = (uint32_t)buf[8] << 24 | (uint32_t)buf[9] << 16 | (uint32_t)buf[10] << 8 | buf[11];
	} else {
		hc_make_read_cap10(&c, lun, 1);
		e = hc_scsi_cmd(lun, &c, 4096, buf, 8, &status, &skey);
		if (e != 0) {
			return e;
		}
		last_lba = (uint64_t)((uint32_t)buf[0] << 24 | (uint32_t)buf[1] << 16 | (uint32_t)buf[2] << 8 | buf[3]);
		blk_sz = (uint32_t)buf[4] << 24 | (uint32_t)buf[5] << 16 | (uint32_t)buf[6] << 8 | buf[7];
	}
	if (blk_sz != BLOCK) {
		return EINVAL;
	}
	info->present = true;
	info->block_size = blk_sz;
	info->blocks = last_lba + 1;
	return 0;
}

bool
ufshc_init_standalone(uint64_t phys_addr, uint32_t spi_irq)
{
	uint32_t cap, ver, hce, hcs, slots = 31, poll = 0;
	uint32_t ucd_stride, tm_off, ucd_off, total_bytes;
	vm_offset_t dma_va = 0, area;
	uint64_t dma_pa;

	if (!hc_whitelist_selftest()) {
		return false;
	}
	if (phys_addr == 0 || (phys_addr & 0xfff)) {
		hc_say("ufs: standalone: invalid host controller address %llx\n", phys_addr);
		return false;
	}
	PE_parse_boot_argn("ufs_native_buffer", &hc_slot_buffer, sizeof(hc_slot_buffer));
	if (hc_slot_buffer < BLOCK || hc_slot_buffer > (4u << 20) || hc_slot_buffer % BLOCK) {
		hc_slot_buffer = SLOT_BUFFER_DEFAULT;
	}
	PE_parse_boot_argn("ufs_native_slots", &slots, sizeof(slots));
	if (slots < 1 || slots > SLOTS - 1) {
		slots = SLOTS - 1;
	}
	PE_parse_boot_argn("ufs_native_spin", &hc_spin_us, sizeof(hc_spin_us));
	if (hc_spin_us > 5000) {
		hc_spin_us = 5000;
	}
	/* boot-arg ufs_poll=1: poll UFSHC completion instead of using its GIC SPI interrupt */
	PE_parse_boot_argn("ufs_poll", &poll, sizeof(poll));

	hc_at = phys_addr;
	hc = ml_io_map((vm_offset_t)phys_addr, UFSHC_SIZE);
	ver = hc_read(UFSHC_VER);
	cap = hc_read(UFSHC_CAP);
	if (ver < 0x200 || ver >= 0x400 || CAP_NUTRS(cap) < SLOTS || (cap & CAP_64AS) == 0) {
		hc_say("ufs: standalone: unsupported controller at %llx (VER %08x CAP %08x)\n", phys_addr, ver, cap);
		return false;
	}
	/* Cold/warm UFSHCI bring-up (JESD223): enable host controller and run DME_LINKSTARTUP if link is down. */
	hce = hc_read(UFSHC_HCE);
	hcs = hc_read(UFSHC_HCS);
	if ((hce & 1) == 0 || (hcs & HCS_DP) == 0) {
		int link_err = ETIMEDOUT;

		if (hce & 1) {
			hc_write(UFSHC_HCE, 0);
			(void)hc_wait_reg(UFSHC_HCE, 1, 0, 100000);
		}
		hc_write(UFSHC_HCE, 1);
		if (!hc_wait_reg(UFSHC_HCE, 1, 1, 100000) || !hc_wait_reg(UFSHC_HCS, HCS_UCRDY, HCS_UCRDY, 100000)) {
			hc_say("ufs: standalone: HCE enable timed out (HCE %08x HCS %08x)\n",
			    hc_read(UFSHC_HCE), hc_read(UFSHC_HCS));
			return false;
		}
		hc_write(UFSHC_IS, hc_read(UFSHC_IS));
		for (int try = 0; try < 3; try++) {
			link_err = hc_uic_linkstartup();
			if (link_err == 0) {
				break;
			}
		}
		if (link_err != 0 || !hc_wait_reg(UFSHC_HCS, HCS_DP, HCS_DP, 500000)) {
			hc_say("ufs: standalone: UIC DME_LINKSTARTUP failed (%d, HCS %08x)\n", link_err, hc_read(UFSHC_HCS));
			return false;
		}
	}
	/* Stop any inherited lists before programming our kernel-owned UTRL and UTMRL. */
	if (hc_read(UFSHC_UTRLRSR) & 1) {
		hc_write(UFSHC_UTRLRSR, 0);
		if (!hc_wait_reg(UFSHC_UTRLRSR, 1, 0, 50000)) {
			hc_say("ufs: standalone: UTRL did not stop\n");
			return false;
		}
	}
	if (hc_read(UFSHC_UTMRLRSR) & 1) {
		hc_write(UFSHC_UTMRLRSR, 0);
		(void)hc_wait_reg(UFSHC_UTMRLRSR, 1, 0, 50000);
	}
	hc_write(UFSHC_IE, 0);
	hc_write(UFSHC_IS, hc_read(UFSHC_IS));
	hc_write(UFSHC_UTRLCNR, hc_read(UFSHC_UTRLCNR));

	/* Allocate kernel-owned UTRL (offset 0), UTMRL (offset 1024), and UCDs (offset 2048). */
	ucd_stride = ((UCD_PRDT + 16u * (hc_slot_buffer / PRD_MAX + 2u) + 127u) & ~127u);
	tm_off = 1024u;
	ucd_off = 2048u;
	total_bytes = (uint32_t)round_page(ucd_off + SLOTS * ucd_stride);
	if (kmem_alloc_contig(kernel_map, &dma_va, total_bytes, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		hc_say("ufs: standalone: no DMA memory for descriptor lists\n");
		return false;
	}
	FlushPoC_DcacheRegion(dma_va, total_bytes);
	dma_pa = kvtophys(dma_va);
	area = ml_io_map_unmappable((vm_offset_t)(dma_pa & ~(uint64_t)PAGE_MASK), total_bytes, VM_WIMG_WCOMB) +
	    (vm_offset_t)(dma_pa & PAGE_MASK);

	hc_list_lo = (uint32_t)dma_pa;
	hc_list_hi = (uint32_t)(dma_pa >> 32);
	hc_lun_mask = 0xff;
	hc_irq_active = false;
	for (uint32_t i = 0; i < SLOTS; i++) {
		struct hc_slot *s = &hc_slots[i];
		struct hc_cmd c;

		s->number = i;
		s->utrd = (volatile uint32_t *)(area + 32u * i);
		s->ucd = (volatile uint32_t *)(area + ucd_off + i * ucd_stride);
		s->ucd_pa = dma_pa + ucd_off + (uint64_t)i * ucd_stride;
		if (i >= 1 && i <= slots) {
			vm_offset_t data = 0;

			if (kmem_alloc_contig(kernel_map, &data, round_page(hc_slot_buffer), PAGE_MASK, 0, 0,
			    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
				hc_say("ufs: standalone: no memory for slot buffers\n");
				return false;
			}
			s->data = (uint8_t *)data;
			s->data_pa = kvtophys(data);
			FlushPoC_DcacheRegion(data, hc_slot_buffer);
		}
		hc_make_tur(&c, 0, (uint8_t)i);
		if (hc_place(s, &c, 0) != 0) {
			hc_say("ufs: standalone: slot %u rejected initial TEST UNIT READY\n", i);
			return false;
		}
	}

	hc_write(UFSHC_UTRLBA, hc_list_lo);
	hc_write(UFSHC_UTRLBAU, hc_list_hi);
	hc_write(UFSHC_UTMRLBA, (uint32_t)(dma_pa + tm_off));
	hc_write(UFSHC_UTMRLBAU, (uint32_t)((dma_pa + tm_off) >> 32));
	hc_write(UFSHC_UTRLRSR, 1);
	hc_write(UFSHC_UTMRLRSR, 1);
	if (!hc_wait_reg(UFSHC_HCS, HCS_DP | HCS_UTRLRDY, HCS_DP | HCS_UTRLRDY, 50000) ||
	    (hc_read(UFSHC_UTRLRSR) & 1) == 0) {
		hc_say("ufs: standalone: transfer list failed to start (HCS %08x RSR %08x)\n",
		    hc_read(UFSHC_HCS), hc_read(UFSHC_UTRLRSR));
		return false;
	}

	if (spi_irq != 0 && poll == 0) {
		uint32_t intid = spi_irq + GIC_SPI_FIRST;

		hc_write(UFSHC_UTRIACR, 0);
		hc_write(UFSHC_AHIT, 0);
		if (gic_v3_spi_attach(intid, false, hc_isr, NULL) == KERN_SUCCESS) {
			hc_irq_active = true;
			hc_irq_intid = intid;
			hc_write(UFSHC_IE, IE_ENABLE_MASK);
		}
	}
	if (!hc_irq_active) {
		thread_t th;

		if (kernel_thread_start(hc_poller, NULL, &th) != KERN_SUCCESS) {
			hc_say("ufs: standalone: failed to start poller thread\n");
			return false;
		}
		thread_deallocate(th);
	}
	hc_nslots = slots;
	hc_free = (uint32_t)(((1ULL << (slots + 1)) - 1) & ~1ULL);
	hc_standalone = true;
	hc_in = true;
	hc_proven = true;
	hc_usable = true;
	hc_say("ufs: standalone: UFSHCI at %llx (VER %08x, %u slots, %u KB/slot, %s%s)\n",
	    phys_addr, ver, slots, hc_slot_buffer >> 10,
	    hc_irq_active ? "GICv3 SPI IRQ " : "polled",
	    hc_irq_active ? "" : "");
	if (hc_irq_active) {
		hc_say("ufs: standalone: completion IRQ INTID %u (SPI %u) armed\n", hc_irq_intid, spi_irq);
	}
	return true;
}

/*
 * What the controller looks like as UEFI left it, and whether this kernel may put a list of its
 * own in (only == true: say so and do not use it).
 */
bool
ufshc_probe(const struct ufshc_loader *loader, bool only)
{
	uint32_t cap, ver, hcs, hce, is, ie, iacr, ahit, base, baseu, db, rsr, cnr, tm_base, tm_baseu, tm_db, tm_rsr;
	uint32_t uefi_dw0 = 0, slots = 31;
	uint8_t uefi_upiu[32] = { 0 };
	uint64_t uefi_pa;
	const char *no = NULL;
	vm_offset_t area;

	if (!hc_whitelist_selftest()) {
		return false;
	}
	hc_loader = *loader;
	/*
	 * ufs_native_buffer=BYTES: each slot's buffer, whole blocks up to 4 MB (default 256 KB).
	 * ufs_native_slots=N: how many slots carry reads, 1 to 31 (default 31).
	 */
	PE_parse_boot_argn("ufs_native_buffer", &hc_slot_buffer, sizeof(hc_slot_buffer));
	if (hc_slot_buffer < BLOCK || hc_slot_buffer > (4u << 20) || hc_slot_buffer % BLOCK) {
		hc_slot_buffer = SLOT_BUFFER_DEFAULT;
	}
	PE_parse_boot_argn("ufs_native_slots", &slots, sizeof(slots));
	if (slots < 1 || slots > SLOTS - 1) {
		slots = SLOTS - 1;
	}
	PE_parse_boot_argn("ufs_native_leave", &hc_leave, sizeof(hc_leave));
	PE_parse_boot_argn("ufs_native_hang", &hc_hang_after, sizeof(hc_hang_after));
	hc_at = loader->hc_pa;
	if (loader->hc_pa == 0 || (loader->hc_pa & 0xfff) || loader->area_pa == 0 || loader->slots != SLOTS || (loader->area_pa & 0x3ff) ||
	    loader->ucd_size < UCD_PRDT + 16 * (hc_slot_buffer / PRD_MAX + 1) || (loader->ucd_offset & 0x7f) ||
	    (loader->ucd_size & 0x7f) || loader->ucd_offset < SLOTS * 32 ||
	    loader->area_size < loader->ucd_offset + SLOTS * loader->ucd_size) {
		hc_say("ufs: native: not used: the loader offers no area for a list (or not one as expected: controller %llx, "
		    "area %llx of %u, command descriptors at %u of %u)\n", loader->hc_pa, loader->area_pa, loader->area_size,
		    loader->ucd_offset, loader->ucd_size);
		return false;
	}
	if (pmap_valid_address(loader->area_pa) || pmap_valid_address(loader->area_pa + loader->area_size - 1)) {
		hc_say("ufs: native: not used: the loader's area %llx is memory this kernel manages\n", loader->area_pa);
		return false;
	}
	hc = ml_io_map(UFSHC_PHYS, UFSHC_SIZE);
	cap = hc_read(UFSHC_CAP);
	ver = hc_read(UFSHC_VER);
	hcs = hc_read(UFSHC_HCS);
	hce = hc_read(UFSHC_HCE);
	is = hc_read(UFSHC_IS);
	ie = hc_read(UFSHC_IE);
	iacr = hc_read(UFSHC_UTRIACR);
	ahit = hc_read(UFSHC_AHIT);
	base = hc_read(UFSHC_UTRLBA);
	baseu = hc_read(UFSHC_UTRLBAU);
	db = hc_read(UFSHC_UTRLDBR);
	rsr = hc_read(UFSHC_UTRLRSR);
	cnr = hc_read(UFSHC_UTRLCNR);
	tm_base = hc_read(UFSHC_UTMRLBA);
	tm_baseu = hc_read(UFSHC_UTMRLBAU);
	tm_db = hc_read(UFSHC_UTMRLDBR);
	tm_rsr = hc_read(UFSHC_UTMRLRSR);
	hc_say("ufs: native: controller at %llx: CAP %08x (%u slots, 64-bit %s), VER %08x, HCDDID %08x, HCPMID %08x\n",
	    UFSHC_PHYS, cap, CAP_NUTRS(cap), (cap & CAP_64AS) ? "yes" : "no", ver, hc_read(UFSHC_HCDDID),
	    hc_read(UFSHC_HCPMID));
	hc_say("ufs: native: HCE %08x, HCS %08x, IS %08x, IE %08x, UTRIACR %08x, AHIT %08x\n", hce, hcs, is, ie, iacr, ahit);
	hc_say("ufs: native: transfer list %08x:%08x (the loader's note of UEFI's: %08x:%08x), doorbell %08x, run %08x, "
	    "completion %08x; task management list %08x:%08x, doorbell %08x, run %08x\n", baseu, base, loader->uefi_hi,
	    loader->uefi_lo, db, rsr, cnr, tm_baseu, tm_base, tm_db, tm_rsr);
	uefi_pa = (uint64_t)baseu << 32 | base;

	if ((hce & 1) == 0) {
		no = "the controller is not enabled";
	} else if ((hcs & (HCS_DP | HCS_UTRLRDY)) != (HCS_DP | HCS_UTRLRDY)) {
		no = "no device present or the transfer list not ready";
	} else if ((rsr & 1) == 0) {
		no = "the transfer list is not running";
	} else if (ver < 0x200 || ver >= 0x400) {
		no = "a controller version other than 2.x or 3.x";
	} else if (CAP_NUTRS(cap) < SLOTS) {
		no = "fewer than 32 slots";
	} else if ((cap & CAP_64AS) == 0) {
		no = "no 64-bit addressing";
	} else if (is & IS_FATAL) {
		no = "an error status";
	} else if (base != loader->uefi_lo || baseu != loader->uefi_hi) {
		no = "the transfer list is not the one the loader noted as UEFI's";
	} else if (db != 0) {
		no = "a request in flight";
	} else if (pmap_valid_address(uefi_pa)) {
		no = "UEFI's transfer list is in memory this kernel manages";
	}
	if (no == NULL) {
		/* UEFI's list and command descriptor (the page they are in), not cached here, only read */
		hc_uefi_map_pa = uefi_pa & ~(uint64_t)PAGE_MASK;
		hc_uefi_map_size = PAGE_SIZE;
		hc_uefi_map_va = ml_io_map_unmappable((vm_offset_t)hc_uefi_map_pa, PAGE_SIZE, VM_WIMG_WCOMB);
		hc_uefi_list = (volatile uint32_t *)(hc_uefi_map_va + (uefi_pa - hc_uefi_map_pa));
		hc_say("ufs: native: UEFI's slot 0: %08x %08x %08x %08x %08x %08x %08x %08x\n", hc_uefi_list[0], hc_uefi_list[1],
		    hc_uefi_list[2], hc_uefi_list[3], hc_uefi_list[4], hc_uefi_list[5], hc_uefi_list[6], hc_uefi_list[7]);
		no = hc_uefi_slot0(uefi_upiu, &uefi_dw0);
		hc_say("ufs: native: UEFI's last command: UPIU %02x %02x %02x %02x, CDB %02x %02x %02x %02x %02x %02x %02x %02x "
		    "%02x %02x\n", uefi_upiu[0], uefi_upiu[1], uefi_upiu[2], uefi_upiu[3], uefi_upiu[16], uefi_upiu[17],
		    uefi_upiu[18], uefi_upiu[19], uefi_upiu[20], uefi_upiu[21], uefi_upiu[22], uefi_upiu[23], uefi_upiu[24],
		    uefi_upiu[25]);
	}
	if (no != NULL) {
		hc_say("ufs: native: not used: %s; the storage is read through the loader\n", no);
		return false;
	}
	if (only) {
		hc_say("ufs: native: as expected; ufs_native=2 asks for no more than this look\n");
		return false;
	}

	/* this kernel's list and command descriptors, in the loader's area; every slot TEST UNIT READY to begin with */
	area = ml_io_map_unmappable((vm_offset_t)(loader->area_pa & ~(uint64_t)PAGE_MASK),
	    (vm_size_t)round_page((loader->area_pa & PAGE_MASK) + loader->area_size), VM_WIMG_WCOMB) +
	    (vm_offset_t)(loader->area_pa & PAGE_MASK);
	hc_list_lo = (uint32_t)loader->area_pa;
	hc_list_hi = (uint32_t)(loader->area_pa >> 32);
	for (uint32_t i = 0; i < SLOTS; i++) {
		struct hc_slot *s = &hc_slots[i];
		struct hc_cmd c;

		s->number = i;
		s->utrd = (volatile uint32_t *)(area + 32 * i);
		s->ucd = (volatile uint32_t *)(area + loader->ucd_offset + i * loader->ucd_size);
		s->ucd_pa = loader->area_pa + loader->ucd_offset + i * loader->ucd_size;
		if (i >= 1 && i <= slots) {
			vm_offset_t data = 0;

			if (kmem_alloc_contig(kernel_map, &data, round_page(hc_slot_buffer), PAGE_MASK, 0, 0,
			    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
				hc_say("ufs: native: not used: no memory for the slots' buffers\n");
				return false;
			}
			s->data = (uint8_t *)data;
			s->data_pa = kvtophys(data);
			FlushPoC_DcacheRegion(data, hc_slot_buffer);
		}
		hc_make_tur(&c, 0, (uint8_t)i);
		if (hc_place(s, &c, 0) != 0) {
			hc_say("ufs: native: not used: slot %u would not take its TEST UNIT READY\n", i);
			return false;
		}
	}
	/* boot-arg ufs_native_spin=US: how long a waiter looks at its slot before it sleeps, at most 5000 (default 40) */
	PE_parse_boot_argn("ufs_native_spin", &hc_spin_us, sizeof(hc_spin_us));
	if (hc_spin_us > 5000) {
		hc_spin_us = 5000;
	}
	{
		thread_t th;

		if (kernel_thread_start(hc_poller, NULL, &th) != KERN_SUCCESS) {
			hc_say("ufs: native: not used: no poller thread\n");
			return false;
		}
		thread_deallocate(th);
	}
	hc_nslots = slots;
	hc_free = (uint32_t)(((1ULL << (slots + 1)) - 1) & ~1ULL);       /* slots 1..n */
	hc_usable = true;
	hc_say("ufs: native: usable: a list of %u slots at %llx (the loader's), reads in %u of them, %u KB each (the logical units reads may go to are set by bsd/dev/board/storage/ufs.c)%s\n",
	    SLOTS, loader->area_pa, slots, hc_slot_buffer >> 10, hc_leave ? "; ufs_native_leave=1: the list is left in "
	    "at the end, for the loader to take back" : "");
	return true;
}

/*
 * Before the kernel gives the phone back to the loader (loader_return, the other processors
 * already stopped): nothing more is sent, what is in flight is waited for, UEFI's list put back.
 * No locks (a stopped processor may hold one).
 */
void
darwin_ufs_quiesce(void)
{
	struct hc_put_back_result r;

	if (hc_kept_count != 0) {
		hc_say_late("ufs: native: what happened in this run, again:\n");
		for (uint32_t i = hc_kept_count > KEPT_LINES ? hc_kept_count - KEPT_LINES : 0; i < hc_kept_count; i++) {
			const char *line = hc_kept[i % KEPT_LINES];

			hc_say_late("> %s%s", line, line[0] != 0 && line[strlen(line) - 1] == '\n' ? "" : "...\n");
		}
	}
	if (!hc_usable) {
		return;
	}
	hc_closed = true;
	darwin_barrier();
	if (hc_standalone) {
		uint64_t t;

		hc_in = false;
		hc_write(UFSHC_IE, 0);
		if (hc_irq_active) {
			gic_v3_spi_mask(hc_irq_intid);
		}
		for (t = mach_absolute_time(); hc_read(UFSHC_UTRLDBR) != 0 && hc_us_since(t) < 1000000;) {
			__builtin_arm_yield();
		}
		hc_write(UFSHC_UTRLRSR, 0);
		hc_write(UFSHC_UTMRLRSR, 0);
		hc_report("at the end", true);
		return;
	}
	hc_say_late("ufs: native: at the end: entered with doorbell %08x, %u reads of this kernel's in flight, its list %s\n",
	    hc_read(UFSHC_UTRLDBR), hc_in_flight, hc_in ? "in" : "out");
	if (!hc_in && hc_read(UFSHC_UTRLBA) == hc_loader.uefi_lo && hc_read(UFSHC_UTRLBAU) == hc_loader.uefi_hi &&
	    (hc_read(UFSHC_UTRLRSR) & 1)) {
		hc_say_late("ufs: native: at the end: UEFI's list is in (doorbell %08x)\n", hc_read(UFSHC_UTRLDBR));
		hc_report("at the end", true);
		return;
	}
	hc_in = false;
	if (hc_leave) {
		hc_say_late("ufs: native: at the end: this kernel's list LEFT IN for the loader to take back "
		    "(ufs_native_leave=1; doorbell %08x)\n", hc_read(UFSHC_UTRLDBR));
		hc_report("at the end", true);
		return;
	}
	hc_put_back(&r);
	hc_put_back_print("at the end", &r, true);
	hc_report("at the end", true);
}
