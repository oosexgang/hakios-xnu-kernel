/*
 * The command queue, and how many command buffers may be on their way at once.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/* Apple's own semaphore on the queue, by name. A Metal that keeps it elsewhere is said out loud: the right answer then
 * is to find out, not to run with a queue that blocks on its 64th command buffer without a word. */
dispatch_semaphore_t
hm_queue_semaphore(id queue)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		looked = YES;
		ivar = hm_ivar("_MTLCommandQueue", "_commandBufferSemaphore");
		if (ivar == NULL) {
			hm_print("_MTLCommandQueue has no _commandBufferSemaphore in this Metal: the slot every command buffer "
				 "takes cannot be given back, and a queue will block on its maxCommandBufferCount'th buffer\n");
		}
	}
	return ivar != NULL ? (dispatch_semaphore_t)object_getIvar(queue, ivar) : nil;
}

/* Apple's own completion-queue ivar, for the same reason: the base class's getter reads it, so a queue made from a
 * descriptor that carried one must read back as what it is */
static Ivar
hm_completion_ivar(void)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		looked = YES;
		ivar = hm_ivar("_MTLCommandQueue", "_completionQueue");
		if (ivar == NULL) {
			hm_print("_MTLCommandQueue has no _completionQueue in this Metal; -setCompletionQueue: keeps it in the plug-in's own field\n");
		}
	}
	return ivar;
}

@implementation ArcturusCommandQueue

+ (void)load
{
	hm_adopt(self, @protocol(MTLCommandQueue), "MTLCommandQueue");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithDarwinDevice:(ArcturusDevice *)device descriptor:(id)descriptor
{
	/* the initialiser IOGPUMetalCommandQueue sends to super; the descriptor must not be nil (the base asserts) */
	self = [super initWithDevice:device descriptor:descriptor];
	if (self == nil) {
		return nil;
	}
	_queue = arcturus_engine_queue_new([device darwinDevice]);
	if (_queue == NULL) {
		hm_print("refused: a command queue: %s\n", arcturus_engine_error());
		[self release];
		return nil;
	}
	{
		/* Deferred recording, by a thread of arcturus-engine's own: the window server's render thread spends 8 us on a draw
		 * where it spent 25 (POCO X5 Pro, 2026-12-25). -commit returns once the kernel has the work (darwinCommitNow), so that
		 * the display never shows a surface ahead of it. Boot-arg metal_defer=0: each draw recorded by its caller. */
		if (!hm_boot_arg_set("metal_defer=0")) {
			arcturus_engine_queue_set_deferred(_queue, 1);
			HM_ONCE("command buffers recorded deferred, by a thread of arcturus-engine's (metal_defer=0: by the caller)\n");
		}
	}
	_device = [device retain];
	pthread_mutex_init(&_placesLock, NULL);
	_places = CFArrayCreateMutable(NULL, 0, NULL);
	HM_ONCE("a command queue takes %lu command buffers at a time (maxCommandBufferCount); each one waits on the queue's "
		"semaphore in -[_MTLCommandBuffer initWithQueue:...], and this plug-in gives the slot back when the buffer "
		"completes%s\n", (unsigned long)[self maxCommandBufferCount],
		hm_queue_semaphore(self) != nil ? "" : ", EXCEPT that the semaphore was not found and it cannot");
	return self;
}

- (void)dealloc
{
	if (_queue != NULL) {
		arcturus_engine_queue_free(_queue);
	}
	if (_places != NULL) {
		CFRelease(_places);     /* empty: a command buffer in it holds this queue */
		pthread_mutex_destroy(&_placesLock);
	}
	[_device release];
	[_completionQueue release];   /* only the plug-in's own copy; Apple's ivar is -[_MTLCommandQueue dealloc]'s */
	if (_deferred != NULL) {
		dispatch_release(_deferred);   /* every block on it holds a command buffer, which holds this queue: none is left */
	}
	[super dealloc];
}

- (arcturus_engine_queue *)darwinQueue { return _queue; }
- (id)device { return _device; }

- (id)commandBuffer
{
	return [[[ArcturusCommandBuffer alloc] initWithDarwinQueue:self] autorelease];
}

/* retained and unretained references are the same here: arcturus-engine keeps every buffer and kernel a command buffer
 * names alive until the GPU is done with it, whatever the application releases meanwhile */
- (id)commandBufferWithUnretainedReferences { return [self commandBuffer]; }

- (id)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor
{
	if (descriptor != nil && [descriptor errorOptions] != MTLCommandBufferErrorOptionNone) {
		HM_ONCE("a command buffer was asked for with error options %lu (encoder execution status); the error this "
			"plug-in reports is arcturus-engine's sentence, without per-encoder status\n", (unsigned long)[descriptor errorOptions]);
	}
	return [self commandBuffer];
}

- (void)insertDebugCaptureBoundary { }   /* there is no GPU capture tool to mark a boundary for */

/*
 * What the system's daemons send a queue first (backboardd and mediaserverd: 58 -setGPUPriority: and 30
 * -setCompletionQueue: in a hundred seconds, each one an unrecognized-selector abort until answered). Both are required
 * members of <MTLCommandQueueSPI>, which is declared in the AGX bundle and so in no process here. -setGPUPriority: is
 * not bookkeeping in Apple's driver -- the number goes to the GPU's scheduler -- but arcturus-engine has one ring and one
 * priority, so the number is remembered, reported back and said once not to schedule anything. The range check is
 * Apple's own (0..5, and 3 is background-only), and like Apple's it reports rather than refuses.
 */
- (BOOL)setGPUPriority:(NSUInteger)priority
{
	if (priority > 5 || priority == 3) {
		HM_ONCE("GPU priority %lu is outside what Apple's _validateGPUPriority allows (0..5, 3 background-only); kept as asked\n",
			(unsigned long)priority);
	}
	HM_ONCE("a GPU priority of %lu was asked for; this plug-in has one ring and one priority, so the number is remembered "
		"and reported back but nothing schedules by it\n", (unsigned long)priority);
	_gpuPriority = priority;
	return YES;
}

- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
	if (offset != 0) {
		HM_ONCE("a GPU priority offset of %u is ignored: one ring has no bands to be placed in\n", (unsigned)offset);
	}
	return [self setGPUPriority:priority];
}

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority
{
	HM_ONCE("a background GPU priority of %lu was asked for; remembered, not honoured, as the foreground one\n",
		(unsigned long)priority);
	_backgroundGPUPriority = priority;
	return YES;
}

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
	(void)offset;
	return [self setBackgroundGPUPriority:priority];
}

