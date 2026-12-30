/*
 * The display's driver (iokit/Kernel/MiniIOMobileFramebuffer*.cpp), compiled as it is over the stand-in for IOKit (fakeiokit/),
 * with the window server that swaps, the surfaces it swaps and the panel played by the test. What is looked at is the panel: that a
 * frame is on it as it was drawn, that nothing else is -- the frame before, another program's picture, what lies past a surface's
 * memory -- and that no surface is held longer or let go sooner than the display needs it.
 *
 *   framebuffer_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <sys/mman.h>
#include <unistd.h>

#include "fakeiokit.h"
#include <sys/board/loader.h>

/* (a port is a number here, and a pointer in the kernel) */
#if defined(__clang__)
#pragma clang diagnostic ignored "-Wnull-arithmetic"
#pragma clang diagnostic ignored "-Wnull-conversion"
#else
#pragma GCC diagnostic ignored "-Wconversion-null"
#pragma GCC diagnostic ignored "-Wpointer-arith"
#endif
#include "DisplayPlanes.cpp"
#include "MiniIOMobileFramebuffer.cpp"
#undef IOLog
#include "MiniIOMobileFramebufferUserClient.cpp"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- the surfaces: a table of them, the lowest free number given to the next ---- */

#define SURFACES 32
static pthread_mutex_t surfaces_lock = PTHREAD_MUTEX_INITIALIZER;
static MiniIOSurface * surfaces[SURFACES];

struct minisurf_guard {
	~minisurf_guard() { pthread_mutex_unlock(&surfaces_lock); }
	minisurf_guard() { pthread_mutex_lock(&surfaces_lock); }
};

void MiniIOSurface::free(void) { OSObject::free(); }

/* memory with nothing after it: a pixel read past its end ends the test */
static uint8_t *
fenced(size_t size)
{
	const size_t whole = round_page(size);
	uint8_t * at = (uint8_t *) mmap(NULL, whole + PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);

	if (at == MAP_FAILED || mprotect(at + whole, PAGE_SIZE, PROT_NONE) != 0) {
		fake_panic("the test has no memory");
	}
	return at + whole - size;
}

static MiniIOSurface *
surface(uint32_t width, uint32_t height, uint32_t stride = 0)
{
	MiniIOSurface * s = new MiniIOSurface();
	minisurf_guard guard;

	s->init();
	s->info.width = width;
	s->info.height = height;
	s->info.bytesPerRow = stride != 0 ? stride : width * 4;
	s->info.bytesPerElement = 4;
	s->info.pixelFormat = 'BGRA';
	s->info.allocSize = s->info.bytesPerRow * height;
	s->kpixels = fenced(s->info.allocSize);
	s->kbase = (uint8_t *) calloc(1, PAGE_SIZE);
	s->shared()->seed = 1;
	s->holders = 1;
	for (uint32_t sid = 1; sid < SURFACES; sid++) {
		if (surfaces[sid] == NULL) {
			surfaces[sid] = s;
			s->sid = sid;
			return s;
		}
	}
	fake_panic("more than %d surfaces", SURFACES - 1);
}

static MiniIOSurface *
filled(uint32_t width, uint32_t height, uint32_t pixel)
{
	MiniIOSurface * s = surface(width, height);

	for (uint32_t i = 0; i < width * height; i++) {
		((uint32_t *) (void *) s->kpixels)[i] = pixel;
	}
	return s;
}

MiniIOSurface *
MiniIOSurfaceCopy(uint32_t sid)
{
	minisurf_guard guard;
	MiniIOSurface * s = sid < SURFACES ? surfaces[sid] : NULL;

	if (s != NULL) {
		s->holders++;
	}
	return s;
}

void
MiniIOSurfaceDrop(MiniIOSurface * s)
{
	minisurf_guard guard;

	if (s->holders == 0 || surfaces[s->sid] != s) {
		fake_panic("a surface let go once too often");
	}
	if (--s->holders == 0) {
		if (s->shownReading != 0) {
			fake_panic("surface %u freed while the display reads it", s->sid);
		}
		surfaces[s->sid] = NULL;
		mprotect((void *) trunc_page_64((uintptr_t) s->kpixels), round_page(s->info.allocSize), PROT_NONE);
		s->release();
	}
}

static unsigned
surfaces_there(void)
{
	minisurf_guard guard;
	unsigned count = 0;

	for (unsigned i = 0; i < SURFACES; i++) {
		count += surfaces[i] != NULL;
	}
	return count;
}

static volatile bool gpu_busy;          /* the GPU does not get done with anything */
static volatile unsigned gpu_waits;
bool
MiniIOSurfaceDrawn(MiniIOSurface *, uint64_t)
{
	__sync_add_and_fetch(&gpu_waits, 1);
	while (gpu_busy) {
		usleep(500);
	}
	return true;
}
static MiniIOSurface * volatile not_given;      /* its frame's submission is promised, and not at the GPU yet */
static volatile unsigned given_waits;
bool
MiniIOSurfaceGiven(MiniIOSurface * surface, uint64_t milliseconds)
{
	CHECK(surface->everShown, "a promise may be made for it from now on");
	for (uint64_t i = 0; not_given == surface && i < 2 * milliseconds; i++) {
		given_waits += i == 0;
		usleep(500);
	}
	return not_given != surface;
}
MiniIOSurface * MiniIOSurfaceCreateSimple(uint32_t width, uint32_t height, uint32_t) { return surface(width, height); }
void MiniIOSurfaceCost(uint32_t * made, uint64_t * making, uint32_t * freed, uint64_t * freeing, uint32_t * again)
{ *made = *freed = *again = 0; *making = *freeing = 0; }
void MiniIOSurfaceClearKept(void) {}
mach_port_name_t MiniIOSurfaceMakeSendRight(task_t, MiniIOSurface * s) { return 0x100 + s->sid; }
IOMemoryDescriptor * MiniIOLowMemory(vm_size_t, IOOptionBits, uint64_t *, void **) { return NULL; }
/* (the window server's surfaces of that size are where the display controller can fetch them, if there is to be one) */
static bool scanout_there;
unsigned MiniIOSurfaceSetScanout(uint32_t, uint32_t) { return scanout_there ? 3 : 0; }
uint64_t MiniIOSurfaceScanoutAddress(MiniIOSurface * s) { return s->scanoutPhys; }

/* ---- the panel and what else stands around the driver ---- */

struct vc_info vinfo;
static uint32_t panel_width, panel_height, panel_words;         /* (words: a row's, with some past the last pixel) */
static uint8_t * boot_frame;
static unsigned console_told;
void PE_initialize_console(void *, int) { console_told++; }
void MiniIOAcceleratorStart(IOService *) {}
static struct darwin_board the_board;
static bool there_is_a_board;
static uint32_t pipe_registers[0x400], ctl_registers[0x400], intf_registers[0x400];
static volatile uint32_t fetched;       /* where the panel's pipe reads the frame from: taken at a refresh */
static volatile bool refreshing;
static volatile bool refresh_held;      /* the panel takes no flush for now */

extern "C" {
const struct darwin_board * darwin_board(void) { return there_is_a_board ? &the_board : NULL; }
void
darwin_tl(const char * format, ...)
{
	char line[1024];
	va_list arguments;

	va_start(arguments, format);
	vsnprintf(line, sizeof(line), format, arguments);
	va_end(arguments);
	loader_log_line(line);
}
void darwin_cpufreq_frame(void) {}
uint64_t darwin_touched_at(void) { return 0; }
unsigned darwin_slow_cores(void) { return 0; }
int darwin_bind_slow_core(unsigned) { return -1; }
bool darwin_display_scan_start(void) { return there_is_a_board; }
static uint64_t scan_period;             /* the panel's refreshes can be read, and come so often (0: they cannot) */
bool
darwin_display_scan(uint32_t * frame, uint32_t * line)
{
	const uint64_t now = mach_absolute_time();

	if (scan_period == 0) {
		return false;
	}
	*frame = (uint32_t) (now / scan_period);
	*line = (uint32_t) (now % scan_period * panel_height / scan_period);
	return true;
}
bool darwin_display_scan_video(void) { return false; }
void darwin_mmio_watch(const char *, uint32_t) {}
static uint32_t dimmed = 256;
static void (*redraw)(void);
static bool soft_light;
bool darwin_backlight_soft(void) { return soft_light; }
uint32_t darwin_backlight_dim(void) { return dimmed; }
void darwin_backlight_set_redraw(void (*how)(void)) { redraw = how; }
void loader_screen_shown(uint64_t) {}
void loader_screen_shown_frame(uint64_t, uint32_t, uint32_t, uint32_t) {}
uint64_t loader_recording[3];
}

