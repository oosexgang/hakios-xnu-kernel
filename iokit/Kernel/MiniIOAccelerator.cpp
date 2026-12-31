/*
 * The graphics accelerator's service (IOAcceleratorES, "sgx"), which CoreAnimation waits for before it looks for a GPU, and which
 * with boot-arg metal=1 names the GPU driver's Metal plug-in to every process that asks Metal for a device.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/board/drivers.h>
#include <sys/board/loader.h>

#include "MiniDrivers.h"
#if DARWIN_GSI
#include <IOKit/IOUserClient.h>
#include "../../osfmk/gsi/gsi_gpu.h"
#endif

/* darwin: once user space owns the console the kernel's IOLog reaches no log we can read: say it in the loader's */
#define IOLog(...) darwin_tl(__VA_ARGS__)

/*
 * The graphics accelerator. There is none, but CoreAnimation waits half a minute for a
 * service of this class to appear before it looks for a GPU at all (once per process). An
 * accelerator without the properties that name its Metal and OpenGL ES drivers is passed
 * over by both, which leaves CoreAnimation with its software renderer, as before.
 *
 * With boot-arg metal=1 the service names our Metal plug-in from the start: MetalPluginName
 * "DarwinMetal", MetalPluginClassName "DarwinMetalDevice" (gpu/metal/plugin/, installed as
 * /System/Library/Extensions/DarwinMetal.bundle), and a program that asks Metal for a device gets
 * ours -- CoreAnimation in backboardd among them, which then draws the screen with the GPU. A user
 * process may also remove the two, or put them back as they were (setProperties below): removing
 * them is the way back to the software renderer without a reboot. Without metal=1 (the default)
 * nothing changes: CoreAnimation keeps its software renderer, as in the RAM-only release. See
 * doc/graphics/metal-glass.md.
 */

#if DARWIN_GSI
/*
 * the GSI: the GPU is darwin-gpud's (osfmk/gsi/gsi_gpu.h), reims-vgpu's graphics device over the phone's Vulkan driver,
 * and the plug-in reims-vgpu's (RgfxMetalDevice), whose calls on this service's user clients go to gpud (GsiGpu.cpp).
 * It is where the system image looks for ours, /System/Library/Extensions/DarwinMetal.bundle (a link into the small
 * image, /darwin/lib), which the GSI's small image has in its place (gsi/image/mkroot.sh). With metal=1, and only
 * where the launcher started gpud.
 */
#undef kAcceleratorPluginClassName       /* (MiniDrivers.h's: the phone's own) */
#define kAcceleratorPluginClassName    "RgfxMetalDevice"
/*
 * ... or, where gpud's GPU is the phone's Adreno through kgsl (bsd/dev/gsi/gsi_kgsl.c: DarwinGPU then serves it, as on
 * a phone of Darwin's own), GPU driver's plug-in: in the same bundle of the small image, one bundle within the
 * other (gsi/image/mkroot.sh), the system image having that one link alone. Metal's path of this name is
 * /System/Library/Extensions/DarwinMetal.bundle/Gpu.bundle.
 */
#define kAcceleratorGpuName       "DarwinMetal.bundle/Gpu"
#define kAcceleratorGpuClassName  "GpuDevice"
static bool gAcceleratorGpu;               /* so: darwin_gsi_kgsl_start() said the GPU is kgsl's */
/*
 * ... or, where gpud's GPU is the phone's Mali through kbase (bsd/dev/gsi/gsi_mali.c: DarwinMali then serves it),
 * GPU driver's plug-in over its Mali backend (gpu/mali, gpu-mali.sh): the
 * same plug-in's code over the other backend, one more bundle within the same one (mkroot.sh GPU_MALI=). Its
 * class has the Adreno's name, and only one of the two is ever loaded.
 */
#define kAcceleratorMaliName           "DarwinMetal.bundle/GpuMali"
static bool gAcceleratorMali;                   /* so: darwin_gsi_mali_start() said the GPU is kbase's */
extern "C" uint64_t gsi_gpu_region_size(void);  /* osfmk/gsi/gsi_gpu.c */
static bool gAcceleratorVulkan;                 /* gpud's GPU is the phone's Vulkan driver, for the GPU driver */
static bool gAcceleratorGLES;                   /* gpud's GPU is the phone's OpenGL ES: no Metal (gsi_gles.h) */
extern "C" void darwin_gsi_gpu_init(void);
extern "C" bool darwin_gsi_kgsl_start(void);    /* bsd/dev/gsi/gsi_kgsl.c */
extern "C" bool darwin_gsi_mali_start(void);    /* bsd/dev/gsi/gsi_mali.c */
extern "C" void GsiMaliStart(void);             /* GsiMali.cpp */
IOReturn GsiGpuNewUserClient(IOService * provider, task_t owningTask, void * securityID, UInt32 type,
    OSDictionary * properties, IOUserClient ** handler);
