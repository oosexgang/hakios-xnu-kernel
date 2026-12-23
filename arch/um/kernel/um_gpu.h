/*
 * Darwin arch/um: the GPU, and what the launcher, the kernel and the GPU's host say to each other.
 *
 * The GPU is reims-vgpu's graphics device (libreims_vgpu_c, over the phone's own Vulkan driver) in a process of
 * Android's of its own, darwin-gpud (arch/um/gpud), which the launcher starts before the kernel with the machine's
 * memory: the device reads and writes the machine's pages as a PCI device's DMA does, and its region (its BAR 2:
 * memory the library keeps in a memfd of its own) is memory the machine's processes map, at UMG_REGION_PHYS as the
 * kernel sees it (osfmk/um/um_mmu.c, um_user.c: the stub maps it from UM_FD_GPU, which every process has).
 *
 * The device's driver -- what a Mac's kext does: its rings, its contexts, its blocks of the region, its answers --
 * is in darwin-gpud too, beside the device (arch/um/gpud/gpud.cpp). The kernel's part is the accelerator's user
 * clients (iokit/Kernel/UmGpu.cpp): each call of a process on one (IOConnectCallMethod) goes to gpud whole, on a
 * channel of the kernel's thread's own, and its answer comes back there. While gpud carries a call out it may ask
 * the calling thread for what only the kernel can do in the caller's task (UMG_UPCALL: map a part of the region
 * into it, take a mapping away), and, where the call waits for the device (a pipeline's compile, a command buffer's
 * completion), whether to go on waiting (UMG_AGAIN): the thread's process may be ending.
 *
 * A channel is a SOCK_SEQPACKET socket pair: a message is one read. The launcher makes UMG_CHANNELS of them; its
 * ends are the kernel's (the device tree's /um-gpu: "channel-fd" the first, "channels" how many, one after the
 * other), gpud's from UMG_GPUD_CHANNEL_FD on. The first message on gpud's setup socket (UMG_GPUD_SETUP_FD) says
 * whether the device was made, with the region's memfd.
 *
 *   darwin-gpud RAM-FD RAM-PHYS RAM-BYTES CHANNELS PANEL-WIDTH PANEL-HEIGHT [SCANOUT-FD]   (numbers in C's notation)
 *
 * SCANOUT-FD: the display's memory (um_boot.h's struct um_display), a dma-buf, where the launcher has it.
 *
 * Or the GPU is the phone's own Adreno through Linux's kgsl, for Arcturus Engine (UMG_KIND_KGSL below): gpud says so
 * in its hello, where DARWIN_GPU=arcturus is in its environment (arch/um/gsi/start.sh) and kgsl took a buffer of the
 * machine's memory and ran a command buffer of gpud's on it. Then nothing above is reims-vgpu's: the kernel's
 * DarwinGPU (iokit/Kernel/BoardGPU.cpp) serves Arcturus Engine's plug-in as on a phone of Darwin's own, and what it
 * would do to the GPU itself (bsd/dev/board/adreno.c's darwin_gpu_*) it asks gpud on the same channels
 * (bsd/dev/um/um_kgsl.c, arch/um/gpud/kgsl.cpp): a buffer of the machine's pages entered into the GPU's address space
 * at the address the kernel gave it, gone again, command buffers run. The region is one page then, struct
 * umg_kgsl_page: what kgsl says of the GPU, and the last submission it has finished, which the kernel reads as the
 * phones' read their fence word.
 *
 * Or, where reims-vgpu's device cannot be made over the phone's Vulkan driver (it is below metal2vulkan's floor: a
 * Bifrost Mali's) and there is no kgsl, the phone's OpenGL ES (UMG_KIND_GLES, um_gles.h): no Metal, CoreAnimation's
 * window server draws with its OpenGL ES renderer, whose calls gpud carries out on the phone's driver. The region is
 * the contexts' spans then; the kernel's part is the accelerator's clients of type UMG_GLES_CLIENT, whose calls go
 * to gpud whole as reims-vgpu's do.
 *
 * Or the GPU is the phone's own Mali through Arm's kbase (UMG_KIND_KBASE below), the Arcturus way: gpud only puts
 * memory into the GPU's address space and runs the job chains the kernel gives it, and the region is memory the GPU and
 * every process of the machine see, uncached.
 */