/*
 * What is behind the pipe of a controller whose planes are used: its version, mixer 0, and two pipes with no scaler, each with
 * the registers it has and those it works by, taken at the refresh after its bit in CTL_FLUSH. The numbers are Linux's
 * (drivers/gpu/drm/msm/disp/dpu1), written down here once more and not taken from DisplayPlanes.cpp.
 */
static uint32_t top_registers[0x400], mixer_registers[0x400], dma_registers[2][0x400];
static struct {
	uint32_t pipe[3][0x400], ctl[0x400], mixer[0x400];
} by;
static const struct { uint32_t * registers; unsigned flush, layer, shift, wide, fetch, clock_at, clock_bit; } pipes_there[3] = {
	{ pipe_registers, 0, 0x00, 0, 7, 16, 0, 0 },            /* VIG0 */
	{ dma_registers[0], 11, 0x00, 18, 7, 0, 0x2ac, 8 },     /* DMA0 */
	{ dma_registers[1], 12, 0x00, 21, 7, 1, 0x2b4, 8 },     /* DMA1 */
};
static volatile bool planes_there;
static volatile unsigned unclocked;     /* registers of a pipe taken whose clock is off */

static void
planes_taken(uint32_t flush)
{
	for (unsigned i = 0; i < 3; i++) {
		if (flush & 1u << pipes_there[i].flush) {
			memcpy(by.pipe[i], pipes_there[i].registers, sizeof(by.pipe[i]));
			unclocked += i != 0 && !(top_registers[pipes_there[i].clock_at / 4] >> pipes_there[i].clock_bit & 1);
		}
	}
	if (flush & 1u << 17) {
		memcpy(by.ctl, ctl_registers, sizeof(by.ctl));
	}
	if (flush & 1u << 6) {
		memcpy(by.mixer, mixer_registers, sizeof(by.mixer));
	}
}

/* the display controller: at a refresh, some every millisecond here, what was flushed is taken */
static void *
refreshes(void *)
{
	while (refreshing) {
		if (!refresh_held && __atomic_load_n(&ctl_registers[CTL_FLUSH / 4], __ATOMIC_ACQUIRE) != 0) {
			fetched = pipe_registers[SSPP_SRC0_ADDR / 4];
			if (planes_there) {
				planes_taken(ctl_registers[CTL_FLUSH / 4]);
			}
			__atomic_store_n(&ctl_registers[CTL_FLUSH / 4], 0, __ATOMIC_RELEASE);
		}
		usleep(1000);
	}
	return NULL;
}

static IOMobileFramebuffer * fb;
static IOService * platform;

/* a panel of WIDTH x HEIGHT, the display user space is told of, and the driver started on it */
static void
display(uint32_t width, uint32_t height, uint32_t shown_width, uint32_t shown_height)
{
	panel_width = width;
	panel_height = height;
	panel_words = width + 12;
	boot_frame = fenced(panel_words * 4 * height);
	for (uint32_t i = 0; i < panel_words * height; i++) {
		((uint32_t *) (void *) boot_frame)[i] = 0xff00b007;     /* (the boot logo) */
	}
	vinfo.v_width = width;
	vinfo.v_height = height;
	vinfo.v_depth = 32;
	vinfo.v_rowbytes = panel_words * 4;
	vinfo.v_baseaddr = (unsigned long) boot_frame;
	vinfo.v_physaddr = 0x90000000;
	fake_physical(vinfo.v_physaddr, boot_frame, panel_words * 4 * height);
	fetched = (uint32_t) vinfo.v_physaddr;
	gFBWidth = shown_width;
	gFBHeight = shown_height;
	gFBCanvas = 0;
	gCalmHz = 0;                    /* (no frame is held back for a slower refresh) */
	fake_node("/chosen");
	fake_node("/arm-io");
	platform = new IOService();
	platform->init();
	MiniIOMobileFramebufferStart(platform);
	fb = platform->clients.empty() ? NULL : OSDynamicCast(IOMobileFramebuffer, platform->clients[0]);
	if (fb == NULL) {
		fake_panic("the driver does not start");
	}
}

/* ... on a phone whose board says where the pipe is: frames are shown by address */
static void
flipping_display(uint32_t width, uint32_t height)
{
	pthread_t thread;

	there_is_a_board = true;
	the_board.display.scanout_pipe = 0x0ae05000;
	the_board.display.ctl0 = 0x0ae16000;
	the_board.display.intf = 0x0ae35000;
	the_board.display.scanout_flush_bit = 0;
	the_board.display.flip_region = 64 << 20;
	fake_physical(the_board.display.scanout_pipe, pipe_registers, sizeof(pipe_registers));
	fake_physical(the_board.display.ctl0, ctl_registers, sizeof(ctl_registers));
	fake_physical(the_board.display.intf, intf_registers, sizeof(intf_registers));
	pipe_registers[SSPP_SRC0_ADDR / 4] = 0x90000000;
	fake_low_memory = 16 << 20;
	refreshing = true;
	pthread_create(&thread, NULL, refreshes, NULL);
	pthread_detach(thread);
	display(width, height, width, height);
}

/* the pixel the panel shows at X, Y */
static uint32_t
shown_at(uint32_t x, uint32_t y)
{
	const uint8_t * frame = fake_at_physical(fetched, panel_words * 4 * panel_height);

	return frame != NULL ? ((const uint32_t *) (const void *) frame)[y * panel_words + x] : 0;
}

/* ---- the window server ---- */

static IOMobileFramebufferUserClient *
opened(task_t task)
{
	IOMobileFramebufferUserClient * client = OSTypeAlloc(IOMobileFramebufferUserClient);

	if (!client->initWithTask(task, NULL, 0, NULL) || !client->attach(fb) || !client->start(fb)) {
		fake_panic("the client does not start");
	}
	return client;
}

static void
closed(IOMobileFramebufferUserClient * client)
{
	client->clientClose();
	client->detach(fb);
	client->release();
}

struct rect {
	int32_t x, y, width, height;
};
static const struct rect all = { 0, 0, 0, 0 };

/* a swap of Darwin 16.5's or 26's, put together layer by layer */
struct swap {
	uint8_t bytes[SWAP26_SIZE];
	unsigned at;

	explicit swap(bool new_one = false) : at(new_one ? SWAP26_SHIFT : 0) { memset(bytes, 0, sizeof(bytes)); }
	void word(unsigned offset, uint32_t value) { memcpy(bytes + at + offset, &value, 4); }
	uint32_t word(unsigned offset) const { uint32_t value; memcpy(&value, bytes + at + offset, 4); return value; }

	struct swap &
	set(unsigned layer, const MiniIOSurface * s, struct rect from = all, struct rect to = all)
	{
		word(SWAP_SURFACE(layer), s != NULL ? s->sid : 0);
		memcpy(bytes + at + SWAP_SOURCE(layer), &from, sizeof(from));
		memcpy(bytes + at + SWAP_DEST(layer), &to, sizeof(to));
		word(SWAP_LAYERS_SET, word(SWAP_LAYERS_SET) | 1u << layer);
		return *this;
	}
	struct swap &
	clear(unsigned layer)
	{
		word(SWAP_LAYERS_CLEARED, word(SWAP_LAYERS_CLEARED) | 1u << layer);
		return *this;
	}
};

static void
ended(IOMobileFramebufferUserClient * client, const struct swap & s)
{
	IOExternalMethodArguments a = {};

	a.structureInput = s.bytes;
	a.structureInputSize = s.at != 0 ? SWAP26_SIZE : SWAP_SIZE;
	CHECK(client->externalMethod(kFBMethodSwapEnd, &a, NULL, NULL, NULL) == kIOReturnSuccess, "SwapEnd");
}

