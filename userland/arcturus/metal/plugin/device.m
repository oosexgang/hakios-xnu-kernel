/*
 * The device: how it is opened, what it says it can do, its queues, buffers and pipeline libraries.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/* whether the window server, or SpringBoard, may start on the processor once more: one that has died so several times in a
 * row is left to CoreAnimation's own software road for the rest of the boot, rather than to a phone that never gets past its
 * logo. Asked once a process (every later device of it gets the same answer). */
static bool
hm_processor_may_start(void)
{
	static dispatch_once_t once;
	static bool may = true;

	dispatch_once(&once, ^{
		const char *name = getprogname();
		char boot[64] = "";
		size_t size = sizeof(boot) - 1;

		if (name == NULL || (strcmp(name, "backboardd") != 0 && strcmp(name, "SpringBoard") != 0)) {
			return;
		}
		(void)sysctlbyname("kern.bootsessionuuid", boot, &size, NULL, 0);
		may = arcturus_engine_processor_start_allowed(getenv("ARCTURUS_ENGINE_CACHE"), name, boot,
		    clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / NSEC_PER_SEC);
	});
	return may;
}

/*
 * The device this process draws with: the phone's GPU when this engine drives it, and its processor when it does not (a Mali,
 * a PowerVR, an Adreno of another family, a GPU whose firmware the phone did not give). The first asks the kernel for its
 * DarwinGPU, which is there only for a GPU the kernel has started: on any other phone not one register is touched to find out.
 * Boot-arg metal_cpu=1: the processor whatever the GPU is. metal_cpu=0: the GPU or no device.
 * Boot-arg metal_threads=N: at most N of the processor's threads draw (1 to 16; not given: half of its cores).
 */
static arcturus_engine_device *
hm_open_device(void)
{
	static atomic_bool on_gpu;       /* what this process has compiled is the GPU's: it takes no other device later */
	const int choice = arcturus_engine_processor_choice(hm_boot_args());

#if TARGET_OS_OSX
	/* (the plug-in's test on a Mac: the engine's fake GPU, which runs the packets it is given) */
	if (getenv("ARCTURUS_ENGINE_FAKE") != NULL) {
		return arcturus_engine_open_fake();
	}
#endif
	if (choice != 1) {
		arcturus_engine_device *gpu = arcturus_engine_open();

		if (gpu != NULL) {
			/* (by way of Vulkan it is the processor's programs all the same, which the processor takes too) */
			atomic_store(&on_gpu, !arcturus_engine_on_processor(gpu) && arcturus_engine_driver_name(gpu) == NULL);
			return gpu;
		}
		if (choice == 0 || atomic_load(&on_gpu)) {
			return NULL;
		}
		HM_ONCE("no GPU for this engine (%s): the processor draws (metal_cpu=0: nobody does)\n", arcturus_engine_error());
	}
	if (!hm_processor_may_start()) {
		HM_ONCE("%s has started on the processor several times within minutes and did not last: CoreAnimation's own "
		    "software road until the next boot\n", getprogname());
		return NULL;
	}
	(void)arcturus_engine_processor_threads(hm_boot_args());
	return arcturus_engine_open_processor();
}

/* what feeds the phone while its processor draws: more than a charger gives comes out of the battery */
void
hm_print_power(void)
{
	static const char *const names[5] = {"kern.darwin.battery_soc", "kern.darwin.battery_voltage_mv", "kern.darwin.battery_current_ma",
		"kern.darwin.battery_charger_present", "kern.darwin.battery_charging"};
	int v[5];

	for (int i = 0; i < 5; i++) {
		size_t size = sizeof(v[i]);

		if (sysctlbyname(names[i], &v[i], &size, NULL, 0) != 0 || size != sizeof(v[i])) {
			return;
		}
	}
	hm_print("fps: ... power: battery %d%%, %d mV, %d mA out of it, charger %d, charging %d\n", v[0], v[1], v[2], v[3], v[4]);
}

/* Declared at +load because Metal loads this bundle and is therefore already in the process; -initWithAcceleratorPort:
 * declares it again for a process that loaded the bundle by hand before asking Metal anything. */
static void
hm_ensure_spi(Class cls)
{
	hm_adopt(cls, objc_getProtocol("MTLDeviceSPI"), "MTLDeviceSPI");
}

@implementation ArcturusDevice

