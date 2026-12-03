/* Part of the loader (included by loader.c, not compiled alone): the page through which the kernel asks for the storage's blocks, as both sides lay it out. */
/* ------------------------------------------------------------------------ */
/* UFS block service (ufs=2): the kernel reads the phone's storage through  */
/* this loader, and this loader through Qualcomm's own UFS driver           */

/*
 * The kernel has no driver for the phone's storage, and does not need one: UEFI never exits here,
 * Qualcomm's UFS driver (UFSDxe) has the controller, its PHY, clocks and power up and stays
 * resident, and this loader already serves the kernel from core 0 while the kernel runs on another
 * (the battery). So the kernel asks for blocks through a page both can see, and core 0 reads them
 * with that driver's ReadBlocks into a buffer both can see. The kernel's side is
 * bsd/dev/board/ufs.c; it gets the page's address as ufs_shared_pa= on its command line.
 *
 * Reads, and -- with ufs_write=1 on the command line -- writes into one partition and nowhere
 * else: the port's own darwin, proved by its GPT entry (name, both GUIDs, first and last LBA, its
 * logical unit), and in it only past everything the build writes from the computer, so that no
 * answer to the kernel can reach Android's partitions, the Darwin volume or the cryptexes. The
 * refusals are here, in the kernel (bsd/dev/board/ufs.c) and in UEFI's own driver, which gives
 * out a partition's BlockIo and bounds it: a request has to pass all three.
 *
 * Each side writes its own cache lines only: the kernel the request, core 0 the answer (and the
 * table, once, before the kernel starts). A line one side cleans out of its cache therefore never
 * carries a stale copy of what the other side wrote into it. Into the data buffer core 0 writes
 * only what it has read back after a write of its own, so after the controller's DMA there is
 * nothing of its own in its cache to write back over the data; the kernel, which fills the buffer
 * for a write, cleans its own lines of it before it asks.
 */
#define BLOCK_MAGIC        0x4b434f4c42574452ULL       /* "RDWBLOCK" */
#define BLOCK_VERSION      3
#define BLOCK_MAX_PARTS    160
#define BLOCK_MAX_UNITS    16
#define BLOCK_PART_UNIT    1u                          /* the entry is a whole logical unit, not a partition */
#define BLOCK_PART_DSU     2u                          /* the DSU image: blocks mapped through its extents, read only */
#define BLOCK_PART_RAW_GPT 4u                          /* GPT slice on a raw UEFI Block I/O handle */
#define BLOCK_OP_READ      0u
#define BLOCK_OP_WRITE     1u

/*
 * The one partition a write may reach, and from which of its blocks. darwin is the port's own
 * 20 GiB at the end of logical unit 0 (README, "The port's partition"); what the build puts there
 * from the computer (tools/darwin-write.py) is the Darwin volume at its start and the two cryptexes
 * behind it, and nothing of this port reads or writes the rest -- so the data of Darwin lives there
 * and a write is refused before that block. The identity is the whole of darwin-write.py's: the
 * same partition, named the same, of the same size, in the same place, on logical unit 0.
 */
/* (which partition that is on a phone, and from which block: the board file's storage { }, in struct platform) */
#define BLOCK_WRITE_FIRST  (PLAT->own.write_first)      /* darwin's blocks of 4096: past what the build put there */
#define BLOCK_DARWIN_FIRST (PLAT->own.first_lba)        /* its first and last LBA of unit 0, as the GPT has them */
#define BLOCK_DARWIN_LAST  (PLAT->own.last_lba)

/*
 * The partitions first, then the logical units they are on (BLOCK_PART_UNIT, named unit0, unit1,
 * ... in the order UEFI lists them). Each partition says which of those it is on and where it
 * begins there, so that a reader of the units themselves -- the kernel's own UFS driver -- finds
 * it; a unit says its logical unit number if its device path does.
 */
struct loader_block_part {
	char name[36];
	uint32_t block_size;
	uint64_t blocks;
	uint64_t start_lba;            /* where it begins on its unit, in the unit's blocks (0 for a unit) */
	uint16_t unit;                 /* the unit it is on, its number among the units; 0xffff: not known */
	uint8_t lun;                   /* a unit's logical unit number as its device path says; 0xff: it does not */
	uint8_t flags;                 /* BLOCK_PART_UNIT */
	uint32_t reserved;
};