/* every swap handed over is on the panel */
static void
settled(void)
{
	for (int i = 0; i < 20000; i++) {
		unsigned waiting;

		IOLockLock(fb->fSwapLock);
		waiting = fb->fSwapsWaiting;
		IOLockUnlock(fb->fSwapLock);
		if (waiting == 0) {
			IOLockLock(fb->fLock);          /* (show() is over when it gives this one back) */
			IOLockUnlock(fb->fLock);
			usleep(refreshing ? 5000 : 500);
			return;
		}
		usleep(200);
	}
	fake_panic("a frame that is never shown");
}

static void
shown(IOMobileFramebufferUserClient * client, const struct swap & s)
{
	ended(client, s);
	settled();
}

/* the panel's pixels from X, Y on, WIDTH x HEIGHT of them, are all PIXEL */
static bool
panel_is(uint32_t x0, uint32_t y0, uint32_t width, uint32_t height, uint32_t pixel)
{
	for (uint32_t y = y0; y < y0 + height; y++) {
		for (uint32_t x = x0; x < x0 + width; x++) {
			if (shown_at(x, y) != pixel) {
				fprintf(stderr, "  at %u,%u: %#x, not %#x\n", x, y, shown_at(x, y), pixel);
				return false;
			}
		}
	}
	return true;
}

#define RED     0xffff0000u
#define GREEN   0xff00ff00u
#define BLUE    0xff0000ffu
#define WHITE   0xffffffffu
#define BLACK   0u

/* ---- the scenarios ---- */

/* what the driver says of itself, and a frame of the panel's size: on it as it is, in both forms of the request */
static void
one_frame(void)
{
	display(120, 240, 120, 240);
	IOMobileFramebufferUserClient * client = opened(fake_program());
	uint64_t out[2] = { 0, 0 };
	IOExternalMethodArguments a = {};

	a.scalarOutput = out;
	a.scalarOutputCount = 2;
	CHECK(client->externalMethod(kFBMethodGetDisplaySize, &a, NULL, NULL, NULL) == kIOReturnSuccess && out[0] == 120 && out[1] == 240,
	    "%llu x %llu", (unsigned long long) out[0], (unsigned long long) out[1]);
	CHECK(fb->getProperty("TimingElements") != NULL && fb->registered && fake_children("/arm-io") == 1, "what is found of it");
	for (int form = 0; form < 2; form++) {
		MiniIOSurface * s = surface(120, 240, 120 * 4 + 64);

		srandom(7 + (unsigned) form);
		for (uint32_t y = 0; y < 240; y++) {
			for (uint32_t x = 0; x < 120; x++) {
				((uint32_t *) (void *) (s->kpixels + y * s->info.bytesPerRow))[x] = 0xff000000u | (uint32_t) random() >> 8;
			}
		}
		shown(client, swap(form == 1).set(0, s));
		unsigned wrong = 0;
		for (uint32_t y = 0; y < 240; y++) {
			for (uint32_t x = 0; x < 120; x++) {
				wrong += shown_at(x, y) != ((const uint32_t *) (const void *) (s->kpixels + y * s->info.bytesPerRow))[x];
			}
			wrong += shown_at(120, y) != 0xff00b007;        /* (past the row's end: nobody's) */
		}
		CHECK(wrong == 0, "%u pixels wrong", wrong);
		MiniIOSurfaceDrop(s);
	}
	CHECK(console_told == 2, "the text console is told once: %u", console_told);
	CHECK(surfaces_there() == 1, "%u surfaces there, and one on the panel", surfaces_there());
	closed(client);
	CHECK(surfaces_there() == 0, "%u surfaces held by no one", surfaces_there());
}

static uint32_t
channel(uint32_t a, uint32_t b, uint32_t c, uint32_t d, double across, double down, unsigned shift)
{
#define OF(p) ((double) ((p) >> shift & 0xff))
	return (uint32_t) ((OF(a) * (1 - across) + OF(b) * across) * (1 - down) + (OF(c) * (1 - across) + OF(d) * across) * down);
#undef OF
}

/* a picture's rectangles stretched, shrunk and partly off the panel, against the same worked out with fractions */
static void
scaled(void)
{
	display(160, 200, 120, 150);
	IOMobileFramebufferUserClient * client = opened(fake_program());
	MiniIOSurface * s = surface(90, 70, 400);
	uint32_t * pixels = (uint32_t *) (void *) s->kpixels;

	srandom(11);
	for (uint32_t y = 0; y < 70; y++) {
		for (uint32_t x = 0; x < 90; x++) {
			/* (smooth enough that a pixel beside the right one is seen, and noise in the low bits) */
			pixels[y * 100 + x] = 0xff000000u | (x * 2 + ((uint32_t) random() & 7)) << 16 | (y * 3) << 8 | ((x + y) & 0x7f);
		}
	}
	for (int turn = 0; turn < 60; turn++) {
		struct rect from, to;

		from.x = (int32_t) (random() % 60);
		from.y = (int32_t) (random() % 50);
		from.width = 1 + (int32_t) random() % (90 - from.x);
		from.height = 1 + (int32_t) random() % (70 - from.y);
		to.x = (int32_t) (random() % 180) - 60;
		to.y = (int32_t) (random() % 220) - 70;
		to.width = 1 + (int32_t) random() % 200;
		to.height = 1 + (int32_t) random() % 200;
		shown(client, swap().set(0, s, from, to));
		const int x0 = (int) ((int64_t) to.x * 160 / 120), x1 = (int) ((int64_t) (to.x + to.width) * 160 / 120);
		const int y0 = (int) ((int64_t) to.y * 200 / 150), y1 = (int) ((int64_t) (to.y + to.height) * 200 / 150);
		unsigned wrong = 0;
		for (int y = 0; y < 200; y++) {
			for (int x = 0; x < 160; x++) {
				const uint32_t is = shown_at((uint32_t) x, (uint32_t) y);

				if (x < x0 || x >= x1 || y < y0 || y >= y1) {
					wrong += is != BLACK;
					continue;
				}
				double sx = (x - x0 + 0.5) * from.width / (x1 - x0) - 0.5, sy = (y - y0 + 0.5) * from.height / (y1 - y0) - 0.5;
				sx = sx < 0 ? 0 : sx > from.width - 1 ? from.width - 1 : sx;
				sy = sy < 0 ? 0 : sy > from.height - 1 ? from.height - 1 : sy;
				const int cx = (int) sx, cy = (int) sy, nx = cx + 1 < from.width ? cx + 1 : cx, ny = cy + 1 < from.height ? cy + 1 : cy;
#define AT(X, Y) pixels[(from.y + (Y)) * 100 + from.x + (X)]
				for (unsigned shift = 0; shift < 24; shift += 8) {
					const int want = (int) channel(AT(cx, cy), AT(nx, cy), AT(cx, ny), AT(nx, ny), sx - cx, sy - cy, shift);
					const int got = (int) (is >> shift & 0xff);

					wrong += got < want - 3 || got > want + 3;
				}
#undef AT
			}
		}
		CHECK(wrong == 0, "turn %d: from %d,%d %dx%d to %d,%d %dx%d: %u wrong", turn, from.x, from.y, from.width, from.height, to.x, to.y,
		    to.width, to.height, wrong);
	}
	MiniIOSurfaceDrop(s);
	closed(client);
}