- (NSUInteger)getGPUPriority           { return _gpuPriority; }
- (NSUInteger)getBackgroundGPUPriority { return _backgroundGPUPriority; }

/* SERVED: the dispatch queue a daemon wants its completion handlers on, so that none runs on its render thread. Kept
 * in Apple's own ivar so that the base class's getter and this plug-in read the same thing. */
- (void)setCompletionQueue:(dispatch_queue_t)queue
{
	Ivar ivar = hm_completion_ivar();
	dispatch_queue_t held = ivar != NULL ? (dispatch_queue_t)object_getIvar(self, ivar) : _completionQueue;

	if (held == queue) {
		return;
	}
	[queue retain];
	[held release];
	if (ivar != NULL) {
		object_setIvar(self, ivar, queue);
	} else {
		_completionQueue = queue;
	}
}

- (dispatch_queue_t)darwinCompletionQueue
{
	Ivar ivar = hm_completion_ivar();

	return ivar != NULL ? (dispatch_queue_t)object_getIvar(self, ivar) : _completionQueue;
}

/* A command buffer that waits for an event is committed to the GPU on _deferred once the value has come; every buffer
 * committed after it, while one is held, goes the same way, so that the queue's order is the order they reach the GPU
 * in (Metal's: a queue's buffers run in commit order). */
- (BOOL)darwinDeferring
{
	return __atomic_load_n(&_deferring, __ATOMIC_ACQUIRE) != 0;
}

- (void)darwinDefer:(dispatch_block_t)commit
{
	@synchronized (self) {
		if (_deferred == NULL) {
			_deferred = dispatch_queue_create("org.arcturus.engine.deferred-commits", DISPATCH_QUEUE_SERIAL);
		}
	}
	__atomic_add_fetch(&_deferring, 1, __ATOMIC_ACQ_REL);
	dispatch_async(_deferred, ^{
		commit();
		__atomic_sub_fetch(&_deferring, 1, __ATOMIC_ACQ_REL);
	});
}

