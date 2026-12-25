/*
 * The command buffer: arcturus-engine's, with Metal's handlers and slot bookkeeping around it.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

#define HM_ARENA_ALIGN 256          /* (as a constant buffer's binding wants it) */

/*
 * metal_canary (a diagnostic: boot-arg metal_canary=1, or /private/var/tmp/arcturus-engine-canary present): every draw's
 * vertex and fragment buffers -- the first HM_CANARY_BYTES from where each is bound -- fingerprinted when the command
 * buffer is committed and again when the GPU is done with it, before its handlers run. Bytes that differ were written
 * while the GPU had them: a client reusing a buffer before its frame is done, or this plug-in handing memory on early.
 * (Metal lets a client fill a buffer after encoding a draw, up to the commit; after the commit it is a race.) Looked for
 * when an app's card in the close animation lost its lower part or one triangle of its quad (30.11).
 */
#define HM_CANARY_MAX 512
#define HM_CANARY_BYTES 256

/* (an A/B on the phone: /private/var/tmp/darwin-sched-old present -- -waitUntilScheduled and the scheduled handlers as
 * before 30.11, at once after the commit call, whether the commit has reached the kernel or not) */
static BOOL
hm_sched_old(void)
{
	static uint32_t polls;
	static BOOL file;

	if ((__atomic_fetch_add(&polls, 1, __ATOMIC_RELAXED) & 127u) == 0) {
		__atomic_store_n(&file, access("/private/var/tmp/darwin-sched-old", F_OK) == 0, __ATOMIC_RELAXED);
	}
	return __atomic_load_n(&file, __ATOMIC_RELAXED);
}
static uint64_t hm_commit_seq, hm_completed_max_seq;    /* (metal_canary) commits numbered; the highest whose completion has come */
static unsigned hm_completed_out_of_order;              /* completions that came after a later commit's */

static void
hm_completed(arcturus_engine_cb *cb, void *context)
{
	ArcturusCommandBuffer *self = (ArcturusCommandBuffer *)context;
	const BOOL needTime = hm_fps_on() || hm_timeline_on() || hm_touch_lat_on();
	const double now = needTime ? hm_now() : 0.0;

	if (hm_timeline_on()) {
		hm_timeline([self darwinCreatedAt], [self GPUStartTime], now, (double)arcturus_engine_cb_gpu_nanoseconds(cb) / 1e9);
	}
	if (hm_touch_lat_on()) {
		fprintf(stderr, "tl: M made %.0f committed %.0f done %.0f gpu %.0f by %s\n", [self darwinCreatedAt] * 1e6,
			[self GPUStartTime] * 1e6, now * 1e6, (double)arcturus_engine_cb_gpu_nanoseconds(cb) / 1e3, getprogname());
	}
	if (hm_fps_on()) {
		hm_fps_note(NO, (double)arcturus_engine_cb_gpu_nanoseconds(cb) / 1e9, now - [self GPUStartTime], cb);
	}
	/* arcturus-engine's queue thread has no autorelease pool of its own, and the NSError built here and whatever a
	 * handler autoreleases would otherwise leak, silently, once per command buffer */
	@autoreleasepool {
		[self darwinCompletedNow];
	}
	[self release];
}

/* a part before the last is done (struct hm_cb_part): its signals, which the wait after it may be for */
static void
hm_part_completed(arcturus_engine_cb *cb, void *context)
{
	ArcturusCommandBuffer *self = (ArcturusCommandBuffer *)context;

	@autoreleasepool {
		[self darwinPartCompleted:cb];
	}
	[self release];
}

static void
hm_where(char *out, size_t size, uintptr_t address)
{
	size_t length = 0;
	const uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&length);
	Dl_info info;

	if (address >= cache && address < cache + length) {
		snprintf(out, size, " %lx", (unsigned long)(address - cache + 0x180000000UL));
	} else if (dladdr((const void *)address, &info) != 0 && info.dli_fname != NULL) {
		const char *base = strrchr(info.dli_fname, '/');

		snprintf(out, size, " %s+%lx", base != NULL ? base + 1 : info.dli_fname, (unsigned long)(address - (uintptr_t)info.dli_fbase));
	} else {
		snprintf(out, size, " ?%lx", (unsigned long)address);
	}
}

static void
hm_note_handler(const char *kind, id handler)
{
	static int on = -1;
	static uintptr_t seen[96];
	static unsigned count;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	void *frames[5];
	char line[512];
	size_t at;
	uintptr_t invoke, key;
	int n;

	if (on < 0) {
		on = hm_boot_arg_set("metal_handlers=1");
	}
	if (!on || handler == NULL) {
		return;
	}
	invoke = (uintptr_t)ptrauth_strip(((void **)(__bridge void *)handler)[2], ptrauth_key_function_pointer);
	n = backtrace(frames, 5);
	key = invoke ^ (uintptr_t)kind ^ (n > 2 ? (uintptr_t)frames[2] : 0);
	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < count; i++) {
		if (seen[i] == key) {
			pthread_mutex_unlock(&lock);
			return;
		}
	}
	if (count < sizeof(seen) / sizeof(seen[0])) {
		seen[count++] = key;
	}
	pthread_mutex_unlock(&lock);
	at = (size_t)snprintf(line, sizeof(line), "handler: %s, its function", kind);
	hm_where(line + at, sizeof(line) - at, invoke);
	at += strlen(line + at);
	at += (size_t)snprintf(line + at, sizeof(line) - at, "; added from");
	for (int i = 2; i < n && at < sizeof(line) - 40; i++) {
		hm_where(line + at, sizeof(line) - at, (uintptr_t)ptrauth_strip(frames[i], ptrauth_key_return_address));
		at += strlen(line + at);
	}
	hm_print("%s\n", line);
}

static void
hm_signal(NSArray *signals)
{
	for (NSArray *sg in signals) {
		[[sg objectAtIndex:0] darwinSignal:[[sg objectAtIndex:1] unsignedLongLongValue]];
	}
}