+ (void)load
{
	hm_ensure_spi(self);
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithAcceleratorPort:(io_service_t)port
{
	/* (darwin) the window server is shown the device, and the processes of hm_shown(): every other client of this
	 * image's Metal (SpringBoard through SiriUICore, mediaserverd, ...) finds pipeline libraries made for Apple's GPUs
	 * with no default.metallib beside them and aborts, while without a device it takes the road it takes today.
	 * Boot-arg metal_all=1: all. */
	{
		const char *name = getprogname();

		if (!hm_shown(name)) {
			HM_ONCE("%s is not shown the device: the window server is%s%s (metal_all=1: every process; "
			    "metal_procs=NAME,NAME: those too)\n", name ? name : "?", HM_SHOWN[0] ? ", and " : "", HM_SHOWN);
			return nil;     /* (not released: before -init, _MTLDevice's -dealloc reads what -init never set) */
		}
	}
	hm_library_stand_ins();
	ca_prof_start();
	/* (darwin) the window server's compiled stages kept on disk (arcturus-engine: compileStage's cache), so that a
	 * CoreAnimation shader compiled once is not compiled again by the next window server; and no listings.
	 * In /var/db, not /var/tmp: var_store (var_store=1 ufs_write=1) keeps /private/var across boots but leaves tmp
	 * out by design, so a cache in /var/tmp started empty at every boot and the first minute of every boot paid the
	 * 66 to 103 compiles again. A cache in the image (HM_CACHE_SEED, read-only, put there by
	 * tools/metal-cache-seed.sh from an earlier boot's) is looked in after it and never written. */
	/* (a process that may not use HM_CACHE_DIR -- the window server's sandbox, or one of hm_shown()'s that is not root --
	 * falls back on /var/tmp as before, and past a directory there that another user holds on one of its own: a cache
	 * for this boot only is better than none, and one shared with another user is worse than none) */
	/* (HM_CACHE_DIR made by the system for all, root's and sticky: this user's directory inside it, HM_CACHE_DIR/UID --
	 * hm_shared_cache_parent()) */
	{
		char mine[64], shared[sizeof(HM_CACHE_DIR) + 16];
		const char *dir = NULL;
		const bool parent = hm_shared_cache_parent(HM_CACHE_DIR);

		snprintf(mine, sizeof(mine), "/var/tmp/arcturus-engine-cache-%u", (unsigned)geteuid());
		snprintf(shared, sizeof(shared), "%s/%u", HM_CACHE_DIR, (unsigned)geteuid());
		if (hm_own_cache_dir(parent ? shared : HM_CACHE_DIR)) {
			dir = parent ? shared : HM_CACHE_DIR;
		} else if (hm_own_cache_dir("/var/tmp/arcturus-engine-cache")) {
			dir = "/var/tmp/arcturus-engine-cache";
		} else if (hm_own_cache_dir(mine)) {
			dir = mine;
		}
		if (dir != NULL) {
			setenv("ARCTURUS_ENGINE_CACHE", dir, 0);
		}
	}
	{
		struct stat st;

		if (stat(HM_CACHE_SEED, &st) == 0 && S_ISDIR(st.st_mode)) {
			setenv("ARCTURUS_ENGINE_CACHE_SEED", HM_CACHE_SEED, 0);
		}
	}
	setenv("ARCTURUS_ENGINE_LISTING", "0", 0);
	hm_ensure_spi([self class]);
	hm_functions_encode_from_metadata();
	self = [super init];
	if (self == nil) {
		return nil;
	}
	_acceleratorService = port;
	if (port != IO_OBJECT_NULL) {
		IOObjectRetain(port);
	}
	/*
	 * The GPU, or the processor where there is none for this engine (hm_open_device()). With neither, no device: nil here
	 * makes Metal skip the service -- its MTLRegisterDevices does so silently, which is why the reason is printed first --
	 * and every process then takes CoreAnimation's software road. The alternative, a device that exists and refuses every
	 * buffer, was measured worse than none: it lets CoreAnimation choose the Metal road and abort on it.
	 */
	_gpu = hm_open_device();
	if (_gpu == NULL) {
		hm_print("no device: %s\n", arcturus_engine_error());
		[self release];
		return nil;
	}
	/* On processor fallback without thermal sensors exposed (non-Qualcomm boards), unlock full SMP worker scaling instead
	 * of double-halving thread count, unless overridden by metal_threads= or ARCTURUS_ENGINE_THREADS. (hacki-oss-distributions) */
	if (arcturus_engine_on_processor(_gpu) && hm_boot_arg("metal_threads=") == NULL && getenv("ARCTURUS_ENGINE_THREADS") == NULL) {
		int32_t therm = 0;
		size_t tsz = sizeof(therm);
		if (sysctlbyname("hw.thermal.hottest", &therm, &tsz, NULL, 0) != 0 || therm <= -2730) {
			long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
			if (ncpu > 2) {
				char opt[32];
				long target = ncpu > 8 ? 8 : ncpu - 1;
				if (target < 2) target = 2;
				snprintf(opt, sizeof(opt), "metal_threads=%ld", target);
				arcturus_engine_processor_threads(opt);
			}
		}
	}
	/* (the window server, once a boot, takes away the stages of other builds of the compiler, in the background: they
	 * can never be found again, and the cache lives in memory with the rest of /private/var.
	 * After the device is open: which stages are this one's depends on who runs them, the GPU or the processor) */
	if (strcmp(getprogname(), "backboardd") == 0) {
		static dispatch_once_t pruned;

		dispatch_once(&pruned, ^{
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				const unsigned gone = arcturus_engine_cache_prune();

				if (gone != 0) {
					hm_print("the stage cache: %u stages of other builds of the compiler taken away\n", gone);
				}
				hm_prewarm_start();
			});
		});
	}
	/* Without this the device inherits _MTLDevice's own name, "Apple GPU": true of the code, false of the hardware.
	 * The chip id is asked of the kernel (arcturus-engine reads it off the GPU's parameters), not written down. */
	const char *driver = arcturus_engine_driver_name(_gpu);
	_name = driver != NULL
	    ? [[NSString alloc] initWithFormat:@"%s (Arcturus Engine 2.0, Vulkan)", driver]
	    : arcturus_engine_on_processor(_gpu)
	    ? [[NSString alloc] initWithString:@"Processor (Arcturus Engine 2.0)"]
	    : [[NSString alloc] initWithFormat:@"Adreno (Arcturus Engine 2.0, chip %#llx)", (unsigned long long)arcturus_engine_gpu_id(_gpu)];
	/* The struct -targetDeviceInfo answers by pointer, filled once here where nobody can have asked yet: the name
	 * with its spaces removed is Apple's own rule for a device that does not answer, and the bytes are copied into
	 * the object because the pointer is handed out for as long as the device lives. */
	snprintf(_targetName, sizeof(_targetName), "%s",
		 [[_name stringByReplacingOccurrencesOfString:@" " withString:@""] UTF8String]);
	_target.target = 0;
	_target.version = 0;
	_target.name = _targetName;
	hm_print("device: %s on IOAcceleratorES service %#x; the compiler is %s; feature profile 1 (Apple1, Apple2 and "
		 "Common1); pipelines.%s is the precompiled pipeline library the framework will look for and not find\n",
		 [_name UTF8String], (unsigned)port,
		 arcturus_engine_has_compiler() ? "in this build" : "NOT in this build (make ios MESA=1): every pipeline will be refused",
		 _targetName);
	hmd_install();
	return self;
}

