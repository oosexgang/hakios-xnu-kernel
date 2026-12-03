/*
 * GenericARMPE: a minimal platform expert for non-Apple ARMv8 boards.
 *
 * On Apple hardware the platform expert comes from a closed kext
 * (AppleARMPlatform). Without one, IOKit falls through to IOPanicPlatform
 * ("Unable to find driver for this platform"). This class is the least that
 * lets IOKit start on a board described by a loader-built device tree:
 * it publishes the device-tree nodes as nubs and names the machine.
 */
extern "C" {
#include <pexpert/pexpert.h>

#include <pexpert/arm64/board_config.h>
#include <kern/cpu_number.h>        /* boot_cpu_id: the boot processor's number (arm_init()) */
}
#include <machine/machine_routines.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOCPU.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/pwr_mgt/IOPMPrivate.h>

#include "MiniDrivers.h"
#include "build_date.h"

extern "C" {
kern_return_t processor_exit(processor_t processor);

/* osfmk/arm64/psci_smp.c and gic_v3_irq.c */
void psci_smp_init(void);
kern_return_t psci_smp_start_cpu(int cpu);
void psci_smp_cpu_running(void);
void psci_smp_cpu_off(void) __dead2;
void psci_smp_cpu_sleep(void) __dead2;
void psci_smp_sleep_boot_cpu(void) __dead2;
void ml_cpu_init_completed(void);
/* the scheduler knows every processor (ml_cpu_init_completed()): the system may sleep (iokit/Kernel/IOPMrootDomain.cpp) */
bool hakios_cpus_ready;
extern uint64_t psci_sleep_wake_at;
void gic_v3_irq_signal(uint32_t phys_id);
uint64_t ml_get_hwclock(void);
void loader_log_line(const char *line);        /* osfmk/arm64/loader_return.c: the log the loader keeps whole */

/* the kernel's version string, with the date it was built (libkern/version.h, which the build makes from a template) */
extern const char version[];
}

static void cpusReady(thread_call_param_t, thread_call_param_t);
static long hwSeconds(void);
static void scheduledWake(void);
static void registerWakeSettings(void);

/*
 * GenericARMCPU: registers a device-tree CPU node with the kernel. The closed
 * AppleARMCPU driver does this on Apple hardware; without it the kernel waits
 * forever for the CPU count (ml_wait_max_cpus) and never calls
 * cpu_machine_init() on the boot processor.
 *
 * The other processors are started through the firmware (PSCI CPU_ON, see
 * osfmk/arm64/psci_smp.c) and signalled with interrupts of the GIC
 * (osfmk/arm64/gic_v3_irq.c). How many there are is the device tree's and the
 * boot-arg cpus=N's to say (ml_parse_cpu_topology()); with one, nothing of
 * that is used.
 */
class GenericARMCPU : public IOCPU
{
	OSDeclareDefaultStructors(GenericARMCPU);

	uint32_t physID;        /* the device tree's "reg": the low affinity fields of the core's MPIDR */

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual void initCPU(bool boot) APPLE_KEXT_OVERRIDE;
	virtual void quiesceCPU(void) APPLE_KEXT_OVERRIDE;
	virtual kern_return_t startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr) APPLE_KEXT_OVERRIDE;
	virtual void haltCPU(void) APPLE_KEXT_OVERRIDE;
	virtual void signalCPU(IOCPU * target) APPLE_KEXT_OVERRIDE;
	virtual const OSSymbol * getCPUName(void) APPLE_KEXT_OVERRIDE;

	static int cpuNumberOfNub(IOService * nub);
};

OSDefineMetaClassAndStructors(GenericARMCPU, IOCPU);

/* The kernel's number for the processor of a /cpus node, -1 if it is not to be used (boot-arg cpus=N). */
int
GenericARMCPU::cpuNumberOfNub(IOService * nub)
{
	OSData * reg = OSDynamicCast(OSData, nub->getProperty("reg"));

	if (nub->getProperty("state") == NULL || reg == NULL || reg->getLength() < sizeof(uint32_t)) {
		return -1;
	}
	return ml_get_cpu_number(*(const uint32_t *)reg->getBytesNoCopy());
}

/*
 * Registers the processor, and that starts it: ml_processor_register() boots every processor it registers when there is
 * no AppleARMSMP (processor_boot(): the boot processor's initCPU() here, the others through startCPU()).
 */
