/*
 * Darwin GSI: the GPU, and what the launcher, the kernel and the GPU's host say to each other.
 *
 * The GPU is reims-vgpu's graphics device (libreims_vgpu_c, over the phone's own Vulkan driver) in a process of
 * Android's of its own, darwin-gpud (gsi/gpud), which the launcher starts before the kernel with the machine's
 * memory: the device reads and writes the machine's pages as a PCI device's DMA does, and its region (its BAR 2:
 * memory the library keeps in a memfd of its own) is memory the machine's processes map, at GSI_GPU_REGION_PHYS as the
 * kernel sees it (osfmk/gsi/gsi_mmu.c, gsi_user.c: the stub maps it from GSI_FD_GPU, which every process has).
 *
 * The device's driver -- what a Mac's kext does: its rings, its contexts, its blocks of the region, its answers --
 * is in darwin-gpud too, beside the device (gsi/gpud/gpud.cpp). The kernel's part is the accelerator's user
 * clients (iokit/Kernel/GsiGpu.cpp): each call of a process on one (IOConnectCallMethod) goes to gpud whole, on a
 * channel of the kernel's thread's own, and its answer comes back there. While gpud carries a call out it may ask
 * the calling thread for what only the kernel can do in the caller's task (GSI_GPU_UPCALL: map a part of the region
 * into it, take a mapping away), and, where the call waits for the device (a pipeline's compile, a command buffer's
 * completion), whether to go on waiting (GSI_GPU_AGAIN): the thread's process may be ending.
 *
 * A channel is a SOCK_SEQPACKET socket pair: a message is one read. The launcher makes GSI_GPU_CHANNELS of them; its
 * ends are the kernel's (the device tree's /gsi-gpu: "channel-fd" the first, "channels" how many, one after the
 * other), gpud's from GSI_GPU_GPUD_CHANNEL_FD on. The first message on gpud's setup socket (GSI_GPU_GPUD_SETUP_FD) says
 * whether the device was made, with the region's memfd.
 *
 *   darwin-gpud RAM-FD RAM-PHYS RAM-BYTES CHANNELS PANEL-WIDTH PANEL-HEIGHT [SCANOUT-FD]   (numbers in C's notation)
 *
 * SCANOUT-FD: the display's memory (gsi_boot.h's struct gsi_display), a dma-buf, where the launcher has it.
 *
 * Or the GPU is the phone's own Adreno through Linux's kgsl, for Arcturus Engine (GSI_GPU_KIND_KGSL below): gpud says
 * so in its hello, where DARWIN_GPU=arcturus is in its environment (gsi/image/start.sh) and kgsl took a buffer of the
 * machine's memory and ran a command buffer of gpud's on it. Then nothing above is reims-vgpu's: the kernel's
 * DarwinGPU (iokit/Kernel/BoardGPU.cpp) serves Arcturus Engine's plug-in as on a phone of Darwin's own, and what it
 * would do to the GPU itself (bsd/dev/board/adreno.c's darwin_gpu_*) it asks gpud on the same channels
 * (bsd/dev/gsi/gsi_kgsl.c, gsi/gpud/kgsl.cpp): a buffer of the machine's pages entered into the GPU's address space
 * at the address the kernel gave it, gone again, command buffers run. The region is one page then, struct
 * gsi_gpu_kgsl_page: what kgsl says of the GPU, and the last submission it has finished, which the kernel reads as the
 * phones' read their fence word.
 *
 * Or, where reims-vgpu's device cannot be made over the phone's Vulkan driver (it is below metal2vulkan's floor: a
 * Bifrost Mali's) and there is no kgsl, the phone's OpenGL ES (GSI_GPU_KIND_GLES, gsi_gles.h): no Metal,
 * CoreAnimation's window server draws with its OpenGL ES renderer, whose calls gpud carries out on the phone's driver.
 * The region is the contexts' spans then; the kernel's part is the accelerator's clients of type GSI_GPU_GLES_CLIENT,
 * whose calls go to gpud whole as reims-vgpu's do.
 *
 * Or the GPU is whatever the phone's own Vulkan driver draws with (GSI_GPU_KIND_VULKAN), for Arcturus Engine: a client of
 * type GSI_GPU_VULKAN_CLIENT for each process that draws, whose calls go to gpud whole (userland/arcturus/vulkan/wire.hpp says what
 * they are) and are carried out on a device of the process's own (gsi/gpud/vulkan.cpp). The region is the memory of all of
 * them. Nothing here is a GPU's in particular: an Adreno's, a Mali's and a PowerVR's drivers are asked the same.
 *
 * Or the GPU is the phone's own Mali through Arm's kbase (GSI_GPU_KIND_KBASE below), the Arcturus way: gpud only puts
 * memory into the GPU's address space and runs the job chains the kernel gives it, and the region is memory the GPU and
 * every process of the machine see, uncached.
 */