- (void)dealloc
{
	if (_gpu != NULL) {
		arcturus_engine_close(_gpu);
	}
	if (_acceleratorService != IO_OBJECT_NULL) {
		IOObjectRelease(_acceleratorService);
	}
	[_name release];
	[_architecture release];
	[super dealloc];
}

- (arcturus_engine_device *)darwinDevice { return _gpu; }

/* The profile is what -[_MTLDevice initLimits] switches on: measured on the phone, 0, 1 and 4 to 9 fill the limits
 * table and 2, 3 and 10 to 12 abort inside Apple on _limits.maxColorAttachments > 0. 0 claims only Apple1 and Common1
 * in -supportsFamily:, and that cost SpringBoard its life: MPSDevice::GetMPSDevice asks for Apple8 down to Apple2
 * (1008 .. 1002) and, with none, MPSKernel's init reports "device is not supported" through MTLReportFailure, which
 * aborts -- from the Siri orb SpringBoard builds at startup (seven crashes in a row). 1 claims
 * Apple1, Apple2 and Common1 (measured: the line at the first queue), the least that MPS takes; the render test passes
 * as with 0, and SpringBoard then finishes its startup and stays up. What Apple2 promises beyond
 * Apple1 that is not served -- ASTC, say -- is refused where it is asked for, by name, as everything else is. */
- (NSUInteger)featureProfile
{
	/*
	 * Boot-arg metal_profile=NAME:N gives the process NAME profile N instead (an experiment, one process at a time):
	 * Weather's VFX asks for Apple3 to Apple5 and Metal3 and, told no, never loads its scene -- the sky is a gradient
	 * with no clouds. Which profile serves it, and what it then asks that is not served, is what this measures.
	 */
	static long asked = -2;

	if (asked == -2) {
		const char *name = getprogname(), *at = hm_boot_arg("metal_profile=");

		asked = -1;
		if (name != NULL && at != NULL) {
			size_t length = strlen(name);

			if (strncmp(at, name, length) == 0 && at[length] == ':') {
				asked = strtol(at + length + 1, NULL, 10);
				HM_ONCE("%s is given feature profile %ld (metal_profile=)\n", name, asked);
			}
		}
	}
	return asked >= 0 ? (NSUInteger)asked : 1;
}

