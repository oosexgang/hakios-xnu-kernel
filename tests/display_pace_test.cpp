/*
 * Which refresh a frame is shown at (iokit/Kernel/DisplayPace.h), over a window server, a GPU and a panel played in numbers:
 * microseconds, refreshes of 8333. What is looked at is what an eye sees: by how many refreshes the picture moves from one frame to
 * the next, against how far apart the frames were made; and what a finger feels, from the hand-over to the panel.
 *
 *   display_pace_test SCENARIO
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "DisplayPace.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static const uint64_t PERIOD = 8333, GUARD = 300;
static const struct refreshes panel = { 1000000, PERIOD, 50 };

struct result { unsigned frames, uneven; double lead; };

/* FRAMES of a window server that ticks with the panel, each handed over PHASE + up to JITTER after its tick, the GPU at each for
 * LEAST to MOST; PACED or, as it was, each at the first refresh after it is done. The first third is not counted. */
static struct result
play(struct display_pace * p, bool paced, unsigned frames, uint64_t phase, uint64_t jitter, uint64_t least, uint64_t most, unsigned skips = 0)
{
	struct result r = {};
	uint64_t gpu = 0, tick = 0;
	int64_t was = 0, tickWas = 0, last = 0, before = 0;
	double lead = 0;

	srand(7);
	for (unsigned i = 0; i < frames; i++) {
		tick += 1 + (skips != 0 && rand() % skips == 0);
		uint64_t swapped = panel.start + tick * PERIOD + phase + (jitter != 0 ? rand() % jitter : 0);
		/* (two frames may wait: the third is handed over when the first of them has gone to the panel) */
		if (i > 2 && last != 0 && swapped < paceTime(&panel, last - 1) - PERIOD) {
			swapped = paceTime(&panel, last - 1) - PERIOD;
		}
		const uint64_t cost = least + rand() % (most - least + 1);
		uint64_t begins = swapped > gpu ? swapped : gpu;
		/* (three surfaces: this one is on the panel until the frame two before this one is) */
		if (i > 2 && begins < paceTime(&panel, before)) {
			begins = paceTime(&panel, before);
		}

		gpu = begins + cost;
		int64_t shown;
		if (paced) {
			shown = paceFrame(p, &panel, swapped, gpu, cost, 1, GUARD, true);
		} else {
			shown = paceUp(paceAt(&panel, gpu + GUARD) + 1);
			shown = shown <= last ? last + 1 : shown;
		}
		CHECK(i == 0 || shown > last, "frame %u at refresh %lld, the one before at %lld", i, (long long) shown, (long long) last);
		CHECK(paceTime(&panel, shown) >= gpu + GUARD, "frame %u shown before it is drawn", i);
		if (i > frames / 3) {
			r.frames++;
			r.uneven += shown - was != (int64_t) tick - tickWas;
			lead += (double) (paceTime(&panel, shown) - swapped) / PERIOD;
		}
		if (getenv("PACE_LOUD") != NULL && shown - was != (int64_t) tick - tickWas) {
			printf("%u: tick +%lld shown +%lld lead %d\n", i, (long long) (tick - tickWas), (long long) (shown - was), paced ? p->lead : 0);
		}
		before = was;
		was = last = shown;
		tickWas = (int64_t) tick;
	}
	r.lead = lead / r.frames;
	return r;
}

static void
near_the_edge(void)
{
	/* the home screen of the POCO X5 Pro at 120 Hz: 6.4 to 8.2 ms of GPU a frame, a tick now and then left out */
	struct display_pace p = {};
	const struct result before = play(NULL, false, 6000, 200, 800, 6400, 8200, 12), now = play(&p, true, 6000, 200, 800, 6400, 8200, 12);

	printf("GPU 6.4 to 8.2 ms: uneven steps %u of %u before, %u now; from hand-over to panel %.2f refreshes before, %.2f now\n",
	    before.uneven, before.frames, now.uneven, before.lead, now.lead);
	CHECK(before.uneven > before.frames / 20, "%u: nothing to better", before.uneven);
	CHECK(now.uneven * 10 < before.uneven, "%u against %u", now.uneven, before.uneven);
	CHECK(now.lead < 2.3, "%.2f refreshes", now.lead);
	CHECK(!p.halved, "at every second refresh, with %llu us a frame", (unsigned long long) p.cost);
}

static void
light(void)
{
	/* a list of text: 2 to 3 ms. No later on the panel than it was, and not one step uneven */
	struct display_pace p = {};
	const struct result before = play(NULL, false, 2000, 1500, 1500, 2000, 3000), now = play(&p, true, 2000, 1500, 1500, 2000, 3000);

	printf("GPU 2 to 3 ms: uneven %u before, %u now; %.2f refreshes before, %.2f now\n", before.uneven, now.uneven, before.lead, now.lead);
	CHECK(now.uneven == 0, "%u", now.uneven);
	CHECK(now.lead <= before.lead + 0.01, "%.2f against %.2f", now.lead, before.lead);
}

static void
hand_overs_at_the_edge(void)
{
	/* the hand-over right around a refresh, now before it and now after: the same to an eye */
	struct display_pace p = {};
	const struct result now = play(&p, true, 3000, 7600, 1600, 3000, 5000);

	printf("hand-over across a refresh: uneven %u of %u, %.2f refreshes\n", now.uneven, now.frames, now.lead);
	CHECK(now.uneven * 100 < now.frames, "%u of %u", now.uneven, now.frames);
}

static void
skipped_ticks(void)
{
	/* a frame the window server did not make is two steps in what it draws: and two on the panel */
	struct display_pace p = {};
	const struct result now = play(&p, true, 3000, 1500, 1500, 3000, 6000, 12);

	printf("one tick in twelve left out: uneven %u of %u\n", now.uneven, now.frames);
	CHECK(now.uneven * 50 < now.frames, "%u of %u", now.uneven, now.frames);
}

