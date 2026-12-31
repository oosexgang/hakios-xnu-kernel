/*
 * Diagnostics: metal_fps=1, a process's frames every two seconds and where their time went.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

BOOL
hm_touch_lat_on(void)
{
	static int on = -1;

	if (on < 0) {
		on = hm_boot_arg_set("touch_lat=1");
	}
	return on != 0;
}
struct hm_fps hm_fps = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, {{0, 0, 0, 0, 0, 0}}, 0, "", {{"", 0, 0}}, NO, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, {0}, {0}, 0, {0}, {{0, 0, 0, 0}} };

/* metal_fps=draws: each draw of a sysmem pass timed alone, by program (only sysmem passes are: without metal_gmem=1) */
BOOL
hm_fps_draws(void)
{
	static int on = -1;

	if (on < 0) {
		/* (or metal_fps=timeline,draws: both, a pass's draws listed under its buffer's timeline -- xl keeps one
		 * metal_fps= of a line) */
		on = hm_boot_arg_set("metal_fps=draws") || hm_boot_arg_set("metal_fps=timeline,draws");
	}
	return on != 0;
}

/* boot-arg metal_gmem_draws=N: GMEM for a pass whose like had at least N draws in the frame before
 * (arcturus_engine_cb_set_gmem_min_draws), sysmem for the rest; 56 when not given, 0 turns it off. SpringBoard's tour: its
 * heavy passes in GMEM 14 ms where 80 draws took 12 to 32 in sysmem, 18 where 141 took 19 to 23, the light ones left
 * in sysmem, the GPU's whole time the same (4.48 s against 4.43). */
unsigned
hm_gmem_draws(void)
{
	static int draws = -1;

	if (draws < 0) {
		char val[64] = "";

		draws = 32;
		if (hm_boot_arg_value("metal_gmem_draws=", val, sizeof(val))) {
			draws = atoi(val);
		}
	}
	return (unsigned)draws;
}

BOOL
hm_fps_on(void)
{
	static int on = -1;

	if (on < 0) {
		on = hm_boot_arg_set("metal_fps");
	}
	return on != 0;
}