#endif

static bool gAcceleratorTakesProperties;        /* boot-arg metal=1 */

#if DARWIN_GSI
/* boot-args gpu_plugin= and gpu_class=: the GPU's plug-in under other names, in an image made with them; empty: ours */
static char gPluginName[64], gPluginClass[64];
#endif

/* the two the service names, and the only ones it takes (setProperties) */
static const char *
acceleratorPluginName(void)
{
#if DARWIN_GSI
	if ((gAcceleratorGpu || gAcceleratorVulkan || gAcceleratorMali) && gPluginName[0] != '\0') {
		return gPluginName;
	}
	return gAcceleratorGpu || gAcceleratorVulkan ? kAcceleratorGpuName : gAcceleratorMali ? kAcceleratorMaliName : kAcceleratorPluginName;
#else
	return kAcceleratorPluginName;
#endif
}

static const char *
acceleratorPluginClassName(void)
{
#if DARWIN_GSI
	if ((gAcceleratorGpu || gAcceleratorVulkan || gAcceleratorMali) && gPluginClass[0] != '\0') {
		return gPluginClass;
	}
	return gAcceleratorGpu || gAcceleratorVulkan || gAcceleratorMali ? kAcceleratorGpuClassName : kAcceleratorPluginClassName;
#else
	return kAcceleratorPluginClassName;
#endif
}

class IOAcceleratorES : public IOService
{
	OSDeclareDefaultStructors(IOAcceleratorES);

public:
	virtual IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;
#if DARWIN_GSI
	virtual IOReturn newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
	    IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
#endif
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

#if DARWIN_GSI
IOReturn
IOAcceleratorES::newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
    IOUserClient ** handler)
{
	IOReturn r;

	if (gAcceleratorGpu || gAcceleratorMali) {
		/* (GPU driver's plug-in opens DarwinGPU or DarwinMali, not this; nothing of gpud's is here) */
		return IOService::newUserClient(owningTask, securityID, type, properties, handler);
	}
	r = GsiGpuNewUserClient(this, owningTask, securityID, type, properties, handler);
	return r == kIOReturnUnsupported ? IOService::newUserClient(owningTask, securityID, type, properties, handler) : r;
}
#endif

/*
 * Switch Metal's own device discovery on, from user space: IORegistryEntrySetCFProperties() with
 * MetalPluginName and MetalPluginClassName. Metal reads the first (getMetalPluginClassForService,
 * 0x181a39ba4), builds "/System/Library/Extensions/" + it + ".bundle", opens that with NSBundle
 * and takes the class the second names; with the first missing it returns nil before it even
 * reads the second, and that single `cbz` is where the chain breaks on this port today.
 *
 * This method is the only thing that was in the way. IORegistryEntry::setProperties is
 * "return kIOReturnUnsupported" (IORegistryEntry.cpp) and IOService does not override it; the
 * MAC check in front of the call has no policy to ask, because this kernel registers no iokit
 * hook (bsd/kern/kern_minimac.c); and this service carries no property whitelist.
 *
 * Why it is gated on a boot-arg, which is a measured risk and not caution in general
 * (docs/metal.md 10.14): the conditions Metal puts on a device object are asserts, not soft
 * refusals (10.2-10.3). A process that asks Metal and is handed a half-made device does not
 * degrade to another renderer -- it aborts ("Assertion failed: ([self
 * conformsToProtocol:@protocol(MTLDeviceSPI)])", "failed assertion _limits.maxColorAttachments
 * > 0"), and an aborting daemon is restarted by launchd, which is a loop. Published instead at
 * registerService() time, the properties would exist before launchd, backboardd and SpringBoard
 * are born, so each of the three would take the Metal road on its first call, with nobody left
 * to read the log. Behind a boot-arg, a machine that has them is a machine booted on purpose to
 * have them, and the first such boot is meant to be RC=rc.darwin, where launchd is never born.
 *
 * An empty string removes a property rather than setting it. That is the way out of the loop
 * above without a reboot: the properties live only in the registry, so processes started after
 * they are gone go back to the software road.
 *
 * Everything else is refused, and refused whole, before anything is set: every process on the
 * machine can reach this method and the only thing it exists for is this one switch. That goes for
 * the values too: each property is either our plug-in's own name (kAcceleratorPluginName,
 * kAcceleratorPluginClassName) or empty. Metal makes a path of the first, so any other string
 * -- "../../../tmp/x", say -- would have every process that asks Metal for a device afterwards
 * load a bundle of the sender's choosing; compared whole with our name, no "/" or ".." gets by.
 */