/* an engine's command buffer of QUEUE's, with the settings this process draws by */
static arcturus_engine_cb *
hm_new_cb(ArcturusCommandQueue *queue)
{
	arcturus_engine_cb *cb = arcturus_engine_cb_new([queue darwinQueue]);

	if (cb == NULL) {
		return NULL;
	}
	arcturus_engine_cb_skip_refused(cb, !hm_strict());
	arcturus_engine_cb_set_profile(cb, hm_fps_on());
	arcturus_engine_cb_set_gmem(cb, hm_gmem_on() || hm_gmem_draws() != 0);
	arcturus_engine_cb_set_gmem_min_draws(cb, hm_gmem_draws());
	arcturus_engine_cb_set_gmem_max_tiles(cb, hm_gmem_max_tiles());
	arcturus_engine_cb_set_gmem_binning(cb, hm_binning_on());
	arcturus_engine_cb_set_null_fs_textures(cb, (hm_gmem_off() & 32) != 0);   /* 32: no texture reads, to time the shaders alone */
	/*
	 * The static groups (the core's appendGrouped: a draw's program-and-pass state set as one draw-state group,
	 * kept per pass) are off: on the phone's command processor they lose draws that the GPU model draws the same
	 * with them and without (render_test's static_groups_leave_each_draw_the_registers_it_has_without_them).
	 * In WidgetRenderer RenderBox's large text -- the weather widget's temperature and the lines under it -- was
	 * never drawn; in the window server the first application launched after a boot zoomed in as a white shape
	 * from the screen's corner or with a vertex at its middle (every first launch; launches after it, and the first
	 * after SpringBoard alone restarted, were whole). NoStatics (1 << 26) brought both back, every time.
	 * Ruled out on the phone (01.12): a found group's words differing from the draw's own (0 in 41802, kGmemVerifyStatics
	 * with the canary), registers in both a static group and another (0), the group set again before every draw
	 * (1 << 28), every other group set again after one (1 << 29), a new copy at every switch (1 << 30), and any
	 * one part of the static state kept out of it (arcturus-engine-statics-exclude: with every part out it draws, with
	 * any part in it does not). /private/var/tmp/arcturus-engine-statics turns them on again, to go on looking.
	 */
	arcturus_engine_cb_set_gmem_off(cb, hm_gmem_off() | (hm_statics_on() ? 0u : 1u << 26) | (hm_canary_on() ? 1u << 27 : 0u));
	arcturus_engine_cb_set_statics_exclude(cb, hm_statics_exclude());
	arcturus_engine_cb_set_gmem_tuned(cb, (hm_gmem_off() & 8) == 0);   /* metal_gmem_off's 8: GMEM wherever a pass can have it */
	arcturus_engine_cb_set_profile_draws(cb, hm_fps_draws());
	return cb;
}

@implementation ArcturusCommandBuffer

- (void)darwinCanaryNote:(id)buffer offset:(uint64_t)offset stage:(unsigned)stage index:(unsigned)index
{
	const uint8_t *base = buffer != nil ? (const uint8_t *)[(id<MTLBuffer>)buffer contents] : NULL;
	const NSUInteger length = buffer != nil ? [(id<MTLBuffer>)buffer length] : 0;

	if (base == NULL || offset >= length) return;
	@synchronized (self) {
		if (_committed) return;
		for (unsigned k = _canaryCount > 8 ? _canaryCount - 8 : 0; k < _canaryCount; k++) {
			if (_canary[k].buffer == buffer && _canary[k].offset == offset) return;   /* (the same as a draw just before) */
		}
		if (_canary == NULL) _canary = calloc(HM_CANARY_MAX, sizeof(*_canary));
		if (_canary == NULL || _canaryCount >= HM_CANARY_MAX) return;
		struct hm_canary *c = &_canary[_canaryCount++];
		c->buffer = [buffer retain];
		c->offset = offset;
		c->length = (uint32_t)MIN((NSUInteger)HM_CANARY_BYTES, length - offset);
		c->stage = (uint8_t)stage, c->index = (uint8_t)index;
	}
}

/* at commit: the fingerprints */
- (void)darwinCanaryCommit
{
	for (unsigned k = 0; k < _canaryCount; k++) {
		struct hm_canary *c = &_canary[k];
		c->hash = hm_canary_hash((const uint8_t *)[(id<MTLBuffer>)c->buffer contents] + c->offset, c->length);
	}
}

/* at completion, before the handlers: the same bytes again */
- (void)darwinCanaryCheck
{
	for (unsigned k = 0; k < _canaryCount; k++) {
		struct hm_canary *c = &_canary[k];
		const uint8_t *p = (const uint8_t *)[(id<MTLBuffer>)c->buffer contents] + c->offset;

		__atomic_add_fetch(&hm_canary_checked, 1, __ATOMIC_RELAXED);
		if (hm_canary_hash(p, c->length) != c->hash) {
			const unsigned n = __atomic_add_fetch(&hm_canary_changed, 1, __ATOMIC_RELAXED);
			if (n <= 40 || (n & (n - 1)) == 0) {
				NSString *bl = [(id<MTLBuffer>)c->buffer label], *cl = [self label];
				hm_print("canary: %s buffer %u's bytes %llu..+%u (%s, %lu bytes) changed while the GPU had them; command buffer "
					 "\"%s\" (commit %llu, %s, queue \"%s\"), %.1f ms after its commit; %u of %u checked so far\n",
					 c->stage ? "fragment" : "vertex", c->index,
					 c->offset, c->length, bl != nil ? [bl UTF8String] : "no label", (unsigned long)[(id<MTLBuffer>)c->buffer length],
					 cl != nil ? [cl UTF8String] : "", _commitSeq, _wasHeld ? "held" : "not held",
					 [_queue label] != nil ? [[_queue label] UTF8String] : "", (hm_now() - _committedAt) * 1000, n, hm_canary_checked);
			}
		}
	}
	for (unsigned k = 0; k < _canaryCount; k++) {
		[_canary[k].buffer release];
		_canary[k].buffer = nil;
	}
	_canaryCount = 0;
	{
		static double lastSaid;
		const double now = hm_now();
		if (now - lastSaid >= 5.0) {
			lastSaid = now;
			hm_print("canary: so far %u changed of %u checked; %u completions after a later commit's; depth limit %u, %u waits; "
				 "reuse before the GPU was done %u of %u\n", hm_canary_changed, hm_canary_checked, hm_completed_out_of_order,
				 hm_depth_limit(), hm_depth_waits, hm_reuse_racing, hm_reuse_checked);
		}
	}
}