bool
GenericARMCPU::start(IOService * provider)
{
	ml_processor_info_t info;
	perfmon_interrupt_handler_func pmi_handler = NULL;
	int cpu = cpuNumberOfNub(provider);

	if (cpu < 0 || !IOCPU::start(provider)) {
		return false;
	}
	const ml_topology_cpu_t * topology = &ml_get_topology_info()->cpus[cpu];

	physID = topology->phys_id;
	setCPUNumber((UInt32)cpu);

	bzero(&info, sizeof(info));
	info.cpu_id = (cpu_id_t)this;
	info.log_id = getCPUNumber();
	info.phys_id = physID;
	info.cluster_id = topology->cluster_id;
	info.cluster_type = topology->cluster_type;
	/*
	 * Before it is registered: registering starts it, and it says it runs (initCPU()) before ml_processor_register()
	 * returns -- set after, this took that back, and IOKit believed no processor ran: IOCPUSleepKernel() would have left
	 * them all running into the system's sleep, and the scheduler was never told they were up (cpusReady()).
	 */
	setCPUState(kIOCPUStateUninitalized);
	if (ml_processor_register(&info, &machProcessor, &ipi_handler, &pmi_handler) != KERN_SUCCESS) {
		IOLog("GenericARMCPU: ml_processor_register failed\n");
		return false;
	}
	registerService();
	IOLog("GenericARMCPU: cpu %u (phys id 0x%x) registered\n", (unsigned)getCPUNumber(), physID);
	return true;
}

/* On the processor itself, with its interrupts off, when it joins (or rejoins) the scheduler. */
void
GenericARMCPU::initCPU(bool boot)
{
	/* The interrupt controller and timer were set up in arm_init / arm_init_cpu (pe_init_fiq). */
	setCPUState(kIOCPUStateRunning);
	if (ml_get_cpu_count() > 1) {
		psci_smp_cpu_running();
		/*
		 * A processor takes no signals until it has handled an interrupt for one
		 * (cpu_signal_handler() lifts SIGPdisabled), and until then it does not go to
		 * sleep when idle either: send it its first.
		 */
		gic_v3_irq_signal(physID);
	}
}

/*
 * On the processor itself, at the end of processor_exit() (cpu_sleep()): it is to stop, for good or until the system
 * wakes. The boot processor comes here only when the system sleeps (IOCPUSleepKernel(), the last processor to go): it
 * sleeps in osfmk/arm64/psci_smp.c and goes from there the way Apple's take on waking (arm_init_cpu()).
 */
void
GenericARMCPU::quiesceCPU(void)
{
	if (getCPUNumber() != (UInt32)boot_cpu_id) {
		setCPUState(kIOCPUStateStopped);
		psci_smp_cpu_sleep();
	}
	scheduledWake();
	psci_smp_sleep_boot_cpu();
}

kern_return_t
GenericARMCPU::startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr)
{
	return psci_smp_start_cpu((int)getCPUNumber());
}

void
GenericARMCPU::haltCPU(void)
{
	char line[100];

	/* (IOCPUSleepKernel(), for each processor before processor_sleep(): the loader's log has where a sleep got to) */
	snprintf(line, sizeof(line), "hakios: sleep: cpu %u to go%s\n", (unsigned)getCPUNumber(),
	    getCPUNumber() == (UInt32)boot_cpu_id ? ", the boot processor, last" : "");
	loader_log_line(line);
	if (getCPUNumber() != (UInt32)boot_cpu_id) {
		processor_exit(machProcessor);
	}
}

void
GenericARMCPU::signalCPU(IOCPU * target)
{
	gic_v3_irq_signal(((GenericARMCPU *)target)->physID);
}

const OSSymbol *
GenericARMCPU::getCPUName(void)
{
	char name[32];
	snprintf(name, sizeof(name), "Primary%u", (unsigned)getCPUNumber());
	return OSSymbol::withCString(name);
}

class GenericARMPE : public IODTPlatformExpert
{
	OSDeclareDefaultStructors(GenericARMPE);

public:
	virtual IOService * probe(IOService * provider, SInt32 * score) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual const char * deleteList(void) APPLE_KEXT_OVERRIDE;
	virtual const char * excludeList(void) APPLE_KEXT_OVERRIDE;
	virtual bool getMachineName(char * name, int maxLength) APPLE_KEXT_OVERRIDE;
	virtual long getGMTTimeOfDay(void) APPLE_KEXT_OVERRIDE;
	virtual void setGMTTimeOfDay(long secs) APPLE_KEXT_OVERRIDE;
};

