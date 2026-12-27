/*
 * MiniIOSurface: a stand-in for Apple's closed IOSurface.kext (see MiniIOSurface.h).
 *
 * A surface is a piece of wired kernel memory: one page of state that clients read directly,
 * followed by the pixels. Every client that knows a surface has the whole of it mapped once.
 * Surfaces travel between processes as Mach send rights (IOSurfaceSendRight) or by number.
 *
 * What is not here: child surfaces, wrapping of client memory, purgeability (what is marked
 * volatile is only counted: MiniIOSurfaceVolatile()), compression, notifications. Calls that are
 * not implemented are logged once and refused.
 */

#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitServer.h>                  /* ipc_port_copy_send_mqueue: a send right of its own for each waiting notification */
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSUnserialize.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/thread_call.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/board/services.h>
#include <sys/board/loader.h>
#include <sys/board/gpu.h>

#include "MiniIOSurfacePrivate.h"

#if DARWIN_GSI
extern "C" uint64_t gsi_display_memory(uint64_t * phys);       /* osfmk/gsi/gsi_console.c */
extern "C" uint32_t gsi_display_row(void);
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
#endif
/* darwin: once user space owns the console the kernel's IOLog reaches no log we can read: say it in the loader's */
#define IOLog(...) darwin_tl(__VA_ARGS__)

static_assert(sizeof(struct minisurf_plane) == 0x80, "plane layout");
static_assert(sizeof(struct minisurf_result) == 0x68, "result layout");
static_assert(offsetof(struct minisurf_shared, attachments) == 0x34, "shared layout");
static_assert(sizeof(struct minisurf_shared) == 0xb8, "shared layout");
static_assert(sizeof(struct minisurf_result) + 20 * sizeof(struct minisurf_plane) == MINISURF_RESULT_MAX, "result size");

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

IOLock *         gSurfaceLock;
/*
 * The keys CoreVideo bridges between a pixel buffer's attachments and its surface's values (colour primaries, transfer
 * function and the like), as IOSurfaceSetCoreVideoBridgedKeys (selector 54) names them, once per process that uses
 * CoreVideo. IOSurfaceRemoveCoreVideoBridgedValues (trap 8) takes those values off a surface, which is how a buffer
 * handed back to a pool forgets the colour of the picture it held. Unanswered, every process printed
 * "kIOSurfaceMethodSetCoreVideoBridgedKeys failed: e00002c7" and a buffer kept its attachments when it was reused.
 * With gSurfaceLock.
 */
OSArray *        gBridgedKeys;
MiniIOSurface *  gSurfaceTable[MINISURF_TABLE_SIZE];     /* index = surface number; [0] unused */
static uint32_t         gSurfaceNext = 1;
static uint32_t         gSurfaceCount;
static uint64_t         gSurfaceBytes;
static uint32_t         gSurfaceUnheld;         /* surfaces around client memory that could not be made (said a few times) */
/* what making surfaces and taking them away has cost since it was last asked (MiniIOSurfaceCost()) */
uint64_t         gSurfaceMaking, gSurfaceFreeing;
uint32_t         gSurfacesMade, gSurfacesFreed;
uint64_t         gSurfaceLogged[2];                      /* selectors already complained about */
/* Boot-arg surftrace=N: log the first N surfaces created (default 24). */
TUNABLE(uint32_t, gSurfaceTrace, "surftrace", 24);
uint32_t         gSurfaceTraced;                         /* (a tunable is read-only after boot) */
/*
 * Boot-arg surftrace_of=NAME: only the surfaces made by programs whose name begins with NAME count for
 * surftrace (then up to N of theirs), and what becomes of them is said as well: the ports made for them
 * and who looks them up from a port (another program, which shows it: the window server for a layer).
 */
char             gSurfaceTraceOf[32];