/* LENGTH bytes copied into this buffer's arena: the arena, and where in it at *OFFSET; nil for more than an arena holds
 * (the caller makes a buffer of its own then) */
- (ArcturusBuffer *)darwinArenaBytes:(const void *)bytes length:(NSUInteger)length offset:(NSUInteger *)offset
{
	const NSUInteger room = (length + HM_ARENA_ALIGN - 1) & ~(NSUInteger)(HM_ARENA_ALIGN - 1);
	ArcturusBuffer *arena;

	if (length == 0 || room > HM_ARENA_BYTES) return nil;
	@synchronized (self) {
		arena = [_arenas lastObject];
		if (arena == nil || _arenaUsed + room > HM_ARENA_BYTES) {
			arena = hm_arena_take([self device]);
			if (arena == nil) return nil;
			if (_arenas == nil) _arenas = [[NSMutableArray alloc] init];
			[_arenas addObject:arena];
			[arena release];
			_arenaUsed = 0;
		}
		*offset = _arenaUsed;
		_arenaUsed += room;
	}
	memcpy((uint8_t *)[arena contents] + *offset, bytes, length);
	return arena;
}

/* _MTLCommandBuffer declares conformance to nothing, and MPSCommandBufferImageCache tests conformsToProtocol: before it
 * asks the buffer anything else; a NO there ended mediaserverd 59 times. */
+ (void)load
{
	hm_adopt(self, @protocol(MTLCommandBuffer), "MTLCommandBuffer");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithDarwinQueue:(ArcturusCommandQueue *)queue
{
	if (hm_window_server()) {
		static __thread BOOL qosSet;
		if (!qosSet) {
			qosSet = YES;
			pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
		}
	}
	/* what IOGPUMetalCommandBuffer sends to super. THIS CALL BLOCKS when the queue's semaphore is empty, so by the
	 * time it returns a slot is held and owed (see -darwinPaySlot) */
	self = [super initWithQueue:queue retainedReferences:YES synchronousDebugMode:NO];
	if (self == nil) {
		return nil;
	}
	_queue = [queue retain];
	_cb = hm_new_cb(queue);
	if (hm_fps_on() || hm_timeline_on() || hm_touch_lat_on()) {
		_createdAt = hm_now();
	}
	_owesSlot = YES;
	return self;
}

/*
 * Give the queue's slot back, exactly once: at completion, which is when Metal's own drivers give it back, or at
 * -dealloc for a buffer that was never committed. Apple's own "this buffer still owes a signal" flag is cleared at the
 * same time, so that its bookkeeping and this one cannot disagree about a debt that has been settled.
 */
- (void)darwinPaySlot
{
	static Ivar flag;
	static BOOL looked;
	dispatch_semaphore_t semaphore;

	if (!_owesSlot) {
		return;
	}
	_owesSlot = NO;
	if (!looked) {
		looked = YES;
		flag = hm_ivar("_MTLCommandBuffer", "_needsCommandBufferSemaphoreSignal");
	}
	if (flag != NULL) {
		*(unsigned char *)((char *)self + ivar_getOffset(flag)) = 0;
	}
	semaphore = hm_queue_semaphore(_queue);
	if (semaphore != nil) {
		dispatch_semaphore_signal(semaphore);
	}
}

- (void)dealloc
{
	if (_enqueued && !_committed) {
		[_queue darwinForget:self];
	}
	[self darwinPaySlot];
	if (_cb != NULL) {
		arcturus_engine_cb_free(_cb);   /* one in flight is waited for inside; one completed is not */
	}
	for (unsigned k = 0; k < _partCount; k++) {
		arcturus_engine_cb_free(_parts[k].cb);
		[_parts[k].waits release];
		[_parts[k].signals release];
	}
	free(_parts);
	for (unsigned k = 0; k < _canaryCount; k++) [_canary[k].buffer release];
	free(_canary);
	/* (its GPU work is over now: the arenas may be written again) */
	if (_arenas != nil) hm_arenas_give(_arenas);
	[_arenas release];
	[_scheduled release];
	[_completed release];
	[_signals release];
	[_turned release];
	[_waits release];
	if (_sent != NULL) {
		dispatch_release(_sent);
	}
	[_error release];
	[_queue release];
	[super dealloc];
}

- (arcturus_engine_cb *)darwinCommandBuffer { return _cb; }

- (id)device               { return [_queue device]; }
- (id)commandQueue         { return _queue; }
- (BOOL)retainedReferences { return YES; }
- (MTLCommandBufferErrorOption)errorOptions { return MTLCommandBufferErrorOptionNone; }

/* Metal's own numbers, which arcturus_engine_status copies: not enqueued 0, enqueued 1, committed 2, scheduled 3,
 * completed 4, error 5. The engine knows of a commit once it is given it: one held for an event or for a place before
 * it is committed all the same, and a program that asked would else read that it never was. */
- (MTLCommandBufferStatus)status
{
	const MTLCommandBufferStatus status = (MTLCommandBufferStatus)arcturus_engine_cb_status(_cb);

	/* (its parts end in their order: once the last has completed, whether one before it failed is known) */
	if (status == MTLCommandBufferStatusCompleted && [self darwinFailedPart] != NULL) return MTLCommandBufferStatusError;
	if (status >= MTLCommandBufferStatusCommitted) return status;
	return _committed ? MTLCommandBufferStatusCommitted : _enqueued ? MTLCommandBufferStatusEnqueued : status;
}

/* The status and the sentence are read before the lock is taken: with deferred recording they wait for the commit
 * still queued on the recording thread, and a commit that fails there completes the buffer on that thread, where
 * darwinCompletedNow asks for this error -- under the lock, which this thread would be holding while it waited. */
- (NSError *)error
{
	NSString *why = nil;
	arcturus_engine_cb *part = [self darwinFailedPart];
	BOOL failed = part != NULL || arcturus_engine_cb_status(_cb) == ARCTURUS_ENGINE_ERROR;

	if (failed) {
		why = [NSString stringWithUTF8String:arcturus_engine_cb_error(part != NULL ? part : _cb)];
	}
	@synchronized (self) {
		if (_error == nil && failed) {
			_error = [[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
						  userInfo:@{ NSLocalizedDescriptionKey: why != nil ? why : @"(no reason recorded)" }] retain];
		}
		return _error;
	}
}

/* no logs: the kernels this plug-in runs have no logging to collect; said once rather than answered nil quietly */
- (id)logs
{
	HM_ONCE("a command buffer's logs were asked for; there is no shader logging here, and nil is answered\n");
	return nil;
}

/* The times Metal reports: the start is when the work was committed (host clock), the end that plus what the GPU
 * says it took (arcturus_engine_cb_gpu_nanoseconds: commit to fence). The kernel's times are the same two numbers --
 * there is no separate kernel scheduler clock to read on this port. */
- (CFTimeInterval)GPUStartTime    { return _committedAt; }
- (double)darwinCreatedAt         { return _createdAt; }
- (CFTimeInterval)GPUEndTime
{
	uint64_t ns = arcturus_engine_cb_gpu_nanoseconds(_cb);

	for (unsigned k = 0; k < _partCount; k++) ns += arcturus_engine_cb_gpu_nanoseconds(_parts[k].cb);
	return _committedAt + (double)ns / 1e9;
}
- (CFTimeInterval)kernelStartTime { return [self GPUStartTime]; }
- (CFTimeInterval)kernelEndTime   { return [self GPUEndTime]; }

/* --- the encoders --- */

- (id)computeCommandEncoder
{
	_surfacesUnknown = YES;
	return [[[ArcturusComputeCommandEncoder alloc] initWithDarwinCommandBuffer:self] autorelease];
}

/* serial and concurrent dispatch are the same thing on one ring that runs a buffer's commands in order */
- (id)computeCommandEncoderWithDispatchType:(MTLDispatchType)type
{
	(void)type;
	return [self computeCommandEncoder];
}

- (id)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)descriptor
{
	(void)descriptor;   /* its sample buffer attachments name counters this GPU does not publish */
	return [self computeCommandEncoder];
}