#define super IODTPlatformExpert

OSDefineMetaClassAndStructors(GenericARMPE, IODTPlatformExpert);

IOService *
GenericARMPE::probe(IOService * provider, SInt32 * score)
{
	/*
	 * IODTPlatformExpert::probe() wants an IONameMatch against the root
	 * node; this expert is the only one built in, so it takes any board.
	 */
	if (!IOPlatformExpert::probe(provider, score)) {
		return NULL;
	}
	return this;
}

/*
 * Every processor of the topology up: the scheduler is told so (ml_cpu_init_completed(), which AppleARMSMP calls once its
 * processors are registered and booted). Only then does the Edge scheduler build its policy between the clusters
 * (sched_edge_cpu_init_completed(): threads spill from the performance cores to the efficiency ones, weighted, never
 * back; realtime ones stay in their own kind of cluster), and the scheduler take charge of the cores' power -- without
 * which it refuses the system's sleep (panic "Attempting to sleep before all CPUS are registered" in
 * IOCPUSleepKernel()). It waits for every processor of the topology to finish starting and panics for one that does
 * not: so it is told only once each of them says it runs (initCPU()), looked at again every second for a minute, and
 * until then the system does not sleep (hakios_cpus_ready, iokit/Kernel/IOPMrootDomain.cpp).
 */
static GenericARMCPU * gCPUs[MAX_CPUS];

static void
cpusReady(thread_call_param_t, thread_call_param_t)
{
	static thread_call_t again;
	static unsigned int looks;
	unsigned int running = 0, topology = ml_get_topology_info()->max_cpu_id + 1;
	char states[MAX_CPUS + 1] = { };

	for (unsigned int number = 0; number < MAX_CPUS && number < topology; number++) {
		UInt32 state = gCPUs[number] != NULL ? gCPUs[number]->getCPUState() : kIOCPUStateUnregistered;

		states[number] = "-usR"[state < kIOCPUStateCount ? state : 0];
		running += state == kIOCPUStateRunning;
	}
	char line[200];

	looks++;
	if (running == topology) {
		ml_cpu_init_completed();
		hakios_cpus_ready = true;
		snprintf(line, sizeof(line), "GenericARMPE: all %u processors are running (%s): the scheduler is told\n", topology,
		    states);
		loader_log_line(line);
		return;
	}
	if (looks == 1 || looks == 60) {
		snprintf(line, sizeof(line), "GenericARMPE: %u of %u processors are running (%s: R running, s stopped, u not yet, "
		    "- none)%s\n", running, topology, states,
		    looks == 60 ? ": given up, the system does not sleep" : ": looked at again each second");
		loader_log_line(line);
	}
	if (looks < 60) {
		uint64_t deadline;

		if (again == NULL) {
			again = thread_call_allocate(cpusReady, NULL);
		}
		clock_interval_to_deadline(1, NSEC_PER_SEC, &deadline);
		thread_call_enter_delayed(again, deadline);
	}
}