/* A line about a traced surface: to the loader's log too, where it outlives the kernel's own, short log. */
void
traceLine(const char * format, ...)
{
	char line[600];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	if (gSurfaceTraceOf[0] != 0) {
		loader_log_line(line);
	}
	IOLog("%s", line);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

OSDefineMetaClassAndStructors(MiniIOSurface, OSObject);

/*
 * The memory of the big surfaces is kept when they go, a few pieces of it, and given to the
 * next surface of the same size. CoreAnimation makes a surface of the whole display for every
 * frame and frees one: 14 MB got, cleared, entered into the kernel's map and taken out of it
 * again, sixty times a second -- 2.8 ms to make and 2 ms to free each, a quarter of the time
 * there is for a frame, on the thread that draws it. A piece that is kept is cleared again
 * before it is given out: a new surface is all zeroes, whoever makes it. The clearing is done
 * by the display's driver between two frames (MiniIOSurfaceClearKept(): while it copies a
 * frame to the panel the memory is busy enough, and the copy took half as long again when
 * this ran beside it), or a moment later by a thread of this file's if no frames are going
 * out, or by whoever asks for the memory if that comes first.
 */
#define SURFACE_KEPT            4
#define SURFACE_CLEAR_MS        40              /* kept memory is cleared this long after, if the display's driver has not done it */

static struct {
	IOBufferMemoryDescriptor *      memory;
	bool                            clear;          /* cleared since it was last a surface's */
	bool                            busy;           /* being cleared right now */
	uint64_t                        since;          /* when it was kept */
} gSurfaceKept[SURFACE_KEPT];
uint32_t         gSurfacesNotKept[2];    /* memory not kept: somebody else had it too; it put out a piece kept longer */
static IOLock *         gSurfaceKeptLock;
static thread_call_t    gSurfaceClearing;
static uint32_t         gSurfacesGivenAgain;    /* for MiniIOSurfaceCost() */
/* boot-arg surf_clear=0: kept memory is given out as it is (to see what the clearing costs; a surface is then not all zeroes) */
static TUNABLE(uint32_t, gSurfaceClear, "surf_clear", 1);

/*
 * Zeroes the processor wrote are in its cache, dirty, until they are written back: the GPU then draws into the memory
 * underneath, and the display's driver cleans and invalidates the surface before it copies it out -- which could write
 * those zeroes back OVER the GPU's frame. Memory a surface gets is written back to memory as soon as it has been zeroed.
 */
void
surfaceMemoryWriteBack(const void * from, vm_size_t bytes)
{
	for (uintptr_t line = (uintptr_t) from & ~(uintptr_t) 63; line < (uintptr_t) from + bytes; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* (what it costs, for sysctl kern.darwin.gpu_memory: locks that found the GPU's drawing newer than the cache, those of
 * them that had to wait for the GPU, and the time they waited) */
uint64_t gSurfaceLockSyncs, gSurfaceLockWaits, gSurfaceLockWaited;

void
MiniIOSurfaceLockReport(uint64_t * syncs, uint64_t * waits, uint64_t * waitedUs)
{
	*syncs = gSurfaceLockSyncs;
	*waits = gSurfaceLockWaits;
	*waitedUs = gSurfaceLockWaited;
}

void
MiniIOSurfaceReport(uint64_t * count, uint64_t * bytes, uint64_t * kept)
{
	*count = gSurfaceCount;
	*bytes = gSurfaceBytes;
	*kept = 0;
	if (gSurfaceKeptLock != NULL) {
		IOLockLock(gSurfaceKeptLock);
		for (unsigned i = 0; i < SURFACE_KEPT; i++) {
			*kept += gSurfaceKept[i].memory != NULL ? gSurfaceKept[i].memory->getCapacity() : 0;
		}
		IOLockUnlock(gSurfaceKeptLock);
	}
}

void
MiniIOSurfaceClearKept(void)
{
	if (gSurfaceKeptLock == NULL || !gSurfaceClear) {
		return;
	}
	IOLockLock(gSurfaceKeptLock);
	for (unsigned i = 0; i < SURFACE_KEPT; i++) {
		IOBufferMemoryDescriptor * memory = gSurfaceKept[i].memory;

		if (memory == NULL || gSurfaceKept[i].clear || gSurfaceKept[i].busy) {
			continue;
		}
		gSurfaceKept[i].busy = true;
		IOLockUnlock(gSurfaceKeptLock);
		bzero(memory->getBytesNoCopy(), memory->getCapacity());
		surfaceMemoryWriteBack(memory->getBytesNoCopy(), memory->getCapacity());
		IOLockLock(gSurfaceKeptLock);
		gSurfaceKept[i].busy = false;
		gSurfaceKept[i].clear = true;
	}
	IOLockUnlock(gSurfaceKeptLock);
}

static void
surfaceMemoryClear(thread_call_param_t unused0 __unused, thread_call_param_t unused1 __unused)
{
	MiniIOSurfaceClearKept();
}

/* Memory for a surface: the state page and `bytes` after it, all zeroes. */
/*
 * The display's size, whose frames of the window server's are made in one piece below 4 GB (MiniIOSurfaceSetScanout), for the
 * display controller to fetch them itself: from pieces put aside as the display starts. Asked for when the window server
 * makes its surfaces, there was no such piece any more -- the kernel's memory below 4 GB is
 * a window of some 190 MB, taken in pages by then.
 */
#define SCANOUT_SLOTS   4
static uint32_t gScanoutWidth, gScanoutHeight;
static uint32_t gScanoutRow;            /* (gsi) the display's memory's rows, which its frames keep to; 0: any */
static IOLock * gScanoutLock;
/*
 * Memory whose surface (or GPU buffer) is gone and that somebody still holds, a program's mapping of it as a rule: in no
 * count, it was found only as the wired memory that neither the surfaces nor the GPU's buffers explained -- some 700 MB
 * after 18 starts of Camera (17.12), the system thrashing. The place's own reference is the maker's, let go once it is
 * the last one: looked at every MEMORY_HELD_MS for as long as there is any.
 */
#define MEMORY_HELD     256
#define MEMORY_HELD_MS  1000
static thread_call_t    gMemoryHeldLook;
static struct {
	IOMemoryDescriptor *    memory;
	bool                    surface;
} gMemoryHeld[MEMORY_HELD];

/* With gSurfaceKeptLock held: what only its place here still holds, let go; how many are left */
static unsigned
memoryHeldSweep(void)
{
	unsigned left = 0;

	for (unsigned i = 0; i < MEMORY_HELD; i++) {
		if (gMemoryHeld[i].memory != NULL && gMemoryHeld[i].memory->getRetainCount() == 1) {
			OSSafeReleaseNULL(gMemoryHeld[i].memory);
		}
		left += gMemoryHeld[i].memory != NULL;
	}
	return left;
}

static void
memoryHeldLook(thread_call_param_t unused0 __unused, thread_call_param_t unused1 __unused)
{
	unsigned left;

	IOLockLock(gSurfaceKeptLock);
	left = memoryHeldSweep();
	IOLockUnlock(gSurfaceKeptLock);
	if (left != 0) {
		AbsoluteTime deadline;

		clock_interval_to_deadline(MEMORY_HELD_MS, kMillisecondScale, &deadline);
		thread_call_enter_delayed(gMemoryHeldLook, deadline);
	}
}

void
MiniIOSurfaceMemoryBack(IOMemoryDescriptor * memory, bool surface)
{
	if (memory->getRetainCount() != 1 && gMemoryHeldLook != NULL) {
		AbsoluteTime deadline;

		IOLockLock(gSurfaceKeptLock);
		(void) memoryHeldSweep();
		for (unsigned i = 0; i < MEMORY_HELD && memory != NULL; i++) {
			if (gMemoryHeld[i].memory == NULL) {
				gMemoryHeld[i].memory = memory;
				gMemoryHeld[i].surface = surface;
				memory = NULL;
			}
		}
		IOLockUnlock(gSurfaceKeptLock);
		clock_interval_to_deadline(MEMORY_HELD_MS, kMillisecondScale, &deadline);
		thread_call_enter_delayed(gMemoryHeldLook, deadline);
	}
	OSSafeReleaseNULL(memory);
}

void
MiniIOSurfaceHeld(task_t task, uint32_t count[2], uint64_t bytes[2])
{
	count[0] = count[1] = 0;
	bytes[0] = bytes[1] = 0;
	if (gSurfaceKeptLock == NULL) {
		return;
	}
	IOLockLock(gSurfaceKeptLock);
	(void) memoryHeldSweep();
	for (unsigned i = 0; i < MEMORY_HELD; i++) {
		IOMemoryDescriptor * memory = gMemoryHeld[i].memory;
		IOMemoryMap * map = NULL;

		if (memory == NULL ||
		    (task != NULL && (map = memory->createMappingInTask(task, 0, kIOMapAnywhere | kIOMapReference)) == NULL)) {
			continue;
		}
		OSSafeReleaseNULL(map);
		count[gMemoryHeld[i].surface]++;
		bytes[gMemoryHeld[i].surface] += memory->getLength();
	}
	IOLockUnlock(gSurfaceKeptLock);
}

static struct {
	IOMemoryDescriptor *            memory;
	uint8_t *                       kernel;
	vm_size_t                       bytes;
	uint64_t                        phys;
	bool                            low;            /* MiniIOLowMemory()'s */
	int                             holds;          /* its retain count when no surface has it (a kept mapping holds it too) */
	bool                            busy;
	bool                            lingering;     /* let go by its surface while somebody else still held the memory */
} gScanoutSlot[SCANOUT_SLOTS];

/*
 * Memory below 4 GB in one piece, out of what the loader kept there for devices with 32-bit addresses (boot-args lowdma=,
 * lowdma_mb=; window.c). A phone whose kernel's window is all above 4 GB has no other: the display controller could then be
 * shown none of the window server's frames, and the processor copied every one of them (redwood, 4 GB and up: 7 s of every 20
 * while anything moved). Taken for good, from the bottom up. Every mapping of it has to say its CACHE: it is none of the
 * kernel's own pages, and would be taken for a device's registers. kIOMapCopybackCache is what the surfaces' other memory
 * has; kIOMapWriteCombineCache is ordinary memory too once the pmap knows the range (darwin_normal_nc_lo, pmap.c).
 * NULL: none kept, or no room left.
 */
extern "C" uint64_t darwin_normal_nc_lo, darwin_normal_nc_hi;       /* (pmap_paddr_t: 64 bits) */

IOMemoryDescriptor *
MiniIOLowMemory(vm_size_t bytes, IOOptionBits cache, uint64_t * phys, void ** kernel)
{
	static uint64_t next, end;
	static bool looked;
	IOMemoryDescriptor * memory;
	IOMemoryMap * map;

	if (!looked) {
		uint64_t from = 0;
		uint32_t megabytes = 0;

		looked = true;
		if (PE_parse_boot_argn("lowdma", &from, sizeof(from)) && PE_parse_boot_argn("lowdma_mb", &megabytes, sizeof(megabytes)) &&
		    from != 0 && from + ((uint64_t) megabytes << 20) <= 0x100000000ULL) {
			next = round_page_64(from);
			end = trunc_page_64(from + ((uint64_t) megabytes << 20));
			if (darwin_normal_nc_hi == 0) {
				darwin_normal_nc_lo = next;
				darwin_normal_nc_hi = end;
			}
		}
	}
	bytes = round_page(bytes);
	if (bytes == 0 || next >= end || bytes > end - next) {
		return NULL;
	}
	memory = IOMemoryDescriptor::withAddressRange(next, bytes, kIODirectionInOut | kIOMemoryMapperNone, NULL);
	map = memory != NULL ? memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | cache) : NULL;
	if (map == NULL) {
		OSSafeReleaseNULL(memory);
		return NULL;
	}
	*phys = next;
	*kernel = (void *) map->getVirtualAddress();    /* (the map is kept: never released) */
	next += bytes;
	return memory;
}

static IOBufferMemoryDescriptor *
surfaceMemory(vm_size_t bytes)
{
	IOBufferMemoryDescriptor * memory = NULL;
	bool clear = false;

	if (bytes >= SURFACE_KEEP_FROM && gSurfaceKeptLock != NULL) {
		IOLockLock(gSurfaceKeptLock);
		for (int pass = 0; pass < 2 && memory == NULL; pass++) {
			/* one that is clear already, if there is one */
			for (unsigned i = 0; i < SURFACE_KEPT && memory == NULL; i++) {
				if (gSurfaceKept[i].memory != NULL && !gSurfaceKept[i].busy && (pass == 1 || gSurfaceKept[i].clear) &&
				    gSurfaceKept[i].memory->getCapacity() == bytes) {
					memory = gSurfaceKept[i].memory;
					clear = gSurfaceKept[i].clear;
					gSurfaceKept[i].memory = NULL;
				}
			}
		}
		gSurfacesGivenAgain += memory != NULL;
		IOLockUnlock(gSurfaceKeptLock);
		if (memory != NULL && !clear) {
			bzero(memory->getBytesNoCopy(), gSurfaceClear ? bytes : PAGE_SIZE);
			surfaceMemoryWriteBack(memory->getBytesNoCopy(), gSurfaceClear ? bytes : PAGE_SIZE);
		}
	}
	if (memory == NULL) {
		memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, bytes,
		    PAGE_SIZE);
		/* (new memory is zeroed by the processor too, page by page) */
		if (memory != NULL) {
			surfaceMemoryWriteBack(memory->getBytesNoCopy(), memory->getCapacity());
		}
	}
	return memory;
}

/*
 * A surface is gone: its memory is kept for the next, if it is big and nobody else has it. When
 * all the places are taken, it takes the place of the piece kept longest: pieces of a size nobody
 * asks for again (a big picture made once) once stayed there for good, and then no frame's memory
 * was kept any more -- each made afresh and freed (2 to 4 ms, and 1 to 2) instead of 0.3 and 0.05.
 */
static void
surfaceMemoryBack(IOBufferMemoryDescriptor * memory)
{
	IOBufferMemoryDescriptor * evicted = NULL;

	if (memory->getCapacity() >= SURFACE_KEEP_FROM && memory->getRetainCount() != 1) {
		OSIncrementAtomic(&gSurfacesNotKept[0]);
	}
	if (memory->getCapacity() >= SURFACE_KEEP_FROM && memory->getRetainCount() == 1 && gSurfaceKeptLock != NULL) {
		int oldest = -1;

		IOLockLock(gSurfaceKeptLock);
		for (unsigned i = 0; i < SURFACE_KEPT && memory != NULL; i++) {
			if (gSurfaceKept[i].memory == NULL) {
				gSurfaceKept[i].memory = memory;
				gSurfaceKept[i].clear = gSurfaceKept[i].busy = false;
				gSurfaceKept[i].since = mach_absolute_time();
				memory = NULL;
			} else if (!gSurfaceKept[i].busy && (oldest < 0 || gSurfaceKept[i].since < gSurfaceKept[oldest].since)) {
				oldest = (int) i;
			}
		}
		if (memory != NULL && oldest >= 0) {
			evicted = gSurfaceKept[oldest].memory;
			gSurfaceKept[oldest].memory = memory;
			gSurfaceKept[oldest].clear = gSurfaceKept[oldest].busy = false;
			gSurfaceKept[oldest].since = mach_absolute_time();
			memory = NULL;
			gSurfacesNotKept[1]++;
		}
		IOLockUnlock(gSurfaceKeptLock);
		if (evicted != NULL) {
			evicted->release();
		}
		if (memory == NULL) {
			if (gSurfaceClear) {
				AbsoluteTime deadline;

				clock_interval_to_deadline(SURFACE_CLEAR_MS, kMillisecondScale, &deadline);
				thread_call_enter_delayed(gSurfaceClearing, deadline);
			}
			return;
		}
	}
	MiniIOSurfaceMemoryBack(memory, true);
}

void
MiniIOSurface::free(void)
{
	uint64_t began = mach_absolute_time();

	if (traced && kpixels != NULL) {
		uint32_t nonzero = 0, middle = 0;

		for (uint32_t at = 0; at + 4 <= info.allocSize; at += 64) {
			nonzero += kpixels[at] != 0 || kpixels[at + 1] != 0 || kpixels[at + 2] != 0 || kpixels[at + 3] != 0;
		}
		memcpy(&middle, kpixels + (info.allocSize / 2 & ~3u), 4);
		traceLine("MiniIOSurface: surface %u (%ux%u) goes: of every 64 bytes %u of %u begin with a pixel that is not 0, one in "
		    "the middle 0x%08x\n", sid, info.width, info.height, nonzero, info.allocSize / 64, middle);
	}

	OSSafeReleaseNULL(values);
	OSSafeReleaseNULL(snapshot);
	if (snapshotLock != NULL) {
		IOLockFree(snapshotLock);
	}
	OSSafeReleaseNULL(clientMap);
	if (client != NULL) {
		client->complete();
		client->release();
		client = NULL;
	}
	if (memory != NULL && scanoutPhys != 0) {
		/* (back to its place, for the window server's next frame; one somebody else still holds is not given again) */
		IOLockLock(gScanoutLock);
		for (unsigned i = 0; i < SCANOUT_SLOTS; i++) {
			if (gScanoutSlot[i].memory == memory) {
				if (memory->getRetainCount() == gScanoutSlot[i].holds + 1) {
					gScanoutSlot[i].busy = false;
				} else {
					/*
					 * Still held (the GPU's mapping of it, freed after the GPU is done; the display's hold on the frame
					 * on the panel): given again once only the slot holds it (see the window server's next frame). Kept
					 * busy for good, a window server that died -- backboardd's crash takes its frames with it -- left
					 * the next one none: every frame of the rest of the boot copied by the processor (27.11, hometl2: "0
					 * of them ... (scanout)", the frames' release some 14 ms late and the home screen at 30 a second).
					 */
					gScanoutSlot[i].lingering = true;
					IOLog("MiniIOSurface: the window server's frame %u is let go, its memory still held (%d): given again when "
					    "let go\n", sid, memory->getRetainCount());
				}
			}
		}
		IOLockUnlock(gScanoutLock);
		memory->release();
		memory = NULL;
	} else if (memory != NULL) {
		surfaceMemoryBack((IOBufferMemoryDescriptor *) memory);         /* (surfaceMemory()'s) */
		memory = NULL;
	}
	OSObject::free();
	OSAddAtomic64((SInt64) (mach_absolute_time() - began), (SInt64 *) &gSurfaceFreeing);
	OSIncrementAtomic(&gSurfacesFreed);
}

unsigned
MiniIOSurfaceSetScanout(uint32_t width, uint32_t height)
{
	/* a frame's rows as the window server lays them out (64-byte aligned, as a rule; 256 here) and room to spare */
	const vm_size_t bytes = PAGE_SIZE + round_page(((width * 4 + 255) & ~255u) * (vm_size_t) height + 65536);
	unsigned made = 0;

	if (gScanoutLock != NULL || width == 0 || height == 0) {
		return 0;
	}
	gScanoutLock = IOLockAlloc();
#if DARWIN_GSI
	/*
	 * the GSI: the pieces are of the display's memory (osfmk/gsi/gsi_boot.h's struct gsi_display), Android's display's, which
	 * the panel's plane fetches the frames from and the GPU draws into as the launcher and darwin-gpud have it -- not
	 * the machine's, which neither can.
	 */
	{
		uint64_t base = 0;
		const uint64_t all = gsi_display_memory(&base);
		uint8_t * kernel = all != 0 ? (uint8_t *) ml_io_map((vm_offset_t) base, (vm_size_t) all) : NULL;
		/*
		 * (a layer of SurfaceFlinger's: the memory is one buffer of Android's, a frame shown as a part of it -- each frame on
		 * its rows, its first pixel, a page into its piece, at a row's start; and the pieces sized by the buffer's rows,
		 * which the window server's frames of the display's size are given)
		 */
		const uint32_t row = gsi_display_row();
		const vm_size_t rows = row != 0 && row > ((width * 4 + 255) & ~255u) ? row : ((width * 4 + 255) & ~255u);
		/* (64 rows and 256 KB to spare: CoreAnimation asks for more than the rows take -- 10649600 bytes for 1080x2400
		 * on rows of 4352 -- and with 65536 to spare no piece was large enough, every frame at that size copied by the
		 * processors) */
		const vm_size_t piece = row != 0 ? PAGE_SIZE + round_page(rows * (vm_size_t) (height + 64) + 262144) : bytes;
		uint64_t at = 0;

		for (unsigned i = 0; kernel != NULL && i < SCANOUT_SLOTS; i++) {
			while (row != 0 && (at + PAGE_SIZE) % row != 0 && at < all) {
				at += PAGE_SIZE;
			}
			if (at + piece > all) {
				break;
			}
			IOMemoryDescriptor * memory = IOMemoryDescriptor::withAddressRange(base + at, piece,
			    kIODirectionInOut | kIOMemoryMapperNone, NULL);

			if (memory == NULL) {
				break;
			}
			gScanoutSlot[i].memory = memory;
			gScanoutSlot[i].kernel = kernel + at;
			gScanoutSlot[i].bytes = piece;
			gScanoutSlot[i].holds = memory->getRetainCount();
			gScanoutSlot[i].phys = base + at;
			made++;
			at += piece;
		}
		gScanoutRow = made != 0 ? row : 0;
		IOLog("MiniIOSurface: scanout: %u pieces of %lu KB of the display's memory (%llu KB at %#llx) put aside for the window "
		    "server's %ux%u frames%s\n", made, (unsigned long) (piece >> 10), (unsigned long long) (all >> 10),
		    (unsigned long long) base, width, height, row != 0 ? ", on the rows of Android's buffer" : "");
		gScanoutWidth = made != 0 ? width : 0;
		gScanoutHeight = made != 0 ? height : 0;
		return made;
	}
#endif
	for (unsigned i = 0; i < SCANOUT_SLOTS; i++) {
		uint64_t phys = 0;
		void * kernel = NULL;
		IOMemoryDescriptor * memory = MiniIOLowMemory(bytes, kIOMapCopybackCache, &phys, &kernel);

		gScanoutSlot[i].low = memory != NULL;
		if (memory == NULL) {
			IOBufferMemoryDescriptor * own = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
			    kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, 0x00000000fffff000ULL);

			memory = own;
			phys = own != NULL ? own->getPhysicalSegment(0, NULL, kIOMemoryMapperNone) : 0;
			kernel = own != NULL ? own->getBytesNoCopy() : NULL;
		}
		if (memory == NULL || phys == 0 || phys + bytes > 0x100000000ULL) {
			IOLog("MiniIOSurface: scanout: no piece %u of %lu KB below 4 GB (%s %#llx)\n", i, (unsigned long) (bytes >> 10),
			    memory == NULL ? "none given" : "given at", (unsigned long long) phys);
			OSSafeReleaseNULL(memory);
			break;
		}
		gScanoutSlot[i].memory = memory;
		gScanoutSlot[i].kernel = (uint8_t *) kernel;
		gScanoutSlot[i].bytes = bytes;
		gScanoutSlot[i].holds = memory->getRetainCount();
		gScanoutSlot[i].phys = phys;
		made++;
	}
	IOLog("MiniIOSurface: scanout: %u pieces of %lu KB below 4 GB put aside for the window server's %ux%u frames, the first at %#llx\n",
	    made, (unsigned long) (bytes >> 10), width, height, (unsigned long long) gScanoutSlot[0].phys);
	gScanoutWidth = made != 0 ? width : 0;
	gScanoutHeight = made != 0 ? height : 0;
	return made;
}