- (id)blitCommandEncoder
{
	_surfacesUnknown = YES;
	return [[[ArcturusBlitCommandEncoder alloc] initWithDarwinCommandBuffer:self] autorelease];
}

- (id)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)descriptor
{
	(void)descriptor;
	return [self blitCommandEncoder];
}

/* A pass that cannot be served ends the command buffer in error and gives NO encoder: a caller then sends its draws
 * to nil, and -commit reports the sentence. (The alternative, an encoder that fails its draws one by one, was measured
 * no clearer in the earlier plug-in, and a nil texture in a drawable was what cost it most -- here the nil is said.) */
- (id)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)descriptor
{
	struct arcturus_engine_render_pass pass;
	ArcturusTexture *texture = nil;
	char why[256];

	if (!hm_read_render_pass(descriptor, &pass, &texture, why, sizeof(why))) {
		hm_print("refused: a render pass: %s; the command buffer is failed and no encoder is returned\n", why);
		arcturus_engine_cb_refuse(_cb, why);
		return nil;
	}
	{
		ArcturusRenderCommandEncoder *encoder = [[[ArcturusRenderCommandEncoder alloc] initWithDarwinCommandBuffer:self pass:&pass
													     colorTexture:texture] autorelease];

		hm_shadow_targets(descriptor, (id<MTLCommandBuffer>)self);
		[self darwinDrawsInto:descriptor];

		[encoder darwinKeepAttachments:descriptor];
		[encoder darwinTakeResolves:descriptor];   /* hm_read_render_pass judged them */
		return encoder;
	}
}

/* the surfaces a pass writes, for the display to be told of at the commit */
- (void)darwinDrawsInto:(MTLRenderPassDescriptor *)descriptor
{
	for (NSUInteger i = 0; i < 16 && !_surfacesUnknown; i++) {
		MTLRenderPassColorAttachmentDescriptor *c = [[descriptor colorAttachments] objectAtIndexedSubscript:i / 2];
		id<MTLTexture> t = i % 2 == 0 ? [c texture] : [c resolveTexture];
		const uint32_t surface = t != nil && [t iosurface] != NULL ? IOSurfaceGetID([t iosurface]) : 0;
		unsigned k = 0;

		while (k < _surfaceCount && _surfaces[k] != surface) k++;
		if (surface == 0 || k < _surfaceCount) {
			continue;
		}
		if (k == HM_SURFACES) {
			_surfacesUnknown = YES;
			return;
		}
		_surfaces[_surfaceCount++] = surface;
	}
}

/* a parallel encoder splits one pass across threads, each sub-encoder its own object (ArcturusParallelRenderCommandEncoder) */
- (id)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)descriptor
{
	struct arcturus_engine_render_pass pass;
	ArcturusTexture *texture = nil;
	char why[256];

	if (!hm_read_render_pass(descriptor, &pass, &texture, why, sizeof(why))) {
		hm_print("refused: a parallel render pass: %s; the command buffer is failed and no encoder is returned\n", why);
		arcturus_engine_cb_refuse(_cb, why);
		return nil;
	}
	hm_shadow_targets(descriptor, (id<MTLCommandBuffer>)self);
	[self darwinDrawsInto:descriptor];
	return [[[ArcturusParallelRenderCommandEncoder alloc] initWithDarwinCommandBuffer:self pass:&pass colorTexture:texture
											descriptor:descriptor] autorelease];
}