/*
 * Argument buffers: the base class answers Tier1 from the profile's limits. What is served here is more than that --
 * a draw or dispatch reads the buffer's words when it is recorded and binds the textures, samplers and buffers they name
 * by gpuResourceID / address (ArcturusArgumentEncoder, arcturus-engine's bindArgumentBuffers) -- and Weather's VFX will
 * not load its scene below Tier2. Boot-arg metal_argbuf=NAME[,NAME...] answers Tier2 to those processes, to see what they then ask.
 */
- (MTLArgumentBuffersTier)argumentBuffersSupport
{
	static int tier2 = -1;

	if (tier2 < 0) {
		const char *name = getprogname(), *at = hm_boot_arg("metal_argbuf=");

		tier2 = name != NULL && at != NULL && hm_listed(at, name);
		if (tier2) {
			HM_ONCE("%s is told argument buffers Tier2 (metal_argbuf=)\n", name);
		}
	}
	return tier2 ? MTLArgumentBuffersTier2 : MTLArgumentBuffersTier1;
}

/* Not measured: nothing has asked the kernel what one allocation may be. It only has to be non-zero for initLimits
 * to accept it; a buffer longer than the kernel gives is refused at -newBufferWithLength:options:, with the reason. */
- (uint64_t)maxBufferLength { return 256ULL << 20; }

/* profile 0's own maxVertexAmplificationCount is 1 */
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count <= 1; }

/* No render target here is rotated: the RB writes rows as they lie, and a turned framebuffer is drawn upright and laid
 * in by the 2D engine (-newTextureWithDescriptor:iosurface:plane:). backboardd does not ask this before it makes one --
 * it set rotation 3 over the display surface with NO answered here as well -- so the answer is the truth for whoever
 * does ask, not what keeps backboardd going. */
- (BOOL)supportsRenderTargetTextureRotation { return NO; }
/* the extended-range formats (550-555): -[CAMetalLayer setPixelFormat:] raises "unsupported extended range format" for
 * them unless the layer's device answers YES (layer_private_check_pixel_format), and ClockKitUI's quad views ask for
 * one on a wide-gamut screen -- the Astronomy wallpaper ended in that exception at every launch, 614 times a boot.
 * Served by the core as BGRA8 or half floats (texture.hpp says how). */
- (BOOL)supportsExtendedXR { return YES; }
- (BOOL)supportsExtendedXR10Formats { return YES; }