uint64_t
MiniIOSurfaceScanoutAddress(MiniIOSurface * surface)
{
	return surface != NULL && surface->scanoutPhys != 0 ? surface->scanoutPhys + PAGE_SIZE + surface->info.offset : 0;
}

/* How many surfaces were made and freed since this was last asked, and the microseconds each took on average. */
void
MiniIOSurfaceCost(uint32_t * made, uint64_t * making, uint32_t * freed, uint64_t * freeing, uint32_t * again)
{
	uint64_t nanos;

	*again = OSBitAndAtomic(0, &gSurfacesGivenAgain);

	*made = OSBitAndAtomic(0, &gSurfacesMade);
	*freed = OSBitAndAtomic(0, &gSurfacesFreed);
	absolutetime_to_nanoseconds(gSurfaceMaking, &nanos);
	*making = *made ? nanos / NSEC_PER_USEC / *made : 0;
	absolutetime_to_nanoseconds(gSurfaceFreeing, &nanos);
	*freeing = *freed ? nanos / NSEC_PER_USEC / *freed : 0;
	gSurfaceMaking = gSurfaceFreeing = 0;
}

/* The values changed: a new seed, and how much room a client needs to fetch them. */
void
MiniIOSurface::updateValuesState(void)
{
	struct minisurf_shared * sh = shared();
	uint32_t size = 0;

	if (values != NULL && values->getCount() != 0) {
		OSSerialize * s = OSSerialize::binaryWithCapacity(4096);
		if (s != NULL) {
			if (values->serialize(s)) {
				size = s->getLength() + VALUE_HEADER;
			}
			s->release();
		}
	}
	sh->valuesSeed = (sh->valuesSeed + 2) | 1;
	sh->valuesSize = size;
}