bool
GenericARMPE::start(IOService * provider)
{
	if (!super::start(provider)) {
		return false;
	}
	IOLog("GenericARMPE: platform \"%s\"\n", provider->getName());
	/*
	 * The time of day is this platform expert's (getGMTTimeOfDay(): the loader's boot epoch), not an
	 * RTC driver's: say so, or bsd_init's IOKitInitializeTime() waits 30 seconds for an "IORTC" that
	 * never comes before it reads the calendar from here all the same.
	 */
	publishResource("IORTC", this);

	/*
	 * super::start() published the /cpus children as nubs. Attach a CPU driver to each
	 * one the kernel has a number for and register it, which starts it; then the count
	 * is settled.
	 */
	GenericARMCPU * cpus[MAX_CPUS] = { };
	unsigned int count = 0;
	OSIterator * iter = getChildIterator(gIOServicePlane);
	if (iter != NULL) {
		OSObject * obj;
		while ((obj = iter->getNextObject()) != NULL) {
			IOService * nub = OSDynamicCast(IOService, obj);
			int number = nub ? GenericARMCPU::cpuNumberOfNub(nub) : -1;

			if (number < 0 || number >= MAX_CPUS || cpus[number] != NULL) {
				continue;
			}
			GenericARMCPU * cpu = new GenericARMCPU;
			if (cpu != NULL && cpu->init() && cpu->attach(nub)) {
				if (cpu->start(nub)) {
					cpus[number] = cpu;     /* kept: the kernel has its address as the cpu's id */
					count++;
					continue;
				}
				cpu->detach(nub);
			}
			if (cpu != NULL) {
				cpu->release();
			}
		}
		iter->release();
	}
	if (boot_cpu_id >= 0 && boot_cpu_id < MAX_CPUS && cpus[boot_cpu_id] != NULL) {
		/* Unblocks everything that waits for the CPU count to be known. */
		ml_set_max_cpus(count);
		memcpy(gCPUs, cpus, sizeof(gCPUs));
		cpusReady(NULL, NULL);
	} else {
		/*
		 * The boot core's own node gave no CPU (no state or reg, or its start refused): nothing would ever say how many
		 * there are, and whatever waits in ml_wait_max_cpus() would wait for good, without a word. Said, and the count
		 * set all the same (the boot core runs whatever this says: it is the one running this).
		 */
		IOLog("GenericARMPE: THE BOOT PROCESSOR (%d) HAS NO CPU OBJECT: %u others made, none started\n", boot_cpu_id,
		    count);
		ml_set_max_cpus(count ? count : 1);
	}

	/* BSD looks the platform expert up by class (IOSecureBSDRoot). */
	registerService();
	/*
	 * The clock is this platform expert (getGMTTimeOfDay below). IOKitInitializeTime waits up to 30 s for a
	 * resource "IORTC", which a real-time clock's driver publishes, before it sets the calendar: without it
	 * every boot of xnu-12377 stood still for those 30 s at "bsd_init: calling IOKitInitializeTime".
	 */
	publishResource("IORTC", this);

	/*
	 * Boot-arg iokit_busy=S: S seconds after this, the services that are still busy -- matching, starting or
	 * waiting -- with their busy count, and the registry root's. iOS's configd makes the network's default
	 * configuration only once the registry is quiet (its InterfaceNamer waits up to 300 s otherwise); this
	 * says what keeps it from being so. (printf: on the console, which the loader keeps whole, where the
	 * kernel's message buffer has lost its first minutes by the end of a run.)
	 */
	uint32_t busy_after = 0;
	if (PE_parse_boot_argn("iokit_busy", &busy_after, sizeof(busy_after)) && busy_after != 0) {
		static thread_call_t busy_call;
		uint64_t deadline;

		busy_call = thread_call_allocate([](thread_call_param_t, thread_call_param_t) {
			IORegistryIterator * iter = IORegistryIterator::iterateOver(gIOServicePlane, kIORegistryIterateRecursively);
			IOService * root = IOService::getServiceRoot();
			unsigned busy = 0;

			printf("iokit_busy: the registry root is %s (busy %u)\n", root && root->getBusyState() ? "BUSY" : "quiet",
			    root ? root->getBusyState() : 0);
			while (iter != NULL) {
				OSObject * obj;
				while ((obj = iter->getNextObject()) != NULL) {
					IOService * service = OSDynamicCast(IOService, obj);
					if (service != NULL && service->getBusyState() != 0) {
						printf("iokit_busy: %s (class %s) busy %u, %s\n", service->getName(), service->getMetaClass()->getClassName(),
						    service->getBusyState(), service->isInactive() ? "inactive" : "active");
						busy++;
					}
				}
				if (iter->isValid()) {
					break;
				}
				iter->reset();
			}
			OSSafeReleaseNULL(iter);
			printf("iokit_busy: %u busy services\n", busy);
		}, NULL);
		clock_interval_to_deadline(busy_after, NSEC_PER_SEC, &deadline);
		thread_call_enter_delayed(busy_call, deadline);
	}

	/* Stand-ins for the closed graphics drivers that the Darwin window server talks to. */
	MiniIOSurfaceStart(this);
	MiniIOMobileFramebufferStart(this);
	MiniAppleKeyStoreStart();
	MiniIONetworkStackStart();
	MiniFairPlayStart();
	MiniIOHIDResourceStart();
	MiniIOReportStart();
	registerWakeSettings();
	return true;
}

