/*
 * What the files of the Wi-Fi driver say (bsd/dev/board/net/wifi.h), where it can be read while the phone runs (board/log.h).
 *
 * With wifi=1 what the steps and the driver say is not for the log of an ordinary session: it is kept here, the last of it, and shown only
 * if the radio does not come up. What that log is for is said with darwin_wifi_tell().
 */
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <sys/systm.h>
#include "log.h"
#include "wifi.h"

#define SHOWN_MOST              (24 * 1024)     /* of what was kept, the last so much */

static LCK_GRP_DECLARE(wifi_log_lock_group, "darwin-wifi-log");
static LCK_MTX_DECLARE(kept_lock, &wifi_log_lock_group);
static bool keeping;                    /* a line that need not be seen is kept */
static bool leaving;                    /* on the way back to the loader: no lock is taken, and the kernel's own log is not written */
static char kept[64 * 1024];            /* a ring: */
static uint32_t kept_at;                /* ... where the next character goes */
static bool kept_wrapped;               /* ... and all of it has been written once */

static void
keep(const char *line)
{
	lck_mtx_lock(&kept_lock);
	for (const char *c = line; *c != 0; c++) {
		kept[kept_at] = *c;
		if (++kept_at == sizeof(kept)) {
			kept_at = 0;
			kept_wrapped = true;
		}
	}
	lck_mtx_unlock(&kept_lock);
}

static int __printflike(2, 0)
wifi_line(bool aloud, const char *format, va_list list)
{
	if (keeping && !aloud && !leaving) {
		char line[400];
		const int length = vsnprintf(line, sizeof(line), format, list);

		keep(line);
		return length;
	}
	return darwin_vlog(leaving ? DARWIN_LOG_LOADER : DARWIN_LOG_BOTH, format, list);
}

int
darwin_wifi_say(const char *format, ...)
{
	va_list list;
	int length;

	va_start(list, format);
	length = wifi_line(false, format, list);
	va_end(list);
	return length;
}

int
darwin_wifi_tell(const char *format, ...)
{
	va_list list;
	int length;

	va_start(list, format);
	length = wifi_line(true, format, list);
	va_end(list);
	return length;
}

bool
darwin_wifi_log_kept(void)
{
	return keeping;
}

void
darwin_wifi_log_keep(void)
{
	keeping = true;
}

/* (who says something meanwhile says it into the log: the ring is nobody's to write from here on) */
void
darwin_wifi_log_show_kept(void)
{
	const uint32_t length = kept_wrapped ? sizeof(kept) : kept_at, from = length < SHOWN_MOST ? 0 : length - SHOWN_MOST;
	char piece[201];

	keeping = false;
	lck_mtx_lock(&kept_lock);
	for (uint32_t i = from; i < length; i += sizeof(piece) - 1) {
		const uint32_t n = length - i < sizeof(piece) - 1 ? length - i : sizeof(piece) - 1;

		for (uint32_t k = 0; k < n; k++) {
			piece[k] = kept[(kept_wrapped ? kept_at + i + k : i + k) % sizeof(kept)];
		}
		piece[n] = 0;
		darwin_wifi_tell("%s", piece);
	}
	lck_mtx_unlock(&kept_lock);
}

void
darwin_wifi_log_leave(void)
{
	leaving = true;
}