/* where a texture over a buffer's bytes may start, and its rows' pitch: what the texture processor takes from memory as
 * it lies (-[ArcturusBuffer newTextureWithDescriptor:offset:bytesPerRow:]). IconRendering lays its textures out by
 * these; the zeros a missing method returned told it any offset would do. */
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format { (void)format; return 64; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format { (void)format; return 64; }

/* The answer that cannot be nil: see the header. A zeroed struct with an empty name is what Metal's own second cache
 * (the one for `functions`) builds for itself, which is the measurement that says this shape is acceptable; the pipeline
 * cache file then fails to open, Metal fills an NSError "Could not open pipeline cache file" and QuartzCore carries on. */
- (const struct MTLTargetDeviceArch *)targetDeviceInfo
{
	if (_target.name == NULL) {
		_target.name = _targetName;   /* an object built with plain -init: the array is zeroed, so it spells "" */
	}
	HM_ONCE("targetDeviceInfo was asked for (pipelines.%s); answered with a real struct because _MTLDevice's own "
		"answer is a NULL its caller dereferences\n", _target.name);
	return &_target;
}

/*
 * iOS 26 and 27 ask this where 16.5 asked -targetDeviceInfo: +[MTLLoader sliceIDForDevice:legacyDriverVersion:
 * airntDriverVersion:] sends -targetDeviceArchitecture and asserts "Target device architecture is nil" on a nil -- the
 * first thing backboardd's CoreAnimation did with a device of ours on iOS 26, 117 ms into its life (measured with the
 * first generation's plug-in, userland/components/metal/src/metal_driver.m, whose answer this is). The answer is Metal's own
 * MTLTargetDeviceArchitecture, of which the loader reads the cpu type and subtype (the slice of a binary archive to
 * take) and the driver version: a cpu type of 0 is no Apple GPU's, so every precompiled slice misses and each pipeline
 * is compiled from its AIR, which is what this driver does anyway.
 */
- (id)targetDeviceArchitecture
{
	if (_architecture == nil) {
		Class arch = NSClassFromString(@"MTLTargetDeviceArchitecture");
		id a = arch != Nil ? [[arch alloc] init] : nil;

		if ([a respondsToSelector:sel_getUid("setCpuType:")]) {
			((void (*)(id, SEL, uint32_t))objc_msgSend)(a, sel_getUid("setCpuType:"), 0);
		}
		if ([a respondsToSelector:sel_getUid("setSubType:")]) {
			((void (*)(id, SEL, uint32_t))objc_msgSend)(a, sel_getUid("setSubType:"), 0);
		}
		if ([a respondsToSelector:sel_getUid("setDriverVersion:")]) {
			((void (*)(id, SEL, uint64_t))objc_msgSend)(a, sel_getUid("setDriverVersion:"), 0);
		}
		_architecture = a;
		hm_print("targetDeviceArchitecture answers %s (cpu type 0: no precompiled slice is this device's)\n",
			 a != nil ? "a MTLTargetDeviceArchitecture" : "NIL: Metal has no such class here");
	}
	return _architecture;
}

- (NSString *)name { return _name != nil ? _name : @"Arcturus Engine (no GPU)"; }

/* A pipeline library (a .pipelinelib directory: pipelines.desc naming each pipeline's functions, formats and state, and
 * one file of compiled pipelines per Apple GPU) is how ActivityRingsUI -- the Fitness widget's rings -- and QuartzCore
 * build their pipelines: -newRenderPipelineStateWithName:... turns pipelines.desc into an ordinary descriptor and hands
 * it to -newRenderPipelineStateWithDescriptor:options:reflection:error:, which this plug-in serves from the functions.
 * Metal's loader will not get that far without a compiled-pipeline file for this GPU, which no library has: it fails
 * with "Could not open pipeline cache file: <path>", the widget gets nil and draws with no pipeline.
 *
 * So the library is opened again from a copy of its directory in this process's temporary directory: pipelines.desc,
 * functions and the .metallib files beside it as symbolic links, and as the missing file an empty cache that Metal's own
 * _MTLPipelineCache writes (readOnly:NO, then -write), so no byte of its format is spelled here. An empty cache answers
 * every lookup with a miss, which is the truth: nothing is precompiled for this GPU. */
- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)error
{
	NSError *first = nil;
	id library = [super newPipelineLibraryWithFilePath:path error:&first];
	NSString *message, *missing, *mirror, *parent;
	NSFileManager *fm = [NSFileManager defaultManager];
	NSRange at;
	Class cacheClass = NSClassFromString(@"_MTLPipelineCache");
	id cache;

	if (library != nil || path == nil) {
		if (error != NULL) *error = first;
		return library;
	}
	message = [first localizedDescription];
	at = message != nil ? [message rangeOfString:@"Could not open pipeline cache file: "] : NSMakeRange(NSNotFound, 0);
	if (at.location == NSNotFound || cacheClass == Nil) {
		/* no pipelines.desc is a directory that is no pipeline library (mediaserverd asks of a .bundle holding a
		 * default.metallib alone): Metal's own answer, as an Apple GPU would get, and nothing this device lacks */
		const BOOL notALibrary = message != nil && [message rangeOfString:@"pipelines.desc"].location != NSNotFound;
		hm_print("%s a pipeline library at %s: %s\n", notALibrary ? "no" : "refused:", [path fileSystemRepresentation],
			 message != nil ? [message UTF8String] : "no reason given");
		if (error != NULL) *error = first;
		return nil;
	}
	missing = [[message substringFromIndex:NSMaxRange(at)] lastPathComponent];
	parent = [path stringByDeletingLastPathComponent];
	mirror = [[NSTemporaryDirectory() stringByAppendingPathComponent:@"darwin-pipelinelib"]
		  stringByAppendingPathComponent:[NSString stringWithFormat:@"%lx", (unsigned long)[path hash]]];
	NSString *frame = [mirror stringByAppendingPathComponent:[parent lastPathComponent]];
	NSString *copy = [frame stringByAppendingPathComponent:[path lastPathComponent]];
	[fm createDirectoryAtPath:copy withIntermediateDirectories:YES attributes:nil error:NULL];
	/* the library's own files, and the libraries its descriptions name, which are found beside it */
	for (NSString *entry in [fm contentsOfDirectoryAtPath:path error:NULL]) {
		if ([entry isEqualToString:@"pipelines.desc"] || [entry isEqualToString:@"functions"]) {
			[fm createSymbolicLinkAtPath:[copy stringByAppendingPathComponent:entry]
				 withDestinationPath:[path stringByAppendingPathComponent:entry] error:NULL];
		}
	}
	for (NSString *entry in [fm contentsOfDirectoryAtPath:parent error:NULL]) {
		if ([[entry pathExtension] isEqualToString:@"metallib"]) {
			[fm createSymbolicLinkAtPath:[frame stringByAppendingPathComponent:entry]
				 withDestinationPath:[parent stringByAppendingPathComponent:entry] error:NULL];
		}
	}
	/* QuartzCore's of this image (the iPhone X's) has no default.metallib beside it; the one made of its own functions
	 * file (darwin: merge_metallib.py, the four uber shaders, one variant each -- hm_bitcode_for() picks the variant a
	 * pipeline needs) stands in for it, from where the image puts it */
	NSString *ours = @HM_IMAGE_ROOT "/share/ca-share/QuartzCore-default.metallib";
	NSString *beside = [frame stringByAppendingPathComponent:@"default.metallib"];
	if ([path rangeOfString:@"QuartzCore.framework"].location != NSNotFound && ![fm fileExistsAtPath:beside] &&
	    [fm fileExistsAtPath:ours]) {
		[fm createSymbolicLinkAtPath:beside withDestinationPath:ours error:NULL];
		hm_print("QuartzCore's pipeline library is given %s as its default.metallib\n", [ours fileSystemRepresentation]);
	}
	NSString *cachePath = [copy stringByAppendingPathComponent:missing];
	if (![fm fileExistsAtPath:cachePath]) {
		cache = ((id (*)(id, SEL, NSString *, BOOL, const struct MTLTargetDeviceArch *))objc_msgSend)(
			[cacheClass alloc], sel_registerName("initWithFilePath:readOnly:deviceInfo:"), cachePath, NO, [self targetDeviceInfo]);
		if (cache != nil && [cache respondsToSelector:sel_registerName("write")]) {
			((void (*)(id, SEL))objc_msgSend)(cache, sel_registerName("write"));
		}
		[cache release];
	}
	NSError *second = nil;
	library = [super newPipelineLibraryWithFilePath:copy error:&second];
	hm_print("a pipeline library at %s had no %s; opened through %s with an empty cache ArcturusEngine wrote: %s\n",
		 [path fileSystemRepresentation], [missing UTF8String], [copy fileSystemRepresentation],
		 library != nil ? "it opened" : (second != nil ? [[second localizedDescription] UTF8String] : "nil, no reason given"));
	if (error != NULL) *error = library != nil ? nil : (second != nil ? second : first);
	return library;
}