/* one buffer done (GPU seconds, commit-to-completion seconds, what it held) or one frame presented (present set) */
void
hm_fps_note(BOOL present, double gpu, double latency, arcturus_engine_cb *cb)
{
	const double now = hm_now();

	if (!hm_fps_on()) {
		return;
	}
	pthread_mutex_lock(&hm_fps.lock);
	if (hm_fps.since == 0) {
		hm_fps.since = now;
	}
	if (present) {
		hm_fps.presents++;
	} else {
		hm_fps.buffers++;
		hm_fps.gpu += gpu;
		hm_fps.latency += latency;
		hm_fps.latencyMax = MAX(hm_fps.latencyMax, latency);
		if (cb != NULL) {
			unsigned passes = 0, draws = 0, dispatches = 0, copies = 0, clears = 0;

			arcturus_engine_cb_counts(cb, &passes, &draws, &dispatches, &copies, &clears);
			hm_fps.passes += passes + copies + clears + dispatches;
			hm_fps.draws += draws;
			hm_fps.dispatches += dispatches;
			hm_fps.copies += copies + clears;
			{
				unsigned gp = 0, tl = 0;

				arcturus_engine_cb_gmem_counts(cb, &gp, &tl);
				hm_fps.gmemPasses += gp;
				hm_fps.tiles += tl;
				hm_fps.binnedPasses += arcturus_engine_cb_binned_passes(cb);
				if (arcturus_engine_cb_gmem_refusal(cb)[0] != 0) {
					strlcpy(hm_fps.gmemWhy, arcturus_engine_cb_gmem_refusal(cb), sizeof(hm_fps.gmemWhy));
				}
			}
			/* (diagnostic, metal_fps=passes) every pass of one command buffer in 200 that took the GPU 4 ms or more: what a
			 * frame in motion is made of, pass by pass */
			{
				static int passesOn = -1;
				static unsigned seen;
				if (passesOn < 0) {
					passesOn = hm_boot_arg_set("metal_fps=passes");
				}
				int n = passesOn ? arcturus_engine_cb_pass_time(cb, 0, NULL, NULL, NULL, NULL, NULL) : 0;
				double total = 0, us;
				unsigned kind, width, height, draws;
				for (int i = 0; i < n; i++) {
					arcturus_engine_cb_pass_time(cb, (unsigned)i, &kind, &width, &height, &draws, &us);
					total += us;
				}
				if (n > 0 && total >= 4000 && seen++ % 200 == 0) {
					hm_print("passes: %d passes, %.2f ms on the GPU\n", n, total / 1e3);
					for (int i = 0; i < n; i++) {
						arcturus_engine_cb_pass_time(cb, (unsigned)i, &kind, &width, &height, &draws, &us);
						unsigned attached = 0, touched = 0, fetches = 0, barriers = 0;
						arcturus_engine_cb_pass_attachments(cb, (unsigned)i, &attached, &touched);
						arcturus_engine_cb_pass_fetches(cb, (unsigned)i, &fetches, &barriers);
						hm_print("passes:   %2d kind %u %ux%u draws %u (%u fetching, %u barriers) tiles %d attached %#x touched %#x %.3f ms\n", i,
							 kind, width, height, draws, fetches, barriers, arcturus_engine_cb_pass_tiles(cb, (unsigned)i), attached, touched,
							 us / 1e3);
					}
				}
			}
			/* the draws of the slowest pass over 20 ms, once a period: what a heavy frame is made of */
			/* (and with metal_fps=timeline every pass of a few draws over 8 ms, 15 of them: a few draws that cost so much
			 * are a shader's doing, not the pass's) */
			static unsigned fewShown;
			if (hm_fps_draws() && (!hm_fps.heavyShown || hm_timeline_on())) {
				unsigned slow = 0, kind, width, height, draws, slowDraws = 0;
				double slowUs = 0, us;
				int n = arcturus_engine_cb_pass_time(cb, 0, NULL, NULL, NULL, NULL, NULL);

				for (int i = 0; i < n; i++) {
					arcturus_engine_cb_pass_time(cb, (unsigned)i, &kind, &width, &height, &draws, &us);
					if (us > slowUs) slowUs = us, slow = (unsigned)i, slowDraws = draws;
				}
				const BOOL few = hm_timeline_on() && slowUs > 8000 && slowDraws <= 20 && fewShown < 15;
				fewShown += few ? 1 : 0;
				/* (metal_fps=draws,mainpass: the draws of a pass of 40 draws or more over 4 ms, 6 of them -- a frame in
				 * motion's full-screen pass, which is under the 20 ms a heavy pass is shown from; the draws listed need
				 * metal_fps=draws, and xl keeps one metal_fps= of a line, so both in the one value) */
				static int mainOn = -1;
				static unsigned mainShown;
				if (mainOn < 0) {
					mainOn = hm_boot_arg_set("metal_fps=mainpass") || hm_boot_arg_set("metal_fps=draws,mainpass");
				}
				const BOOL main = mainOn && slowUs > 4000 && slowDraws >= 40 && mainShown < 6;
				mainShown += main ? 1 : 0;
				/* (boot-arg metal_heavy_ms=N: a heavy pass from N ms, not 20) */
				static double heavyUs = -1;
				if (heavyUs < 0) {
					char val[64] = "";

					heavyUs = 20000;
					if (hm_boot_arg_value("metal_heavy_ms=", val, sizeof(val))) {
						heavyUs = atoi(val) * 1000.0;
					}
				}
				if ((slowUs > heavyUs && !hm_fps.heavyShown) || few || main) {
					hm_fps.heavyShown = YES;
					hm_print("fps: ... a heavy pass, %.1f ms%s%s; its draws:\n", slowUs / 1e3,
						 arcturus_engine_cb_pass_sysmem_why(cb, slow)[0] != 0 ? ", in sysmem: " : "", arcturus_engine_cb_pass_sysmem_why(cb, slow));
					for (unsigned i = 0;; i++) {
						const char *name = NULL;
						unsigned pass, area[4];
						double dus = 0;

						if (arcturus_engine_cb_draw_place(cb, i, &pass, area) <= (int)i || arcturus_engine_cb_draw_time(cb, i, &name, &dus) <= (int)i) {
							break;
						}
						if (pass == slow) {
							hm_print("fps: ...   %s %.0f us over %ux%u at (%u,%u)\n", name, dus, area[2] - area[0] + 1, area[3] - area[1] + 1, area[0], area[1]);
						}
					}
				}
			}
			/* (metal_fps=draws: the draws of a sysmem pass of 4 draws or fewer over 0.5 ms, 24 such passes -- one draw that
			 * costs a millisecond is its shader's doing or its size's) */
			static unsigned lightShown;
			if (hm_fps_draws() && lightShown < 24) {
				const int n = arcturus_engine_cb_pass_time(cb, 0, NULL, NULL, NULL, NULL, NULL);
				for (int p = 0; p < n && lightShown < 24; p++) {
					unsigned kind, width, height, draws;
					double us;

					arcturus_engine_cb_pass_time(cb, (unsigned)p, &kind, &width, &height, &draws, &us);
					if (draws == 0 || draws > 4 || us < 500 || arcturus_engine_cb_pass_tiles(cb, (unsigned)p) > 0) continue;
					lightShown++;
					hm_print("fps: ... a light pass %d of %u draws, %ux%u, %.2f ms; its draws:\n", p, draws, width, height, us / 1e3);
					for (unsigned i = 0;; i++) {
						const char *name = NULL;
						unsigned pass, area[4];
						double dus = 0;

						if (arcturus_engine_cb_draw_place(cb, i, &pass, area) <= (int)i || arcturus_engine_cb_draw_time(cb, i, &name, &dus) <= (int)i) {
							break;
						}
						if (pass == (unsigned)p) {
							hm_print("fps: ...   %s %.0f us over %ux%u at (%u,%u)\n", name, dus, area[2] - area[0] + 1, area[3] - area[1] + 1,
								 area[0], area[1]);
						}
					}
				}
			}
			for (unsigned i = 0; hm_fps_draws(); i++) {
				const char *name = NULL;
				double us = 0;
				int k;

				if (arcturus_engine_cb_draw_time(cb, i, &name, &us) <= (int)i || name == NULL) {
					break;
				}
				for (k = 0; k < 48 && hm_fps.programs[k].name[0] != 0 && strcmp(hm_fps.programs[k].name, name) != 0; k++) {
				}
				if (k == 48) {
					continue;
				}
				if (hm_fps.programs[k].name[0] == 0) {
					strlcpy(hm_fps.programs[k].name, name, sizeof(hm_fps.programs[k].name));
				}
				hm_fps.programs[k].count++;
				hm_fps.programs[k].us += us;
			}
			/* metal_fps=timeline: a heavy buffer's every pass, the first 80 such buffers (metal_timeline_from=SECONDS: from
			 * so long after the first buffer timed, past the lock screen's say; metal_timeline_from=file: while a file says so) */
			static unsigned heavyListed, heavySeen, listMost = 80, listEvery = 1;
			static double listFrom = -1, listOver = 0.015, lastLook = -1;
			static BOOL byFile, fileThere;
			if (listFrom < 0) {
				char val[64] = "";

				listFrom = hm_now();
				if (hm_boot_arg_value("metal_timeline_from=", val, sizeof(val))) {
					/* (metal_timeline_from=file: while /private/var/tmp/darwin-timeline is there, looked for every
					 * quarter second -- a tour's script says when, whatever the boot took) */
					byFile = strncmp(val, "file", 4) == 0;
					listFrom += byFile ? 0 : atoi(val);
				}
				/* (metal_timeline_ms=N: a buffer is heavy from N ms of commit to completion, not 15; metal_timeline_n=N: N
				 * buffers listed, not 80; metal_timeline_every=N: one of N such, for a longer stretch in the same log) */
				if (hm_boot_arg_value("metal_timeline_ms=", val, sizeof(val))) listOver = atoi(val) / 1e3;
				if (hm_boot_arg_value("metal_timeline_n=", val, sizeof(val))) listMost = (unsigned)atoi(val);
				if (hm_boot_arg_value("metal_timeline_every=", val, sizeof(val))) listEvery = (unsigned)MAX(atoi(val), 1);
			}
			if (byFile && hm_now() - lastLook >= 0.25) {
				lastLook = hm_now();
				fileThere = access("/private/var/tmp/darwin-timeline", F_OK) == 0;
			}
			const BOOL listAll = gpu > listOver && heavyListed < listMost && hm_timeline_on() && (byFile ? fileThere : hm_now() >= listFrom) &&
					     heavySeen++ % listEvery == 0;
			NSMutableString *all = listAll ? [NSMutableString string] : nil;

			heavyListed += listAll ? 1 : 0;
			for (unsigned i = 0;; i++) {
				unsigned kind, width, height, draws;
				double us;

				if (arcturus_engine_cb_pass_time(cb, i, &kind, &width, &height, &draws, &us) <= (int)i) {
					/* (in pieces of 8 passes: the console cuts a line at 1023 bytes, and a buffer of CoreAnimation's
					 * has 37 passes) */
					if (all != nil) {
						NSArray *each = [all componentsSeparatedByString:@"|"];
						static unsigned listed;
						listed++;
						for (NSUInteger k = 1; k < [each count]; k += 8) {
							NSRange r = NSMakeRange(k, MIN((NSUInteger)8, [each count] - k));
							/* (done at US: the microseconds of mach_absolute_time the tl: lines use, as their M's done) */
							hm_print("timeline: buffer %u of %.1f ms on the GPU, done at %.0f, %lu passes, from %lu:%s\n", listed, gpu * 1e3,
								 hm_now() * 1e6, (unsigned long)[each count] - 1, (unsigned long)k - 1,
								 [[[each subarrayWithRange:r] componentsJoinedByString:@""] UTF8String]);
						}
						/* (with metal_fps=draws as well: every draw of a buffer of 20 passes or more -- an application
						 * opening or closing -- by pass, the first 12 such: a sysmem pass's draws timed, a GMEM pass's
						 * listed with 0) */
						static unsigned drawsListed;
						if (hm_fps_draws() && [each count] - 1 >= 20 && drawsListed < 12) {
							drawsListed++;
							for (unsigned d = 0;; d++) {
								const char *name = NULL;
								unsigned pass, area[4];
								double dus = 0;

								if (arcturus_engine_cb_draw_time(cb, d, &name, &dus) <= (int)d || arcturus_engine_cb_draw_place(cb, d, &pass, area) <= (int)d) {
									break;
								}
								hm_print("timeline: buffer %u pass %u: %.0f us over %ux%u: %.200s\n", listed, pass, dus,
									 area[2] - area[0] + 1, area[3] - area[1] + 1, name);
							}
						}
					}
					break;
				}
				if (all != nil) {
					unsigned attached = 0, touched = 0;
					arcturus_engine_cb_pass_attachments(cb, i, &attached, &touched);

					if (arcturus_engine_cb_pass_reader(cb, i)[0] != 0) {
						/* (which draw of the pass reads a later attachment, once each: that keeps its bin) */
						static NSMutableSet *said;
						NSString *who = [NSString stringWithFormat:@"%ux%u: attachment %s", width, height, arcturus_engine_cb_pass_reader(cb, i)];

						if (said == nil) said = [[NSMutableSet alloc] init];
						if ([said count] < 64 && ![said containsObject:who]) {
							[said addObject:who];
							hm_print("timeline: a pass of %s\n", [who UTF8String]);
						}
					}
					[all appendFormat:@"| [%u %ux%u %ud%@ %.2f]", kind, width, height, draws,
							  arcturus_engine_cb_pass_tiles(cb, i) > 0 ? [NSString stringWithFormat:@" %dt %#x/%#x",
														      arcturus_engine_cb_pass_tiles(cb, i), attached, touched] : @"",
							  us / 1e3];
				}
				hm_fps.passUs += us;
				for (int k = 0; k < 4; k++) {
					if (us > hm_fps.slowest[k].us) {
						memmove(&hm_fps.slowest[k + 1], &hm_fps.slowest[k], (size_t)(3 - k) * sizeof(hm_fps.slowest[0]));
						hm_fps.slowest[k].kind = kind;
						hm_fps.slowest[k].width = width;
						hm_fps.slowest[k].height = height;
						hm_fps.slowest[k].draws = draws;
						hm_fps.slowest[k].tiles = (unsigned)MAX(arcturus_engine_cb_pass_tiles(cb, i), 0);
						strlcpy(hm_fps.slowest[k].why, arcturus_engine_cb_pass_sysmem_why(cb, i), sizeof(hm_fps.slowest[k].why));
						hm_fps.slowest[k].us = us;
						break;
					}
				}
			}
		}
	}
	if (now - hm_fps.since >= 2.0) {
		const double span = now - hm_fps.since;

		const double per = hm_fps.buffers ? (double)hm_fps.buffers : 1.0;

		hm_print("fps: %.1f frames/s over %.1f s (%u presented, %u command buffers); GPU busy %.0f ms (%.0f%%), -commit on the "
			 "caller's thread %.0f ms, commit to completion %.1f ms on average, %.1f at most; a buffer holds %.1f passes "
			 "(each with its flush and wait for idle), %.1f draws, %.1f dispatches, %.1f copies or clears; %.1f passes in GMEM "
			 "(%.1f tiles, %.1f of the passes binned)\n",
			 hm_fps.presents / span, span, hm_fps.presents, hm_fps.buffers, hm_fps.gpu * 1e3, 100.0 * hm_fps.gpu / span,
			 hm_fps.commit * 1e3, hm_fps.buffers ? hm_fps.latency * 1e3 / hm_fps.buffers : 0.0, hm_fps.latencyMax * 1e3,
			 hm_fps.passes / per, hm_fps.draws / per, hm_fps.dispatches / per, hm_fps.copies / per, hm_fps.gmemPasses / per,
			 hm_fps.tiles / per, hm_fps.binnedPasses / per);
		if (hm_fps.gapsOnTime + hm_fps.gapsLate + hm_fps.gapsStall != 0) {
			hm_print("fps: ... gaps between commits while something moves: %u on time (20 ms at most), %u a frame late (to 50 ms), "
				 "%u stalls (past 50); a buffer made to committed %.1f ms on average, %.1f at most; %u held for an event; "
				 "%u waits for completion, %.0f ms in them; %u draw calls, %.0f us of ours each (%.0f of them the core's)\n",
				 hm_fps.gapsOnTime, hm_fps.gapsLate, hm_fps.gapsStall, hm_fps.encode * 1e3 / per, hm_fps.encodeMax * 1e3, hm_fps.held,
				 hm_fps.waits, hm_fps.waited * 1e3, hm_fps.drawCalls, hm_fps.drawCalls ? hm_fps.drawCpu * 1e6 / hm_fps.drawCalls : 0.0,
				 hm_fps.drawCalls ? hm_fps.coreCpu * 1e6 / hm_fps.drawCalls : 0.0);
		}
		if (hm_sampling()) hm_sample_report();
		if (hm_timeline_on() && hm_fps.sampledBytes[0] + hm_fps.sampledBytes[1] + hm_fps.sampledBytes[2] + hm_fps.sampledBytes[3] + hm_fps.sampledBytes[4] +
		    hm_fps.sampledBytes[5] > 0) {
			hm_print("fps: ... textures bound to draws (MB, by their size): surfaces %.0f, shared %.0f, over buffers %.0f, private %.0f, memoryless %.0f, "
				 "compressed %.0f\n",
				 hm_fps.sampledBytes[0] / 1e6, hm_fps.sampledBytes[1] / 1e6, hm_fps.sampledBytes[2] / 1e6, hm_fps.sampledBytes[3] / 1e6,
				 hm_fps.sampledBytes[4] / 1e6, hm_fps.sampledBytes[5] / 1e6);
			memset(hm_fps.sampledBytes, 0, sizeof(hm_fps.sampledBytes));
			for (unsigned k = 0; k < 16 && hm_fps.bySize[k].bytes != 0; k++) {
				hm_print("fps: ... sampled: %ux%u origin %u: %.0f MB\n", hm_fps.bySize[k].w, hm_fps.bySize[k].h, hm_fps.bySize[k].origin,
					 hm_fps.bySize[k].bytes / 1e6);
			}
			memset(hm_fps.bySize, 0, sizeof(hm_fps.bySize));
		}
		{
			unsigned made, reused;
			unsigned long long bytes;

			arcturus_engine_buffer_counts(&made, &reused, &bytes);
			{
				unsigned jobs = 0;
				unsigned long long us = 0;
				const unsigned threads = arcturus_engine_processor_load(&jobs, &us);

				if (jobs != 0) {
					hm_print("fps: ... the processor drew %u command buffers in %llu ms, %.1f ms each, with %u threads\n", jobs,
						 us / 1000, (double)us / 1000.0 / jobs, threads);
					hm_print_power();
					{
						static char text[4096];

						arcturus_engine_processor_programs(text, sizeof(text));
						if (text[0] != 0) {
							for (char *at = text, *next; at != NULL && *at != 0; at = next) {
								next = strstr(at, "; ");
								if (next != NULL) {
									*next = 0, next += 2;
								}
								hm_print("fps: ... by program: %s\n", at);
							}
						}
					}
				}
			}
			hm_print("fps: ... buffers: %u made (%llu KB), %u taken again from the pool; memoryless textures: %u new, %u over kept memory, "
				 "%u given up and kept, %u freed\n", made, bytes >> 10, reused, hm_memoryless_stat.made, hm_memoryless_stat.again,
				 hm_memoryless_stat.kept, hm_memoryless_stat.freed);
			memset(&hm_memoryless_stat, 0, sizeof(hm_memoryless_stat));
			if (hm_paths_stat.cut + hm_paths_stat.left + hm_paths_stat.asIs + hm_paths_stat.fills != 0) {
				hm_print("fps: ... paths: %u path_blit/path_clear cut to %u rectangles, %u left out, %u as they came; the whole mask marked "
					 "%u times (the last by %s)\n", hm_paths_stat.cut, hm_paths_stat.rects, hm_paths_stat.left, hm_paths_stat.asIs,
					 hm_paths_stat.fills, hm_paths_stat.fillBy[0] ? hm_paths_stat.fillBy : "-");
				memset(&hm_paths_stat, 0, sizeof(hm_paths_stat));
			}
		}
		if (hm_fps.drawCalls != 0) {
			char by[200] = "";
			size_t at = 0;

			for (unsigned c = 0; c < 8; c++) {
				if (hm_fps.drawsOn[c] != 0 && at < sizeof(by)) {
					at += (size_t)snprintf(by + at, sizeof(by) - at, " cpu%u %u at %.0f us", c, hm_fps.drawsOn[c], hm_fps.drawUsOn[c] / hm_fps.drawsOn[c]);
				}
			}
			hm_print("fps: ... draw calls by processor:%s (TPIDR_EL0 %#llx)\n", by, (unsigned long long)hm_fps.lastTpidr);
			memset(hm_fps.drawsOn, 0, sizeof(hm_fps.drawsOn));
			memset(hm_fps.drawUsOn, 0, sizeof(hm_fps.drawUsOn));
		}
		if (hm_fps.slowest[0].us > 0) {
			static const char *const kinds[] = {"draw", "copy", "clear", "dispatch"};
			char line[1024];
			size_t n = 0;

			for (int k = 0; k < 4 && hm_fps.slowest[k].us > 0 && n < sizeof(line) - 1; k++) {
				char tiles[128] = "";

				if (hm_fps.slowest[k].tiles != 0) {
					snprintf(tiles, sizeof(tiles), " in %u tiles", hm_fps.slowest[k].tiles);
				} else if (hm_fps.slowest[k].kind == 0 && hm_fps.slowest[k].why[0] != 0) {
					/* (why it stayed in sysmem: SpringBoard's "home" pass, 1127x2438 and 33 draws, did with no reason seen) */
					snprintf(tiles, sizeof(tiles), " in sysmem (%s)", hm_fps.slowest[k].why);
				}
				n += (size_t)snprintf(line + n, sizeof(line) - n, "%s %s %ux%u%s%u%s %.2f ms", k ? ";" : "",
						      kinds[hm_fps.slowest[k].kind & 3], hm_fps.slowest[k].width, hm_fps.slowest[k].height,
						      hm_fps.slowest[k].kind == 0 ? " draws " : " ", hm_fps.slowest[k].kind == 0 ? hm_fps.slowest[k].draws : 0,
						      tiles, hm_fps.slowest[k].us / 1e3);
				n = MIN(n, sizeof(line) - 1);   /* (snprintf says what it would have written: never past the line) */
			}
			hm_print("fps: ... passes timed by the GPU: %.0f ms in all; the slowest:%s\n", hm_fps.passUs / 1e3, line);
		}
		for (int shown = 0; shown < 8; shown++) {
			int best = -1;

			for (int k = 0; k < 48 && hm_fps.programs[k].name[0] != 0; k++) {
				if (hm_fps.programs[k].count != 0 && (best < 0 || hm_fps.programs[k].us > hm_fps.programs[best].us)) {
					best = k;
				}
			}
			if (best < 0) {
				break;
			}
			hm_print("fps: ... draws of %s: %u, %.2f ms on the GPU (%.0f us each)\n", hm_fps.programs[best].name,
				 hm_fps.programs[best].count, hm_fps.programs[best].us / 1e3, hm_fps.programs[best].us / hm_fps.programs[best].count);
			hm_fps.programs[best].count = 0;
		}
		memset(hm_fps.programs, 0, sizeof(hm_fps.programs));
		hm_fps.heavyShown = NO;
		if (hm_fps.gmemWhy[0] != 0) {
			hm_print("fps: ... a pass left in sysmem: %s\n", hm_fps.gmemWhy);
			hm_fps.gmemWhy[0] = 0;
		}
		memset(hm_fps.slowest, 0, sizeof(hm_fps.slowest));
		hm_fps.passUs = 0;
		if (hm_fps.shadowIns + hm_fps.shadowOuts != 0) {
			hm_print("fps: ... surface copies on the processor: %u taken from their surfaces in %.0f ms, %u written back in %.0f ms\n",
				 hm_fps.shadowIns, hm_fps.shadowIn * 1e3, hm_fps.shadowOuts, hm_fps.shadowOut * 1e3);
		}
		hm_fps.passes = hm_fps.draws = hm_fps.dispatches = hm_fps.copies = hm_fps.gmemPasses = hm_fps.tiles = hm_fps.binnedPasses = 0;
		hm_fps.shadowIn = hm_fps.shadowOut = 0;
		hm_fps.shadowIns = hm_fps.shadowOuts = 0;
		hm_fps.since = now;
		hm_fps.presents = hm_fps.buffers = 0;
		hm_fps.gpu = hm_fps.commit = hm_fps.latency = hm_fps.latencyMax = 0;
		hm_fps.gapsOnTime = hm_fps.gapsLate = hm_fps.gapsStall = hm_fps.held = 0;
		hm_fps.encode = hm_fps.encodeMax = hm_fps.waited = 0;
		hm_fps.waits = hm_fps.drawCalls = 0;
		hm_fps.drawCpu = hm_fps.coreCpu = 0;
	}
	pthread_mutex_unlock(&hm_fps.lock);
}