/*
 * The time of day. There is no driver for a real-time clock here; whoever started the kernel
 * says what time it was then -- the boot-arg epoch= (seconds since 1970, put there by the
 * host scripts) or, failing that, the property boot-epoch of /chosen (the loader, from the
 * firmware's clock) -- and the counter of the generic timer counts from there. Without either, or
 * with one earlier than this kernel was built, the calendar starts at the build (build_date.h): a
 * time we know to have passed, where 1970 has every daemon catch up on fifty-six years once the
 * network says the date. Process 1 may raise it further from what the volumes last wrote. The
 * counter, not mach_absolute_time(): that stops while the system sleeps, and on waking the kernel
 * learns how long it slept from this clock (clock_wakeup_calendar()).
 */
static long gBootEpoch;         /* the calendar time at which the counter read zero */
static bool gBootEpochKnown;

/* The counter in seconds (it goes on while the system sleeps), in the kernel's timebase. */
static long
hwSeconds(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(ml_get_hwclock(), &ns);
	return (long) (ns / NSEC_PER_SEC);
}

static void
findBootEpoch(void)
{
	uint64_t epoch = 0;
	long earliest;
	const char * from = "epoch=";

	if (gBootEpochKnown) {
		return;
	}
	gBootEpochKnown = true;
	earliest = build_date_floor(version);
	if (!PE_parse_boot_argn("epoch", &epoch, sizeof(epoch)) || epoch == 0) {
		IORegistryEntry * chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
		OSData * data = chosen ? OSDynamicCast(OSData, chosen->getProperty("boot-epoch")) : NULL;

		from = "the loader's boot-epoch";
		if (data != NULL && data->getLength() == sizeof(epoch)) {
			memcpy(&epoch, data->getBytesNoCopy(), sizeof(epoch));
		}
		OSSafeReleaseNULL(chosen);
	}
	if (epoch < (uint64_t) earliest) {
		if (epoch == 0) {
			printf("GenericARMPE: no time given: the calendar starts at %ld, this kernel's build\n", earliest);
		} else {
			printf("GenericARMPE: %s (%llu) is before this kernel's build: the calendar starts at %ld instead\n", from,
			    (unsigned long long) epoch, earliest);
		}
		epoch = (uint64_t) earliest;
	}
	gBootEpoch = (long) epoch - hwSeconds();
}

long
GenericARMPE::getGMTTimeOfDay(void)
{
	findBootEpoch();
	if (gBootEpoch == 0) {
		return 0;
	}
	return gBootEpoch + hwSeconds();
}

void
GenericARMPE::setGMTTimeOfDay(long secs)
{
	gBootEpoch = secs - hwSeconds();
	gBootEpochKnown = true;
}

/*
 * Wakes asked for while the system sleeps: the alarms and powerd's maintenance, which on an iPhone the real-time
 * clock's driver takes (the same settings of the power management's root domain): a date for each kind, and the
 * debug wake so many seconds after sleeping. The earliest of them, at the time of day above, is given to the sleeping
 * processor as an interval (osfmk/arm64/psci_smp.c) when the system goes to sleep: quiesceCPU().
 */
enum { kWakeCalendar, kWakeMaintenance, kWakeSleepService, kWakeKinds };
static long gWakeUTC[kWakeKinds];       /* seconds since 1970; 0: none */
static long gWakeRelative;              /* seconds after sleeping; 0: none */

/* An IOPMCalendarStruct (UTC) in seconds since 1970; 0 for one without a year (a wake taken back). */
static long
calendarSeconds(const IOPMCalendarStruct * c)
{
	long y = (long) c->year, m = c->month, d = c->day;

	if (c->year == 0 || m < 1 || m > 12 || d < 1 || d > 31) {
		return 0;
	}
	/* days from 1970-01-01 to that date (the proleptic Gregorian calendar, Howard Hinnant's days_from_civil) */
	y -= m <= 2;
	long era = (y >= 0 ? y : y - 399) / 400;
	long yoe = y - era * 400;
	long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	long days = era * 146097 + doe - 719468;

	return days * 86400 + c->hour * 3600 + c->minute * 60 + c->second;
}

