/*
 * Which of the panel's refreshes a frame is for.
 *
 * A frame put on the panel as soon as the GPU is done with it is there at the next refresh, whichever that is. Where the GPU's
 * work takes about as long as a refresh lasts (7 to 8.5 ms of 8.33: the home screen, a sheet of glass, on the POCO X5 Pro at
 * 120 Hz) one frame just makes it and the next just does not: the picture moves by one refresh, then by two, then by one, though
 * the frames were made for even steps. So every frame is meant for a refresh of its own when it is handed over, as many after
 * the one before it as it was handed over after it, and waits for that one if it is ready sooner.
 *
 * A frame that misses its refresh moves those after it with it: they are a refresh further behind the finger from then on, and
 * have that much more time. That is taken back once enough frames in a row had a refresh to spare, at the next frame the window
 * server leaves out (one refresh cannot show two). A delay that had to come back soon after it was taken back is given up less
 * readily the next time.
 *
 * Where the frames cost more than a refresh whatever the delay, on a fast panel they are shown at every second one, evenly, until
 * they cost less.
 *
 * That a delay should follow the misses is an idea of tiann's iDroid, whose frames SurfaceFlinger shows; the code is not.
 *
 * Nothing here touches a register or a clock: times come in and a refresh's number goes out (tests/display_pace_test.cpp). Times
 * are in any one unit; a refresh's number is the panel's own count of them.
 */
#ifndef _IOKIT_DISPLAYPACE_H
#define _IOKIT_DISPLAYPACE_H

#include <stdbool.h>
#include <stdint.h>

#define PACE_ONE                256                     /* a refresh: positions between two are in parts of it */
#define PACE_LEAD_LEAST         (PACE_ONE / 2)          /* the first of a movement: from its hand-over to the panel, at least */
#define PACE_LEAD_MOST          (PACE_ONE + PACE_ONE / 2)
#define PACE_FAR                (2 * PACE_ONE + PACE_ONE / 4)   /* no frame is meant for later than this after its hand-over */
#define PACE_SPARE              24                      /* frames in a row that had a refresh to spare, before the delay is taken back */
#define PACE_SPARE_MOST         1536
#define PACE_REGRET             240                     /* a miss so few frames after that: it should not have been */
#define PACE_PAUSE              (6 * PACE_ONE)          /* a frame so long after the one before follows nothing */
#define PACE_CHEAP              30                      /* frames in a row well under a refresh's time, before every refresh again */

/* the panel's refreshes: number NUMBER began at START, and they come every PERIOD */
struct refreshes {
	uint64_t        start, period;
	int64_t         number;
};

struct display_pace {
	bool            going;                          /* there is a frame before */
	int64_t         swapped;                        /* its hand-over, a position, */
	int64_t         shown;                          /* ... and the refresh it got */
	int32_t         lead;                           /* what the first frame of a movement is given */
	uint32_t        late;                           /* a bit a frame, the newest lowest */
	uint32_t        spare, spareAsked, sinceTaken;
	uint64_t        cost;                           /* the GPU's time a frame, over the last sixteen or so */
	uint32_t        cheap;
	bool            halved;                         /* every second refresh: the frames cost more than one */
	/* for whoever reports: frames that missed theirs, delays taken back, and steps on the panel that were not the hand-overs' */
	uint32_t        statLate, statTaken, statUneven;
};

/* where TIME is among the refreshes, in parts of one */
static inline int64_t
paceAt(const struct refreshes * r, uint64_t time)
{
	const int64_t after = (int64_t) (time - r->start), period = (int64_t) r->period;
	int64_t whole = after / period, rest = after % period;

	if (rest < 0) {
		rest += period;
		whole--;
	}
	return (r->number + whole) * PACE_ONE + rest * PACE_ONE / period;
}

/* when refresh NUMBER begins */
static inline uint64_t
paceTime(const struct refreshes * r, int64_t number)
{
	return r->start + (uint64_t) ((number - r->number) * (int64_t) r->period);
}

/* the first refresh at or after a position */
static inline int64_t
paceUp(int64_t at)
{
	return at >= 0 ? (at + PACE_ONE - 1) / PACE_ONE : -(-at / PACE_ONE);
}

/*
 * The refresh for a frame handed over at SWAPPED whose drawing is done at READY and took the GPU COST. SPACING: refreshes between
 * two frames at least (1; more where nobody is touching the screen). GUARD: how long before a refresh a frame has to be given to
 * the panel to be taken at it. FAST: the panel has refreshes to give away (every second one is still 60 a second).
 */