/* time spent copying a surface's rows into its copy (IN) or back (OUT) */
void
hm_fps_shadow(BOOL in, double seconds)
{
	if (!hm_fps_on()) {
		return;
	}
	pthread_mutex_lock(&hm_fps.lock);
	if (in) {
		hm_fps.shadowIn += seconds;
		hm_fps.shadowIns++;
	} else {
		hm_fps.shadowOut += seconds;
		hm_fps.shadowOuts++;
	}
	pthread_mutex_unlock(&hm_fps.lock);
}

/* the driver's own time in a draw call (the plug-in's and the core's encoding), of the caller's thread */
void
hm_fps_drew(double seconds, unsigned cpu)
{
	pthread_mutex_lock(&hm_fps.lock);
	hm_fps.drawCpu += seconds;
	hm_fps.drawCalls++;
	if (cpu < 8) {
		hm_fps.drawsOn[cpu]++;
		hm_fps.drawUsOn[cpu] += seconds * 1e6;
	}
	pthread_mutex_unlock(&hm_fps.lock);
}

/* ...and of that, the core's (arcturus_engine_cb_draw*) */
void
hm_fps_core(double seconds)
{
	pthread_mutex_lock(&hm_fps.lock);
	hm_fps.coreCpu += seconds;
	pthread_mutex_unlock(&hm_fps.lock);
}