#ifndef _UM_UM_GPU_H_
#define _UM_UM_GPU_H_

#include <stdint.h>

#define UMG_MAGIC               0x31474d55u             /* "UMG1" */
#define UMG_REGION_PHYS         0x800000000ULL          /* the region's first byte, as the kernel sees it (32 GB) */
#define UMG_REGION_MAX          (4ULL << 30)            /* at most: the stub's offsets say UM_OFF_GPU below it */
#define UMG_CHANNELS            48                      /* the kernel's threads in calls to gpud at once */
#define UMG_GPUD_SETUP_FD       10                      /* (gpud's) the setup socket */
#define UMG_GPUD_SFSHOW_FD      11                      /* (gpud's) its socket to darwin-sfshow, where there is one (um_gles.h) */
#define UMG_GPUD_CHANNEL_FD     16                      /* (gpud's) its first channel; the others after it */
#define UMG_SCALARS             16                      /* IOKit's most scalars in or out */
#define UMG_STRUCT_MAX          (64 * 1024)             /* the most struct bytes in or out a call carries */

enum {
	/* gpud -> launcher (setup): a[0] the region's bytes, a[1] the wire's version, a[2] the GPU's kind (UMG_KIND_*);
	 * its memfd in SCM_RIGHTS */
	UMG_HELLO       = 1,
	/* gpud -> launcher (setup), in its place: no device (why: on gpud's stderr) */
	UMG_FAIL        = 2,
	/* kernel -> gpud: a client of type `selector` opened by process `pid` (its name after the header, in
	 * `bytes`), whose number is `client`; answered UMG_RETURN (`ret`: refused unless kIOReturnSuccess) */
	UMG_OPEN        = 3,
	/* kernel -> gpud: client `client` is closed (its process's close, or its end); answered UMG_RETURN */
	UMG_CLOSE       = 4,
	/* kernel -> gpud: a call on client `client` by process `pid`: `selector`, `nscalars` scalars in a[],
	 * `bytes` of struct in after the header; it wants `out_scalars` scalars and `out_bytes` of struct out at
	 * most. Answered UMG_RETURN: `ret`, `nscalars` scalars out in a[], `bytes` of struct out after the header. */
	UMG_CALL        = 5,
	UMG_RETURN      = 6,
	/* gpud -> kernel, in a call: it waits for the device; the kernel answers UMG_GO_ON, or UMG_CANCEL where the
	 * thread was interrupted (its process ends): the call then returns soon, kIOReturnAborted */
	UMG_AGAIN       = 7,
	UMG_GO_ON       = 8,
	UMG_CANCEL      = 9,
	/* gpud -> kernel, in a call: `selector` one of UMG_UP_*, in the calling task; answered UMG_UPRET (`ret`, a[]) */
	UMG_UPCALL      = 10,
	UMG_UPRET       = 11,
};

/* the upcalls: what gpud asks of the calling thread's task */
enum {
	/* a[0] bytes, a[1] alignment: a range of the task's addresses, mapped to nothing; a[0] out its address */
	UMG_UP_RESERVE  = 1,
	/* a[0] the address, a[1] the region's offset, a[2] bytes, a[3] UMG_MAP_*: that part of the region there,
	 * in place of what was (a range UMG_UP_RESERVE gave) */
	UMG_UP_MAP      = 2,
	/* a[0] the address, a[1] bytes: mapped to nothing again (the range stays the task's) */
	UMG_UP_UNMAP    = 3,
	/* a[0] the address, a[1] bytes: the range given back to the task */
	UMG_UP_RELEASE  = 4,
	/* a[0] an address of the task's, a[1] bytes from it, which must be mapped: a[0] out the physical address of the
	 * first (what names an IOSurface's plane across the processes that map it) */
	UMG_UP_PHYS     = 5,
};
#define UMG_MAP_WRITE           1
#define UMG_MAP_WRITE_COMBINE   2