/* the layers over each other by their alpha; and where none is, or the one over it lets it through, black: not the frame before */
static void
behind_the_layers(void)
{
	display(100, 100, 100, 100);
	IOMobileFramebufferUserClient * client = opened(fake_program());
	MiniIOSurface * red = filled(100, 100, RED), * green = filled(40, 40, GREEN), * window = filled(100, 100, WHITE);
	uint32_t * pixels = (uint32_t *) (void *) window->kpixels;

	shown(client, swap().set(0, red));
	CHECK(panel_is(0, 0, 100, 100, RED), "a red frame");
	/* one layer, smaller than the display */
	shown(client, swap().set(0, green, all, { 10, 10, 40, 40 }));
	CHECK(panel_is(10, 10, 40, 40, GREEN), "the small layer");
	CHECK(panel_is(0, 0, 100, 10, BLACK) && panel_is(50, 0, 50, 100, BLACK), "the red frame is seen beside it still");
	/* the window server's frame over it, with a hole in it that is larger */
	for (uint32_t y = 0; y < 60; y++) {
		memset(pixels + y * 100, 0, 60 * 4);
	}
	pixels[99 * 100 + 99] = 0x80000080u;            /* (half of blue) */
	shown(client, swap().set(0, red));
	shown(client, swap().set(0, red).set(1, window));
	CHECK(panel_is(0, 0, 60, 60, RED) && panel_is(60, 0, 40, 99, WHITE), "red through the hole");
	CHECK(shown_at(99, 99) == 0xff7f0080u || shown_at(99, 99) == 0xff800080u, "half red, half blue: %#x", shown_at(99, 99));
	shown(client, swap().set(0, green, all, { 10, 10, 40, 40 }));
	CHECK(panel_is(10, 10, 40, 40, GREEN) && panel_is(60, 0, 40, 99, WHITE), "green through the hole");
	CHECK(panel_is(0, 0, 60, 10, BLACK) && panel_is(50, 0, 10, 60, BLACK), "red beside the green still");
	/* the bottom layer gone: the window server's alone, copied as it is */
	shown(client, swap().clear(0));
	CHECK(panel_is(0, 0, 60, 60, BLACK) && panel_is(60, 0, 40, 99, WHITE), "the window server's alone");
	/* and that one too: black, all of it */
	shown(client, swap().clear(1));
	CHECK(panel_is(0, 0, 100, 100, BLACK), "nothing at all");
	/* one moved off the display on the left covers only what is left of it */
	shown(client, swap().set(0, red));
	shown(client, swap().set(0, green, all, { -30, 0, 100, 100 }));
	CHECK(panel_is(0, 0, 70, 100, GREEN) && panel_is(70, 0, 30, 100, BLACK), "one moved to the left");
	MiniIOSurfaceDrop(red);
	MiniIOSurfaceDrop(green);
	MiniIOSurfaceDrop(window);
	closed(client);
	CHECK(surfaces_there() == 0, "%u surfaces left", surfaces_there());
}

/* a layer that stands while others are swapped is the picture it was, whatever became of its surface's number since */
static void
layer_that_stands(void)
{
	display(100, 100, 100, 100);
	IOMobileFramebufferUserClient * client = opened(fake_program());
	MiniIOSurface * map = filled(100, 100, GREEN), * window = filled(100, 100, 0);
	const uint32_t sid = map->sid;

	shown(client, swap().set(0, map).set(1, window));
	CHECK(panel_is(0, 0, 100, 100, GREEN), "the map");
	/* its maker lets go of it, and another program makes surfaces */
	MiniIOSurfaceDrop(map);
	MiniIOSurface * others[4];
	for (int i = 0; i < 4; i++) {
		others[i] = filled(100, 100, RED);
	}
	CHECK(others[0]->sid != sid && others[1]->sid != sid, "its number is given to another");
	shown(client, swap().set(1, window));
	CHECK(panel_is(0, 0, 100, 100, GREEN), "the map stands");
	shown(client, swap().set(1, window).set(0, others[2]));
	CHECK(panel_is(0, 0, 100, 100, RED), "another in its place");
	CHECK(surfaces_there() == 5, "the map is held still: %u surfaces", surfaces_there());
	for (int i = 0; i < 4; i++) {
		MiniIOSurfaceDrop(others[i]);
	}
	MiniIOSurfaceDrop(window);
	/* a program that only looks, and one that dies: its layers go, those of nobody else */
	IOMobileFramebufferUserClient * looks = opened(fake_program()), * next = opened(fake_program());
	ended(looks, swap());
	settled();
	closed(looks);
	CHECK(surfaces_there() == 2, "two layers stand: %u", surfaces_there());
	closed(client);
	CHECK(surfaces_there() == 0, "%u surfaces of one that is gone", surfaces_there());
	CHECK(panel_is(0, 0, 100, 100, RED), "the panel stays as it is until there is another frame");
	MiniIOSurface * small = filled(50, 100, BLUE);
	shown(next, swap().set(0, small, all, { 0, 0, 50, 100 }));
	CHECK(panel_is(0, 0, 50, 100, BLUE) && panel_is(50, 0, 50, 100, BLACK), "the next one's frame, over nothing");
	MiniIOSurfaceDrop(small);
	closed(next);
}

/* a swap given up while the GPU hangs: its frame is lost, what it said of the layers is not */
static void
swap_given_up(void)
{
	display(100, 100, 100, 100);
	IOMobileFramebufferUserClient * client = opened(fake_program());
	MiniIOSurface * red = filled(100, 100, RED), * green = filled(100, 100, GREEN), * window = filled(100, 100, 0);

	shown(client, swap().set(0, red).set(1, window));
	CHECK(panel_is(0, 0, 100, 100, RED), "red");
	gpu_busy = true;
	ended(client, swap().set(1, window));
	ended(client, swap().set(1, window));
	ended(client, swap().set(0, green));            /* (no place for it in 700 ms) */
	gpu_busy = false;
	settled();
	CHECK(fb->fReportLost == 1 && panel_is(0, 0, 100, 100, RED), "%llu lost", (unsigned long long) fb->fReportLost);
	shown(client, swap().set(1, window));
	CHECK(panel_is(0, 0, 100, 100, GREEN), "the layer the lost swap set");
	MiniIOSurfaceDrop(red);
	MiniIOSurfaceDrop(green);
	MiniIOSurfaceDrop(window);
	closed(client);
	CHECK(surfaces_there() == 0, "%u surfaces left", surfaces_there());
}

/* a frame swapped before the submission that draws it is there, as the window server's are: shown once that has come */
static void
promised(void)
{
	display(100, 100, 100, 100);
	IOMobileFramebufferUserClient * client = opened(fake_program());
	MiniIOSurface * red = filled(100, 100, RED), * green = filled(100, 100, GREEN);

	shown(client, swap().set(0, red));
	CHECK(panel_is(0, 0, 100, 100, RED) && given_waits == 0, "red, with nothing to wait for");
	not_given = green;
	ended(client, swap().set(0, green));
	usleep(5000);
	CHECK(given_waits == 1 && panel_is(0, 0, 100, 100, RED), "red still: green is not drawn");
	not_given = NULL;
	settled();
	CHECK(panel_is(0, 0, 100, 100, GREEN), "green");
	not_given = red;                                /* (a promise that is not kept) */
	shown(client, swap().set(0, red));
	CHECK(given_waits > 1 && panel_is(0, 0, 100, 100, RED), "shown all the same");
	not_given = NULL;
	MiniIOSurfaceDrop(red);
	MiniIOSurfaceDrop(green);
	closed(client);
	CHECK(surfaces_there() == 0, "%u surfaces left", surfaces_there());
}

/*
 * work that comes later than the display waits by itself: the frame on the panel, a newer picture than the one in the surface, stays
 * until it has come -- or until a newer frame has
 */