- (id)resourceStateCommandEncoder
{
	hm_refusal(self, _cmd, "has no sparse textures to map; it returns nil");
	return nil;
}

- (id)accelerationStructureCommandEncoder
{
	hm_refusal(self, _cmd, "has no ray tracing; it returns nil");
	return nil;
}

/* --- ordering --- */

/* a place in the queue's order, before the commit (ArcturusCommandQueue's -darwinPlace:); once, and none after it */
- (void)enqueue
{
	@synchronized (self) {
		if (_committed || _enqueued) return;
		_enqueued = YES;
	}
	[_queue darwinPlace:self];
}

- (BOOL *)darwinPlaceReady { return &_placeReady; }

- (void)darwinTurnAtCommit:(id)texture
{
	if (_turned == nil) _turned = [[NSMutableArray alloc] init];
	if (![_turned containsObject:texture]) [_turned addObject:texture];
}

- (void)commit
{
	HM_MAIN_TIMED("commit");
	const BOOL placed = _enqueued || [_queue darwinPlaces];

	@synchronized (self) {
		if (_committed) {
			HM_ONCE("a command buffer was committed twice; ArcturusEngine ignores duplicate commits\n");
			return;
		}
		if (placed) _sent = dispatch_semaphore_create(0);       /* (it may reach the engine later, from another thread) */
		_committed = YES;
	}
	if (placed) {
		[_queue darwinCommitPlaced:self];
	} else {
		[self darwinCommitNow];
	}
}

/* the commit itself, when nothing the queue is to run before it is still to come */
static BOOL
hm_ahead_on(void)
{
	static int on = -1;

	if (on < 0) {
		char val[16] = "";

		on = !hm_boot_arg_value("metal_ahead=", val, sizeof(val)) || val[0] != '0';
	}
	return on != 0;
}

