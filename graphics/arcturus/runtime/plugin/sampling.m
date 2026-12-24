/*
 * Diagnostics: where the threads of a process are, asked many times a second.
 *
 * SPDX-License-Identifier: MIT
 */
#include "plugin.h"

/*
 * boot-arg metal_fps=sample (a diagnostic): where a draw call's time goes on this phone, sampled. A thread of its own
 * stops the thread that is inside a draw call every 200 us, reads its program counter and lets it go on; the counts by
 * function (dladdr) are printed with metal_fps's lines. The host's run of the same encoding takes 5 us a draw where
 * this phone took 40 on a fast core, so the difference is something the host does not show.
 */
volatile mach_port_t hm_sample_thread;   /* the thread inside a draw call, or 0 */
static uint64_t hm_samples[16384], hm_samplesBy[16384], hm_samplesBy2[16384];   /* the PC, and the first caller outside the system's libraries */
/* (and each sample's whole chain of return addresses, 15 at most, written out with the report for a profile on the host:
 * /var/tmp/darwin-samples-PID.bin, records of 16 addresses -- the PC first, 0 after the last --, preceded once by the
 * plug-in's load address) */
static uint64_t hm_stacks[16384][16];
static volatile unsigned hm_sampled;
uint64_t hm_draw_faults, hm_draw_faulted_calls;   /* page faults of the process across draw calls, and the calls */

BOOL
hm_sampling(void)
{
	static int on = -1;

	if (on < 0) {
		on = hm_boot_arg_set("metal_fps=sample") || hm_boot_arg_set("metal_sample=1");
	}
	return on != 0;
}

void *
hm_sampler(void *unused)
{
	(void)unused;
	/* What takes a lock of the system's is asked before a thread is stopped: dladdr takes dyld's and
	 * pthread_from_mach_thread_np the list of threads', and one stopped with either in its hands would never give it
	 * back to this thread, which alone can let it go on. */
	uintptr_t lo = 0, hi = 0;
	Dl_info me;
	if (dladdr((const void *)hm_sampler, &me)) lo = (uintptr_t)me.dli_fbase, hi = lo + (64u << 20);
	for (;;) {
		usleep(200);
		const mach_port_t t = hm_sample_thread;
		if (t == 0 || hm_sampled >= sizeof(hm_samples) / sizeof(hm_samples[0])) continue;
		const pthread_t pt = pthread_from_mach_thread_np(t);
		const uint64_t top = pt != NULL ? (uint64_t)(uintptr_t)pthread_get_stackaddr_np(pt) : 0;
		if (thread_suspend(t) != KERN_SUCCESS) continue;
		arm_thread_state64_t st;
		mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
		if (thread_get_state(t, ARM_THREAD_STATE64, (thread_state_t)&st, &n) == KERN_SUCCESS && hm_sample_thread == t) {
			/* (the frame chain, for the first return address in this plug-in: who called into the system) */
			/* (followed within the thread's own stack alone: a frame pointer is any number in code that keeps none) */
			const uint64_t sp = __darwin_arm_thread_state64_get_sp(st);
			uint64_t by = 0, by2 = 0, fp = __darwin_arm_thread_state64_get_fp(st), lr = __darwin_arm_thread_state64_get_lr(st);
			if (lr >= lo && lr < hi) by = lr;
			for (int d = 0; d < 24 && by2 == 0 && fp >= sp && fp + 16 <= top && (fp & 7) == 0; d++) {
				const uint64_t *f = (const uint64_t *)fp;
				const uint64_t ret = f[1] & 0x0000007fffffffffull;
				if (ret >= lo && ret < hi && ret != by) {
					if (by == 0) by = ret;
					else by2 = ret;
				}
				if (f[0] <= fp) break;
				fp = f[0];
			}
			hm_samplesBy[hm_sampled] = by;
			hm_samplesBy2[hm_sampled] = by2;
			{
				uint64_t *k = hm_stacks[hm_sampled];
				uint64_t f2 = __darwin_arm_thread_state64_get_fp(st);
				int d = 0;
				k[d++] = __darwin_arm_thread_state64_get_pc(st);
				k[d++] = __darwin_arm_thread_state64_get_lr(st) & 0x0000007fffffffffull;
				for (; d < 16 && f2 >= sp && f2 + 16 <= top && (f2 & 7) == 0; d++) {
					const uint64_t *f = (const uint64_t *)f2;
					k[d] = f[1] & 0x0000007fffffffffull;
					f2 = f[0] > f2 ? f[0] : 0;
				}
				for (; d < 16; d++) k[d] = 0;
			}
			hm_samples[hm_sampled++] = __darwin_arm_thread_state64_get_pc(st);
		}
		thread_resume(t);
	}
	return NULL;
}