static void
late_work(void)
{
	display(100, 100, 100, 100);
	IOMobileFramebufferUserClient * client = opened(fake_program());
	MiniIOSurface * one = filled(100, 100, RED), * two = filled(100, 100, GREEN), * fresh = filled(100, 100, BLACK);

	one->drawn = 1, two->drawn = 2;
	shown(client, swap().set(0, one));
	shown(client, swap().set(0, two));
	ended(client, swap().set(0, one));              /* (its new picture is not at the GPU yet) */
	usleep(60000);
	CHECK(panel_is(0, 0, 100, 100, GREEN), "the old picture of it");
	for (uint32_t i = 0; i < 100 * 100; i++) {
		((uint32_t *) (void *) one->kpixels)[i] = BLUE;
	}
	one->drawn = 3;
	settled();
	CHECK(panel_is(0, 0, 100, 100, BLUE), "the new one");

	/* a surface of the window server's nothing was ever drawn into */
	fresh->displayFrame = true;
	ended(client, swap().set(0, fresh));
	usleep(60000);
	CHECK(panel_is(0, 0, 100, 100, BLUE), "a black frame");
	for (uint32_t i = 0; i < 100 * 100; i++) {
		((uint32_t *) (void *) two->kpixels)[i] = WHITE;
	}
	two->drawn = 4;
	ended(client, swap().set(0, two));              /* (a newer frame, drawn: the empty one is not waited for any longer) */
	settled();
	CHECK(panel_is(0, 0, 100, 100, WHITE) && fb->fStatStaleLeft == 1 && fb->fReportLost == 0, "%u left out", fb->fStatStaleLeft);

	/* work that never comes: shown in the end, whatever is in it */
	const uint64_t began = mach_absolute_time();
	shown(client, swap().set(0, fresh));
	CHECK(panel_is(0, 0, 100, 100, BLACK), "as it is");
	CHECK(micros(mach_absolute_time() - began) < 600000, "after %llu us", (unsigned long long) micros(mach_absolute_time() - began));
	MiniIOSurfaceDrop(one);
	MiniIOSurfaceDrop(two);
	MiniIOSurfaceDrop(fresh);
	closed(client);
	CHECK(surfaces_there() == 0, "%u surfaces left", surfaces_there());
}

/* the layers a left out swap gave are as new with the next one: its own layer 0 is waited for as layer 0 of that one */
static void
late_work_left_out(void)
{
	display(100, 100, 100, 100);
	IOMobileFramebufferUserClient * client = opened(fake_program());
	MiniIOSurface * below = filled(100, 100, RED), * window = filled(100, 100, 0), * next = filled(100, 100, 0);

	below->drawn = window->drawn = 1, next->drawn = 2;
	shown(client, swap().set(0, below).set(1, window));
	ended(client, swap().set(0, below));            /* (late) */
	usleep(5000);
	ended(client, swap().set(1, next));
	usleep(60000);
	for (uint32_t i = 0; i < 100 * 100; i++) {
		((uint32_t *) (void *) below->kpixels)[i] = GREEN;
	}
	CHECK(fb->fStatStaleLeft == 1 && fb->fSwapsWaiting == 1 && panel_is(0, 0, 100, 100, RED), "%u left out", fb->fStatStaleLeft);
	below->drawn = 3;
	settled();
	CHECK(panel_is(0, 0, 100, 100, GREEN), "the layer of the swap left out");
	MiniIOSurfaceDrop(below);
	MiniIOSurfaceDrop(window);
	MiniIOSurfaceDrop(next);
	closed(client);
}

/* a program's numbers: rectangles anywhere, surfaces that are not what they say. Nothing is read or written outside */
static void
strange_numbers(void)
{
	static const int32_t odd[] = { 0, 1, -1, 2, 99, 100, 101, 0x3fffffff, 0x40000000, INT32_MAX, INT32_MIN, INT32_MIN + 1, -100 };
	const unsigned n = sizeof(odd) / sizeof(odd[0]);

	display(100, 100, 100, 100);
	IOMobileFramebufferUserClient * client = opened(fake_program());
	srandom(5);
	for (int turn = 0; turn < 3000; turn++) {
		MiniIOSurface * s = filled(100, 100, GREEN), * planes = filled(100, 150, 0x80808080u);
		struct swap one;

		planes->info.planeCount = 2;
		planes->info.bytesPerElement = 0;
		planes->info.pixelFormat = '420v';
		planes->info.height = 100;
		planes->planes[0].width = planes->planes[0].height = 100;
		planes->planes[0].bytesPerRow = planes->planes[1].bytesPerRow = 400;
		planes->planes[1].width = planes->planes[1].height = 50;
		planes->planes[1].offset = 100 * 400;
		switch (random() % 8) {
		case 0: s->info.bytesPerRow = 0xfffffffc; break;
		case 1: s->info.height = 101; break;
		case 2: s->info.offset = 4; break;
		case 3: s->info.width = s->info.height = 0xffffffff; break;
		case 4: planes->planes[1].offset = 0xffffff00; break;
		case 5: planes->planes[0].bytesPerRow = 0x80000000; break;
		case 6: planes->planes[1].height = 200; planes->planes[0].height = 400; break;
		}
#define ODD odd[random() % n]
		for (unsigned layer = 0; layer < 4; layer++) {
			const struct rect from = { ODD, ODD, ODD, ODD }, to = { ODD, ODD, ODD, ODD };

			one.set(layer, layer == 2 ? planes : s, random() % 3 ? all : from, random() % 3 ? all : to);
		}
		one.word(SWAP_SURFACE(3), (uint32_t) ODD);
		ended(client, one);
		MiniIOSurfaceDrop(s);
		MiniIOSurfaceDrop(planes);
	}
	settled();
	unsigned wrong = 0;
	for (uint32_t y = 0; y < 100; y++) {
		for (uint32_t x = 100; x < panel_words; x++) {
			/* (black where a frame put together in memory was copied, whole rows at a time) */
			wrong += shown_at(x, y) != 0xff00b007 && shown_at(x, y) != 0;
		}
	}
	CHECK(wrong == 0, "%u words of a picture past the rows", wrong);
	shown(client, swap().clear(0).clear(1).clear(2).clear(3));
	CHECK(surfaces_there() == 0, "%u surfaces left", surfaces_there());
	IOExternalMethodArguments a = {};
	a.structureInput = "short";
	a.structureInputSize = 5;
	CHECK(client->externalMethod(kFBMethodSwapEnd, &a, NULL, NULL, NULL) == kIOReturnBadArgument, "a short request");
	closed(client);
}

/* a surface of 2^32 rows of 4 bytes, begun some way into its memory (the surfaces' driver makes none; this one is not to
 * depend on that): rows gigabytes past it are asked for */
static void
rows_that_wrap(void)
{
	display(100, 100, 100, 100);
	IOMobileFramebufferUserClient * client = opened(fake_program());
	MiniIOSurface * s = surface(1024, 2), * planes = surface(1024, 2);

	s->info.offset = 4096;
	s->info.bytesPerRow = 4;
	s->info.height = 0xfffffffe;
	shown(client, swap().set(0, s, { 0, 0x7ffffffe, 1, 0x7ffffff0 }));
	planes->info.planeCount = 2;
	planes->info.bytesPerElement = 0;
	planes->info.pixelFormat = '420v';
	for (int plane = 0; plane < 2; plane++) {
		planes->planes[plane].offset = 4096;
		planes->planes[plane].bytesPerRow = 4;
		planes->planes[plane].width = 4;
		planes->planes[plane].height = 0xfffffffe;
	}
	shown(client, swap().set(0, planes, { 0, 0x7ffffffe, 1, 0x7ffffff0 }));
	CHECK(fb->fSwapsShown == 2, "%u swaps", fb->fSwapsShown);
	MiniIOSurfaceDrop(s);
	MiniIOSurfaceDrop(planes);
	closed(client);
}

/* a video of two planes under the window server's frame, seen through its hole */
static void
video(void)
{
	display(100, 100, 100, 100);
	IOMobileFramebufferUserClient * client = opened(fake_program());
	MiniIOSurface * window = filled(100, 100, WHITE), * v = surface(64, 48);
	uint32_t * pixels = (uint32_t *) (void *) window->kpixels;

	v->info.planeCount = 2;
	v->info.bytesPerElement = 0;
	v->info.pixelFormat = '420f';
	v->planes[0].width = 64;
	v->planes[0].height = 48;
	v->planes[0].bytesPerRow = v->planes[1].bytesPerRow = 64;
	v->planes[1].width = 32;
	v->planes[1].height = 24;
	v->planes[1].offset = 64 * 48;
	memset(v->kpixels, 200, 64 * 48);
	memset(v->kpixels + 64 * 48, 128, 64 * 24);
	for (uint32_t y = 0; y < 80; y++) {
		memset(pixels + y * 100, 0, 100 * 4);
	}
	shown(client, swap().set(0, window));
	/* (the video from 10 to 70, the hole from 0 to 80) */
	shown(client, swap().set(0, window).set(1, v, all, { 0, 10, 100, 60 }));
	CHECK(panel_is(0, 10, 100, 60, 0xffc8c8c8u), "the video");
	CHECK(panel_is(0, 80, 100, 20, WHITE), "the window server's");
	CHECK(panel_is(0, 0, 100, 10, BLACK) && panel_is(0, 70, 100, 10, BLACK), "the video's borders");
	MiniIOSurfaceDrop(window);
	MiniIOSurfaceDrop(v);
	closed(client);
}