- (void)darwinCommitNow
{
	BOOL met = YES;

	_committedAt = hm_now();        /* (the start a program reads: 0 is Metal's for a buffer the GPU has not begun) */
	if (hm_canary_on()) {
		/* (metal_canary: registers a draw's other words wrote that its static group holds -- appendGrouped's invariant, 0) */
		/* (and kGmemVerifyStatics, on with the canary: draws whose static group held other words than their own) */
		static double lastSaid;
		static uint64_t overlap, checked, mismatched;
		static char first[600];
		uint64_t c = 0;
		char f[600];
		overlap += arcturus_engine_draw_static_overlap();
		f[0] = 0;
		mismatched += arcturus_engine_draw_static_mismatch(&c, f, sizeof(f));
		checked += c;
		if (first[0] == 0 && f[0] != 0) memcpy(first, f, sizeof(first));
		if (_committedAt - lastSaid >= 5.0) {
			lastSaid = _committedAt;
			hm_print("statics: %llu registers written both in a static group and in the draw's other groups so far; %llu of %llu draws "
				 "found a static group of other words than their own%s%s\n", (unsigned long long)overlap, (unsigned long long)mismatched,
				 (unsigned long long)checked, first[0] ? ": " : "", first);
			first[0] = 0;
		}
	}
	_commitSeq = __atomic_add_fetch(&hm_commit_seq, 1, __ATOMIC_RELAXED);
	if (_canaryCount != 0) [self darwinCanaryCommit];
	/* each turned framebuffer drawn into, laid into its surface by the 2D engine after everything that drew it */
	for (ArcturusTexture *t in _turned) {
		[t darwinTurnInto:_cb];
	}
	[self retain];
	if (_partCount != 0) met = NO;          /* (a wait after a signal of its own: not met before that signal has come) */
	for (NSArray *w in _waits) {
		met = met && [[w objectAtIndex:0] darwinReached:[[w objectAtIndex:1] unsignedLongLongValue]];
	}
	if (hm_fps_on()) {
		hm_fps_encoded(_committedAt - _createdAt, !met || [_queue darwinDeferring]);
	}
	if (!met || [_queue darwinDeferring]) {
		/* held: committed to the GPU from the queue's own serial queue once every value it waits for has come */
		NSArray *waits = [_waits copy];

		if (_sent == NULL) _sent = dispatch_semaphore_create(0);
		_wasHeld = YES;
		[self retain];
		const double heldAt = hm_now();
		const BOOL ownWait = !met;
		[_queue darwinDefer:^{
			for (unsigned k = 0; k < _partCount; k++) {
				for (NSArray *w in _parts[k].waits) {
					[[w objectAtIndex:0] darwinWaitFor:[[w objectAtIndex:1] unsignedLongLongValue]];
				}
				[self retain];
				arcturus_engine_cb_commit(_parts[k].cb, hm_part_completed, self);
			}
			for (NSArray *w in waits) {
				[[w objectAtIndex:0] darwinWaitFor:[[w objectAtIndex:1] unsignedLongLongValue]];
			}
			{
				/* (how often and how long the GPU gets a command buffer later than its commit: whatever was shown meanwhile
				 * did not have it -- metal_canary says each one) */
				static unsigned held;
				const unsigned n = __atomic_add_fetch(&held, 1, __ATOMIC_RELAXED);
				if (hm_canary_on() && (n <= 60 || (n & (n - 1)) == 0)) {
					NSString *cl = [self label];
					hm_print("held: command buffer \"%s\" (queue \"%s\") reached the GPU %.1f ms after its commit, %s %lu event "
						 "values (%u so)\n", cl != nil ? [cl UTF8String] : "", [_queue label] != nil ? [[_queue label] UTF8String] : "",
						 (hm_now() - heldAt) * 1000, ownWait ? "waiting itself for" : "behind a held one; its own waits",
						 (unsigned long)[waits count], n);
				}
			}
			[waits release];
			arcturus_engine_cb_commit(_cb, hm_completed, self);
			arcturus_engine_cb_wait_scheduled(_cb);
			dispatch_semaphore_signal(_sent);
			[self darwinDeliverScheduled];
			[self release];
		}];
		return;
	}
	{
		const double began = hm_fps_on() ? hm_now() : 0.0;
		/* (a turned framebuffer's surface, a copy at the commit, is not among them; metal_ahead=0: as it was) */
		const BOOL ahead = arcturus_engine_cb_commit_ahead(_cb, hm_completed, self, _surfaces,
		    hm_ahead_on() && !_surfacesUnknown && [_turned count] == 0 ? _surfaceCount : 0) != 0;

		/*
		 * Until it has reached the kernel, with deferred recording too: the window server hands the surface to the display
		 * right after this. The display knows only of work it has been given, so it put the surface on the panel as an
		 * earlier buffer of the frame had left it; this buffer, which draws into it, then waited in the kernel for the
		 * panel to let the surface go, which it does for a newer frame alone: 30 ms, GPU_SHOWN_WAIT_MS, some 25 times a second
		 * (POCO X5 Pro, 2026-12-25). The recording has been going on beside the caller all along: what is left is its end,
		 * still 2 ms of a frame of 14 there. Not where the kernel could be told that the work is coming (AHEAD): the
		 * display waits for it, and the caller goes on to its next frame.
		 */
		if (!ahead) arcturus_engine_cb_wait_scheduled(_cb);
		if (began != 0.0) hm_fps_commit(hm_now() - began);
		if (_sent != NULL) dispatch_semaphore_signal(_sent);
	}
	if (_canaryCount != 0) {
		const uint32_t fence = arcturus_engine_cb_fence(_cb);
		arcturus_engine_queue *q = [_queue darwinQueue];
		const double now = hm_now();

		pthread_mutex_lock(&hm_reuse_lock);
		for (unsigned k = 0; k < _canaryCount && fence != 0; k++) {
			const void *b = (const void *)_canary[k].buffer;
			const uint64_t o = _canary[k].offset;
			const unsigned slot = (unsigned)(((uintptr_t)b >> 4) * 2654435761u ^ (o >> 4) * 40503u) % HM_REUSE_SLOTS;
			if (hm_reuse[slot].buffer == b && hm_reuse[slot].offset == o && hm_reuse[slot].fence != 0 && hm_reuse[slot].fence != fence) {
				hm_reuse_checked++;
				/* (the same bytes bound again, unchanged -- a table -- is no reuse at all) */
				if (hm_reuse[slot].hash != _canary[k].hash &&
				    !arcturus_engine_queue_fence_passed(hm_reuse[slot].queue, hm_reuse[slot].fence)) {
					const unsigned n = ++hm_reuse_racing;
					if (n <= 30 || (n & (n - 1)) == 0) {
						NSString *bl = [(id<MTLBuffer>)_canary[k].buffer label];
						hm_print("reuse: %s buffer %u's bytes at %llu (%s) written for submission %u while submission %u, which "
							 "binds them too and was committed %.1f ms ago, is not done on the GPU (%u so, of %u checked)\n",
							 _canary[k].stage ? "fragment" : "vertex", _canary[k].index, o, bl != nil ? [bl UTF8String] : "no label",
							 fence, hm_reuse[slot].fence, (now - hm_reuse[slot].at) * 1000, n, hm_reuse_checked);
					}
				}
			}
			hm_reuse[slot].buffer = b, hm_reuse[slot].offset = o, hm_reuse[slot].fence = fence, hm_reuse[slot].queue = q;
			hm_reuse[slot].hash = _canary[k].hash;
			hm_reuse[slot].at = now;
		}
		pthread_mutex_unlock(&hm_reuse_lock);
	}
	{
		const unsigned k = hm_depth_limit();
		id older = nil;

		if (k != 0) {
			pthread_mutex_lock(&hm_depth_lock);
			const unsigned slot = hm_depth_at % (k + 1);
			older = hm_depth_ring[slot];          /* the one committed K + 1 commits ago (taken over: released below) */
			hm_depth_ring[slot] = [self retain];
			hm_depth_at++;
			pthread_mutex_unlock(&hm_depth_lock);
		}
		if (older != nil) {
			const double began = hm_now();
			BOOL waited = NO;
			while ([(id<MTLCommandBuffer>)older status] < MTLCommandBufferStatusCompleted && hm_now() - began < 0.1) {
				waited = YES;
				usleep(200);
			}
			if (waited) {
				const unsigned n = __atomic_add_fetch(&hm_depth_waits, 1, __ATOMIC_RELAXED);
				hm_depth_waited += hm_now() - began;
				if ((n & (n - 1)) == 0) {
					hm_print("depth: %u commits waited for the GPU to come within %u command buffers, %.1f ms each\n", n, k,
						 hm_depth_waited * 1000 / n);
				}
			}
			[older release];
		}
	}
	[self darwinDeliverScheduled];
}

/* abstract in _MTLCommandBuffer (its body is doesNotRecognizeSelector:), so inheriting it aborts. The deadline is
 * for a GPU scheduler to order by; there is one ring here and nothing to tell, but the COMMIT must happen: a late
 * frame is a late frame, a frame never committed is a daemon waiting for ever. */
- (void)commitWithDeadline:(NSUInteger)deadline
{
	(void)deadline;
	HM_ONCE("a command buffer was committed with a deadline; one ring, no scheduler to tell: committed, deadline not promised\n");
	[self commit];
}