struct loader_block {
	/* written by the loader, once, before the kernel starts */
	uint64_t magic;
	uint32_t version, size;
	uint32_t parts, buffer_size;
	uint64_t buffer_pa;
	/*
	 * Which partition takes writes this run, as its index among part[] plus one (0: none), and
	 * from which of its blocks. They are here, in what was padding before ask, so that the page
	 * stays the size and the version it was: one phone is shared between working copies, and a
	 * kernel built before writes existed must go on reading through a loader built after them,
	 * and the other way about -- a kernel that does not know these fields leaves ask.op zero,
	 * which is a read, and a loader that does not know them leaves these zero, which is no write.
	 */
	uint32_t write_part_plus_one;
	uint32_t write_reserved;
	uint64_t write_first;
	/* written by the kernel: what it wants, then request is advanced */
	struct {
		volatile uint32_t request;
		uint32_t part;
		uint64_t lba, count;           /* in the partition's own blocks */
		uint32_t op;                   /* BLOCK_OP_READ, BLOCK_OP_WRITE */
		uint32_t reserved;
	} ask __attribute__((aligned(128)));
	/* written by the loader: answered becomes request when the data is in the buffer */
	struct {
		volatile uint32_t answered;
		uint32_t reserved;
		int64_t status;                /* the EFI status of the read, 0 when it went well */
		uint64_t served, failed, bytes, ticks;
	} answer __attribute__((aligned(128)));
	struct loader_block_part part[BLOCK_MAX_PARTS] __attribute__((aligned(128)));
	/*
	 * Written by the loader before the kernel starts, with ufs_native= on the command line: where
	 * the kernel may put a transfer request list of its own into the UFS host controller for the
	 * run (hc_area, below), and UEFI's, which the loader puts back. hc_pa 0: it may not.
	 */
	struct {
		uint64_t hc_pa;                /* the controller's registers */
		uint64_t area_pa;              /* the list (1 KB, at the start) and command descriptors */
		uint32_t area_size, ucd_offset, ucd_size, slots;
		uint32_t uefi_utrlba, uefi_utrlbau;
	} native __attribute__((aligned(128)));
	/* written by the loader during a run: it takes the controller back (a hung kernel); send nothing more */
	struct {
		volatile uint32_t take_back;
	} loader_native __attribute__((aligned(128)));
	/* written by the kernel: its list is in the controller (for the loader's log) */
	struct {
		volatile uint32_t list_in;
		uint32_t switched_in, switched_out;
		volatile uint32_t cnr_at_switch;       /* UTRLCNR when the kernel's list went in */
	} kernel_native __attribute__((aligned(128)));
};

_Static_assert(__builtin_offsetof(struct loader_block, ask) == 128,
    "the page must stay the size it was: the fields before ask have to fit in what was padding");

/*
 * Right after the page, at its size (a multiple of 128): where this loader is in its loop while a kernel runs, for the
 * kernel to say when the loader stops going round (bsd/dev/board/ufs.c, ufs_watch_loader). A phone whose loader stopped
 * answering USB mid-run kept running for minutes after it (logs/202318-run.log.live: the loader silent from 155 s, the
 * kernel drawing until 292 s), and nothing said where the loader stood. The page's own layout and size are untouched.
 */
#define WATCH_MAGIC        0x4843544157524457ULL       /* "WDRWATCH" */
struct loader_watch {
	uint64_t magic;
	uint64_t freq;                 /* CNTFRQ_EL0, for stage_at */
	volatile uint64_t beats;       /* passes of the loop while a kernel runs */
	volatile uint64_t stage_at;    /* CNTVCT_EL0 when the stage began */
	volatile uint32_t stage, detail;
} __attribute__((aligned(128)));

/* the stages (watch_stage(), ufs_block.c) */
#define WATCH_PASS         1       /* the top of a pass */
#define WATCH_WDT          2       /* feeding the hypervisor's watchdog */
#define WATCH_CHARGER      3       /* the firmware's charger protocols */
#define WATCH_BLOCK        4       /* block_poll(): a request of the kernel's looked at */
#define WATCH_BLOCK_READ   41      /* ... and served through the firmware's Block I/O (detail: the request) */
#define WATCH_USB          5       /* usb_poll_command() */
#define WATCH_USB_RX       51      /* the firmware's USB: the receive queued */
#define WATCH_USB_EVENT    52      /* the firmware's USB: its events */
#define WATCH_USB_COMMAND  53      /* a command (detail: its first four bytes) */
#define WATCH_USB_WAIT     54      /* a transfer waited for (detail: the endpoint) */
#define WATCH_USB_WDT      55      /* the watchdog fed from that wait */
#define WATCH_PAUSE        6       /* the pause between passes */