- (uint64_t)registryID
{
	uint64_t entry = 0;

	if (_acceleratorService != IO_OBJECT_NULL && IORegistryEntryGetRegistryEntryID(_acceleratorService, &entry) == KERN_SUCCESS) {
		return entry;
	}
	return 0;
}

/* true of this SoC: the GPU reads the same DRAM the processor does, and every buffer here is mapped on both sides */
- (BOOL)hasUnifiedMemory { return YES; }

/* CoreImage sizes its caches by these two (asked in iconservicesagent at its first context): all of the phone's memory
 * is shared with the GPU and none of it is the GPU's alone, as hasUnifiedMemory says. The zeros a missing method gave
 * told it the GPU had no memory at all. */
- (uint64_t)sharedMemorySize
{
	uint64_t bytes = 0;
	size_t size = sizeof(bytes);

	return sysctlbyname("hw.memsize", &bytes, &size, NULL, 0) == 0 ? bytes : 0;
}
- (uint64_t)dedicatedMemorySize { return 0; }

/* the GPU memory this device has allocated and not given back (arcturus-engine counts every buffer it asks the kernel
 * for); Resident Evil 4 sizes what it keeps resident by it */
- (NSUInteger)currentAllocatedSize
{
	return _gpu != NULL ? (NSUInteger)arcturus_engine_device_allocated_bytes(_gpu) : 0;
}

/* 1024 is the A6xx threadgroup limit and the NDRANGE fields' width (arcturus-engine's compute::kMaxLocalThreads); each
 * dimension alone may be that large, the product may not, and the dispatch refuses one that is, by name */
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 1024); }

/* --- command queues --- */

