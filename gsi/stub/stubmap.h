/*
 * Darwin GSI: the process's mappings, which are the machine's TLB (stub.c includes it): made as its threads fault,
 * taken away as the kernel flushes them. Any of them may be taken away at any time, and is made again by the next fault.
 *
 * Linux gives a process vm.max_map_count mappings (65530 unless raised; the GSI's start.sh raises it), and pages that
 * do not follow each other in the memory are one each. At the limit mmap() fails, and so does an munmap() that would
 * make two of one, by a hole in its middle: the page the kernel had taken away stayed the process's. All of them are
 * taken away then, which never needs one more, and what was asked is done after it.
 */
#ifndef _GSI_STUB_STUBMAP_H_
#define _GSI_STUB_STUBMAP_H_

/* all the process has, but the stub's own */
static void
drop_all(const char *why, uint64_t va)
{
	say(why, va);
	if (sys(NR_munmap, 0, GSI_USER_END, 0) != 0) {
		die("the process's mappings could not be taken away", va);
	}
}

static void
apply_map(const struct gsi_op *op)
{
	if (op->va >= GSI_USER_END || op->len > GSI_USER_END - op->va) {
		die("a mapping outside the process's range at", op->va);
	}
	/* (the memory's pages, the GPU's region's or the display's memory's: gsi_user.c's fill says which) */
	const int fd = (op->off & GSI_OFF_GPU) ? GSI_FD_GPU : (op->off & GSI_OFF_SCANOUT) ? GSI_FD_SCANOUT : GSI_FD_RAM;
	for (int again = 0;; again++) {
		const long r = sys6(NR_mmap, (long)op->va, (long)op->len, op->prot, MAP_SHARED | MAP_FIXED, fd,
		    (long)(op->off & ~(GSI_OFF_GPU | GSI_OFF_SCANOUT)));

		if (r == (long)op->va) {
			return;
		}
		if (r != -ENOMEM || again != 0) {
			die("mmap failed at", op->va);
		}
		drop_all("as many mappings as Linux gives a process (vm.max_map_count): all made again, from", op->va);
	}
}

static void
apply_unmap(const struct gsi_op *op)
{
	if (op->va >= GSI_USER_END || op->len > GSI_USER_END - op->va) {
		die("an unmapping outside the process's range at", op->va);
	}
	if (sys(NR_munmap, op->va, op->len, 0) != 0) {
		drop_all("a mapping could not be taken out of another (vm.max_map_count): all made again, from", op->va);
	}
}

#endif /* _GSI_STUB_STUBMAP_H_ */