/* the samples so far by function, the 12 most, into the log; then from nothing again */
void
hm_sample_report(void)
{
	static struct { const char *name; unsigned count; } by[256];
	unsigned kinds = 0, total = hm_sampled;

	if (total == 0) return;
	for (unsigned i = 0; i < total; i++) {
		Dl_info info;
		const char *name = dladdr((const void *)hm_samples[i], &info) && info.dli_sname ? info.dli_sname : "?";
		/* (in the system's code: named by the caller of ours it was reached from) */
		static char named[256][160];
		Dl_info caller;
		static uintptr_t mine;
		if (mine == 0) {
			Dl_info me;
			if (dladdr((const void *)hm_sampler, &me)) mine = (uintptr_t)me.dli_fbase;
		}
		if (hm_samplesBy[i] != 0 && (uintptr_t)info.dli_fbase != mine &&
		    dladdr((const void *)hm_samplesBy[i], &caller) && caller.dli_sname) {
			char buf[160];
			Dl_info caller2;
			const char *n2 = hm_samplesBy2[i] != 0 && dladdr((const void *)hm_samplesBy2[i], &caller2) && caller2.dli_sname ? caller2.dli_sname : "";
			snprintf(buf, sizeof(buf), "%.24s <- %.60s <- %.60s", name, caller.dli_sname, n2);
			unsigned k = 0;
			while (k < 256 && named[k][0] != 0 && strcmp(named[k], buf) != 0) k++;
			if (k < 256) {
				if (named[k][0] == 0) strlcpy(named[k], buf, sizeof(named[k]));
				name = named[k];
			}
		}
		unsigned k = 0;
		while (k < kinds && by[k].name != name && strcmp(by[k].name, name) != 0) k++;
		if (k == kinds) {
			if (kinds == 256) continue;
			by[kinds].name = name, by[kinds].count = 0, kinds++;
		}
		by[k].count++;
	}
	for (unsigned r = 0; r < 12 && r < kinds; r++) {
		unsigned best = r;
		for (unsigned k = r + 1; k < kinds; k++) if (by[k].count > by[best].count) best = k;
		const typeof(by[0]) t = by[r]; by[r] = by[best]; by[best] = t;
		hm_print("fps: ... sampled in draw calls: %4.1f%% %s\n", 100.0 * by[r].count / total, by[r].name);
	}
	/* (and inside the two commonest functions of this image, the places: offsets from the image's start, for
	 * llvm-symbolizer against the plug-in's file) */
	for (unsigned r = 0; r < 2 && r < kinds; r++) {
		static struct { uint64_t off; unsigned count; } at[64];
		unsigned places = 0;
		for (unsigned i = 0; i < total; i++) {
			Dl_info info;
			if (!dladdr((const void *)hm_samples[i], &info) || info.dli_sname == NULL || strcmp(info.dli_sname, by[r].name) != 0) continue;
			const uint64_t off = hm_samples[i] - (uint64_t)info.dli_fbase;
			unsigned k = 0;
			while (k < places && at[k].off != off) k++;
			if (k == places) {
				if (places == 64) continue;
				at[places].off = off, at[places].count = 0, places++;
			}
			at[k].count++;
		}
		for (unsigned q = 0; q < 10 && q < places; q++) {
			unsigned best = q;
			for (unsigned k = q + 1; k < places; k++) if (at[k].count > at[best].count) best = k;
			const typeof(at[0]) t = at[q]; at[q] = at[best]; at[best] = t;
			hm_print("fps: ... sampled at: %4.1f%% +%#llx in %.60s\n", 100.0 * at[q].count / total, (unsigned long long)at[q].off, by[r].name);
		}
	}
	{
		char path[64];
		snprintf(path, sizeof(path), "/var/tmp/darwin-samples-%d.bin", getpid());
		FILE *f = fopen(path, "ab");
		if (f != NULL) {
			fseek(f, 0, SEEK_END);
			if (ftell(f) == 0) {
				Dl_info me;
				uint64_t base = dladdr((const void *)hm_sampler, &me) ? (uint64_t)me.dli_fbase : 0;
				fwrite(&base, sizeof(base), 1, f);
			}
			fwrite(hm_stacks, sizeof(hm_stacks[0]), total, f);
			fclose(f);
		}
	}
	{
		uint64_t d[13];
		arcturus_engine_draw_stats(d);
		if (d[0] != 0) {
			hm_print("fps: ... tiled draws %llu: words %.0f a draw, register packets %.1f (kept %.1f), registers held %.1f (place "
				 "missed %.1f), groups looked at %.2f (same words %.2f, same contents %.2f, built %.2f), contents %.0f words, "
				 "to the GPU %.0f words a draw; joined %llu\n", (unsigned long long)d[0], (double)d[1] / d[0], (double)d[2] / d[0],
				 (double)d[3] / d[0], (double)d[4] / d[0], (double)d[5] / d[0], (double)d[6] / d[0], (double)d[7] / d[0],
				 (double)d[8] / d[0], (double)d[9] / d[0], (double)d[12] / d[0], (double)d[10] / d[0], (unsigned long long)d[11]);
		}
		uint64_t b[8], w[8], o[8];
		arcturus_engine_draw_group_stats(b, w, o);
		if (d[0] != 0) {
			char line[512];
			size_t at = 0;
			for (int g = 0; g < 8; g++) {
				at += (size_t)snprintf(line + at, sizeof(line) - at, " g%d %.2f x %.0f (own %.0f)", g, (double)b[g] / d[0],
						       b[g] ? (double)w[g] / b[g] : 0.0, b[g] ? (double)o[g] / b[g] : 0.0);
			}
			hm_print("fps: ... groups built a draw x their words:%s (g7: the static groups set); static registers written elsewhere %llu\n",
				 line, (unsigned long long)arcturus_engine_draw_static_overlap());
		}
		uint32_t regs[24], counts[24];
		const int got = arcturus_engine_draw_changed(regs, counts, 24);
		if (d[0] != 0 && got > 0) {
			char line[1024];
			size_t at = 0;
			for (int k = 0; k < got; k++) at += (size_t)snprintf(line + at, sizeof(line) - at, " %#x:%.2f", regs[k], (double)counts[k] / d[0]);
			hm_print("fps: ... registers written anew a draw:%s\n", line);
		}
		uint32_t loads[256];
		arcturus_engine_draw_loads(loads);
		if (d[0] != 0) {
			char line[1024];
			size_t at = 0;
			for (int k = 0; k < 256 && at < sizeof(line) - 32; k++) {
				if (loads[k] != 0) at += (size_t)snprintf(line + at, sizeof(line) - at, " %#x:%.2f", k, (double)loads[k] / d[0]);
			}
			hm_print("fps: ... loads a draw by kind:%s\n", line);
		}
	}
	if (hm_draw_faulted_calls != 0) {
		hm_print("fps: ... page faults across draw calls: %llu in %llu calls (%.2f a call)\n", (unsigned long long)hm_draw_faults,
			 (unsigned long long)hm_draw_faulted_calls, (double)hm_draw_faults / (double)hm_draw_faulted_calls);
		hm_draw_faults = hm_draw_faulted_calls = 0;
	}
	hm_sampled = 0;
}