/* the light made in software: the frame is kept, and shown darker at once when the light changes */
static void
light(void)
{
	soft_light = true;
	display(100, 100, 100, 100);
	IOMobileFramebufferUserClient * client = opened(fake_program());
	MiniIOSurface * white = filled(100, 100, WHITE), * small = filled(50, 50, GREEN);

	shown(client, swap().set(0, white));
	CHECK(panel_is(0, 0, 100, 100, WHITE), "white");
	dimmed = 128;
	redraw();
	for (int i = 0; i < 5000 && shown_at(99, 99) == WHITE; i++) {
		usleep(200);
	}
	usleep(5000);
	CHECK(panel_is(0, 0, 100, 100, 0x7f7f7f7fu), "half as light");
	dimmed = 256;
	shown(client, swap().set(0, small, all, { 0, 0, 50, 50 }));
	CHECK(panel_is(0, 0, 50, 50, GREEN) && panel_is(50, 0, 50, 100, BLACK), "a small layer, and the white frame gone");
	MiniIOSurfaceDrop(white);
	MiniIOSurfaceDrop(small);
	closed(client);
}

/* frames shown by address: each in a buffer the panel does not read, the window server's own surfaces as they are, held for as
 * long as the panel reads them; and on the way back to the loader the last one is in the firmware's buffer */
static void
flipping(void)
{
	scanout_there = true;
	flipping_display(100, 100);
	IOMobileFramebufferUserClient * client = opened(fake_program());
	CHECK(fb->fFlipCount == 3 && gFlipping == fb, "%u buffers", fb->fFlipCount);
	uint32_t before = fetched;

	for (int i = 0; i < 12; i++) {
		MiniIOSurface * s = filled(100, 100, 0xff000000u | (uint32_t) i * 0x111111u);

		shown(client, swap().set(0, s));
		/* (the first ends the text console, which draws in the firmware's buffer: it goes there too) */
		CHECK(i == 0 || fetched != before, "frame %d is drawn into the buffer on the panel", i);
		before = fetched;
		CHECK(panel_is(0, 0, 100, 100, 0xff000000u | (uint32_t) i * 0x111111u), "frame %d", i);
		MiniIOSurfaceDrop(s);
	}
	/* surfaces the display controller can fetch: shown from where they are, wider than any drawn here so far */
	for (int i = 0; i < 6; i++) {
		MiniIOSurface * s = filled(200, 200, i == 5 ? BLUE : RED);

		s->scanoutPhys = 0xb0000000ull + (uint64_t) i * 0x100000;
		fake_physical(s->scanoutPhys, s->kpixels, s->info.allocSize);
		shown(client, swap().set(0, s));
		CHECK(fetched == (uint32_t) s->scanoutPhys, "frame %d is at %#x", i, fetched);
		CHECK(s->shownReading == 1, "the GPU may draw into the frame on the panel");
		MiniIOSurfaceDrop(s);
		darwin_display_poll_settle();
		CHECK(surfaces_there() == 1, "after frame %d: %u surfaces, and one on the panel", i, surfaces_there());
	}
	/* one on the panel and the next on its way: how long the first is still read is what is left of the refresh, and nothing
	 * is said close to one, of another surface, or once the panel has taken the frame */
	MiniIOSurface * on = filled(200, 200, RED), * next = filled(200, 200, BLUE), * other = filled(200, 200, GREEN);

	on->scanoutPhys = 0xb0600000ull, next->scanoutPhys = 0xb0700000ull;
	fake_physical(on->scanoutPhys, on->kpixels, on->info.allocSize);
	fake_physical(next->scanoutPhys, next->kpixels, next->info.allocSize);
	shown(client, swap().set(0, on));
	refresh_held = true;
	shown(client, swap().set(0, next));
	gPanel.period = usToAbs(1000000);
	gPanel.start = mach_absolute_time() + usToAbs(500000);
	gPanel.ok = true;
	const uint32_t left = darwin_display_settle_us(on);
	CHECK(left > 100000 && left < 500000, "half a second to the refresh, %u us said", left);
	CHECK(darwin_display_settle_us(next) > 100000 && darwin_display_settle_us(NULL) > 100000, "the one on its way");
	CHECK(darwin_display_settle_us(other) == 0, "a surface the panel has nothing to do with");
	gPanel.start = mach_absolute_time() - gPanel.period;
	CHECK(darwin_display_settle_us(on) == 0, "a refresh is due now");
	gPanel.ok = false;
	CHECK(darwin_display_settle_us(on) == 0, "no refresh known");
	gPanel.ok = true;
	refresh_held = false;
	usleep(5000);
	darwin_display_poll_settle();
	gPanel.start = mach_absolute_time() + usToAbs(500000);
	CHECK(on->shownReading == 0 && darwin_display_settle_us(on) == 0 && darwin_display_settle_us(next) == 0, "the panel has taken it");
	gPanel = {};
	MiniIOSurfaceDrop(on);
	MiniIOSurfaceDrop(next);
	MiniIOSurfaceDrop(other);
	closed(client);
	CHECK(surfaces_there() == 1, "the one on the panel is held though its maker is gone: %u", surfaces_there());
	/* back to the loader: the other processors are stopped, nothing may wait */
	fake_no_waiting = true;
	darwin_display_quiesce();
	fake_no_waiting = false;
	usleep(5000);
	CHECK(fetched == 0x90000000u && panel_is(0, 0, 100, 100, BLUE), "the last frame in the firmware's buffer (%#x)", fetched);
	refreshing = false;
}

/*
 * a panel whose refreshes are known: each frame has one of its own, no two the same, and every frame is shown (whether the steps
 * are even is display_pace_test.cpp's; here a busy computer's timers have their say)
 */
static void
paced(void)
{
	scanout_there = true;
	flipping_display(100, 100);
	IOMobileFramebufferUserClient * client = opened(fake_program());
	MiniIOSurface * s[3];

	for (unsigned i = 0; i < 3; i++) {
		s[i] = filled(200, 200, RED);
		s[i]->scanoutPhys = 0xb0000000ull + i * 0x100000;
		fake_physical(s[i]->scanoutPhys, s[i]->kpixels, s[i]->info.allocSize);
	}
	shown(client, swap().set(0, s[0]));
	CHECK(fb->fStatPaced == 0, "nothing is known of the refreshes yet");
	scan_period = 8333333;
	gPanel = {};
	gPanel.lines = panel_height;
	gPanel.line_ticks = scan_period / panel_height;
	gPanel.period = scan_period;
	gPanel.start = gPanel.ref_start = mach_absolute_time() / scan_period * scan_period;
	gPanel.frame = gPanel.ref_frame = (uint32_t) (gPanel.start / scan_period);
	gPanel.ok = true;
	gCalmHz = 0;
	const uint64_t began = mach_absolute_time();
	int64_t last = 0;
	for (unsigned i = 1; i <= 60; i++) {
		s[i % 3]->drawn = i;
		shown(client, swap().set(0, s[i % 3]));
		CHECK(fetched == (uint32_t) s[i % 3]->scanoutPhys, "frame %u is not on the panel", i);
		CHECK(i == 1 || fb->fPace.shown > last, "frame %u for refresh %lld, the one before for %lld", i, (long long) fb->fPace.shown, (long long) last);
		last = fb->fPace.shown;
	}
	CHECK(fb->fStatPaced == 60, "%u of 60", fb->fStatPaced);
	CHECK(micros(mach_absolute_time() - began) > 59 * 8333 * 9 / 10, "60 frames in %llu us", (unsigned long long) micros(mach_absolute_time() - began));
	/* the refreshes no longer to be read: as without them */
	scan_period = 0;
	shown(client, swap().set(0, s[2]));
	CHECK(!gPanel.ok && fb->fStatPaced == 60 && fetched == (uint32_t) s[2]->scanoutPhys, "one more");
	for (unsigned i = 0; i < 3; i++) {
		MiniIOSurfaceDrop(s[i]);
	}
	closed(client);
	refreshing = false;
}