- (void)waitUntilScheduled
{
	HM_MAIN_TIMED("waitUntilScheduled");
	if (!_committed) {
		HM_ONCE("a command buffer was waited on for scheduling before it was committed; ArcturusEngine returns "
			"immediately\n");
		return;
	}
	/*
	 * Not "committed, so scheduled": a commit held for an event goes to the GPU from the queue's serial queue later
	 * (_sent), and with deferred recording even an immediate one is only posted to the queue's recording thread. A
	 * caller that hands the drawing on after this -- CoreAnimation does with an app's snapshot -- had another queue's
	 * frame reach the kernel first and show the picture half drawn: the first frames of an app's close, the card's
	 * lower part missing below a straight line (30.11, filmed; the switcher's snapshot without its title, 29.11, the
	 * same race seen from the processor's side). So: until the commit has run and reached the kernel.
	 */
	if (hm_sched_old()) {
		return;
	}
	if (_sent != NULL) {
		dispatch_semaphore_wait(_sent, DISPATCH_TIME_FOREVER);
		dispatch_semaphore_signal(_sent);
	}
	arcturus_engine_cb_wait_scheduled(_cb);
}

- (void)waitUntilCompleted
{
	HM_MAIN_TIMED("waitUntilCompleted");
	if (!_committed) {
		HM_ONCE("a command buffer was waited on before it was committed; ArcturusEngine returns immediately\n");
		return;
	}
	if (_sent != NULL) {
		/* a held commit: first that it has reached the GPU (passed on to the next waiter) */
		dispatch_semaphore_wait(_sent, DISPATCH_TIME_FOREVER);
		dispatch_semaphore_signal(_sent);
	}
	{
		const double began = hm_now();

		arcturus_engine_cb_wait(_cb);   /* returns after the completion callback has run: the handlers are delivered by then */
		hm_fps_waited(hm_now() - began);
	}
}

/* --- handlers --- */

/* where a handler runs: on the completion queue the daemon named, if it named one, else right here */
- (void)darwinDeliver:(MTLCommandBufferHandler)handler
{
	dispatch_queue_t queue = [_queue darwinCompletionQueue];

	if (queue != nil) {
		dispatch_async(queue, ^{ handler((id<MTLCommandBuffer>)self); });   /* the block retains the buffer and the handler */
		return;
	}
	handler((id<MTLCommandBuffer>)self);
}

- (void)darwinDeliverScheduled
{
	NSArray *scheduled;

	@synchronized (self) {
		scheduled = _scheduled;
		_scheduled = nil;
	}
	if ([scheduled count] == 0) {
		[scheduled release];
		return;
	}
	if (hm_sched_old()) {
		for (id handler in scheduled) {
			[self darwinDeliver:(MTLCommandBufferHandler)handler];
		}
		[scheduled release];
		return;
	}
	/* (once the commit has reached the kernel, as -waitUntilScheduled waits for: off this thread, which a deferred
	 * recording leaves free to go on, and in order with whatever the handlers tell) */
	[self retain];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
		arcturus_engine_cb_wait_scheduled(_cb);
		for (id handler in scheduled) {
			[self darwinDeliver:(MTLCommandBufferHandler)handler];
		}
		[scheduled release];
		[self release];
	});
}

/* the parts before the last that a wait after a signal cut this buffer into (-encodeWaitForEvent:value:) */
- (void)darwinPartCompleted:(arcturus_engine_cb *)cb
{
	for (unsigned k = 0; k < _partCount; k++) {
		if (_parts[k].cb == cb) hm_signal(_parts[k].signals);
	}
}

- (arcturus_engine_cb *)darwinFailedPart
{
	for (unsigned k = 0; k < _partCount; k++) {
		if (arcturus_engine_cb_status(_parts[k].cb) == ARCTURUS_ENGINE_ERROR) return _parts[k].cb;
	}
	return NULL;
}

- (void)darwinCompletedNow
{
	NSArray *completed;

	if (hm_canary_on() && _commitSeq != 0) {
		uint64_t max = __atomic_load_n(&hm_completed_max_seq, __ATOMIC_RELAXED);
		if (_commitSeq < max) {
			const unsigned n = __atomic_add_fetch(&hm_completed_out_of_order, 1, __ATOMIC_RELAXED);
			if (n <= 20 || (n & (n - 1)) == 0) {
				NSString *ql = [_queue label];
				hm_print("canary: commit %llu completes after commit %llu's has (%u so); %s, %lu event waits, queue \"%s\", "
					 "%.1f ms after its commit\n", _commitSeq, max, n, _wasHeld ? "HELD for an event" : "not held",
					 (unsigned long)[_waits count], ql != nil ? [ql UTF8String] : "", (hm_now() - _committedAt) * 1000);
			}
		}
		while (max < _commitSeq && !__atomic_compare_exchange_n(&hm_completed_max_seq, &max, _commitSeq, NO, __ATOMIC_RELAXED,
									 __ATOMIC_RELAXED)) {
		}
	}
	if (_canaryCount != 0) [self darwinCanaryCheck];

	[self error];   /* built now, on the completing thread, so that a handler reading -error gets the sentence */
	/* the events this buffer signals, now that its work is done: before its handlers, which may read them */
	hm_signal(_signals);
	@synchronized (self) {
		completed = _completed;
		_completed = nil;
		_completedTaken = YES;
	}
	for (id handler in completed) {
		[self darwinDeliver:(MTLCommandBufferHandler)handler];
	}
	[completed release];
	[self darwinPaySlot];
}

/* A handler added once the stage it is about has passed is delivered at once rather than dropped: Metal calls that
 * undefined, and losing it would be exactly the kind of silence this file exists to stop having. */
- (void)addScheduledHandler:(MTLCommandBufferHandler)handler
{
	if (handler == NULL) {
		return;
	}
	hm_note_handler("scheduled", handler);
	@synchronized (self) {
		if (!_committed) {
			if (_scheduled == nil) {
				_scheduled = [[NSMutableArray alloc] init];
			}
			[_scheduled addObject:[[handler copy] autorelease]];
			return;
		}
	}
	[self darwinDeliver:handler];
}

