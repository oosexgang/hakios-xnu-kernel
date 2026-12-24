/*
 * Darwin GSI: which buffers of the kernel's kgsl has, for darwin-gpud (kgsl.cpp), apart from how kgsl is asked for them, so
 * that the build machine can try it (workbench/kgsl_buffers_test.cpp).
 *
 * A buffer comes in by GSI_GPU_KGSL_MAP, its pages in one message or several, and is kgsl's with the last of them. The kernel may
 * enter one range of addresses as several buffers that follow each other (the ones it makes ahead: BoardGPU.cpp,
 * spareThread(), a megabyte at a time, others' work let through in between) and gives the whole range back at once: a range
 * given back takes with it every buffer that starts in it. One left behind would be the GPU's still -- its pages somebody
 * else's by then, and its addresses refused to the next buffer.
 *
 * OS is what does the work:
 *   int alias(uint64_t phys, uint64_t address, uint64_t bytes)          the machine's pages at an address; 0 or -errno
 *   int import(uint64_t address, uint64_t bytes, bool read_only, unsigned int *id)     kgsl takes them; its number, never 0
 *   void release(unsigned int id)                                       ... and lets go
 *   int fresh(uint64_t address, uint64_t bytes)                         the addresses with nothing in them again
 */
#ifndef _GSI_GPUD_KGSL_BUFFERS_H_
#define _GSI_GPUD_KGSL_BUFFERS_H_

#include <errno.h>
#include <stdint.h>

#include <map>

#include "gsi_gpu.h"

template <typename OS>
class kgsl_buffers {
public:
	uint64_t ram_phys = 0, ram_bytes = 0;   /* the machine's memory: no page of a buffer is outside it */
	uint64_t bytes = 0, mappings = 0;       /* of the buffers kgsl has; the mappings all were made of */

	kgsl_buffers(OS &os, uint64_t start, uint64_t size) : os(os), first(start), span(size) {}

	/* how many kgsl has */
	uint64_t
	taken() const
	{
		uint64_t n = 0;

		for (auto &b : buffers)
			n += b.second.id != 0;
		return n;
	}

	/* a buffer's pages, runs of the machine's, from offset on; and with GSI_GPU_KGSL_LAST, the buffer taken by kgsl */
	int
	map(uint64_t address, uint64_t size, uint64_t offset, uint32_t flags, const gsi_gpu_kgsl_run *runs, uint32_t n)
	{
		buffer &b = buffers[address];
		uint64_t at = offset;
		int r = 0;

		if (b.id != 0)
			return -EEXIST;
		for (uint32_t i = 0; i < n && !r; i++) {
			const gsi_gpu_kgsl_run &run = runs[i];

			if (run.phys < ram_phys || run.bytes == 0 || run.bytes > ram_bytes ||
			    run.phys - ram_phys > ram_bytes - run.bytes || ((run.phys | run.bytes) & (PAGE - 1)) ||
			    !in_range(address + at, run.bytes)) {
				r = -ERANGE;
				break;
			}
			r = os.alias(run.phys, address + at, run.bytes);
			at += run.bytes;
			b.runs++;
			mappings++;
		}
		if (!r && (flags & GSI_GPU_KGSL_LAST)) {
			if (!in_range(address, size) || at != size)
				r = -EINVAL;
			else
				r = os.import(address, size, flags & GSI_GPU_KGSL_READ_ONLY, &b.id);
			if (!r) {
				b.size = size;
				bytes += size;
			}
		}
		return r;
	}

	/* every buffer that starts in the range out of kgsl, and the addresses with nothing in them again */
	int
	unmap(uint64_t address, uint64_t size)
	{
		if (!in_range(address, size))
			return -ERANGE;

		uint64_t end = address + size;

		for (auto it = buffers.lower_bound(address); it != buffers.end() && it->first < end;) {
			if (it->second.id != 0) {
				os.release(it->second.id);
				bytes -= it->second.size;
				if (it->first + it->second.size > end)
					end = it->first + it->second.size;
			}
			mappings -= it->second.runs;
			it = buffers.erase(it);
		}
		return os.fresh(address, end - address);
	}

	void
	release_all()
	{
		for (auto &b : buffers)
			if (b.second.id != 0)
				os.release(b.second.id);
		buffers.clear();
		bytes = mappings = 0;
		os.fresh(first, span);
	}

private:
	static constexpr uint64_t PAGE = 4096;
	struct buffer {
		uint64_t size = 0;
		unsigned int id = 0;            /* kgsl's; 0: pages mapped, not yet taken (no GSI_GPU_KGSL_LAST so far) */
		uint32_t runs = 0;              /* the mappings it was made of */
	};
	std::map<uint64_t, buffer> buffers;     /* by address */
	OS &os;
	const uint64_t first, span;             /* the addresses that are the kernel's to give */

	bool
	in_range(uint64_t address, uint64_t size) const
	{
		return address >= first && size && size <= span && address - first <= span - size &&
		       !((address | size) & (PAGE - 1));
	}
};

#endif /* _GSI_GPUD_KGSL_BUFFERS_H_ */