static inline int64_t
paceFrame(struct display_pace * p, const struct refreshes * r, uint64_t swapped, uint64_t ready, uint64_t cost, uint32_t spacing,
    uint64_t guard, bool fast)
{
	const int64_t at = paceAt(r, swapped), soonest = paceUp(paceAt(r, ready + guard) + 1);
	int64_t meant, steps = 0;
	bool follows = p->going && at >= p->swapped && at - p->swapped <= PACE_PAUSE;

	if (p->spareAsked == 0) {
		p->spareAsked = PACE_SPARE;
		p->sinceTaken = PACE_REGRET;
		p->lead = PACE_LEAD_LEAST;
	}
	p->cost = p->cost == 0 ? cost : p->cost - p->cost / 16 + cost / 16;
	if (p->halved && spacing < 2) {
		spacing = 2;
	}
	if (follows) {
		/* as far after the one before as it was handed over after it, by whole refreshes: hand-overs wander about within one */
		steps = (at - p->swapped + PACE_ONE / 2) / PACE_ONE;
		if (steps < (int64_t) spacing) {
			steps = spacing;
		}
		meant = p->shown + steps;
		if (steps > (int64_t) spacing && p->spare >= p->spareAsked) {
			meant--;
			p->spare = 0;
			p->sinceTaken = 0;
			p->statTaken++;
			p->lead = PACE_LEAD_LEAST;
		}
		if (meant * PACE_ONE - at > PACE_FAR + (int64_t) (spacing - 1) * PACE_ONE) {
			meant = paceUp(at + PACE_ONE);
			/* (but the spacing holds: a window server that hands over at every refresh is slowed by this and nothing else, its
			 * queue full until a frame has gone) */
			if (meant < p->shown + (int64_t) spacing) {
				meant = p->shown + spacing;
			}
		}
	} else {
		meant = paceUp(at + p->lead);
		p->late = 0;
		p->spare = 0;
	}
	/* (never two frames for one refresh -- unless the panel's count has begun anew, and the one before was for a refresh far off) */
	if (p->going && meant <= p->shown && p->shown * PACE_ONE - at < PACE_PAUSE) {
		meant = p->shown + 1;
	}

	const bool late = soonest > meant;
	const int64_t target = late ? soonest : meant;

	if (follows) {
		p->late = p->late << 1 | late;
		p->statLate += late;
		p->statUneven += target - p->shown != steps;
		p->sinceTaken += p->sinceTaken < PACE_REGRET;
		p->spare = soonest < meant ? p->spare + 1 : 0;
		if (late) {
			p->lead = PACE_LEAD_MOST;
			if (p->sinceTaken < PACE_REGRET && p->spareAsked < PACE_SPARE_MOST) {
				p->spareAsked *= 4;
			}
			p->sinceTaken = PACE_REGRET;
		}
	}
	if (p->halved) {
		p->cheap = cost < r->period * 3 / 4 ? p->cheap + 1 : 0;
		p->halved = p->cheap < PACE_CHEAP;
		p->late = 0;
	} else if (fast && __builtin_popcount(p->late) >= 4 && p->cost > r->period - r->period / 16) {
		p->halved = true;
		p->cheap = 0;
	}
	p->going = true;
	p->swapped = at;
	p->shown = target;
	return target;
}

/* A frame shown as soon as it is ready, as without all this: only the uneven steps are counted, to be told against the others'. */
static inline void
paceWatch(struct display_pace * p, const struct refreshes * r, uint64_t swapped, uint64_t ready, uint64_t guard)
{
	const int64_t at = paceAt(r, swapped);
	int64_t target = paceUp(paceAt(r, ready + guard) + 1);

	if (p->going && target <= p->shown && p->shown * PACE_ONE - at < PACE_PAUSE) {
		target = p->shown + 1;
	}
	if (p->going && at >= p->swapped && at - p->swapped <= PACE_PAUSE) {
		const int64_t steps = (at - p->swapped + PACE_ONE / 2) / PACE_ONE;

		p->statUneven += target - p->shown != (steps < 1 ? 1 : steps);
	}
	p->going = true;
	p->swapped = at;
	p->shown = target;
}

#endif /* _IOKIT_DISPLAYPACE_H */