/* time a client spent in -waitUntilCompleted: a renderer that waits there cannot draw its next frame meanwhile */
void
hm_fps_waited(double seconds)
{
	if (!hm_fps_on()) {
		return;
	}
	pthread_mutex_lock(&hm_fps.lock);
	hm_fps.waited += seconds;
	hm_fps.waits++;
	pthread_mutex_unlock(&hm_fps.lock);
}

/* a command buffer's life from its making to -commit (the client's encoding, ours included), and whether it was held
 * for an event it waits on */
void
hm_fps_encoded(double seconds, BOOL held)
{
	if (!hm_fps_on()) {
		return;
	}
	pthread_mutex_lock(&hm_fps.lock);
	hm_fps.encode += seconds;
	if (seconds > hm_fps.encodeMax) hm_fps.encodeMax = seconds;
	hm_fps.held += held ? 1 : 0;
	pthread_mutex_unlock(&hm_fps.lock);
}

void
hm_fps_commit(double seconds)
{
	if (!hm_fps_on()) {
		return;
	}
	pthread_mutex_lock(&hm_fps.lock);
	hm_fps.commit += seconds;
	{
		const double now = hm_now(), gap = now - hm_fps.lastCommit;

		if (hm_fps.lastCommit != 0 && gap < 0.25) {
			if (gap <= 0.020) hm_fps.gapsOnTime++;
			else if (gap <= 0.050) hm_fps.gapsLate++;
			else hm_fps.gapsStall++;
		}
		hm_fps.lastCommit = now;
	}
	pthread_mutex_unlock(&hm_fps.lock);
}