/* the GPU's kind: the device tree's /um-gpu "kind" (absent: reims) */
#define UMG_KIND_REIMS          0               /* reims-vgpu's device over the phone's Vulkan driver */
#define UMG_KIND_KGSL           1               /* the phone's Adreno through kgsl, for Arcturus Engine */
#define UMG_KIND_GLES           2               /* the phone's OpenGL ES, for CoreAnimation's renderer of it (um_gles.h) */
#define UMG_KIND_KBASE          3               /* the phone's Mali through Arm's kbase (below) */

/*
 * UMG_KIND_KGSL: the kernel's calls (UMG_CALL, client 0, `selector` one of these); each answered UMG_RETURN with
 * `ret` 0 or Linux's -errno.
 *
 *   MAP     pages of the machine's at a buffer's GPU address: a[0] the buffer's address, a[1] its bytes, a[2] where
 *           in it this message's pages start, a[3] UMG_KGSL_*; the struct, runs of contiguous pages (struct
 *           umg_kgsl_run), one after the other from there. With UMG_KGSL_LAST the buffer is whole: kgsl takes it.
 *   UNMAP   the buffer at a[0], a[1] bytes, gone from the GPU's address space: its pages are the kernel's again
 *           once this is answered
 *   SUBMIT  command buffers to run in order as submission a[0] (the kernel's number); the struct, a[1] of them
 *           (struct umg_kgsl_ib). Answered once kgsl has them, not once they have run: the page's `retired`
 *   STOP    the run is ending: what is pending is waited for (a second at most), every buffer let go
 */
enum {
	UMG_KGSL_MAP    = 0x4b01,
	UMG_KGSL_UNMAP  = 0x4b02,
	UMG_KGSL_SUBMIT = 0x4b03,
	UMG_KGSL_STOP   = 0x4b04,
};
#define UMG_KGSL_READ_ONLY      0x1             /* MAP: the GPU only reads the buffer */
#define UMG_KGSL_LAST           0x2             /* MAP: the buffer's last pages */
#define UMG_KGSL_IBS            128             /* command buffers in a submission, at most */
#define UMG_KGSL_MAGIC          0x4c53474b474d55ULL     /* "UMGKGSL" */
/* 2: chip_id with the speed bin above it, gmem_base the UCHE's, the UBWC swizzle and macrotile mode gpud's; 3: cleaned */
#define UMG_KGSL_VERSION        3

struct umg_kgsl_run {
	uint64_t        phys;           /* the machine's physical address of the first page */
	uint64_t        bytes;
};

struct umg_kgsl_ib {
	uint64_t        address;
	uint32_t        words;
	uint32_t        reserved;
};

/* the region (UMG_KIND_KGSL): gpud writes it, the kernel reads it */
struct umg_kgsl_page {
	uint64_t        magic;          /* UMG_KGSL_MAGIC */
	uint32_t        version;        /* UMG_KGSL_VERSION */
	uint32_t        state;          /* UMG_KGSL_READY, ... */
	volatile uint32_t retired;      /* the last submission the GPU has finished (or kgsl has given up) */
	volatile uint32_t submitted;    /* the last given to kgsl */
	uint32_t        pid;            /* gpud's */
	uint32_t        highest_bank_bit, ubwc_mode;
	/* msm's UBWC_SWIZZLE and MACROTILE_MODE, as turnip on kgsl has them from ubwc_mode (tu_knl_kgsl.cc) */
	uint16_t        ubwc_swizzle, macrotile_mode;
	uint64_t        chip_id;        /* msm's CHIP_ID, Mesa's numbering: kgsl's chip id, its speed bin in bits 47..32 */
	/* GMEM's bytes, and where the UCHE (a texture descriptor) sees it: kgsl's UCHE_GMEM_VADDR, msm's GMEM_BASE */
	uint64_t        gmem_bytes, gmem_base;
	uint64_t        max_hz;         /* the fastest clock */
	uint64_t        va_start, va_size;      /* the GPU's addresses the kernel gives out (gpud holds them) */
	volatile uint64_t gpu_ticks;    /* the GPU's time on the submissions, 19.2 MHz ticks, in all */
	volatile uint32_t timed;        /* ... on how many */
	volatile uint32_t timed_by[7];  /* ... how many under 0.1, 0.25, 0.5, 1, 2, 4 ms and longer */
	volatile uint32_t faults;       /* submissions kgsl did not finish (a hang's, a fault's) */
	volatile uint32_t contexts;     /* contexts made (a new one after each fault) */
	volatile uint64_t buffers, buffer_bytes, mappings;      /* in the GPU's address space now; gpud's mappings */
	char            name[32];       /* "Adreno 642" */
	/* the display's memory (um_boot.h's struct um_display), the GPU's for good: kgsl's address for its first byte, and its
	 * bytes (0: not had) -- kgsl puts a dma-buf where it likes, so the kernel's buffers there are at this address */
	uint64_t        scanout_gpu, scanout_bytes;
	/*
	 * 1: the GPU does not see the cores' caches (kgsl gave the machine's memory no I/O coherence: the A610, the A680), and
	 * the kernel's every page a core may have written goes out of the caches before a submission that names it, as the
	 * phones' own kernels clean theirs for these chips; and is dropped from them once the GPU has written it. 0: it sees.
	 */
	uint32_t        cleaned;
	uint32_t        reserved;
};
enum {
	UMG_KGSL_READY = 1,
	UMG_KGSL_STOPPED = 2,
};