#ifndef _GSI_GPU_H_
#define _GSI_GPU_H_

#include <stdint.h>

#define GSI_GPU_MAGIC           0x31475347u             /* "GSG1" */
#define GSI_GPU_REGION_PHYS     0x800000000ULL          /* the region's first byte, as the kernel sees it (32 GB) */
#define GSI_GPU_REGION_MAX      (4ULL << 30)            /* at most: the stub's offsets say GSI_OFF_GPU below it */
#define GSI_GPU_CHANNELS        48                      /* the kernel's threads in calls to gpud at once */
#define GSI_GPU_GPUD_SETUP_FD   10                      /* (gpud's) the setup socket */
#define GSI_GPU_GPUD_SFSHOW_FD  11                      /* (gpud's) its socket to darwin-sfshow, where there is one (gsi_gles.h) */
#define GSI_GPU_GPUD_CHANNEL_FD 16                      /* (gpud's) its first channel; the others after it */
#define GSI_GPU_SCALARS         16                      /* IOKit's most scalars in or out */
#define GSI_GPU_STRUCT_MAX      (64 * 1024)             /* the most struct bytes in or out a call carries */

enum {
	/* gpud -> launcher (setup): a[0] the region's bytes, a[1] the wire's version, a[2] the GPU's kind (GSI_GPU_KIND_*);
	 * its memfd in SCM_RIGHTS */
	GSI_GPU_HELLO   = 1,
	/* gpud -> launcher (setup), in its place: no device (why: on gpud's stderr) */
	GSI_GPU_FAIL    = 2,
	/* kernel -> gpud: a client of type `selector` opened by process `pid` (its name after the header, in
	 * `bytes`), whose number is `client`; answered GSI_GPU_RETURN (`ret`: refused unless kIOReturnSuccess) */
	GSI_GPU_OPEN    = 3,
	/* kernel -> gpud: client `client` is closed (its process's close, or its end); answered GSI_GPU_RETURN */
	GSI_GPU_CLOSE   = 4,
	/* kernel -> gpud: a call on client `client` by process `pid`: `selector`, `nscalars` scalars in a[],
	 * `bytes` of struct in after the header; it wants `out_scalars` scalars and `out_bytes` of struct out at
	 * most. Answered GSI_GPU_RETURN: `ret`, `nscalars` scalars out in a[], `bytes` of struct out after the header.
	 *  */
	GSI_GPU_CALL    = 5,
	GSI_GPU_RETURN  = 6,
	/* gpud -> kernel, in a call: it waits for the device; the kernel answers GSI_GPU_GO_ON, or GSI_GPU_CANCEL where the
	 * thread was interrupted (its process ends): the call then returns soon, kIOReturnAborted */
	GSI_GPU_AGAIN   = 7,
	GSI_GPU_GO_ON   = 8,
	GSI_GPU_CANCEL  = 9,
	/* gpud -> kernel, in a call: `selector` one of GSI_GPU_UP_*, in the calling task; answered GSI_GPU_UPRET (`ret`, a[]) */
	GSI_GPU_UPCALL  = 10,
	GSI_GPU_UPRET   = 11,
};