uint32_t
dictNumber(OSDictionary * dict, const char * key, uint32_t missing)
{
	OSObject * obj = dict ? dict->getObject(key) : NULL;
	OSNumber * num = OSDynamicCast(OSNumber, obj);

	if (num != NULL) {
		return num->unsigned32BitValue();
	}
	if (obj == kOSBooleanTrue) {
		return 1;
	}
	if (obj == kOSBooleanFalse) {
		return 0;
	}
	return missing;
}

static uint32_t
alignUp(uint64_t value, uint32_t to)
{
	return (uint32_t) ((value + to - 1) / to * to);
}

/* Bytes per element when the client did not say. */
static uint32_t
defaultBytesPerElement(uint32_t format)
{
	switch (format) {
	case FOURCC('L', '0', '0', '8'):
	case FOURCC('A', '0', '0', '8'):
	case 0x00000008:
		return 1;
	case FOURCC('L', '5', '6', '5'):
	case FOURCC('B', '5', '6', '5'):
	case FOURCC('L', '5', '5', '5'):
	case FOURCC('2', 'v', 'u', 'y'):
	case FOURCC('y', 'u', 'v', 's'):
	case FOURCC('y', 'u', 'v', 'f'):
	case FOURCC('L', '0', '1', '6'):
	case FOURCC('L', '0', '0', 'h'):
		return 2;
	case FOURCC('R', 'G', 'h', 'A'):
		return 8;
	case FOURCC('R', 'G', 'f', 'A'):
		return 16;
	default:
		return 4;
	}
}

/*
 * Two-plane YCbCr formats: luma, then interleaved chroma.
 * Returns false for anything else. *wide: 10-bit samples in 16 bits.
 */
static bool
biplanarLayout(uint32_t format, uint32_t * hsub, uint32_t * vsub, bool * wide)
{
	switch (format) {
	case FOURCC('4', '2', '0', 'v'): case FOURCC('4', '2', '0', 'f'):
		*hsub = 2; *vsub = 2; *wide = false; return true;
	case FOURCC('4', '2', '2', 'v'): case FOURCC('4', '2', '2', 'f'):
		*hsub = 2; *vsub = 1; *wide = false; return true;
	case FOURCC('4', '4', '4', 'v'): case FOURCC('4', '4', '4', 'f'):
		*hsub = 1; *vsub = 1; *wide = false; return true;
	case FOURCC('x', '4', '2', '0'): case FOURCC('x', 'f', '2', '0'):
		*hsub = 2; *vsub = 2; *wide = true; return true;
	case FOURCC('x', '4', '2', '2'): case FOURCC('x', 'f', '2', '2'):
		*hsub = 2; *vsub = 1; *wide = true; return true;
	case FOURCC('x', '4', '4', '4'): case FOURCC('x', 'f', '4', '4'):
		*hsub = 1; *vsub = 1; *wide = true; return true;
	default:
		return false;
	}
}

static void
describeComponents(struct minisurf_plane * plane, uint32_t format)
{
	/* in memory order; names: 1 alpha, 2 red, 3 green, 4 blue */
	static const uint8_t bgra[4] = { 4, 3, 2, 1 };
	static const uint8_t rgba[4] = { 2, 3, 4, 1 };
	const uint8_t * names;

	if (format == FOURCC('B', 'G', 'R', 'A')) {
		names = bgra;
	} else if (format == FOURCC('R', 'G', 'B', 'A')) {
		names = rgba;
	} else {
		return;
	}
	plane->componentCount = 4;
	for (unsigned i = 0; i < 4; i++) {
		plane->componentBitDepth[i] = 8;
		plane->componentBitOffset[i] = (uint8_t) (8 * i);
		plane->componentName[i] = names[i];
		plane->componentType[i] = 1;            /* unsigned integer */
		plane->componentRange[i] = 1;           /* full range */
	}
}

/*
 * Make a surface from the properties a client gave to IOSurfaceCreate().
 * Returned with one holder, and entered in the table.
 */
