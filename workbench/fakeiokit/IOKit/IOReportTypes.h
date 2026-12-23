/* What a driver's reports look like in memory, as far as drivers/iokit/MiniIOReport.cpp reads them: an element is 64 bytes. */
#ifndef FAKE_IOREPORTTYPES_H
#define FAKE_IOREPORTTYPES_H
#include <stdint.h>

#define IOR_VALUES_PER_ELEMENT          4
#define kIOReportInvalidIntValue        INT64_MIN

enum { kIOReportInvalidFormat, kIOReportFormatSimple, kIOReportFormatState, kIOReportFormatHistogram, kIOReportFormatSimpleArray };
enum { kIOReportDisable, kIOReportEnable, kIOReportGetDimensions };     /* configureReport()'s actions */
enum { kIOReportCopyChannelData = 1 };                                  /* updateReport()'s */

typedef struct {
	uint8_t         report_format, reserved;
	uint16_t        categories, nelements;
	int16_t         element_idx;
} IOReportChannelType;

typedef struct {
	uint64_t        channel_id;
	IOReportChannelType channel_type;
} IOReportChannel;

typedef struct {
	uint32_t        nchannels;
	IOReportChannel channels[];
} IOReportChannelList;

typedef struct {
	uint64_t        v[IOR_VALUES_PER_ELEMENT];
} IOReportElementValues;

typedef struct {
	uint64_t        provider_id, channel_id;
	IOReportChannelType channel_type;
	uint64_t        timestamp;
	IOReportElementValues values;
} IOReportElement;
static_assert(sizeof(IOReportElement) == 64, "an element is 64 bytes");
#endif