/*
 * UMG_KIND_KBASE: the phone's Mali through Arm's kbase driver (/dev/mali0 of a job manager's kbase, interface 11),
 * which darwin-gpud has as one context of its own (arch/um/gpud/kbase.cpp; the kernel's side bsd/dev/um/um_mali.c).
 * gpud says so in its hello where DARWIN_GPU=mali is in its environment and a job of its own ran through the region.
 *
 * The region is memory of the GPU's for good: a buffer that gpud had made by Android's ION (or a dma-buf heap) that the
 * processors do not cache -- what a core writes there goes to memory, where the Mali reads it, and what the Mali wrote
 * a core reads from memory -- imported into kbase once: byte X of the region is the GPU's byte `region_gpu` + X. Its
 * first UMG_KBASE_PAGE bytes are gpud's page (struct umg_kbase_page); the rest, from `window` on, the kernel's to give
 * out as it likes: no call makes a buffer of it or takes one away, its address is known from its offset.
 *
 * The kernel's calls (UMG_CALL, client 0, `selector` one of these), each answered UMG_RETURN with `ret` 0 or Linux's
 * -errno:
 *
 *   ALLOC   memory of kbase's own, which no processor of the machine reaches: a[0] its bytes, a[1] UMG_KBASE_MEM_*;
 *           a[0] out its GPU address. PRIVATE: the GPU's to read and write (a target or texture only the GPU touches),
 *           never across a line of 4 GB (a thread's storage may not cross one); HEAP: the tiler's heap, a[0] bytes of
 *           the GPU's addresses held, a[2] of them there at first, more had at the GPU's faults past them; CODE:
 *           shaders, which the GPU may run and not write, in kbase's one window of 4 GB for them -- filled by WRITE
 *   WRITE   bytes into memory of ALLOC's CODE: a[0] its GPU address, a[1] where in it; the struct, the bytes
 *   FREE    memory of ALLOC's or MAP's at a[0] let go once submission a[1] is done (0: now) -- before `retired`
 *           says so, so that the machine's pages of a MAP are kbase's no more once it does (kbase invalidates their
 *           lines as it lets them go: gpud writes them back to memory first)
 *   MAP     pages of the machine's as the GPU's: a[0] the buffer's bytes, a[1] where in it this message's pages start,
 *           a[2] UMG_KBASE_*, a[3] the kernel's name for it, the same in each of its messages; the struct, runs of
 *           contiguous pages (struct umg_kbase_run), one after the other from there. With UMG_KBASE_LAST the buffer is
 *           whole: kbase takes it, and a[0] out is its GPU address. The machine's memory is cached by the processors and
 *           the Mali does not see their caches (umg_kbase_page's coherent 0): what a core wrote is to be cleaned out
 *           of them before a job reads it, and what the GPU wrote dropped from them before a core reads it
 *   SUBMIT  job chains to run as submission a[0] (the kernel's number: one more than the one before, from 1): the
 *           struct, a[1] of them (struct umg_kbase_chain), in order -- each begins once the one before it, this
 *           submission's or the last one's, has ended. Answered once kbase has them; the page's `retired` says when
 *           they are done
 *   WAIT    until submission a[0] is done (the page's `retired` at or past it), a[1] milliseconds at most: -ETIMEDOUT
 *           past them. The caller's thread sleeps in the channel meanwhile
 *   STOP    the run is ending: what is pending is waited for (a second at most), everything let go
 */