MiniIOSurface *
surfaceCreate(OSDictionary * props, IOReturn * error)
{
	MiniIOSurface * s;
	struct minisurf_result * info;
	uint32_t width, height, format, bpe, ew, eh, bpr, alloc, offset, planeCount = 0;
	uint32_t hsub, vsub;
	bool wide, onePlane = false, lossless = false;
	OSArray * planeInfo;
	OSNumber * wrapped;
	uint64_t needed;

	*error = kIOReturnBadArgument;
	width = dictNumber(props, "IOSurfaceWidth", 0);
	height = dictNumber(props, "IOSurfaceHeight", 0);
	format = dictNumber(props, "IOSurfacePixelFormat", 0);
	const uint32_t asked = format;
	/*
	 * Ten bits a colour, packed into 32-bit pixels: what a device with a wide-gamut display
	 * (the iPhone X is one) asks for when it wants a picture of the screen, a snapshot for a
	 * transition for instance. CoreAnimation's software renderer does not draw into those
	 * ("SW renderer invalid destination format w30r": the transition comes out black), and
	 * there is no wide gamut on this panel anyway. The surface is made as ordinary BGRA of
	 * the same geometry, and says so: whoever uses it reads the format back from the surface.
	 */
	if (format == 'w30r' || format == 'l10r' || format == 'w30R') {
		format = 'BGRA';
	}
	/*
	 * The same with alpha in a plane of its own: what CoreAnimation makes the screen's own
	 * surfaces of once it draws with a GPU's renderer (OpenGL ES, userland/src/eagl.c) instead
	 * of its software one. One plane of BGRA here too; the framebuffer shows nothing else.
	 */
	if (format == 'b3a8') {
		format = 'BGRA';
		onePlane = true;
	}
	/*
	 * Darwin 26: what CoreAnimation makes the screen's surfaces of once it draws with Metal --
	 * kCVPixelFormatType_Lossless_32BGRA, BGRA that Apple's GPU keeps compressed, described in
	 * planes (the pixels and the compression's metadata). There is no compression here: one
	 * plane of plain BGRA, which is what the display driver copies to the panel (it skipped
	 * these, a plane count of more than none, and the panel kept the loader's picture).
	 */
	if (format == '&BGA') {
		format = 'BGRA';
		onePlane = true;
		lossless = true;
	}
	/*
	 * ... and its ten-bit, extended-range kin, kCVPixelFormatType_Lossless_30RGBLE_XR: what a CAMetalLayer of an XR
	 * format (BGR10_XR_sRGB, 555) is given its drawables in -- the Astronomy wallpaper's. Plain BGRA here as well, which
	 * is what this port's Metal keeps the 32-bit XR formats in (metal texture.hpp). Left '&w3r', every drawable was
	 * refused, CoreAnimation asked for new ones without end, and the memory ran out under the whole system (29.11: 212
	 * surfaces of 6 MB, then the window server, SpringBoard and a dozen daemons ended on SIGBUS).
	 */
	if (format == '&w3r') {
		format = 'BGRA';
		onePlane = true;
		lossless = true;
	}
	ew = dictNumber(props, "IOSurfaceElementWidth", 1);
	eh = dictNumber(props, "IOSurfaceElementHeight", 1);
	bpe = dictNumber(props, "IOSurfaceBytesPerElement", 0);
	offset = dictNumber(props, "IOSurfaceOffset", 0);
	if (lossless) {
		/* (the element geometry asked for is the compressed one's: plain pixels here) */
		ew = eh = 1;
		bpe = 4;
	}
	if (width > MINISURF_MAX_DIMENSION || height > MINISURF_MAX_DIMENSION || ew == 0 || eh == 0 || ew > 255 || eh > 255) {
		return NULL;
	}
	if (props->getObject("IOSurfaceAddressRanges") != NULL) {
		IOLog("MiniIOSurface: wrapping client memory in pieces is not supported\n");
		*error = kIOReturnUnsupported;
		return NULL;
	}
	/*
	 * A surface around memory the client has already: CoreAnimation's OpenGL ES renderer makes
	 * them around pictures it has in memory (an application's icon, a layer's contents as the
	 * application has drawn them), to hand them to the GPU as they are. The surface's pixels
	 * are that memory itself, not a copy: the picture goes on being drawn into after the
	 * surface is made, and whoever looks at the surface is to see what is there now.
	 */
	wrapped = OSDynamicCast(OSNumber, props->getObject("IOSurfaceAddress"));

	s = OSTypeAlloc(MiniIOSurface);
	if (s == NULL || !s->init()) {
		OSSafeReleaseNULL(s);
		*error = kIOReturnNoMemory;
		return NULL;
	}
	info = &s->info;

	planeInfo = onePlane ? NULL : OSDynamicCast(OSArray, props->getObject("IOSurfacePlaneInfo"));
	needed = 0;
	if (planeInfo != NULL && planeInfo->getCount() != 0) {
		planeCount = planeInfo->getCount();
		if (planeCount > MINISURF_MAX_PLANES) {
			IOLog("MiniIOSurface: %u planes asked for, %u supported\n", planeCount, MINISURF_MAX_PLANES);
			s->release();
			return NULL;
		}
		for (uint32_t i = 0; i < planeCount; i++) {
			OSDictionary * pd = OSDynamicCast(OSDictionary, planeInfo->getObject(i));
			struct minisurf_plane * p = &s->planes[i];
			uint32_t pew = dictNumber(pd, "IOSurfacePlaneElementWidth", 1);
			uint32_t peh = dictNumber(pd, "IOSurfacePlaneElementHeight", 1);

			if (pew == 0 || peh == 0 || pew > 255 || peh > 255) {
				s->release();
				return NULL;
			}
			p->width = dictNumber(pd, "IOSurfacePlaneWidth", width);
			p->height = dictNumber(pd, "IOSurfacePlaneHeight", height);
			/* a plane is no bigger than a surface may be: the sizes below are not allowed to wrap */
			if (p->width > MINISURF_MAX_DIMENSION || p->height > MINISURF_MAX_DIMENSION) {
				s->release();
				return NULL;
			}
			p->bytesPerElement = (uint16_t) dictNumber(pd, "IOSurfacePlaneBytesPerElement", bpe ? bpe : 1);
			p->elementWidth = (uint8_t) pew;
			p->elementHeight = (uint8_t) peh;
			p->bytesPerRow = dictNumber(pd, "IOSurfacePlaneBytesPerRow", 0);
			if (p->bytesPerRow == 0) {
				p->bytesPerRow = alignUp((uint64_t) ((p->width + pew - 1) / pew) * p->bytesPerElement, MINISURF_ROW_ALIGN);
			}
			p->size = dictNumber(pd, "IOSurfacePlaneSize", 0);
			if (p->size == 0) {
				/* (in 64 bits: a stride of the caller's times the rows can pass 32) */
				uint64_t planeBytes = (uint64_t) p->bytesPerRow * ((p->height + peh - 1) / peh);

				if (planeBytes > MINISURF_MAX_ALLOC) {
					s->release();
					return NULL;
				}
				p->size = (uint32_t) planeBytes;
			}
			p->offset = dictNumber(pd, "IOSurfacePlaneOffset", dictNumber(pd, "IOSurfacePlaneBase", (uint32_t) needed));
			p->extendedPixels[0] = dictNumber(pd, "IOSurfacePlaneExtendedPixelsOnLeft", 0);
			p->extendedPixels[1] = dictNumber(pd, "IOSurfacePlaneExtendedPixelsOnRight", 0);
			p->extendedPixels[2] = dictNumber(pd, "IOSurfacePlaneExtendedPixelsOnTop", 0);
			p->extendedPixels[3] = dictNumber(pd, "IOSurfacePlaneExtendedPixelsOnBottom", 0);
			if ((uint64_t) p->offset + p->size > needed) {
				needed = (uint64_t) p->offset + p->size;
			}
		}
	} else if (biplanarLayout(format, &hsub, &vsub, &wide) && width != 0 && height != 0) {
		struct minisurf_plane * y = &s->planes[0], * c = &s->planes[1];

		planeCount = 2;
		y->width = width;
		y->height = height;
		y->bytesPerElement = wide ? 2 : 1;
		y->elementWidth = y->elementHeight = 1;
		y->bytesPerRow = alignUp((uint64_t) width * y->bytesPerElement, MINISURF_ROW_ALIGN);
		y->size = y->bytesPerRow * height;
		y->offset = 0;
		c->width = (width + hsub - 1) / hsub;
		c->height = (height + vsub - 1) / vsub;
		c->bytesPerElement = wide ? 4 : 2;
		c->elementWidth = c->elementHeight = 1;
		c->bytesPerRow = alignUp((uint64_t) c->width * c->bytesPerElement, MINISURF_ROW_ALIGN);
		c->size = c->bytesPerRow * c->height;
		c->offset = y->size;
		needed = (uint64_t) c->offset + c->size;
	}

	if (bpe == 0) {
		bpe = planeCount ? s->planes[0].bytesPerElement : defaultBytesPerElement(format);
	}
	bpr = dictNumber(props, "IOSurfaceBytesPerRow", 0);
	if (lossless && bpr < (uint64_t) width * 4) {
		bpr = 0;
	}
	if (bpr == 0) {
		bpr = planeCount ? s->planes[0].bytesPerRow
		    : alignUp((uint64_t) ((width + ew - 1) / ew) * bpe, MINISURF_ROW_ALIGN);
	}
	/*
	 * (gsi, a layer of SurfaceFlinger's: a frame of the display's size is a part of Android's buffer, and its rows are
	 * that buffer's -- where the window server asked for others, it is given the buffer's, which it reads back as any
	 * surface's; they are as wide at least)
	 */
	if (gScanoutRow != 0 && wrapped == NULL && planeCount == 0 && bpe == 4 && width == gScanoutWidth &&
	    height == gScanoutHeight && bpr != gScanoutRow && gScanoutRow >= (uint64_t) width * 4) {
		static bool said;

		if (!said) {
			said = true;
			IOLog("MiniIOSurface: the window server's %ux%u frames: %llu bytes a row, as Android's buffer has them "
			    "(asked for %llu)\n", width, height, (unsigned long long) gScanoutRow, (unsigned long long) bpr);
		}
		bpr = gScanoutRow;
	}
	/*
	 * A surface around its maker's memory gets a copy of that memory (`snapshot`, below) with four
	 * rows to spare after it, and the GPU's side sizes its own copy of one the same way (BoardGPU.cpp
	 * clientSurfaceBuffer): rows of the maker's bytesPerRow, which nothing above ties to the memory
	 * the maker has. A 4 KB picture said to have one row of 512 MB had the kernel ask for 2 GB of
	 * wired memory for its copy, and one of no rows said to be 4 GB less a byte long, 16 GB. A row of
	 * such a surface is no longer than methodInit says a row may be (the widest surface at 16 bytes
	 * a pixel), so the rows to spare are a megabyte at most past memory that is the maker's size.
	 * Surfaces of our own memory are left as they were: nothing is allocated past their end (the
	 * GPU sees the pages there as repeats of the last one), and their rows times their height are
	 * held to MINISURF_MAX_ALLOC below.
	 */
	if (wrapped != NULL && bpr > MINISURF_MAX_BYTES_PER_ROW) {
		s->release();
		return NULL;
	}
	if (planeCount == 0) {
		needed = (uint64_t) bpr * ((height + eh - 1) / eh);
		/* the one implicit plane, for the per-plane getters */
		s->planes[0].width = width;
		s->planes[0].height = height;
		s->planes[0].bytesPerRow = bpr;
		s->planes[0].bytesPerElement = (uint16_t) bpe;
		s->planes[0].elementWidth = (uint8_t) ew;
		s->planes[0].elementHeight = (uint8_t) eh;
		s->planes[0].size = (uint32_t) needed;
		describeComponents(&s->planes[0], format);
	}
	needed += offset;
	alloc = dictNumber(props, "IOSurfaceAllocSize", 0);
	if (alloc < needed) {
		/* (a surface around the owner's memory has the owner's size: a mask's last row is only as long as it is wide) */
		if (alloc != 0 && wrapped == NULL) {
			IOLog("MiniIOSurface: alloc size %u too small for %ux%u '%.4s', using %llu\n", alloc, width, height,
			    (const char *) &format, needed);
		}
		if (needed > MINISURF_MAX_ALLOC) {
			s->release();
			return NULL;
		}
		alloc = (uint32_t) needed;
	}
	if (alloc == 0 || alloc > MINISURF_MAX_ALLOC) {
		s->release();
		return NULL;
	}
	if (wrapped == NULL) {
		alloc = alignUp(alloc, (uint32_t) PAGE_SIZE);
	} else {
		/* (the memory is as big as its owner says, and not a byte of ours is added to it) */
		alloc = dictNumber(props, "IOSurfaceAllocSize", (uint32_t) needed);
		/* the owner's number replaced the checked one above: it gets the same limits, so that a size of 0 or of gigabytes is not taken */
		if (alloc == 0 || alloc > MINISURF_MAX_ALLOC) {
			s->release();
			return NULL;
		}
	}

	if (wrapped == NULL && planeCount == 0 && bpe == 4) {
		char maker[32] = "";
		OSString * frames = OSDynamicCast(OSString, props->getObject("IOSurfaceMemoryRegion"));

		proc_selfname(maker, sizeof(maker));
		s->displayFrame = strcmp(maker, "backboardd") == 0 && frames != NULL && frames->isEqualTo("PurpleGfxMem");
	}
	/* the window server's frames, the display's size: one piece below 4 GB, for the display controller (MiniIOSurfaceSetScanout) */
	if (wrapped == NULL && planeCount == 0 && bpe == 4 && gScanoutWidth != 0 && width == gScanoutWidth && height == gScanoutHeight) {
		char who[32] = "";

		/* (QuartzCore's own frames for the display ask for the memory region "PurpleGfxMem", the display's on Apple's phones;
		 * the window server's other surfaces of the display's size -- one more at start, made without -- took a piece each
		 * otherwise, and the third frame CoreAnimation shows found none: a third of the frames copied, scan5's run) */
		OSString * region = OSDynamicCast(OSString, props->getObject("IOSurfaceMemoryRegion"));

		proc_selfname(who, sizeof(who));
		if (strcmp(who, "backboardd") == 0 && region != NULL && region->isEqualTo("PurpleGfxMem")) {
			IOLockLock(gScanoutLock);
			for (unsigned i = 0; i < SCANOUT_SLOTS; i++) {
				/* (a piece whose last holder has let go since its surface did) */
				if (gScanoutSlot[i].busy && gScanoutSlot[i].lingering && gScanoutSlot[i].memory->getRetainCount() == gScanoutSlot[i].holds) {
					gScanoutSlot[i].busy = gScanoutSlot[i].lingering = false;
					IOLog("MiniIOSurface: scanout: piece %u let go at last: given again\n", i);
				}
			}
			/* (and the GPU's buffer of it runs four rows and a page past the surface: BoardGPU.cpp surfaceBuffer) */
			const uint64_t room = (uint64_t) PAGE_SIZE + round_page_64(round_page_64(alloc) + 4 * (uint64_t) bpr) + PAGE_SIZE;

			for (unsigned i = 0; i < SCANOUT_SLOTS && s->memory == NULL; i++) {
				if (gScanoutSlot[i].memory != NULL && !gScanoutSlot[i].busy &&
				    gScanoutSlot[i].bytes >= room) {
					gScanoutSlot[i].busy = true;
					s->memory = gScanoutSlot[i].memory;
					s->memory->retain();
					s->scanoutPhys = gScanoutSlot[i].phys;
					s->kbase = gScanoutSlot[i].kernel;
					s->memoryCache = gScanoutSlot[i].low ? kIOMapCopybackCache : 0;
				}
			}
			IOLockUnlock(gScanoutLock);
			if (s->memory != NULL) {
				bzero(s->kbase, (size_t) PAGE_SIZE + alloc);
				surfaceMemoryWriteBack(s->kbase, (vm_size_t) PAGE_SIZE + alloc);
			}
			IOLog("MiniIOSurface: a %ux%u frame of the window server's (%u bytes): %s (%#llx)\n", width, height, alloc,
			    s->scanoutPhys != 0 ? "in one piece, for the display controller" : "no piece put aside free, as any other",
			    (unsigned long long) s->scanoutPhys);
		}
	}
	if (s->memory == NULL) {
		s->memory = surfaceMemory((vm_size_t) PAGE_SIZE + (wrapped ? 0 : alloc));
	}
	/* (none: the GPU's programs' kept buffers let go -- BoardGPU.cpp's trimming -- and once more) */
	if (s->memory == NULL && darwin_gpu_trim_all() != 0) {
		s->memory = surfaceMemory((vm_size_t) PAGE_SIZE + (wrapped ? 0 : alloc));
	}
	if (s->memory == NULL) {
		IOLog("MiniIOSurface: no memory for %u bytes (%u surfaces, %llu MB in use)\n", alloc, gSurfaceCount,
		    gSurfaceBytes >> 20);
		s->release();
		*error = kIOReturnNoMemory;
		return NULL;
	}
	if (s->kbase == NULL) {
		s->kbase = (uint8_t *) ((IOBufferMemoryDescriptor *) s->memory)->getBytesNoCopy();
	}
	s->values = OSDictionary::withCapacity(4);
	s->kpixels = s->kbase + PAGE_SIZE;
	if (wrapped != NULL) {
		s->clientTask = get_task_uniqueid(current_task());
		s->clientAddress = wrapped->unsigned64BitValue();
		IOReturn held = kIOReturnNoMemory;

		/* (held for writing if it can be written, which a picture that is only shown need not be) */
		for (unsigned attempt = 0; attempt < 2 && held != kIOReturnSuccess; attempt++) {
			OSSafeReleaseNULL(s->client);
			s->client = IOMemoryDescriptor::withAddressRange(s->clientAddress, alloc,
			    attempt == 0 ? kIODirectionInOut : kIODirectionOut, current_task());
			held = s->client != NULL ? s->client->prepare() : kIOReturnNoMemory;
			s->clientReadOnly = attempt != 0;
		}
		if (held == kIOReturnSuccess) {
			s->clientMap = s->client->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
		} else {
			OSSafeReleaseNULL(s->client);
		}
		if (s->clientMap == NULL) {
			if (gSurfaceUnheld++ < 8) {
				IOLog("MiniIOSurface: the memory to make a surface around (%u bytes at %#llx) cannot be %s (%#x)\n", alloc,
				    s->clientAddress, held == kIOReturnSuccess ? "seen from here" : "held", held);
			}
			s->release();
			*error = kIOReturnVMError;
			return NULL;
		}
		s->kpixels = (uint8_t *) s->clientMap->getVirtualAddress();
		/* the pixels as they are now (see `snapshot`): rows to spare after them, as freedreno lays an image out
		 * with its height aligned to four rows, and the page after (BoardGPU.cpp clientSurfaceBuffer) */
		s->snapshot = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared | kIOMapWriteCombineCache,
		    (vm_size_t) round_page_64((uint64_t) alloc + 4 * (uint64_t) bpr) + PAGE_SIZE, PAGE_SIZE);
		if (s->snapshot != NULL) {
			s->snapshotLock = IOLockAlloc();
			if (s->snapshotLock == NULL) {
				s->release();
				*error = kIOReturnNoMemory;
				return NULL;
			}
			memcpy(s->snapshot->getBytesNoCopy(), s->kpixels, alloc);
			s->snapshotSeed = s->cpuSeed();
		}
	}

	info->allocSize = alloc;
	info->width = width;
	info->height = height;
	info->bytesPerRow = bpr;
	info->offset = offset;
	info->pixelFormat = format;
	info->planeCount = planeCount;
	info->bytesPerElement = (uint16_t) bpe;
	info->elementWidth = (uint8_t) ew;
	info->elementHeight = (uint8_t) eh;
	info->cacheMode = dictNumber(props, "IOSurfaceCacheMode", 0);
	info->subsampling = (uint8_t) dictNumber(props, "IOSurfaceSubsampling", 0);
	info->prohibitUseCount = (uint8_t) dictNumber(props, "IOSurfaceProhibitUseCount", 0);
	info->sliceCount = dictNumber(props, "IOSurfaceSliceCount", 0);
	info->protectionOptions = dictNumber(props, "IOSurfaceProtectionOptions", 0);
	s->touched = mach_absolute_time();

	IOLockLock(gSurfaceLock);
	uint32_t sid = 0;
	for (uint32_t tries = 0; tries < MINISURF_TABLE_SIZE - 1; tries++) {
		uint32_t candidate = gSurfaceNext;

		gSurfaceNext = (gSurfaceNext + 1 < MINISURF_TABLE_SIZE) ? gSurfaceNext + 1 : 1;
		if (gSurfaceTable[candidate] == NULL) {
			sid = candidate;
			break;
		}
	}
	if (sid == 0) {
		IOLockUnlock(gSurfaceLock);
		IOLog("MiniIOSurface: the surface table is full\n");
		s->release();
		*error = kIOReturnNoResources;
		return NULL;
	}
	s->sid = sid;
	s->holders = 1;
	info->sid = sid;
	info->traceID = sid;
	gSurfaceTable[sid] = s;                 /* the table owns the object until the last holder goes */
	gSurfaceCount++;
	gSurfaceBytes += alloc;

	struct minisurf_shared * sh = s->shared();
	sh->registryID = 0x100000000ULL + sid;
	sh->seed = 1;
	sh->valuesSeed = 1;
	/*
	 * The ten-bit FourCCs without alpha ('w30r': two bits of padding, not alpha) made BGRA above: whoever made the surface
	 * still holds it to be what it asked for -- a CVPixelBuffer keeps its own FourCC, and VideoToolbox reads one of 'w30r'
	 * through RGB10A2Unorm, whose two top bits are alpha, zero in every such pixel: its pictures came out transparent.
	 * The FourCC asked for is kept in the values, where this port's Metal reads it (DarwinMetalCA.m: a ten-bit view of
	 * such a surface reads alpha as one).
	 */
	if (asked != format && (asked == 'w30r' || asked == 'w30R') && s->values != NULL) {
		OSNumber * n = OSNumber::withNumber(asked, 32);

		if (n != NULL) {
			s->values->setObject("DarwinAskedPixelFormat", n);
			n->release();
			s->updateValuesState();
		}
	}
	sh->pixelSizeCasting = (uint8_t) dictNumber(props, "IOSurfacePixelSizeCastingAllowed", 1);
	sh->displayable = 1;
	sh->sysMemOnly = (uint8_t) dictNumber(props, "IOSurfaceSysMemOnly", 0);
	IOLockUnlock(gSurfaceLock);

	*error = kIOReturnSuccess;
	return s;
}

