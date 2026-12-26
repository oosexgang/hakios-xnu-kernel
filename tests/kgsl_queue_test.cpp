/*
 * darwin-gpud's books of the submissions kgsl has not done (gsi/gpud/kgsl_queue.h), compiled as gpud does. The test is kgsl:
 * contexts whose numbers are given again, timestamps of each one's own, and a GPU that hangs when it is told to.
 */
#include <stdio.h>

#include <map>
#include <set>
#include <vector>

#include "kgsl_queue.h"

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

struct fake_kgsl {
	struct ctx {
		uint32_t given = 0, done = 0;
		bool hung = false;
		std::vector<uint32_t> fences;           /* by timestamp - 1 */
	};
	std::map<unsigned int, ctx> contexts;
	std::set<uint32_t> ran;                         /* what the GPU has done, whatever the books say */
	uint32_t next_retired = 1;
	unsigned int made = 0, lost_all = 0, hangs = 0;
	std::vector<std::pair<uint32_t, bool>> told;    /* fences retired, and whether they are said to have run */
	int refuse = 0;                                 /* the next submission's answer */

	int
	create(unsigned int *id)
	{
		for (*id = 1; contexts.count(*id); ++*id) {     /* (the lowest number free, as Linux's idr) */
		}
		contexts[*id] = {};
		made++;
		return 0;
	}
	void
	destroy(unsigned int id)
	{
		CHECK(contexts.erase(id) == 1, "context %u, which there is not", id);
	}
	int
	give(unsigned int id, uint32_t fence, const gsi_gpu_kgsl_ib *, unsigned int, uint32_t *timestamp)
	{
		CHECK(contexts.count(id) == 1, "context %u, which there is not", id);
		ctx &c = contexts[id];

		if (refuse) {
			const int r = -refuse;

			refuse = 0;
			return r;
		}
		if (c.hung)
			return -EDEADLK;
		c.fences.push_back(fence);
		*timestamp = ++c.given;
		return 0;
	}
	int
	retired(unsigned int id, uint32_t *timestamp)
	{
		if (!contexts.count(id))
			return -EINVAL;
		*timestamp = contexts[id].done;
		return 0;
	}
	void
	finished(uint32_t fence, uint64_t, bool did)
	{
		CHECK(fence == next_retired, "%u retired, not %u", fence, next_retired);
		CHECK(did == (ran.count(fence) != 0), "%u is said to have %s", fence, did ? "run" : "been lost");
		next_retired++;
		told.push_back({ fence, did });
	}
	void
	lost(uint32_t, int, unsigned int n)
	{
		lost_all += n;
		hangs++;
	}

	/* the GPU does the next n of what the context there is was given */
	void
	runs(unsigned int n)
	{
		if (contexts.empty())
			return;
		ctx &c = contexts.begin()->second;
		for (; n && !c.hung && c.done < c.given; n--)
			ran.insert(c.fences[c.done++]);
	}
	/* kgsl's answer to a wait for a timestamp of a context's */
	int
	wait(unsigned int id, uint32_t timestamp)
	{
		if (!contexts.count(id) || timestamp > contexts[id].given)
			return -EINVAL;
		return contexts[id].done >= timestamp ? 0 : contexts[id].hung ? -EDEADLK : -ETIMEDOUT;
	}
	void
	hang()
	{
		if (!contexts.empty())
			contexts.begin()->second.hung = true;
	}
};

typedef kgsl_queue<fake_kgsl, 8> queue_type;

/* the retirer's round: until nothing more is retired */
static void
retire(fake_kgsl &k, queue_type &q)
{
	queue_type::waiting w;

	for (size_t before = ~(size_t)0; before != k.told.size() && q.oldest(&w);) {
		before = k.told.size();
		q.waited(w, k.wait(w.id, w.timestamp));
	}
}