enum {
	UMG_KBASE_ALLOC  = 0x4d01,
	UMG_KBASE_WRITE  = 0x4d02,
	UMG_KBASE_FREE   = 0x4d03,
	UMG_KBASE_MAP    = 0x4d04,
	UMG_KBASE_SUBMIT = 0x4d05,
	UMG_KBASE_STOP   = 0x4d06,
	UMG_KBASE_WAIT   = 0x4d07,
};
enum {
	UMG_KBASE_MEM_PRIVATE = 1,
	UMG_KBASE_MEM_HEAP = 2,
	UMG_KBASE_MEM_CODE = 3,
};
#define UMG_KBASE_READ_ONLY     0x1             /* MAP: the GPU only reads the buffer */
#define UMG_KBASE_LAST          0x2             /* MAP: the buffer's last pages */
#define UMG_KBASE_CHAINS        64              /* job chains in a submission, at most */
#define UMG_KBASE_PAGE          16384           /* gpud's page: the region's first bytes */
#define UMG_KBASE_PARAMS        48              /* panfrost's GET_PARAM, DRM_PANFROST_PARAM_GPU_PROD_ID..SELECTED_COHERENCY */
#define UMG_KBASE_MAGIC         0x45534142474d55ULL     /* "UMGBASE" */
#define UMG_KBASE_VERSION       3               /* 3: the faults' ring */
#define UMG_KBASE_FAULTS        64              /* the last submissions whose chains faulted, remembered */

struct umg_kbase_run {
	uint64_t        phys;           /* the machine's physical address of the first page */
	uint64_t        bytes;
};

struct umg_kbase_chain {
	uint64_t        jc;             /* the first job's GPU address */
	uint32_t        requirements;   /* UMG_KBASE_FRAGMENT: a fragment job chain (job slot 0); else vertex, tiler, compute */
	uint32_t        reserved;
};
#define UMG_KBASE_FRAGMENT      0x1

/* the region's first bytes (UMG_KIND_KBASE): gpud writes it, the kernel reads it */
struct umg_kbase_page {
	uint64_t        magic;          /* UMG_KBASE_MAGIC */
	uint32_t        version;        /* UMG_KBASE_VERSION */
	uint32_t        state;          /* UMG_KBASE_READY, ... */
	volatile uint32_t retired;      /* the last submission whose chains, and every one's before it, have ended */
	volatile uint32_t submitted;    /* the last given to kbase */
	uint32_t        pid;            /* gpud's */
	uint32_t        coherent;       /* 1: the GPU sees the processors' caches (for MAP's memory); 0: it does not */
	uint64_t        region_gpu;     /* the GPU's address of the region's first byte */
	uint64_t        region_bytes;
	uint64_t        window;         /* where in the region the kernel's part starts */
	/* the display's memory (um_boot.h's struct um_display), the GPU's for good: its GPU address, and its bytes (0: not
	 * had) */
	uint64_t        scanout_gpu, scanout_bytes;
	/* what the GPU is, as panfrost's GET_PARAM says it, by its parameter's number (DRM_PANFROST_PARAM_*); the system's
	 * timestamp and its frequency are not here (the processors' counter) */
	uint64_t        param[UMG_KBASE_PARAMS];
	uint32_t        kbase_major, kbase_minor;
	volatile uint64_t gpu_nanoseconds;      /* the GPU's time on the submissions, in all */
	volatile uint32_t timed;        /* ... on how many */
	volatile uint32_t faults;       /* job chains that did not end DONE */
	volatile uint64_t allocated, allocated_bytes, mapped, mapped_bytes;     /* ALLOC's and MAP's now */
	char            name[32];       /* "Mali-G72 MP3" */
	/*
	 * (version 3) the submissions a chain of which ended other than DONE -- kbase's event code beside each -- the last
	 * UMG_KBASE_FAULTS of them: chain fault n at [n % UMG_KBASE_FAULTS], fault_count of them in all. Written before
	 * `retired` passes the submission, so whoever has seen it done finds its fault here.
	 */
	volatile uint32_t fault_count;
	volatile uint32_t fault_number[UMG_KBASE_FAULTS];
	volatile uint32_t fault_event[UMG_KBASE_FAULTS];
};
enum {
	UMG_KBASE_READY = 1,
	UMG_KBASE_STOPPED = 2,
};