/* With the lock held. */
void
surfaceHold(MiniIOSurface * s)
{
	s->holders++;
}

/* With the lock held. The caller must not touch the surface afterwards. */
void
surfaceUnhold(MiniIOSurface * s)
{
	if (--s->holders != 0) {
		return;
	}
	gSurfaceTable[s->sid] = NULL;
	gSurfaceCount--;
	gSurfaceBytes -= s->info.allocSize;
	s->release();
}

MiniIOSurface *
MiniIOSurfaceCopy(uint32_t sid)
{
	MiniIOSurface * s = NULL;

	if (gSurfaceLock == NULL || sid == 0 || sid >= MINISURF_TABLE_SIZE) {
		return NULL;
	}
	IOLockLock(gSurfaceLock);
	s = gSurfaceTable[sid];
	if (s != NULL) {
		surfaceHold(s);
		s->kernelHolds++;
		s->touched = mach_absolute_time();
	}
	IOLockUnlock(gSurfaceLock);
	return s;
}

/* How many surfaces there are and how much (wired) memory they hold: for the kernel's memory report. */
extern "C" void
MiniIOSurfaceUsage(uint32_t * count, uint64_t * bytes)
{
	*count = gSurfaceCount;
	*bytes = gSurfaceBytes;
}

/*
 * Surfaces marked volatile (IOSurfaceSetPurgeable): their makers have said the pixels may be thrown away and that they will
 * ask before they draw again. Apple's driver takes the memory of such surfaces when memory runs short; here every surface
 * stays wired whatever it is marked, and the state is only kept to be answered. Whether that matters is what this counts:
 * the OnePlus Nord 2 port of iOS found Photos holding 521 volatile surfaces, 312 MB, never given back while the phone
 * thrashed for memory. After the idea of the OnePlus Nord 2 port's pieces 0417 and 0418, which purge them.
 *
 * Idle, which is what such a purge could take: marked volatile, a use count of 0 in both categories, no part of the kernel
 * holding it (a swap the display has not shown yet, a GPU buffer: kernelHolds) nor the display reading it, and none of that,
 * nor its making, for SURFACE_IDLE_S. Only surfaces of our own memory are counted: one made around its maker's memory
 * (IOSurfaceAddress) is that program's memory, which it would have to give back itself.
 *
 * Why it is only counted. To give such memory back, the pixels under every client's mapping would have to be replaced at
 * once (by one page shared by all, as that port does), the memory freed, and the surface answered Empty from then on. That
 * is not safe with what this file has:
 *  - a client's mapping is of the whole of `memory`, the page of shared state first and the pixels after it, and clients
 *    read that page directly (the seed, the use counts): the pixels cannot go without moving the page, and `kbase` with
 *    it, while the GPU's driver and the display's read `shared()` and the pixels through their own pointers;
 *  - the mappings are known only to each client (fRefs), with no list of them by surface, and the GPU's driver maps the
 *    same pages into its client and its SMMU as buffers of its own (BoardGPU.cpp newBuffer);
 *  - IOMemoryMap::redirect() is made for the display's physical memory (it blocks access with a UPL and maps again as a
 *    unique mapping), and these mappings were not made unique and may be one object for two of a client's references; a
 *    mapping over part of another (kIOMapOverwrite) keeps the old memory held by the first, so nothing would be freed;
 *  - one page shared by every purged surface is a page every client can write and every other read, and made read-only
 *    it kills the first client that draws into a surface it was told was gone.
 * So the count, with sysctl kern.surfaces_volatile and a line in the memory report (loader_return.c), says first whether a
 * phone has enough of them for that work to be worth it.
 */