/* Apple's own -newCommandQueue and -newCommandQueueWithMaxCommandBufferCount: build a descriptor and end here. The
 * base class validates the descriptor and refuses nil, so a direct call with nil gets one made for it. The descriptor
 * class is private in iOS 16.5 (the SDK only forward-declares it), so it is taken from the metal by name. */
- (id)newCommandQueueWithDescriptor:(id)descriptor
{
	{
		/* what the profile makes the base class claim, once: the families an MPS or a CoreAnimation decides by (asked at the
		 * first queue, not in init: the base class answers from limits MTLAddDevice has not filled yet there -- a NULL read) */
		static const NSInteger families[] = { 1001, 1002, 1003, 1004, 1005, 1006, 1007, 1008, 1009, 2001, 2002, 3001, 3002, 3003, 5001 };
		char yes[160] = "";

		for (size_t i = 0; i < sizeof(families) / sizeof(families[0]); i++) {
			if ([(id<MTLDevice>)self supportsFamily:(MTLGPUFamily)families[i]]) {
				char one[8];

				snprintf(one, sizeof(one), " %ld", (long)families[i]);
				strlcat(yes, one, sizeof(yes));
			}
		}
		HM_ONCE("feature profile %lu: supportsFamily answers YES for%s; maxColorAttachments-limited features follow it\n",
			(unsigned long)[self featureProfile], yes[0] ? yes : " none");
	}
	id use = descriptor;

	if (use == nil) {
		Class cls = objc_getClass("MTLCommandQueueDescriptor");

		use = cls != Nil ? [[[cls alloc] init] autorelease] : nil;
		if (use == nil) {
			hm_print("refused: a command queue: no MTLCommandQueueDescriptor class in this Metal to build one from\n");
			return nil;
		}
	}
	return [[ArcturusCommandQueue alloc] initWithDarwinDevice:self descriptor:use];
}

- (id)newCommandQueue { return [self newCommandQueueWithDescriptor:nil]; }

- (id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count
{
	Class cls = objc_getClass("MTLCommandQueueDescriptor");
	id descriptor = cls != Nil ? [[[cls alloc] init] autorelease] : nil;

	if (descriptor != nil && [descriptor respondsToSelector:@selector(setMaxCommandBufferCount:)]) {
		((void (*)(id, SEL, NSUInteger))objc_msgSend)(descriptor, @selector(setMaxCommandBufferCount:), count);
	}
	return [self newCommandQueueWithDescriptor:descriptor];
}

/* --- buffers --- */

/* every allocation here is one kind of memory -- shared, write-combined -- and the buffer says so; the options are
 * read for what cannot be given, so that a request for private storage is not silently given something else */
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
	HM_MAIN_TIMED("newBufferWithLength");
	if ((options & MTLResourceStorageModeMask) == MTLResourceStorageModePrivate) {
		HM_ONCE("a buffer was asked for with private storage; every buffer here is shared memory, and that is what "
			"is given (the GPU reads the same pages the processor maps)\n");
	}
	return [[ArcturusBuffer alloc] initWithDarwinDevice:self length:length];
}

- (id)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(MTLResourceOptions)options
{
	HM_MAIN_TIMED("newBufferWithBytes");
	if ((options & MTLResourceStorageModeMask) == MTLResourceStorageModePrivate) {
		HM_ONCE("a buffer was asked for with private storage; every buffer here is shared memory, and that is what "
			"is given (the GPU reads the same pages the processor maps)\n");
	}
	ArcturusBuffer *buffer = [[ArcturusBuffer alloc] initWithDarwinDevice:self length:length zero:NO];

	if (buffer != nil && bytes != NULL && [buffer contents] != NULL) {
		memcpy([buffer contents], bytes, length);
	}
	return buffer;
}

/* The GPU's memory is the kernel's allocation and nothing else: an application's own pages cannot be handed to it as
 * they are. So the bytes are copied into GPU memory as the buffer is made, and the deallocator is kept and called when
 * the buffer goes, as Metal promises. What the copy loses is the sharing: a write by the GPU is not seen in the caller's
 * pages, nor a later write by the caller in the GPU's. QuartzCore's one caller (CA::OGL::MetalContext::
 * copy_image_to_texture) wraps a decoded image to blit it into a texture at once, which loses neither; refusing it had
 * left those textures as whatever memory they were given. */
- (id)newBufferWithBytesNoCopy:(void *)bytes length:(NSUInteger)length options:(MTLResourceOptions)options
		   deallocator:(void (^)(void *, NSUInteger))deallocator
{
	ArcturusBuffer *buffer = [self newBufferWithBytes:bytes length:length options:options];

	HM_ONCE("a no-copy buffer was asked for; its bytes are copied into GPU memory, so neither side sees the other's later "
		"writes\n");
	if (buffer != nil && deallocator != nil) {
		[buffer darwinSetDeallocator:deallocator bytes:bytes length:length];
	}
	return buffer;
}