/* the upcalls: what gpud asks of the calling thread's task */
enum {
	/* a[0] bytes, a[1] alignment: a range of the task's addresses, mapped to nothing; a[0] out its address */
	GSI_GPU_UP_RESERVE = 1,
	/* a[0] the address, a[1] the region's offset, a[2] bytes, a[3] GSI_GPU_MAP_*: that part of the region there,
	 * in place of what was (a range GSI_GPU_UP_RESERVE gave) */
	GSI_GPU_UP_MAP  = 2,
	/* a[0] the address, a[1] bytes: mapped to nothing again (the range stays the task's) */
	GSI_GPU_UP_UNMAP = 3,
	/* a[0] the address, a[1] bytes: the range given back to the task */
	GSI_GPU_UP_RELEASE = 4,
	/* a[0] an address of the task's, a[1] bytes from it, which must be mapped: a[0] out the physical address of the
	 * first (what names an IOSurface's plane across the processes that map it) */
	GSI_GPU_UP_PHYS = 5,
};
#define GSI_GPU_MAP_WRITE       1
#define GSI_GPU_MAP_WRITE_COMBINE 2

/* the GPU's kind: the device tree's /gsi-gpu "kind" (absent: reims) */
#define GSI_GPU_KIND_REIMS      0               /* reims-vgpu's device over the phone's Vulkan driver */
#define GSI_GPU_KIND_KGSL       1               /* the phone's Adreno through kgsl, for Arcturus Engine */
#define GSI_GPU_KIND_GLES       2               /* the phone's OpenGL ES, for CoreAnimation's renderer of it (gsi_gles.h) */
#define GSI_GPU_KIND_KBASE      3               /* the phone's Mali through Arm's kbase (below) */
#define GSI_GPU_KIND_VULKAN     4               /* any GPU through the phone's Vulkan driver, for Arcturus Engine */
#define GSI_GPU_KIND_LAST       GSI_GPU_KIND_VULKAN
#define GSI_GPU_VULKAN_CLIENT   0x4152564bu     /* 'ARVK': the client type of a process that draws (wire.hpp, kWireClient) */
#define GSI_GPU_VULKAN_VERSION  2               /* what gpud's hello says of it (wire.hpp, kWireVersion) */

/*
 * GSI_GPU_KIND_KGSL: the kernel's calls (GSI_GPU_CALL, client 0, `selector` one of these); each answered GSI_GPU_RETURN
 * with `ret` 0 or Linux's -errno.
 *
 *   MAP     pages of the machine's at a buffer's GPU address: a[0] the buffer's address, a[1] its bytes, a[2] where
 *           in it this message's pages start, a[3] GSI_GPU_KGSL_*; the struct, runs of contiguous pages (struct
 *           gsi_gpu_kgsl_run), one after the other from there. With GSI_GPU_KGSL_LAST the buffer is whole: kgsl takes
 *           it.
 *   UNMAP   the buffer at a[0], a[1] bytes, gone from the GPU's address space: its pages are the kernel's again
 *           once this is answered
 *   SUBMIT  command buffers to run in order as submission a[0] (the kernel's number); the struct, a[1] of them
 *           (struct gsi_gpu_kgsl_ib). Answered once kgsl has them, not once they have run: the page's `retired`
 *   STOP    the run is ending: what is pending is waited for (a second at most), every buffer let go
 */
enum {
	GSI_GPU_KGSL_MAP = 0x4b01,
	GSI_GPU_KGSL_UNMAP = 0x4b02,
	GSI_GPU_KGSL_SUBMIT = 0x4b03,
	GSI_GPU_KGSL_STOP = 0x4b04,
};
#define GSI_GPU_KGSL_READ_ONLY  0x1             /* MAP: the GPU only reads the buffer */
#define GSI_GPU_KGSL_LAST       0x2             /* MAP: the buffer's last pages */
#define GSI_GPU_KGSL_IBS        128             /* command buffers in a submission, at most */
#define GSI_GPU_KGSL_MAGIC      0x4c53474b475347ULL     /* "GSGKGSL" */
/* 2: chip_id with the speed bin above it, gmem_base the UCHE's, the UBWC swizzle and macrotile mode gpud's; 3: cleaned */
#define GSI_GPU_KGSL_VERSION    3

struct gsi_gpu_kgsl_run {
	uint64_t        phys;           /* the machine's physical address of the first page */
	uint64_t        bytes;
};

struct gsi_gpu_kgsl_ib {
	uint64_t        address;
	uint32_t        words;
	uint32_t        reserved;
};

