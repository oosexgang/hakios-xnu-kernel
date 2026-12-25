/*
 * Diagnostics: the time line of a frame, a line an event.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/* boot-arg metal_fps=timeline (a diagnostic): each command buffer of the first 400 after the 30th second, as when it was
 * made, committed and completed (ms of this process's clock) and what the GPU spent on it -- where a frame's time goes
 * between the client, the driver and the GPU */
BOOL
hm_timeline_on(void)
{
	static int on = -1;

	if (on < 0) {
		on = hm_boot_arg_set("metal_fps=timeline");
	}
	return on != 0;
}

/* whether a texture made is still said: the first 200 are. CoreAnimation makes a hundred a second for its passes, and in the
 * megabyte that is kept of a run's log they left no room for the buffers. */
BOOL
hm_timeline_texture(void)
{
	static unsigned said;

	return hm_timeline_on() && __atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 200;
}

void
hm_timeline(double created, double committed, double completed, double gpu)
{
	static unsigned printed;
	static double first;

	if (first == 0) first = hm_now();
	if (!hm_timeline_on() || created - first < 30.0 || printed >= 400) return;
	printed++;
	hm_print("timeline: made %.1f committed %.1f done %.1f gpu %.2f\n", created * 1e3, committed * 1e3, completed * 1e3, gpu * 1e3);
}