/* ---- several layers, each by a pipe of its own ---- */

/* the pixel of the panel at X, Y as the controller makes it: the pipes of each stage over those below */
static uint32_t
blended_at(uint32_t x, uint32_t y)
{
	uint32_t made = 0;

	for (unsigned stage = 2; stage < 8; stage++) {
		for (unsigned i = 0; i < 3; i++) {
			const uint32_t * r = by.pipe[i], * blend = &by.mixer[(0x20 + 0x18 * (stage - 2)) / 4];
			const uint32_t size = r[0], from = r[2], out = r[3], at = r[4];
			const uint32_t ox = at & 0xffff, oy = at >> 16, ow = out & 0xffff, oh = out >> 16;
			uint32_t pixel, sum = 0;

			if ((by.ctl[pipes_there[i].layer / 4] >> pipes_there[i].shift & pipes_there[i].wide) != stage ||
			    !(by.ctl[0xfc / 4] >> pipes_there[i].fetch & 1) || x < ox || y < oy || x >= ox + ow || y >= oy + oh) {
				continue;
			}
			const uint32_t sx = (from & 0xffff) + (x - ox) * (size & 0xffff) / ow, sy = (from >> 16) + (y - oy) * (size >> 16) / oh;
			const uint8_t * pixels = fake_at_physical(r[5] + (uint64_t) sy * r[9] + sx * 4, 4);

			if (pixels == NULL) {
				CHECK(0, "pipe %u fetches from %#x, where there is nothing", i, r[5]);
				return 0;
			}
			memcpy(&pixel, pixels, 4);
			CHECK(blend[0] == (2u << 8 | 1u << 10) && blend[1] == 0xffu << 16, "stage %u blends by %#x %#x", stage, blend[0], blend[1]);
			CHECK((r[0x30 / 4] >> 8 & 1) == 1 && r[0x34 / 4] == 0x03020001, "pipe %u takes no alpha", i);
			for (unsigned shift = 0; shift < 32; shift += 8) {
				sum |= MIN((pixel >> shift & 0xff) + (made >> shift & 0xff) * (255 - (pixel >> 24)) / 255, 255u) << shift;
			}
			made = sum;
		}
	}
	return made;
}

/* the panel is the same as when the processor puts the layers of SWAP together, but for what rounding makes of it */
static void
same_as_drawn(IOMobileFramebufferUserClient * client, const struct swap & s, const char * what)
{
	uint32_t * made = (uint32_t *) malloc(panel_width * panel_height * 4);
	unsigned wrong = 0;

	for (uint32_t i = 0; i < panel_width * panel_height; i++) {
		made[i] = blended_at(i % panel_width, i / panel_width);
	}
	fb->fPlanesOK = false;
	shown(client, s);
	CHECK(!fb->fPlanesUp, "%s: put together in RAM", what);
	for (uint32_t i = 0; i < panel_width * panel_height; i++) {
		const uint32_t drawn = shown_at(i % panel_width, i / panel_width);

		for (unsigned shift = 0; shift < 24; shift += 8) {
			const int off = (int) (made[i] >> shift & 0xff) - (int) (drawn >> shift & 0xff);

			if ((off > 2 || off < -2) && wrong++ == 0) {
				fprintf(stderr, "  at %u,%u: %#x, not %#x\n", i % panel_width, i / panel_width, made[i], drawn);
			}
		}
	}
	CHECK(wrong == 0, "%s: %u components wrong", what, wrong);
	fb->fPlanesOK = true;
	free(made);
}

static MiniIOSurface *
scanned_surface(uint32_t pixel)
{
	static uint64_t next = 0xb0000000ull;
	MiniIOSurface * s = filled(100, 100, pixel);

	s->scanoutPhys = next;
	next += 0x100000;
	fake_physical(s->scanoutPhys, s->kpixels, s->info.allocSize);
	return s;
}

/* a controller of VERSION which the firmware left showing its picture by VIG0 on mixer 0, ENOUGH frames of one layer behind it */
static IOMobileFramebufferUserClient *
planes_display(uint32_t version)
{
	planes_there = true;
	scanout_there = true;
	top_registers[0] = version;
	ctl_registers[0] = 1u << 24 | 2;
	ctl_registers[0xfc / 4] = 1u << 16;
	mixer_registers[0x20 / 4] = 0x100;
	mixer_registers[0x24 / 4] = 0xff0000;
	pipe_registers[0] = pipe_registers[3] = 100 << 16 | 100;
	pipe_registers[9] = (100 + 12) * 4;
	pipe_registers[0x30 / 4] = 0x000236ff;
	pipe_registers[0x34 / 4] = 0x03020001;
	pipe_registers[0x60 / 4] = 0x1111;
	fake_physical(0x0ae01000, top_registers, sizeof(top_registers));
	fake_physical(0x0ae45000, mixer_registers, sizeof(mixer_registers));
	fake_physical(0x0ae25000, dma_registers[0], sizeof(dma_registers[0]));
	fake_physical(0x0ae27000, dma_registers[1], sizeof(dma_registers[1]));
	flipping_display(100, 100);

	IOMobileFramebufferUserClient * client = opened(fake_program());

	for (int i = 0; i < 34; i++) {
		MiniIOSurface * s = scanned_surface(BLUE);

		shown(client, swap().set(0, s));
		MiniIOSurfaceDrop(s);
	}
	CHECK(gPlanes == 2 || (!fb->fPlanesUp && dma_registers[0][5] == 0), "one layer: no pipe but the firmware's");
	return client;
}

#define VERSION_7_2     0x70020000u

static void
planes(void)
{
	IOMobileFramebufferUserClient * client = planes_display(VERSION_7_2);
	MiniIOSurface * window = scanned_surface(BLUE), * panel = filled(40, 20, 0x80800000u), * other = scanned_surface(GREEN);
	const struct rect where = { 30, 50, 40, 20 };

	CHECK(fb->fPlanesOK && fb->fPlanePipes == 2, "a controller of 7.2 has two pipes to spare: %u", fb->fPlanePipes);
	for (uint32_t i = 0; i < 40; i++) {
		((uint32_t *) (void *) panel->kpixels)[i] = WHITE;
	}
	shown(client, swap().set(0, window).set(1, panel, all, where));
	CHECK(fb->fPlanesUp && fetched == (uint32_t) window->scanoutPhys, "the window server's surface is fetched itself");
	CHECK(fb->fStatPlanesDrawn == 1, "%u layers drawn", fb->fStatPlanesDrawn);
	CHECK(blended_at(0, 0) == BLUE && blended_at(31, 50) == WHITE && blended_at(31, 60) == 0xff80007fu, "blended: %#x %#x %#x",
	    blended_at(0, 0), blended_at(31, 50), blended_at(31, 60));
	CHECK(by.pipe[1][0x60 / 4] == 0x1111, "as urgent as the firmware's pipe");
	/* the frame below changes, the layer over it does not: it is not drawn again */
	shown(client, swap().set(0, other));
	CHECK(fb->fStatPlanesDrawn == 1 && blended_at(0, 0) == GREEN && blended_at(31, 50) == WHITE, "drawn %u times", fb->fStatPlanesDrawn);
	/* ... moved, and partly off the panel */
	const struct swap moved = swap().set(0, other).set(1, panel, all, { 80, -10, 40, 40 });

	shown(client, moved);
	CHECK(fb->fPlanesUp && fb->fStatPlanesDrawn == 2, "a layer that moved: %u", fb->fStatPlanesDrawn);
	same_as_drawn(client, moved, "moved");
	/* one layer again: the registers are the firmware's */
	shown(client, swap().set(0, window).clear(1));
	CHECK(!fb->fPlanesUp && by.ctl[0] == (1u << 24 | 2) && by.ctl[0xfc / 4] == 1u << 16 && by.mixer[0x20 / 4] == 0x100 &&
	    by.pipe[0][0x30 / 4] == 0x000236ff, "one layer: %#x %#x %#x %#x", by.ctl[0], by.ctl[0xfc / 4], by.mixer[0x20 / 4], by.pipe[0][0x30 / 4]);
	/* more layers than pipes: put together in RAM, as ever */
	struct swap many = swap().set(0, window);

	for (unsigned layer = 1; layer < 4; layer++) {
		many.set(layer, panel, all, { 0, (int32_t) layer * 20, 40, 20 });
	}
	shown(client, many);
	CHECK(!fb->fPlanesUp && shown_at(1, 60) == WHITE && shown_at(99, 99) == BLUE, "four layers");
	CHECK(unclocked == 0, "%u times a pipe without a clock was written", unclocked);
	/* back to the loader with two layers on the panel: one picture, by the firmware's pipe alone */
	usleep(5000);
	shown(client, swap().set(0, window).set(1, panel, all, where));
	shown(client, swap().set(0, window).set(1, panel, all, where));
	fake_no_waiting = true;
	darwin_display_quiesce();
	fake_no_waiting = false;
	usleep(5000);
	CHECK(fetched == 0x90000000u && by.ctl[0] == (1u << 24 | 2) && by.pipe[0][0x30 / 4] == 0x000236ff, "the firmware's: %#x %#x", fetched, by.ctl[0]);
	refreshing = false;
}