/* the region (GSI_GPU_KIND_KGSL): gpud writes it, the kernel reads it */
struct gsi_gpu_kgsl_page {
	uint64_t        magic;          /* GSI_GPU_KGSL_MAGIC */
	uint32_t        version;        /* GSI_GPU_KGSL_VERSION */
	uint32_t        state;          /* GSI_GPU_KGSL_READY, ... */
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
	/* the display's memory (gsi_boot.h's struct gsi_display), the GPU's for good: kgsl's address for its first byte, and its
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
	GSI_GPU_KGSL_READY = 1,
	GSI_GPU_KGSL_STOPPED = 2,
};

/*
 * GSI_GPU_KIND_KBASE: the phone's Mali through Arm's kbase driver (/dev/mali0 of a job manager's kbase, interface 11),
 * which darwin-gpud has as one context of its own (gsi/gpud/kbase.cpp; the kernel's side bsd/dev/gsi/gsi_mali.c).
 * gpud says so in its hello where DARWIN_GPU=mali is in its environment and a job of its own ran through the region.
 *
 * The region is memory of the GPU's for good: a buffer that gpud had made by Android's ION (or a dma-buf heap) that the
 * processors do not cache -- what a core writes there goes to memory, where the Mali reads it, and what the Mali wrote
 * a core reads from memory -- imported into kbase once: byte X of the region is the GPU's byte `region_gpu` + X. Its
 * first GSI_GPU_KBASE_PAGE bytes are gpud's page (struct gsi_gpu_kbase_page); the rest, from `window` on, the kernel's
 * to give out as it likes: no call makes a buffer of it or takes one away, its address is known from its offset.
 *
 * The kernel's calls (GSI_GPU_CALL, client 0, `selector` one of these), each answered GSI_GPU_RETURN with `ret` 0 or
 * Linux's
 * -errno:
 *
 *   ALLOC   memory of kbase's own, which no processor of the machine reaches: a[0] its bytes, a[1] GSI_GPU_KBASE_MEM_*;
 *           a[0] out its GPU address. PRIVATE: the GPU's to read and write (a target or texture only the GPU touches),
 *           never across a line of 4 GB (a thread's storage may not cross one); HEAP: the tiler's heap, a[0] bytes of
 *           the GPU's addresses held, a[2] of them there at first, more had at the GPU's faults past them; CODE:
 *           shaders, which the GPU may run and not write, in kbase's one window of 4 GB for them -- filled by WRITE
 *   WRITE   bytes into memory of ALLOC's CODE: a[0] its GPU address, a[1] where in it; the struct, the bytes
 *   FREE    memory of ALLOC's or MAP's at a[0] let go once submission a[1] is done (0: now) -- before `retired`
 *           says so, so that the machine's pages of a MAP are kbase's no more once it does (kbase invalidates their
 *           lines as it lets them go: gpud writes them back to memory first)
 *   MAP     pages of the machine's as the GPU's: a[0] the buffer's bytes, a[1] where in it this message's pages start,
 *           a[2] GSI_GPU_KBASE_*, a[3] the kernel's name for it, the same in each of its messages; the struct, runs of
 *           contiguous pages (struct gsi_gpu_kbase_run), one after the other from there. With GSI_GPU_KBASE_LAST the
 *           buffer is
 *           whole: kbase takes it, and a[0] out is its GPU address. The machine's memory is cached by the processors and
 *           the Mali does not see their caches (gsi_gpu_kbase_page's coherent 0): what a core wrote is to be cleaned
 *           out of them before a job reads it, and what the GPU wrote dropped from them before a core reads it
 *   SUBMIT  job chains to run as submission a[0] (the kernel's number: one more than the one before, from 1): the
 *           struct, a[1] of them (struct gsi_gpu_kbase_chain), in order -- each begins once the one before it, this
 *           submission's or the last one's, has ended. Answered once kbase has them; the page's `retired` says when
 *           they are done
 *   WAIT    until submission a[0] is done (the page's `retired` at or past it), a[1] milliseconds at most: -ETIMEDOUT
 *           past them. The caller's thread sleeps in the channel meanwhile
 *   STOP    the run is ending: what is pending is waited for (a second at most), everything let go
 */
enum {
	GSI_GPU_KBASE_ALLOC = 0x4d01,
	GSI_GPU_KBASE_WRITE = 0x4d02,
	GSI_GPU_KBASE_FREE = 0x4d03,
	GSI_GPU_KBASE_MAP = 0x4d04,
	GSI_GPU_KBASE_SUBMIT = 0x4d05,
	GSI_GPU_KBASE_STOP = 0x4d06,
	GSI_GPU_KBASE_WAIT = 0x4d07,
};
enum {
	GSI_GPU_KBASE_MEM_PRIVATE = 1,
	GSI_GPU_KBASE_MEM_HEAP = 2,
	GSI_GPU_KBASE_MEM_CODE = 3,
};
#define GSI_GPU_KBASE_READ_ONLY 0x1             /* MAP: the GPU only reads the buffer */
#define GSI_GPU_KBASE_LAST      0x2             /* MAP: the buffer's last pages */
#define GSI_GPU_KBASE_CHAINS    64              /* job chains in a submission, at most */
#define GSI_GPU_KBASE_PAGE      16384           /* gpud's page: the region's first bytes */
#define GSI_GPU_KBASE_PARAMS    48              /* panfrost's GET_PARAM, DRM_PANFROST_PARAM_GPU_PROD_ID..SELECTED_COHERENCY */
#define GSI_GPU_KBASE_MAGIC     0x45534142475347ULL     /* "GSGBASE" */
#define GSI_GPU_KBASE_VERSION   3               /* 3: the faults' ring */
#define GSI_GPU_KBASE_FAULTS    64              /* the last submissions whose chains faulted, remembered */

struct gsi_gpu_kbase_run {
	uint64_t        phys;           /* the machine's physical address of the first page */
	uint64_t        bytes;
};

struct gsi_gpu_kbase_chain {
	uint64_t        jc;             /* the first job's GPU address */
	uint32_t        requirements;   /* GSI_GPU_KBASE_FRAGMENT: a fragment job chain (job slot 0); else vertex, tiler, compute */
	uint32_t        reserved;
};
#define GSI_GPU_KBASE_FRAGMENT  0x1

/* the region's first bytes (GSI_GPU_KIND_KBASE): gpud writes it, the kernel reads it */
struct gsi_gpu_kbase_page {
	uint64_t        magic;          /* GSI_GPU_KBASE_MAGIC */
	uint32_t        version;        /* GSI_GPU_KBASE_VERSION */
	uint32_t        state;          /* GSI_GPU_KBASE_READY, ... */
	volatile uint32_t retired;      /* the last submission whose chains, and every one's before it, have ended */
	volatile uint32_t submitted;    /* the last given to kbase */
	uint32_t        pid;            /* gpud's */
	uint32_t        coherent;       /* 1: the GPU sees the processors' caches (for MAP's memory); 0: it does not */
	uint64_t        region_gpu;     /* the GPU's address of the region's first byte */
	uint64_t        region_bytes;
	uint64_t        window;         /* where in the region the kernel's part starts */
	/* the display's memory (gsi_boot.h's struct gsi_display), the GPU's for good: its GPU address, and its bytes (0: not
	 * had) */
	uint64_t        scanout_gpu, scanout_bytes;
	/* what the GPU is, as panfrost's GET_PARAM says it, by its parameter's number (DRM_PANFROST_PARAM_*); the system's
	 * timestamp and its frequency are not here (the processors' counter) */
	uint64_t        param[GSI_GPU_KBASE_PARAMS];
	uint32_t        kbase_major, kbase_minor;
	volatile uint64_t gpu_nanoseconds;      /* the GPU's time on the submissions, in all */
	volatile uint32_t timed;        /* ... on how many */
	volatile uint32_t faults;       /* job chains that did not end DONE */
	volatile uint64_t allocated, allocated_bytes, mapped, mapped_bytes;     /* ALLOC's and MAP's now */
	char            name[32];       /* "Mali-G72 MP3" */
	/*
	 * (version 3) the submissions a chain of which ended other than DONE -- kbase's event code beside each -- the last
	 * GSI_GPU_KBASE_FAULTS of them: chain fault n at [n % GSI_GPU_KBASE_FAULTS], fault_count of them in all.
	 * Written before `retired` passes the submission, so whoever has seen it done finds its fault here.
	 */
	volatile uint32_t fault_count;
	volatile uint32_t fault_number[GSI_GPU_KBASE_FAULTS];
	volatile uint32_t fault_event[GSI_GPU_KBASE_FAULTS];
};
enum {
	GSI_GPU_KBASE_READY = 1,
	GSI_GPU_KBASE_STOPPED = 2,
};

struct gsi_gpu_msg {
	uint32_t        magic;
	uint16_t        op;
	uint16_t        nscalars;
	uint32_t        selector;
	int32_t         ret;
	uint64_t        client;
	int32_t         pid;
	uint32_t        bytes;          /* struct bytes after the header */
	uint32_t        out_scalars, out_bytes;
	uint64_t        a[GSI_GPU_SCALARS];
};

#if defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)
/*
 * The kernel's side (osfmk/gsi/gsi_gpu.c): a channel taken for a call, the call written into its message (struct
 * bytes after it, GSI_GPU_STRUCT_MAX at most), sent, and its answer read into the same message; meanwhile the thread
 * sleeps as a thread of Darwin's, and gpud's upcalls are carried out with up(). The channel then given back.
 */
#ifdef __cplusplus
extern "C" {
#endif
struct gsi_gpu_channel;
typedef int32_t (*gsi_gpu_upcall_t)(void *ctx, uint32_t kind, const uint64_t *in, uint32_t nin, uint64_t *out);
uint64_t gsi_gpu_region_size(void);             /* 0: no GPU */
uint32_t gsi_gpu_kind(void);                    /* GSI_GPU_KIND_*, once there is a GPU */
bool darwin_gsi_kgsl_start(void);               /* (bsd/dev/gsi/gsi_kgsl.c) GSI_GPU_KIND_KGSL: DarwinGPU started over it */
/*
 * (bsd/dev/gsi/gsi_mali.c) GSI_GPU_KIND_KBASE: gpud's page read (and gsi_mali_test=1's test run); then the calls below,
 * each
 * 0 or Linux's -errno. The region's bytes from `window` on are the kernel's: gsi_mali_region() maps them.
 */
bool darwin_gsi_mali_start(void);
const volatile struct gsi_gpu_kbase_page *gsi_mali_page(void);
void *gsi_mali_region(uint64_t offset, uint64_t bytes); /* the region's bytes there, mapped for the kernel (NULL: not) */
int gsi_mali_alloc(uint64_t bytes, uint32_t kind, uint64_t initial, uint64_t *gpu);
int gsi_mali_write(uint64_t gpu, uint64_t offset, const void *data, uint32_t bytes);
int gsi_mali_free(uint64_t gpu, uint32_t after);
/* MAP: the buffer's pages, one run after the other, then its end (its GPU address); one buffer at a time (the caller's lock) */
int gsi_mali_map_begin(uint64_t bytes, bool read_only);
int gsi_mali_map_run(uint64_t phys, uint64_t bytes);
int gsi_mali_map_end(uint64_t *gpu);
uint32_t gsi_mali_submit(const struct gsi_gpu_kbase_chain *chains, uint32_t count); /* its number; 0: not given */
bool gsi_mali_done(uint32_t number);
/* (once done) kbase's event code for a chain of submission NUMBER that faulted, 0 when none did -- as far as the page's
 * ring remembers: GSI_GPU_KBASE_FAULTS faults after it, it is gone */
uint32_t gsi_mali_fault(uint32_t number);
bool gsi_mali_wait(uint32_t number, uint32_t ms);       /* asleep until it is done: whether it is (not under a lock) */
uint32_t gsi_mali_last(void);                   /* the last submission's number */
struct gsi_gpu_channel *gsi_gpu_take(void);     /* NULL: gpud is gone */
void gsi_gpu_give(struct gsi_gpu_channel *ch);
struct gsi_gpu_msg *gsi_gpu_message(struct gsi_gpu_channel *ch);
int32_t gsi_gpu_exchange(struct gsi_gpu_channel *ch, gsi_gpu_upcall_t up, void *ctx);
void darwin_gsi_gpu_init(void);
#ifdef __cplusplus
}
#endif
#endif /* KERNEL */

#endif /* _GSI_GPU_H_ */