IOReturn
IOAcceleratorES::setProperties(OSObject * properties)
{
	OSDictionary * dict = OSDynamicCast(OSDictionary, properties);
	OSCollectionIterator * keys;
	OSObject * next;
	char who[32] = "?";

	if (!gAcceleratorTakesProperties) {
		static unsigned said;

		if (said++ < 4) {
			proc_selfname(who, sizeof(who));
			IOLog("IOAcceleratorES: %s asks to set properties on it; boot-arg metal=1 was not given\n", who);
		}
		return kIOReturnUnsupported;
	}
	if (dict == NULL || dict->getCount() == 0) {
		return kIOReturnBadArgument;
	}
	keys = OSCollectionIterator::withCollection(dict);
	if (keys == NULL) {
		return kIOReturnNoMemory;
	}
	proc_selfname(who, sizeof(who));
	while ((next = keys->getNextObject()) != NULL) {
		const OSSymbol * key = OSDynamicCast(OSSymbol, next);

		if (key == NULL || (!key->isEqualTo(kAcceleratorPluginNameKey) &&
		    !key->isEqualTo(kAcceleratorPluginClassNameKey))) {
			IOLog("IOAcceleratorES: refusing what %s sent: only " kAcceleratorPluginNameKey " and "
			    kAcceleratorPluginClassNameKey " are taken here\n", who);
			keys->release();
			return kIOReturnUnsupported;
		}
		OSString * value = OSDynamicCast(OSString, dict->getObject(key));

		if (value == NULL) {
			IOLog("IOAcceleratorES: refusing \"%s\" from %s: Gpu reads it as a CFString\n",
			    key->getCStringNoCopy(), who);
			keys->release();
			return kIOReturnBadArgument;
		}
		if (value->getLength() != 0 && !value->isEqualTo(key->isEqualTo(kAcceleratorPluginNameKey) ?
		    acceleratorPluginName() : acceleratorPluginClassName())) {
			IOLog("IOAcceleratorES: refusing %s from %s: it is \"%s\" or nothing\n", key->getCStringNoCopy(), who,
			    key->isEqualTo(kAcceleratorPluginNameKey) ? acceleratorPluginName() : acceleratorPluginClassName());
			keys->release();
			return kIOReturnBadArgument;
		}
	}
	keys->reset();
	while ((next = keys->getNextObject()) != NULL) {
		const OSSymbol * key = OSDynamicCast(OSSymbol, next);
		OSString * value = OSDynamicCast(OSString, dict->getObject(key));

		if (value->getLength() == 0) {
			removeProperty(key);
			IOLog("IOAcceleratorES: %s removed by %s\n", key->getCStringNoCopy(), who);
		} else if (setProperty(key, value)) {
			IOLog("IOAcceleratorES: %s = %s, set by %s\n", key->getCStringNoCopy(),
			    value->getCStringNoCopy(), who);
		} else {
			IOLog("IOAcceleratorES: %s could not be set\n", key->getCStringNoCopy());
			keys->release();
			return kIOReturnNoMemory;
		}
	}
	keys->release();
	return kIOReturnSuccess;
}

