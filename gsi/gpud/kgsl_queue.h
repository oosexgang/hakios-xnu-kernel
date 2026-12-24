/*
 * Darwin GSI: the submissions kgsl has been given and has not done, for darwin-gpud (kgsl.cpp), apart from how kgsl is asked,
 * so that the build machine can try it (workbench/kgsl_queue_test.cpp).
 *
 * The kernel numbers its submissions (fences) and is told each is retired, in their order, whether it ran or was lost. kgsl
 * numbers what a context was given (timestamps, from 1 on). A hang of the GPU kgsl gives up on takes the context with it, and
 * all that was pending in it: the next submission finds that (EDEADLK), or the wait for the oldest does, whichever is first.
 * What is lost with a context is marked so there and then. Left with its timestamps it would be waited for in the next context,
 * which knows none of them, and the submission that made that context be given up with the rest.
 *
 * OS is what does the work:
 *   int create(unsigned int *context)                          a context; 0 or -errno
 *   void destroy(unsigned int context)
 *   int give(unsigned int context, uint32_t fence, const gsi_gpu_kgsl_ib *ibs, unsigned int count, uint32_t *timestamp)
 *   int retired(unsigned int context, uint32_t *timestamp)     the last it has done
 *   void finished(uint32_t fence, uint64_t given_us, bool ran) a submission is retired
 *   void lost(uint32_t fence, int why, unsigned int count)     the GPU hung: so many submissions are, from fence on
 */
#ifndef _GSI_GPUD_KGSL_QUEUE_H_
#define _GSI_GPUD_KGSL_QUEUE_H_

#include <errno.h>
#include <stdint.h>

#include "gsi_gpu.h"

template <typename OS, unsigned SLOTS>
class kgsl_queue {
public:
	explicit kgsl_queue(OS &os) : os(os) {}

	unsigned int pending() const { return count; }
	/* the slot the next submission's bookends would have is still in use */
	bool full() const { return count >= SLOTS - 1; }

	/* a submission, not full(): 0, or -errno: then it is retired at its turn without having run */
	int
	submit(uint32_t fence, const gsi_gpu_kgsl_ib *ibs, unsigned int n, uint64_t now_us)
	{
		uint32_t timestamp = 0;
		int r = n > GSI_GPU_KGSL_IBS ? -E2BIG : context() ? 0 : make();

		for (int attempt = 0; !r; attempt++) {
			r = os.give(id, fence, ibs, n, &timestamp);
			if (r != -EDEADLK && r != -EINVAL)
				break;
			/* (the context was given up after a fault, and what was pending with it: a new one, once) */
			catch_up();
			if (r == -EDEADLK || running() != 0)
				lose(r);
			drop();
			if (attempt != 0 || make())
				break;
			r = 0;
		}
		ring[(head + count++) % SLOTS] = { fence, r ? 0u : timestamp, now_us };
		return r;
	}

	/* the submission to wait for: of which context (its id, and which of all there were), its timestamp */
	struct waiting {
		unsigned int id, nth;
		uint32_t timestamp;
	};

	/* what is retired without waiting is; then the oldest pending: false, there is none */
	bool
	oldest(waiting *w)
	{
		while (count && !ring[head % SLOTS].timestamp)
			finish(false);
		if (!count)
			return false;
		*w = { id, nth, ring[head % SLOTS].timestamp };
		return true;
	}

	/* the wait for it came back with r (0, or -errno): what has been done meanwhile retired, or all of it lost */
	void
	waited(const waiting &w, int r)
	{
		/* (its context went while it was waited for: what was in that is marked, and a later one's is not this wait's) */
		if (w.nth != nth || !id)
			return;
		catch_up();
		if (r && r != -ETIMEDOUT && r != -EAGAIN && count && ring[head % SLOTS].timestamp == w.timestamp) {
			/* (kgsl will not wait for it: a fault it gave up on, or a timestamp it does not know) */
			lose(r);
			drop();
		}
	}

	void
	drop()
	{
		if (id)
			os.destroy(id);
		id = 0;
	}

	int
	make()
	{
		const int r = os.create(&id);

		if (r)
			id = 0;
		else
			nth++;
		return r;
	}

private:
	struct submission {
		uint32_t fence;                 /* the kernel's number */
		uint32_t timestamp;             /* kgsl's, in the context there is; 0: not there, retired as soon as its turn comes */
		uint64_t given_us;
	} ring[SLOTS] = {};
	unsigned int head = 0, count = 0;       /* the oldest, and how many */
	unsigned int id = 0, nth = 0;           /* the context, 0: none (an id may be given again); which of all it is */
	OS &os;

	bool context() const { return id != 0; }

	unsigned int
	running() const
	{
		unsigned int n = 0;

		for (unsigned int i = 0; i < count; i++)
			n += ring[(head + i) % SLOTS].timestamp != 0;
		return n;
	}

	/* what the context has done is retired */
	void
	catch_up()
	{
		uint32_t done;

		if (os.retired(id, &done) != 0)
			return;
		/* (and what is retired without waiting, on the way: a done one may be behind it) */
		while (count && (!ring[head % SLOTS].timestamp || (int32_t)(done - ring[head % SLOTS].timestamp) >= 0))
			finish(ring[head % SLOTS].timestamp != 0);
	}

	void
	lose(int why)
	{
		os.lost(count ? ring[head % SLOTS].fence : 0, why, running());
		for (unsigned int i = 0; i < count; i++)
			ring[(head + i) % SLOTS].timestamp = 0;
	}

	void
	finish(bool ran)
	{
		const submission s = ring[head % SLOTS];

		head++;
		count--;
		os.finished(s.fence, s.given_us, ran);
	}
};

#endif /* _GSI_GPUD_KGSL_QUEUE_H_ */