#define SURFACE_PURGEABLE_VOLATILE      1               /* kIOSurfacePurgeableVolatile */
#define SURFACE_IDLE_S                  3

extern "C" void
MiniIOSurfaceVolatile(uint32_t * idle, uint64_t * idleBytes, uint32_t * marked, uint64_t * markedBytes)
{
	uint64_t now = mach_absolute_time(), settle;

	*idle = *marked = 0;
	*idleBytes = *markedBytes = 0;
	if (gSurfaceLock == NULL) {
		return;
	}
	nanoseconds_to_absolutetime((uint64_t) SURFACE_IDLE_S * NSEC_PER_SEC, &settle);
	IOLockLock(gSurfaceLock);
	for (uint32_t sid = 1; sid < MINISURF_TABLE_SIZE; sid++) {
		MiniIOSurface * s = gSurfaceTable[sid];

		if (s == NULL || s->client != NULL || s->purgeable != SURFACE_PURGEABLE_VOLATILE) {
			continue;
		}
		(*marked)++;
		*markedBytes += s->info.allocSize;
		if (s->useCount[0] == 0 && s->useCount[1] == 0 && s->kernelHolds == 0 && s->shownReading == 0 &&
		    now - s->touched >= settle) {
			(*idle)++;
			*idleBytes += s->info.allocSize;
		}
	}
	IOLockUnlock(gSurfaceLock);
}