static IOReturn
wakeSetting(OSObject * target, const OSSymbol * type, OSObject * value, uintptr_t refcon)
{
	OSData * data = OSDynamicCast(OSData, value);
	OSNumber * number = OSDynamicCast(OSNumber, value);
	long secs = 0;

	if (data != NULL && data->getLength() == sizeof(IOPMCalendarStruct)) {
		secs = calendarSeconds((const IOPMCalendarStruct *) data->getBytesNoCopy());
	}
	if (refcon < kWakeKinds) {
		gWakeUTC[refcon] = secs;
	} else if (number != NULL) {
		gWakeRelative = (long) number->unsigned32BitValue();
	}
	findBootEpoch();
	IOLog("GenericARMPE: a wake asked for: %s, %ld s from now\n", type->getCStringNoCopy(),
	    refcon < kWakeKinds ? (secs != 0 ? secs - (gBootEpoch + hwSeconds()) : 0) : gWakeRelative);
	return kIOReturnSuccess;
}

static void
registerWakeSettings(void)
{
	static const char * const names[kWakeKinds + 1] = {
		kIOPMSettingAutoWakeCalendarKey, kIOPMSettingMaintenanceWakeCalendarKey, kIOPMSettingSleepServiceWakeCalendarKey,
		kIOPMSettingDebugWakeRelativeKey,
	};
	IOPMrootDomain * root = IOService::getPMRootDomain();
	OSObject * handle = NULL;

	if (root == NULL) {
		IOLog("GenericARMPE: no power management root: wakes asked for are not kept\n");
		return;
	}
	for (uintptr_t i = 0; i <= kWakeKinds; i++) {
		const OSSymbol * one[2] = { OSSymbol::withCString(names[i]), NULL };

		if (root->registerPMSettingController(one, wakeSetting, NULL, i, &handle) != kIOReturnSuccess) {
			IOLog("GenericARMPE: %s cannot be taken\n", names[i]);
		}
		/* (the handle is kept for the system's life: nothing here gives the settings back) */
		one[0]->release();
	}
}

/* At the system's sleep, on the boot processor alone: the earliest wake asked for, as mach_absolute_time(). */
static void
scheduledWake(void)
{
	long now = gBootEpoch + hwSeconds(), earliest = 0;
	uint64_t interval;

	for (int i = 0; i < kWakeKinds; i++) {
		if (gWakeUTC[i] != 0 && (earliest == 0 || gWakeUTC[i] < earliest)) {
			earliest = gWakeUTC[i];
		}
	}
	if (gWakeRelative != 0 && (earliest == 0 || now + gWakeRelative < earliest)) {
		earliest = now + gWakeRelative;
	}
	if (earliest == 0) {
		psci_sleep_wake_at = 0;
		return;
	}
	nanoseconds_to_absolutetime((uint64_t) (earliest > now ? earliest - now : 0) * NSEC_PER_SEC, &interval);
	psci_sleep_wake_at = mach_absolute_time() + interval;
}

/* Device-tree nodes to drop entirely. */
const char *
GenericARMPE::deleteList(void)
{
	return "('packages', 'psuedo-usb', 'psuedo-hid', 'multiboot', 'rtas')";
}

/* Top-level nodes that describe boot state rather than devices: no nubs for these. */
const char *
GenericARMPE::excludeList(void)
{
	return "('chosen', 'memory', 'options', 'aliases', 'defaults', 'pram', 'cpus')";
}

/*
 * hw.machine. On Apple's devices it is the product type ("iPhone10,3"), from the device tree's
 * "model", and Darwin decides from it what kind of device it is on: with anything it does not know
 * MobileGestalt settles for an iPod touch.
 */
bool
GenericARMPE::getMachineName(char * name, int maxLength)
{
	uint32_t real = 1;

	/*
	 * hw.machine is the model the loader put into the device tree, "iPhone10,3". It has to
	 * begin with "iPhone": CoreFoundation picks the device-specific variants of resources
	 * (Something~iphone.plist, Key~iphone in an Info.plist) by this string, and for a name it
	 * does not know it picks none at all -- Control Center, for one, then lays its modules out
	 * without their sizes. (boot-arg machine_name=0: the plain "arm64" this used to be.)
	 */
	PE_parse_boot_argn("machine_name", &real, sizeof(real));
	if (!real || !IODTPlatformExpert::getMachineName(name, maxLength) || name[0] == 0) {
		strlcpy(name, "arm64", maxLength);
	}
	return true;
}
