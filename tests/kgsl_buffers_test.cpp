/*
 * darwin-gpud's books of the buffers kgsl has (gsi/gpud/kgsl_buffers.h), compiled as gpud does. The test is kgsl and gpud's
 * address space: it holds which pages stand at which of the GPU's addresses, and for whom.
 */
#include <stdio.h>

#include <set>

#include "kgsl_buffers.h"

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define START   0x100000000ull
#define SIZE    0x10000000ull
#define RAM     0x80000000ull
#define RAM_END (RAM + 0x4000000ull)
#define MB      0x100000ull

struct fake_kgsl {
	std::map<uint64_t, uint64_t> pages;                     /* GPU address -> the machine's page, of gpud's address space */
	std::map<unsigned, std::pair<uint64_t, uint64_t>> objects;      /* kgsl's: from, bytes */
	unsigned next = 1;
	int refuse = 0;

	int
	alias(uint64_t phys, uint64_t address, uint64_t bytes)
	{
		for (uint64_t o = 0; o < bytes; o += 4096)
			pages[address + o] = phys + o;
		return 0;
	}
	int
	import(uint64_t address, uint64_t bytes, bool, unsigned int *id)
	{
		if (refuse)
			return -refuse;
		for (auto &o : objects)         /* (kgsl: an address of the GPU's is one buffer's) */
			if (address < o.second.first + o.second.second && o.second.first < address + bytes)
				return -EEXIST;
		objects[*id = next++] = { address, bytes };
		return 0;
	}
	void
	release(unsigned int id)
	{
		CHECK(objects.erase(id) == 1, "object %u, which kgsl has not", id);
	}
	int
	fresh(uint64_t address, uint64_t bytes)
	{
		for (auto &o : objects)
			CHECK(address >= o.second.first + o.second.second || o.second.first >= address + bytes,
			    "the pages at %#llx go, and kgsl still has them", (unsigned long long)o.second.first);
		pages.erase(pages.lower_bound(address), pages.lower_bound(address + bytes));
		return 0;
	}
};

int
main()
{
	fake_kgsl k;
	kgsl_buffers<fake_kgsl> b(k, START, SIZE);

	b.ram_phys = RAM;
	b.ram_bytes = RAM_END - RAM;

	/* one buffer, its pages in two messages */
	const gsi_gpu_kgsl_run one = { RAM, 8192 }, two = { RAM + MB, 4096 };
	CHECK(b.map(START, 8192, 0, 0, &one, 1) == 0 && b.taken() == 0, "not whole yet");
	CHECK(b.map(START, 12288, 8192, GSI_GPU_KGSL_LAST, &two, 1) == 0 && b.taken() == 1 && b.bytes == 12288 && b.mappings == 2, "whole");
	CHECK(b.map(START, 4096, 0, GSI_GPU_KGSL_LAST, &one, 1) == -EEXIST, "there is one there");
	CHECK(b.unmap(START, 12288) == 0 && k.objects.empty() && k.pages.empty() && b.bytes == 0 && b.mappings == 0, "let go");

	/* one range entered a megabyte at a time (BoardGPU.cpp's spareThread()), another buffer after it, and given back at once */
	const gsi_gpu_kgsl_run part = { RAM + 2 * MB, MB };
	for (unsigned i = 0; i < 3; i++)
		CHECK(b.map(START + i * MB, MB, 0, GSI_GPU_KGSL_LAST, &part, 1) == 0, "part %u", i);
	CHECK(b.map(START + 3 * MB, 8192, 0, GSI_GPU_KGSL_LAST, &one, 1) == 0, "the neighbour");
	CHECK(b.unmap(START, 3 * MB) == 0, "given back");
	CHECK(k.objects.size() == 1 && b.taken() == 1 && b.bytes == 8192 && b.mappings == 1, "%zu objects of kgsl's are left",
	    k.objects.size());
	CHECK(k.pages.size() == 2 && k.pages.count(START + 3 * MB) == 1, "the neighbour's pages, %zu", k.pages.size());
	/* ... and its addresses are another buffer's, from the middle of it on */
	CHECK(b.map(START + MB, 8192, 0, GSI_GPU_KGSL_LAST, &one, 1) == 0, "the addresses are used again");
	b.release_all();
	CHECK(k.objects.empty() && k.pages.empty() && b.taken() == 0 && b.bytes == 0, "everything let go");

	/* a buffer given up before it was whole, and one kgsl refuses */
	CHECK(b.map(START, 8192, 0, 0, &one, 1) == 0 && b.unmap(START, 8192) == 0 && k.pages.empty() && b.mappings == 0, "given up");
	k.refuse = ENOMEM;
	CHECK(b.map(START, 8192, 0, GSI_GPU_KGSL_LAST, &one, 1) == -ENOMEM && b.taken() == 0 && b.bytes == 0, "refused");
	CHECK(b.unmap(START, 8192) == 0 && k.pages.empty(), "and its pages let go");
	k.refuse = 0;

	/* what the kernel must not get */
	const gsi_gpu_kgsl_run wrong[] = {
		{ RAM - 4096, 4096 }, { RAM_END, 4096 }, { RAM_END - 4096, 8192 }, { RAM + 1, 4096 }, { RAM, 100 }, { RAM, 0 },
		{ RAM, 0 - 4096ull },
	};
	for (unsigned i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
		CHECK(b.map(START, 4096, 0, GSI_GPU_KGSL_LAST, &wrong[i], 1) == -ERANGE, "wrong pages %u", i);
		CHECK(b.unmap(START, 4096) == 0, "after wrong pages %u", i);
	}
	CHECK(b.map(START + SIZE - 4096, 8192, 0, GSI_GPU_KGSL_LAST, &one, 1) == -ERANGE, "past the end of the addresses");
	CHECK(b.map(START, 4096, 0, GSI_GPU_KGSL_LAST, &one, 1) == -EINVAL, "more pages than it says");
	CHECK(b.unmap(START, SIZE + 4096) == -ERANGE && b.unmap(START - 4096, 4096) == -ERANGE && b.unmap(START, 0) == -ERANGE,
	    "ranges that are not the kernel's");
	b.release_all();
	CHECK(k.objects.empty(), "nothing left");
	printf("kgsl_buffers_test: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