/* a video under the window server's frame, seen through its hole */
static void
planes_video(void)
{
	gYUV = 1;
	IOMobileFramebufferUserClient * client = planes_display(VERSION_7_2);
	MiniIOSurface * window = scanned_surface(WHITE), * v = surface(64, 48);

	v->info.planeCount = 2;
	v->info.bytesPerElement = 0;
	v->info.pixelFormat = '420f';
	v->planes[0].width = 64;
	v->planes[0].height = 48;
	v->planes[0].bytesPerRow = v->planes[1].bytesPerRow = 64;
	v->planes[1].width = 32;
	v->planes[1].height = 24;
	v->planes[1].offset = 64 * 48;
	for (uint32_t i = 0; i < 64 * 48; i++) {
		v->kpixels[i] = (uint8_t) (i * 3);
	}
	memset(v->kpixels + 64 * 48, 100, 64 * 24);
	for (uint32_t y = 0; y < 80; y++) {
		for (uint32_t x = 0; x < 100; x++) {    /* (a hole, with a half-clear edge) */
			((uint32_t *) (void *) window->kpixels)[y * 100 + x] = x < 10 ? 0x80404040u : 0;
		}
	}
	const struct swap s = swap().set(0, window).set(1, v, all, { 0, 10, 100, 60 });

	for (int i = 0; i < 4; i++) {
		v->drawn++;
		shown(client, s);
		CHECK(fb->fPlanesUp && fetched == (uint32_t) window->scanoutPhys, "frame %d of the video", i);
	}
	CHECK(blended_at(50, 90) == WHITE && blended_at(50, 5) == 0, "the window, and the hole past the video");
	same_as_drawn(client, s, "video");
	refreshing = false;
}

/* a controller not known, two mixers, an underrun: frames are put together in RAM */
static void
planes_refused(void)
{
	IOMobileFramebufferUserClient * client = planes_display(0x40010000u);
	MiniIOSurface * window = scanned_surface(BLUE), * small = filled(40, 20, RED);

	CHECK(!fb->fPlanesOK, "a controller of 4.1");
	shown(client, swap().set(0, window).set(1, small, all, { 0, 0, 40, 20 }));
	CHECK(!fb->fPlanesUp && shown_at(1, 1) == RED && shown_at(50, 50) == BLUE, "in RAM");
	CHECK(top_registers[0x2ac / 4] == 0 && dma_registers[0][0] == 0, "and nothing of it is touched");
	refreshing = false;
}

static void
planes_two_mixers(void)
{
	ctl_registers[1] = 2;
	IOMobileFramebufferUserClient * client = planes_display(VERSION_7_2);

	(void) client;
	CHECK(!fb->fPlanesOK && top_registers[0x2ac / 4] == 0, "a panel of two mixers");
	refreshing = false;
}

static void
planes_underrun(void)
{
	IOMobileFramebufferUserClient * client = planes_display(VERSION_7_2);
	MiniIOSurface * window = scanned_surface(BLUE), * small = filled(40, 20, RED);
	const struct swap s = swap().set(0, window).set(1, small, all, { 0, 0, 40, 20 });

	shown(client, s);
	CHECK(fb->fPlanesUp, "two layers");
	intf_registers[INTF_INTR_STATUS / 4] = 1;
	shown(client, s);
	intf_registers[INTF_INTR_STATUS / 4] = 0;
	shown(client, s);
	shown(client, s);
	CHECK(!fb->fPlanesOK && !fb->fPlanesUp && fb->fFlipCount == 3 && shown_at(1, 1) == RED, "one layer at a time, still by address");
	refreshing = false;
}

/* fb_planes=2: the square to see it by */
static void
planes_square(void)
{
	gPlanes = 2;
	planes_there = true;
	IOMobileFramebufferUserClient * client = planes_display(VERSION_7_2);

	CHECK(fb->fPlanesUp && blended_at(0, 90) == BLUE, "the frame beside it");
	CHECK((blended_at(50, 50) >> 8 & 0xff) >= 0x7f && (blended_at(50, 50) & 0xff) - 0x7e < 3, "half green over blue: %#x", blended_at(50, 50));
	closed(client);
	refreshing = false;
}

/* the refreshes told to who asks: counted, no closer together than they are, and none once the connection is closed */
static void
refreshes_told(void)
{
	display(100, 100, 100, 100);
	IOMobileFramebufferUserClient * client = opened(fake_program());
	const mach_port_t port = fake_port();
	uint64_t in[4] = { 0x1000, 0x2000, kFBNotifyVSync, 0 };
	IOExternalMethodArguments a = {};
	size_t told;

	a.scalarInput = in;
	a.scalarInputCount = 4;
	CHECK(client->externalMethod(kFBMethodNotifications, &a, NULL, NULL, NULL) == kIOReturnSuccess, "asked for");
	usleep(40000);
	CHECK(fake_messages.empty(), "told to nobody");
	CHECK(client->registerNotificationPort(port, kFBNotifyVSync, 0) == kIOReturnSuccess, "a port");
	CHECK(client->registerNotificationPort(port, kFBNotifyTypes, 0) == kIOReturnBadArgument, "a type there is not");
	usleep(200000);
	client->clientClose();
	told = fake_messages.size();
	CHECK(told >= 4 && told <= 13, "%zu refreshes in 200 ms", told);
	for (size_t i = 1; i < told; i++) {
		const uint64_t was = fake_messages[i - 1].args[0] | fake_messages[i - 1].args[1] << 32;
		const uint64_t is = fake_messages[i].args[0] | fake_messages[i].args[1] << 32;

		CHECK(is >= was + 16000000 && fake_messages[i].args[4] == fake_messages[i - 1].args[4] + 1, "%llu ns", (unsigned long long) (is - was));
	}
	usleep(50000);
	CHECK(fake_messages.size() == told, "told after it was closed");
	a.scalarInputCount = 0;
	CHECK(client->externalMethod(kFBMethodSwapWait, &a, NULL, NULL, NULL) == kIOReturnNotOpen, "a call after it was closed");
	client->detach(fb);
	client->release();
	CHECK(fake_port_rights(port) == 0, "%d rights to the port left", fake_port_rights(port));
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "one_frame", one_frame }, { "scaled", scaled }, { "behind_the_layers", behind_the_layers },
		{ "layer_that_stands", layer_that_stands }, { "swap_given_up", swap_given_up }, { "promised", promised }, { "late_work", late_work }, { "late_work_left_out", late_work_left_out }, { "paced", paced }, { "strange_numbers", strange_numbers },
		{ "rows_that_wrap", rows_that_wrap },		{ "video", video }, { "light", light }, { "flipping", flipping }, { "refreshes_told", refreshes_told },
		{ "planes", planes }, { "planes_video", planes_video }, { "planes_refused", planes_refused },
		{ "planes_two_mixers", planes_two_mixers }, { "planes_underrun", planes_underrun }, { "planes_square", planes_square },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
			_exit(failures ? 1 : 0);        /* (the driver's threads never end) */
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