/* "IDLE IDLE_BYTES MARKED MARKED_BYTES": what MiniIOSurfaceVolatile() counts, for a script on the phone to read. */
static int
surfacesVolatileSysctl(struct sysctl_oid * oidp, void * arg1 __unused, int arg2 __unused, struct sysctl_req * req)
{
	char text[96];
	uint32_t idle, marked;
	uint64_t idleBytes, markedBytes;

	MiniIOSurfaceVolatile(&idle, &idleBytes, &marked, &markedBytes);
	snprintf(text, sizeof(text), "%u %llu %u %llu", idle, idleBytes, marked, markedBytes);
	return sysctl_handle_string(oidp, text, 0, req);
}

SYSCTL_PROC(_kern, OID_AUTO, surfaces_volatile, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, surfacesVolatileSysctl, "A",
    "IOSurfaces marked volatile: idle ones and their bytes, then all of them and their bytes (only counted, never purged)");

void
MiniIOSurfaceDrop(MiniIOSurface * s)
{
	if (s == NULL) {
		return;
	}
	IOLockLock(gSurfaceLock);
	if (s->kernelHolds != 0) {
		s->kernelHolds--;
	}
	s->touched = mach_absolute_time();
	surfaceUnhold(s);
	IOLockUnlock(gSurfaceLock);
}

void
MiniIOSurfaceSeedForGPU(MiniIOSurface * s)
{
	if (s == NULL || gSurfaceLock == NULL) {
		return;
	}
	IOLockLock(gSurfaceLock);
	s->gpuSeeds++;
	s->shared()->seed++;
	IOLockUnlock(gSurfaceLock);
}

MiniIOSurface *
MiniIOSurfaceCreateSimple(uint32_t width, uint32_t height, uint32_t pixelFormat)
{
	OSDictionary * props = OSDictionary::withCapacity(4);
	MiniIOSurface * s = NULL;
	IOReturn error;

	if (props == NULL || gSurfaceLock == NULL) {
		OSSafeReleaseNULL(props);
		return NULL;
	}
	OSNumber * n;
	n = OSNumber::withNumber(width, 32); props->setObject("IOSurfaceWidth", n); n->release();
	n = OSNumber::withNumber(height, 32); props->setObject("IOSurfaceHeight", n); n->release();
	n = OSNumber::withNumber(pixelFormat, 32); props->setObject("IOSurfacePixelFormat", n); n->release();
	s = surfaceCreate(props, &error);
	props->release();
	if (s != NULL) {
		IOLockLock(gSurfaceLock);
		s->kernelHolds = 1;             /* (the maker's hold is the kernel's here, given back with MiniIOSurfaceDrop()) */
		IOLockUnlock(gSurfaceLock);
	}
	return s;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

IOLock * gEventLock;
struct mini_event_wait gEventWaits[MINI_EVENT_WAITS];
uint64_t gEventIds;


OSDefineMetaClassAndStructors(IOSurfaceSendRight, OSObject);

void
IOSurfaceSendRight::free(void)
{
	if (ev != NULL) {
		OSSafeReleaseNULL(ev->page);
		IOFreeData(ev, sizeof(*ev));
		ev = NULL;
	}
	if (surface != NULL) {
		/* (the right's hold, taken by makeSendRight(): not one of the kernel's, which MiniIOSurfaceDrop() would count off) */
		IOLockLock(gSurfaceLock);
		surfaceUnhold(surface);
		IOLockUnlock(gSurfaceLock);
	}
	surface = NULL;
	OSObject::free();
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class IOCoreSurfaceRoot : public IOService
{
	OSDeclareDefaultStructors(IOCoreSurfaceRoot);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOCoreSurfaceRoot, IOService);

bool
IOCoreSurfaceRoot::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "IOSurfaceRootUserClient");
	setName("IOCoreSurfaceRoot");
	registerService();
	return true;
}

void
MiniIOSurfaceStart(IOService * provider)
{
	IOCoreSurfaceRoot * root;

	gSurfaceLock = IOLockAlloc();
	gSurfaceKeptLock = IOLockAlloc();
	gEventLock = IOLockAlloc();
	if (!PE_parse_boot_arg_str("surftrace_of", gSurfaceTraceOf, sizeof(gSurfaceTraceOf))) {
		gSurfaceTraceOf[0] = 0;
	}
	gSurfaceClearing = thread_call_allocate(surfaceMemoryClear, NULL);
	gMemoryHeldLook = thread_call_allocate(memoryHeldLook, NULL);
	root = OSTypeAlloc(IOCoreSurfaceRoot);
	if (root == NULL || !root->init() || !root->attach(provider)) {
		OSSafeReleaseNULL(root);
		IOLog("MiniIOSurface: cannot create the root service\n");
		return;
	}
	if (!root->start(provider)) {
		root->detach(provider);
		IOLog("MiniIOSurface: the root service did not start\n");
	}
	root->release();
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/* Called with the GPU lock held. Keep the last complete snapshot until every writer has let go.
 * A new write lock cannot return halfway through the copy, even if the seed changed at lock time. */
bool
MiniIOSurface::refreshSnapshot(void)
{
	IOLockLock(snapshotLock);
	uint32_t seed = cpuSeed();
	bool changed = writers == 0 && seed != snapshotSeed;
	if (changed) {
		memcpy(snapshot->getBytesNoCopy(), kpixels, (size_t) info.allocSize);
		snapshotSeed = seed;
	}
	IOLockUnlock(snapshotLock);
	return changed;
}