struct umg_msg {
	uint32_t        magic;
	uint16_t        op;
	uint16_t        nscalars;
	uint32_t        selector;
	int32_t         ret;
	uint64_t        client;
	int32_t         pid;
	uint32_t        bytes;          /* struct bytes after the header */
	uint32_t        out_scalars, out_bytes;
	uint64_t        a[UMG_SCALARS];
};

#if defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)
/*
 * The kernel's side (osfmk/um/um_gpu.c): a channel taken for a call, the call written into its message (struct
 * bytes after it, UMG_STRUCT_MAX at most), sent, and its answer read into the same message; meanwhile the thread
 * sleeps as a thread of Darwin's, and gpud's upcalls are carried out with up(). The channel then given back.
 */
#ifdef __cplusplus
extern "C" {
#endif
struct um_gpu_channel;
typedef int32_t (*um_gpu_upcall_t)(void *ctx, uint32_t kind, const uint64_t *in, uint32_t nin, uint64_t *out);
uint64_t um_gpu_region_size(void);              /* 0: no GPU */
uint32_t um_gpu_kind(void);                     /* UMG_KIND_*, once there is a GPU */
bool darwin_um_kgsl_start(void);                /* (bsd/dev/um/um_kgsl.c) UMG_KIND_KGSL: DarwinGPU started over it */
/*
 * (bsd/dev/um/um_mali.c) UMG_KIND_KBASE: gpud's page read (and um_mali_test=1's test run); then the calls below, each
 * 0 or Linux's -errno. The region's bytes from `window` on are the kernel's: um_mali_region() maps them.
 */
bool darwin_um_mali_start(void);
const volatile struct umg_kbase_page *um_mali_page(void);
void *um_mali_region(uint64_t offset, uint64_t bytes);  /* the region's bytes there, mapped for the kernel (NULL: not) */
int um_mali_alloc(uint64_t bytes, uint32_t kind, uint64_t initial, uint64_t *gpu);
int um_mali_write(uint64_t gpu, uint64_t offset, const void *data, uint32_t bytes);
int um_mali_free(uint64_t gpu, uint32_t after);
/* MAP: the buffer's pages, one run after the other, then its end (its GPU address); one buffer at a time (the caller's lock) */
int um_mali_map_begin(uint64_t bytes, bool read_only);
int um_mali_map_run(uint64_t phys, uint64_t bytes);
int um_mali_map_end(uint64_t *gpu);
uint32_t um_mali_submit(const struct umg_kbase_chain *chains, uint32_t count);  /* its number; 0: not given */
bool um_mali_done(uint32_t number);
/* (once done) kbase's event code for a chain of submission NUMBER that faulted, 0 when none did -- as far as the page's
 * ring remembers: UMG_KBASE_FAULTS faults after it, it is gone */
uint32_t um_mali_fault(uint32_t number);
bool um_mali_wait(uint32_t number, uint32_t ms);        /* asleep until it is done: whether it is (not under a lock) */
uint32_t um_mali_last(void);                    /* the last submission's number */
struct um_gpu_channel *um_gpu_take(void);       /* NULL: gpud is gone */
void um_gpu_give(struct um_gpu_channel *ch);
struct umg_msg *um_gpu_message(struct um_gpu_channel *ch);
int32_t um_gpu_exchange(struct um_gpu_channel *ch, um_gpu_upcall_t up, void *ctx);
void darwin_um_gpu_init(void);
#ifdef __cplusplus
}
#endif
#endif /* KERNEL */

#endif /* _UM_UM_GPU_H_ */