static void
too_much(void)
{
	/* 10 to 12 ms a frame: every second refresh, evenly, and every one again when it is less */
	struct display_pace p = {};

	(void) play(&p, true, 300, 1500, 1000, 10000, 12000);
	CHECK(p.halved, "every refresh still asked for");
	int64_t last = p.shown;
	uint64_t swapped = paceTime(&panel, last - 3);
	unsigned odd = 0;
	for (unsigned i = 0; i < 100; i++) {
		swapped += 2 * PERIOD;
		const int64_t shown = paceFrame(&p, &panel, swapped, swapped + 11000, 11000, 1, GUARD, true);
		odd += i > 5 && shown - last != 2;
		last = shown;
	}
	CHECK(odd == 0, "%u of 95 not two refreshes after the one before", odd);
	for (unsigned i = 0; i < 2 * PACE_CHEAP; i++) {
		swapped += 2 * PERIOD;
		(void) paceFrame(&p, &panel, swapped, swapped + 3000, 3000, 1, GUARD, true);
	}
	CHECK(!p.halved, "and back");
	/* a panel of 60: never 30 */
	struct display_pace slow = {};
	for (unsigned i = 0; i < 300; i++) {
		(void) paceFrame(&slow, &panel, panel.start + i * PERIOD, panel.start + i * PERIOD + 11000 + i * 4000, 11000, 1, GUARD, false);
	}
	CHECK(!slow.halved, "a slow panel halved");
}

static void
nobody_touching(void)
{
	struct display_pace p = {};
	int64_t last = 0;

	for (unsigned i = 0; i < 200; i++) {
		const uint64_t swapped = panel.start + 2 * i * PERIOD + 900;
		const int64_t shown = paceFrame(&p, &panel, swapped, swapped + 4000, 4000, 2, GUARD, true);
		CHECK(i == 0 || shown - last == 2, "frame %u: %lld refreshes", i, (long long) (shown - last));
		last = shown;
	}
}

/*
 * A window server that hands over at every refresh for as long as it is let: two frames may wait, and the next is handed over
 * when the first of them has gone. With a spacing of two it gets every second refresh, and is slowed to that by its queue alone
 * (seen on the POCO X5 Pro: 120 frames a second with nobody touching the screen, the spacing given up at every frame).
 */
static void
eager_window_server(void)
{
	for (uint32_t spacing = 1; spacing <= 3; spacing++) {
		struct display_pace p = {};
		int64_t shown[3] = {}, first = 0;
		uint64_t swapped = panel.start;
		unsigned odd = 0;

		for (unsigned i = 0; i < 600; i++) {
			swapped += PERIOD;
			if (i > 2 && swapped < paceTime(&panel, shown[1] - 1)) {
				swapped = paceTime(&panel, shown[1] - 1) + 500;
			}
			const int64_t now = paceFrame(&p, &panel, swapped, swapped + 5000, 5000, spacing, GUARD, true);

			odd += i > 20 && now - shown[0] != (int64_t) spacing;
			first = i == 20 ? now : first;
			shown[2] = shown[1];
			shown[1] = shown[0];
			shown[0] = now;
		}
		printf("spacing %u: %u of 579 steps not of it, %lld refreshes for them\n", spacing, odd, (long long) (shown[0] - first));
		CHECK(odd == 0, "spacing %u: %u steps", spacing, odd);
		CHECK(p.statUneven < 10, "spacing %u: %u counted", spacing, p.statUneven);
	}
}

static void
after_a_pause(void)
{
	/* a finger on a still screen: the frame is not held to anything that was before */
	struct display_pace p = {};

	(void) play(&p, true, 200, 1500, 500, 2000, 3000);
	const uint64_t swapped = paceTime(&panel, p.shown + 100) + 1000;
	const int64_t shown = paceFrame(&p, &panel, swapped, swapped + 2500, 2500, 1, GUARD, true);
	CHECK(paceTime(&panel, shown) - swapped < 2 * PERIOD, "%llu us", (unsigned long long) (paceTime(&panel, shown) - swapped));
}

static void
positions(void)
{
	CHECK(paceAt(&panel, 1000000) == 50 * PACE_ONE && paceAt(&panel, 1000000 - PERIOD) == 49 * PACE_ONE, "whole");
	CHECK(paceAt(&panel, 1000000 - 1) == 50 * PACE_ONE - 1, "just before: %lld", (long long) paceAt(&panel, 999999));
	CHECK(paceUp(-1) == 0 && paceUp(0) == 0 && paceUp(1) == 1 && paceUp(-PACE_ONE) == -1 && paceUp(PACE_ONE) == 1, "up");
	CHECK(paceTime(&panel, 49) == 1000000 - PERIOD, "back");
}

int
main(int argc, char ** argv)
{
	static const struct { const char * name; void (*run)(void); } scenarios[] = {
		{ "positions", positions }, { "light", light }, { "near_the_edge", near_the_edge },
		{ "hand_overs_at_the_edge", hand_overs_at_the_edge }, { "skipped_ticks", skipped_ticks }, { "too_much", too_much },
		{ "nobody_touching", nobody_touching }, { "eager_window_server", eager_window_server }, { "after_a_pause", after_a_pause },
	};

	for (const auto & s : scenarios) {
		if (argc < 2) {
			printf("%s\n", s.name);
		} else if (strcmp(argv[1], s.name) == 0) {
			s.run();
			fprintf(stderr, "%-30s %s\n", s.name, failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	return argc < 2 ? 0 : 2;
}