/*
 * -enqueue: a command buffer's place in the queue's order, taken before it is committed, so that several threads can
 * fill one each and commit them as they finish. The engine runs a queue's buffers as they are committed to it: one
 * committed while there is a place before it that has not been is kept here until it is at the front.
 */
- (void)darwinPlace:(ArcturusCommandBuffer *)commandBuffer
{
	pthread_mutex_lock(&_placesLock);
	CFArrayAppendValue(_places, commandBuffer);
	pthread_mutex_unlock(&_placesLock);
}

/* whether anything is in the way of a commit made now */
- (BOOL)darwinPlaces
{
	pthread_mutex_lock(&_placesLock);
	const BOOL any = CFArrayGetCount(_places) != 0 || _placing;
	pthread_mutex_unlock(&_placesLock);
	return any;
}

/* the committed ones at the front, one after another; by one thread at a time, the lock let go of meanwhile: a commit
 * that fails runs its handlers, which may commit another */
- (void)darwinAdvancePlaces
{
	pthread_mutex_lock(&_placesLock);
	if (!_placing) {
		_placing = YES;
		while (CFArrayGetCount(_places) != 0) {
			ArcturusCommandBuffer *first = (ArcturusCommandBuffer *)CFArrayGetValueAtIndex(_places, 0);

			if (!*[first darwinPlaceReady]) break;
			CFArrayRemoveValueAtIndex(_places, 0);
			pthread_mutex_unlock(&_placesLock);
			[first darwinCommitNow];
			[first release];                /* -darwinCommitPlaced:'s */
			pthread_mutex_lock(&_placesLock);
		}
		_placing = NO;
	}
	pthread_mutex_unlock(&_placesLock);
}

- (void)darwinCommitPlaced:(ArcturusCommandBuffer *)commandBuffer
{
	[self retain];
	[commandBuffer retain];
	pthread_mutex_lock(&_placesLock);
	if (!CFArrayContainsValue(_places, (CFRange){ 0, CFArrayGetCount(_places) }, commandBuffer)) {
		CFArrayAppendValue(_places, commandBuffer);     /* (it had no place: behind all that have) */
	}
	*[commandBuffer darwinPlaceReady] = YES;
	pthread_mutex_unlock(&_placesLock);
	[self darwinAdvancePlaces];
	[self release];
}

/* let go of without a commit: those behind it wait for it no longer */
- (void)darwinForget:(ArcturusCommandBuffer *)commandBuffer
{
	pthread_mutex_lock(&_placesLock);
	const CFIndex at = CFArrayGetFirstIndexOfValue(_places, (CFRange){ 0, CFArrayGetCount(_places) }, commandBuffer);
	if (at >= 0) CFArrayRemoveValueAtIndex(_places, at);
	pthread_mutex_unlock(&_placesLock);
	[self darwinAdvancePlaces];
}

@end

/*
 * (an A/B on the phone: /private/var/tmp/arcturus-engine-depth holding K, 1..8 -- a commit waits, 100 ms at most, until
 * at most K of this process's earlier command buffers are still on the GPU. CoreAnimation draws for a 120 Hz panel
 * while the GPU takes 20 ms and more for an animation's frames; whether it then writes per-draw constants the GPU has
 * not read yet is what this asks.)
 */
unsigned
hm_depth_limit(void)
{
	static uint32_t polls;
	static unsigned k;

	if ((__atomic_fetch_add(&polls, 1, __ATOMIC_RELAXED) & 127u) == 0) {
		FILE *f = fopen("/private/var/tmp/arcturus-engine-depth", "r");
		unsigned v = 0;
		if (f != NULL) {
			if (fscanf(f, "%u", &v) != 1) v = 0;
			fclose(f);
		}
		__atomic_store_n(&k, v > 8 ? 8 : v, __ATOMIC_RELAXED);
	}
	return __atomic_load_n(&k, __ATOMIC_RELAXED);
}

pthread_mutex_t hm_depth_lock = PTHREAD_MUTEX_INITIALIZER;
id hm_depth_ring[9];
unsigned hm_depth_at;
unsigned hm_depth_waits;
double hm_depth_waited;