- (void)addCompletedHandler:(MTLCommandBufferHandler)handler
{
	if (handler == NULL) {
		return;
	}
	hm_note_handler("completed", handler);
	/* (whether the completion has taken the handlers, and not the status: the status waits for a deferred commit, whose
	 * failure completes the buffer on the recording thread under this lock -- see -error) */
	@synchronized (self) {
		if (!_completedTaken) {
			if (_completed == nil) {
				_completed = [[NSMutableArray alloc] init];
			}
			[_completed addObject:[[handler copy] autorelease]];
			return;
		}
	}
	[self darwinDeliver:handler];
}

/* --- presenting --- */

/* Metal's definition is a scheduled handler that sends the drawable -present (MTLCommandBuffer.h): its display then
 * waits for the GPU's work on the surface before it shows it. Nothing here waits so: the compositor and the display
 * read the surface as soon as it is presented, and a drawable presented when its buffer was merely scheduled was
 * shown half resolved -- sokol's clear sample, a band of black rows in some frames. So it is presented when the
 * buffer has COMPLETED, which is what Metal's display waits for anyway; the drawable is kept until then */
- (void)presentDrawable:(id)drawable
{
	if (drawable == nil) {
		return;
	}
	if (![drawable respondsToSelector:@selector(present)]) {
		hm_print("refused: -presentDrawable: of a %s, which does not answer -present; nothing is presented\n", class_getName(object_getClass(drawable)));
		return;
	}
	[drawable retain];
	[self addCompletedHandler:^(id<MTLCommandBuffer> cb) {
		(void)cb;
		[drawable present];
		[drawable release];
		hm_fps_note(YES, 0, 0, NULL);
	}];
}

- (void)presentDrawable:(id)drawable atTime:(CFTimeInterval)time
{
	(void)time;
	[self presentDrawable:drawable];
}

- (void)presentDrawable:(id)drawable afterMinimumDuration:(CFTimeInterval)duration
{
	(void)duration;
	[self presentDrawable:drawable];
}

/* MTLEvent orders work across command buffers and queues (ArcturusEvent): a signal is applied when this buffer
 * completes, a wait holds the buffer back from the GPU until the value has come. A wait encoded after a signal cuts the
 * buffer in two at that point, each part a command buffer of the engine's: the signal must be seen before the value it
 * is answered with can come (the processor's turn in the middle of a command buffer). An event of another kind -- another
 * device's, another process's handle -- has no value here to wait for, and fails the buffer by name. */
- (void)encodeSignalEvent:(id)event value:(uint64_t)value
{
	if (![event isKindOfClass:[ArcturusEvent class]]) {
		hm_print("refused: a signal of a %s, not an event of this device; the command buffer is failed\n", class_getName(object_getClass(event)));
		arcturus_engine_cb_refuse(_cb, "a signal of an event that is not this device's");
		return;
	}
	if (_signals == nil) _signals = [[NSMutableArray alloc] init];
	[_signals addObject:@[ event, @(value) ]];
}

- (void)encodeWaitForEvent:(id)event value:(uint64_t)value
{
	if (![event isKindOfClass:[ArcturusEvent class]]) {
		hm_print("refused: a wait for a %s, not an event of this device; the command buffer is failed\n", class_getName(object_getClass(event)));
		arcturus_engine_cb_refuse(_cb, "a wait for an event that is not this device's");
		return;
	}
	for (NSArray *sg in _signals) {
		/* (signalled by this buffer already, before this point: what follows runs after it as it is) */
		if ([sg objectAtIndex:0] == event && [[sg objectAtIndex:1] unsignedLongLongValue] >= value) return;
	}
	if ([_signals count] != 0) {
		struct hm_cb_part *parts = realloc(_parts, (_partCount + 1) * sizeof(*parts));
		arcturus_engine_cb *next = parts != NULL ? hm_new_cb(_queue) : NULL;

		if (parts != NULL) _parts = parts;
		if (next == NULL) {
			hm_print("refused: a wait for an event after a signal: no command buffer for what follows it; the command buffer is failed\n");
			arcturus_engine_cb_refuse(_cb, "no memory for what follows a wait for an event");
			return;
		}
		_parts[_partCount++] = (struct hm_cb_part){ .cb = _cb, .waits = _waits, .signals = _signals };
		_cb = next;
		_waits = nil;
		_signals = nil;
	}
	if (_waits == nil) _waits = [[NSMutableArray alloc] init];
	[_waits addObject:@[ event, @(value) ]];
}

/* Sent by the window server to every command buffer it makes (78 unrecognized-selector aborts in one boot): declared on
 * IOGPUMetalCommandBuffer, a class and not a protocol. Protected content is memory the GPU reads and the processor
 * cannot, which this port has none of, so the value is kept and not honoured -- the window server asks for it on
 * buffers that carry no protected content at all. */
- (void)setProtectionOptions:(NSUInteger)options
{
	if (options != 0 && _protectionOptions != options) {
		HM_ONCE("a command buffer was asked for protection options %lu; there is no protected memory here, so the "
			"request is kept and not honoured\n", (unsigned long)options);
	}
	_protectionOptions = options;
}

- (NSUInteger)protectionOptions { return _protectionOptions; }

/* iOS 26 and 27: CA::OGL::MetalContext::start_command_buffer names the tasks a command buffer's GPU time is billed to
 * (memory and energy accounting, Apple's GPU driver), on every command buffer of the window server; declared by no
 * protocol, so the forwarder raised and backboardd ended at its first frame (iOS 27.2: 5 times in 180 s). There is no
 * such accounting here: the tasks are not kept. */
- (void)setResponsibleTaskIDs:(const unsigned int *)ids count:(NSUInteger)count
{
	(void)ids;
	HM_ONCE("command buffers name %lu responsible task(s) for their GPU time; there is no accounting of it here\n",
		(unsigned long)count);
}

@end