void
MiniIOAcceleratorStart(IOService * provider)
{
	IOAcceleratorES * accelerator = OSTypeAlloc(IOAcceleratorES);
	uint32_t metal = 0;
	bool hasMetal = PE_parse_boot_argn("metal", &metal, sizeof(metal)) && metal != 0;

	/* metal_cpu=1: with metal=1, the phone's processor draws whatever the GPU is; metal_cpu=0: it never does; not given: the GPU
	 * draws where the engine drives it and the processor on every other phone (slower than a GPU).
	 * The plug-in reads it for itself and decides; here it is for who looks at the service. */
	uint32_t onProcessor = 2;
	const char * renderer;

	if (!PE_parse_boot_argn("metal_cpu", &onProcessor, sizeof(onProcessor))) {
		onProcessor = 2;
	}
	renderer = onProcessor == 1 ? "processor" : onProcessor == 0 ? "GPU" : "GPU or processor";
	gAcceleratorTakesProperties = hasMetal;
#if DARWIN_GSI
	PE_parse_boot_arg_str("gpu_plugin", gPluginName, sizeof(gPluginName));
	PE_parse_boot_arg_str("gpu_class", gPluginClass, sizeof(gPluginClass));
	darwin_gsi_gpu_init();  /* (this may come before bsd_init()'s drivers) */
	if (gAcceleratorTakesProperties && gsi_gpu_region_size() == 0) {
		IOLog("IOAcceleratorES: metal=%u, but the launcher started no GPU (darwin-gpud): no Metal\n", metal);
		gAcceleratorTakesProperties = false;
	}
	gAcceleratorGpu = gAcceleratorTakesProperties && darwin_gsi_kgsl_start();
	/*
	 * gpud's GPU the phone's Mali through kbase (bsd/dev/gsi/gsi_mali.c): taken (and tested, gsi_mali_test=1), DarwinMali
	 * served, and with metal= the GPU driver's plug-in over its Mali backend named to Metal. What that
	 * backend does not draw yet it leaves out by name (gpu_cb_skip_refused), as Metal's own driver runs a
	 * frame whatever is wrong in it.
	 */
	if (gsi_gpu_region_size() != 0 && gsi_gpu_kind() == GSI_GPU_KIND_KBASE && darwin_gsi_mali_start()) {
		GsiMaliStart();                 /* (DarwinMali: the plug-in's, and that of programs that draw on it themselves) */
		gAcceleratorMali = gAcceleratorTakesProperties;
	}
	/*
	 * gpud's GPU the phone's OpenGL ES (osfmk/gsi/gsi_gles.h): Metal has no plug-in, whatever metal= says; the
	 * window server's libdarwin.dylib sees DarwinGLES and puts libdarwin-gl.dylib behind EAGLContext, and
	 * CoreAnimation draws with its OpenGL ES renderer, whose calls go to gpud on this service's clients
	 * (GsiGpu.cpp).
	 */
	gAcceleratorGLES = gsi_gpu_region_size() != 0 && gsi_gpu_kind() == GSI_GPU_KIND_GLES;
	if (gAcceleratorGLES) {
		if (gAcceleratorTakesProperties) {
			IOLog("IOAcceleratorES: metal=%u, but gpud's GPU is the phone's OpenGL ES: no Metal\n",
			    metal);
		}
		gAcceleratorTakesProperties = false;
		gAcceleratorGpu = false;
	}
	/* gpud's GPU the phone's Vulkan driver: the plug-in finds it by itself, on this service (GSI_GPU_VULKAN_CLIENT) */
	gAcceleratorVulkan = gAcceleratorTakesProperties && gsi_gpu_kind() == GSI_GPU_KIND_VULKAN;
	renderer = gAcceleratorVulkan ? "Vulkan" : gAcceleratorGpu ? "Adreno through kgsl" : gAcceleratorMali ? "Mali through kbase" : gAcceleratorGLES ?
	    "Android's OpenGL ES" : gAcceleratorTakesProperties ? "Vulkan through reims-vgpu" : "processor";
#endif
	if (accelerator != NULL && accelerator->init() && accelerator->attach(provider)) {
		accelerator->setName("sgx");
		accelerator->setProperty("GpuVersion", "2.0-gpu");
		accelerator->setProperty("GpuRenderer", renderer);
#if DARWIN_GSI
		if (gAcceleratorGLES) {
			accelerator->setProperty("DarwinGLES", "darwin-gpud");
			IOLog("IOAcceleratorES: the phone's OpenGL ES through darwin-gpud, for CoreAnimation's renderer of it\n");
		}
#endif
		/* (before registerService: whoever finds the service finds it with them) */
		if (gAcceleratorTakesProperties) {
			accelerator->setProperty(kAcceleratorPluginNameKey, acceleratorPluginName());
			accelerator->setProperty(kAcceleratorPluginClassNameKey, acceleratorPluginClassName());
			/* the first line to look for in the log of such a boot */
			IOLog("Gpu: metal=%u: Metal's plug-in is %s (%s, %s); "
			    "user space may remove or restore " kAcceleratorPluginNameKey " and " kAcceleratorPluginClassNameKey "\n",
			    metal, acceleratorPluginName(), acceleratorPluginClassName(), renderer);
		}
		accelerator->registerService();
	}
	OSSafeReleaseNULL(accelerator);
}