int
main()
{
	const gsi_gpu_kgsl_ib ib = {};

	/* one after another */
	{
		fake_kgsl k;
		queue_type q(k);

		for (uint32_t f = 1; f <= 3; f++)
			CHECK(q.submit(f, &ib, 1, 0) == 0, "%u", f);
		k.runs(2);
		retire(k, q);
		CHECK(k.told.size() == 2 && q.pending() == 1 && k.made == 1, "%zu of 2 retired", k.told.size());
		k.runs(1);
		retire(k, q);
		CHECK(q.pending() == 0 && k.lost_all == 0, "the last");
	}
	/* the GPU hangs, and the next submission is the first to see it: it runs, only what was before it is lost */
	for (int waiting = 0; waiting < 2; waiting++) {
		fake_kgsl k;
		queue_type q(k);
		queue_type::waiting w = {};

		for (uint32_t f = 1; f <= 3; f++)
			q.submit(f, &ib, 1, 0);
		k.runs(1);
		CHECK(q.oldest(&w), "nothing to wait for");
		k.hang();
		CHECK(q.submit(4, &ib, 1, 0) == 0 && k.made == 2, "a new context");
		if (waiting)            /* (the wait that was under way comes back: its context is gone, its number another's) */
			q.waited(w, -EINVAL);
		CHECK(k.contexts.size() == 1, "the new context is given up");
		retire(k, q);
		CHECK(k.next_retired == 4 && k.lost_all == 2 && k.hangs == 1, "%u retired, %u lost", k.next_retired - 1, k.lost_all);
		k.runs(1);
		retire(k, q);
		CHECK(k.next_retired == 5 && k.ran.count(4) && k.made == 2, "the submission after the hang is lost too");
	}
	/* ... or the wait is */
	{
		fake_kgsl k;
		queue_type q(k);

		for (uint32_t f = 1; f <= 3; f++)
			q.submit(f, &ib, 1, 0);
		k.hang();
		retire(k, q);
		retire(k, q);
		CHECK(q.pending() == 0 && k.lost_all == 3 && k.contexts.empty(), "%u lost", k.lost_all);
		CHECK(q.submit(4, &ib, 1, 0) == 0 && k.made == 2, "after it");
		k.runs(1);
		retire(k, q);
		CHECK(q.pending() == 0, "after it");
	}
	/* one refused is retired at its turn, not before; one too long is never given */
	{
		fake_kgsl k;
		queue_type q(k);

		q.submit(1, &ib, 1, 0);
		k.refuse = ENOMEM;
		CHECK(q.submit(2, &ib, 1, 0) == -ENOMEM && q.submit(3, &ib, GSI_GPU_KGSL_IBS + 1, 0) == -E2BIG, "refused");
		retire(k, q);
		CHECK(q.pending() == 3 && k.made == 1, "before its turn");
		k.runs(1);
		retire(k, q);
		retire(k, q);
		CHECK(q.pending() == 0 && k.lost_all == 0, "at its turn");
	}
	/* anything, in any order: each retired once, in order, and said to have run where it did */
	{
		fake_kgsl k;
		queue_type q(k);
		queue_type::waiting w = {};
		bool under_way = false;
		uint32_t fence = 0, random = 1;

		for (int step = 0; step < 200000 && !failures; step++) {
			random = random * 1664525 + 1013904223;
			const unsigned int what = (random >> 24) % 16;

			if (what < 6 && !q.full()) {
				q.submit(++fence, &ib, 1, 0);
			} else if (what < 11) {
				k.runs(1 + (random >> 20) % 3);
			} else if (what < 13 && !under_way) {
				under_way = q.oldest(&w);
			} else if (what < 15 && under_way) {
				q.waited(w, k.wait(w.id, w.timestamp));
				under_way = false;
			} else if ((random >> 16) % 8 == 0) {
				k.hang();
			}
		}
		for (int i = 0; i < 20 && q.pending(); i++) {
			k.runs(8);
			retire(k, q);
		}
		CHECK(q.pending() == 0 && k.next_retired == fence + 1 && fence > 50000 && k.hangs > 100, "%u of %u retired, %u hangs",
		    k.next_retired - 1, fence, k.hangs);
		CHECK(k.ran.size() + k.lost_all == fence, "%zu ran and %u were lost, of %u", k.ran.size(), k.lost_all, fence);
	}
	fprintf(stderr, "kgsl_queue_test: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
