/* A driver's counts for IOReport, kept and never asked for: what reads them has a test of its own (ioreport_test.cpp). */
#ifndef FAKE_IOKERNELREPORTERS_H
#define FAKE_IOKERNELREPORTERS_H
#include "../fakeiokit.h"

typedef uint32_t IOReportConfigureAction, IOReportUpdateAction;
#define kIOReportCategoryField          (1 << 8)
#define kIOReportUnitEvents             0
#define IOREPORT_MAKEID(a, b, c, d, e, f, g, h) ((uint64_t) (a) << 56 | (uint64_t) (b) << 48 | (uint64_t) (c) << 40 | \
	(uint64_t) (d) << 32 | (uint64_t) (e) << 24 | (uint64_t) (f) << 16 | (uint64_t) (g) << 8 | (uint64_t) (h))

class IOSimpleReporter : public OSObject
{
public:
	std::map<uint64_t, int64_t> values;

	static IOSimpleReporter * with(IOService *, uint16_t, uint64_t) { return new IOSimpleReporter; }
	IOReturn addChannel(uint64_t id, const char *) { values[id] = 0; return kIOReturnSuccess; }
	IOReturn setValue(uint64_t id, int64_t value) { values[id] = value; return kIOReturnSuccess; }
	IOReturn configureReport(IOReportChannelList *, uint32_t, void *, void *) { return kIOReturnSuccess; }
	IOReturn updateReport(IOReportChannelList *, uint32_t, void *, void *) { return kIOReturnSuccess; }
};
class IOReportLegend
{
public:
	static IOReturn addReporterLegend(IOService *, IOSimpleReporter *, const char *, const char *) { return kIOReturnSuccess; }
};
#endif