/* the layout of a texture's bytes as -newTextureWithBytesNoCopy: here reads them (ArcturusTextureLayout says what) */
- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)descriptor isHeapOrBufferBacked:(BOOL)backed
{
	unsigned bw, bh, bytes;

	(void)backed;
	if (descriptor == nil || !arcturus_engine_format_block((unsigned)[descriptor pixelFormat], &bw, &bh, &bytes) ||
	    ([descriptor textureType] != MTLTextureType2D && [descriptor textureType] != MTLTextureType1D) || [descriptor arrayLength] != 1 ||
	    [descriptor depth] != 1) {
		hm_print("refused: a texture layout for pixel format %lu, type %lu: a 1D or 2D texture of a format this device serves\n",
			 (unsigned long)[descriptor pixelFormat], (unsigned long)[descriptor textureType]);
		return nil;
	}
	return [[ArcturusTextureLayout alloc] initWithDescriptor:descriptor blockW:bw blockH:bh bytes:bytes];
}

/* A texture over the caller's bytes (QuartzCore's, for an image it already holds in memory): copied into a texture of
 * the GPU's own, as a no-copy buffer is, with the rows LENGTH / height bytes apart -- the one layout the call can mean
 * without a bytesPerRow of its own. The caller's bytes are handed back to its deallocator when the texture goes. */
- (id)newTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length descriptor:(MTLTextureDescriptor *)descriptor
		   deallocator:(void (^)(void *, NSUInteger))deallocator
{
	ArcturusTexture *texture = [self newTextureWithDescriptor:descriptor];
	NSUInteger height = [descriptor height], width = [descriptor width];
	NSUInteger pitch = height != 0 ? length / height : 0;
	unsigned bw = 1, bh = 1, bytesPer = 0;

	if (texture == nil) {
		return nil;   /* refused by name in -newTextureWithDescriptor: */
	}
	/* a compressed format, or levels: the bytes are in the layout -newTextureLayoutWithDescriptor: described (each level
	 * in turn, rows of blocks packed tight), as ImageIO staged them through it */
	if (arcturus_engine_format_block((unsigned)[descriptor pixelFormat], &bw, &bh, &bytesPer) && (bw > 1 || bh > 1 || [descriptor mipmapLevelCount] > 1)) {
		const NSUInteger levels = MAX([descriptor mipmapLevelCount], (NSUInteger)1);
		NSUInteger offset, row, rows;

		hm_tight_level(width, height, levels, bw, bh, bytesPer, levels, &offset, &row, &rows);
		if (bytes == NULL || length < offset) {
			hm_print("refused: a no-copy %s texture of %lux%lu, %lu levels over %lu bytes: its layout takes %lu\n", bw > 1 ? "compressed" : "mipmapped",
				 (unsigned long)width, (unsigned long)height, (unsigned long)levels, (unsigned long)length, (unsigned long)offset);
			[texture release];
			return nil;
		}
		for (NSUInteger l = 0; l < levels; l++) {
			hm_tight_level(width, height, levels, bw, bh, bytesPer, l, &offset, &row, &rows);
			[(id<MTLTexture>)texture replaceRegion:MTLRegionMake2D(0, 0, MAX(width >> l, (NSUInteger)1), MAX(height >> l, (NSUInteger)1))
						   mipmapLevel:l withBytes:(const uint8_t *)bytes + offset bytesPerRow:row];
		}
		if (deallocator != nil) {
			[texture darwinSetDeallocator:deallocator bytes:bytes length:length];
		}
		return texture;
	}
	if (bytes == NULL || pitch < width * arcturus_engine_texture_bytes_per_pixel([texture darwinTexture])) {
		hm_print("refused: a no-copy texture of %lux%lu over %lu bytes: rows of %lu bytes do not hold the width\n",
			 (unsigned long)width, (unsigned long)height, (unsigned long)length, (unsigned long)pitch);
		[texture release];
		return nil;
	}
	HM_ONCE("a no-copy texture was asked for; its bytes are copied into GPU memory, so neither side sees the other's later writes\n");
	[(id<MTLTexture>)texture replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0 withBytes:bytes bytesPerRow:pitch];
	if (deallocator != nil) {
		[texture darwinSetDeallocator:deallocator bytes:bytes length:length];
	}
	return texture;
}

@end
