/* Part of the loader (included by loader.c, not compiled alone): the kernel loaded, given its device tree and boot arguments, and run. */
/* The UART's node, by which /defaults names it as the console's ("serial-device"): any number no other node has */
#define UART_PHANDLE    0x75617274u
/*
 * Random bytes: the firmware's generator where it has one, mixed in any case with the counter, read
 * anew for every eight bytes (its low bits differ from run to run by when the firmware got here).
 */
static void
entropy(uint8_t *out, unsigned length)
{
	static const efi_guid rng_guid = EFI_RNG_PROTOCOL_GUID;
	efi_rng *rng = NULL;
	uint64_t state = READ_SYSREG(CNTVCT_EL0);

	if (EFI_ERROR(BS->locate_protocol(&rng_guid, NULL, (void **)&rng)) || rng == NULL ||
	    EFI_ERROR(rng->get_rng(rng, NULL, length, out))) {
		memset(out, 0, length);
	}
	for (unsigned i = 0; i < length; i++) {
		if (i % 8 == 0) {
			state ^= READ_SYSREG(CNTVCT_EL0) << 17;
			state = unit_next(&state);
		}
		out[i] ^= (uint8_t)(state >> (8 * (i % 8)));
	}
}

/*
 * Load and run the kernel from the payload. Returns when the kernel comes
 * back (panic, checkpoint, early exception); the combined log is staged and
 * written to the log partition. Returns 0 if the kernel could not be started.
 */
static int starts_with(const char *s, const char *prefix);

static int
cmd_has_arg(const char *cmd, const char *key)
{
	size_t klen;

	if (cmd == NULL || key == NULL) {
		return 0;
	}
	klen = str_len(key);
	for (const char *c = cmd; *c; c++) {
		if ((c == cmd || c[-1] == ' ' || c[-1] == '\t') && memcmp(c, key, klen) == 0) {
			return 1;
		}
	}
	return 0;
}

static uint32_t
cmd_append_str(char *dst, uint32_t n, uint32_t cap, const char *s)
{
	if (n >= cap - 1) {
		return n;
	}
	if (n > 0 && dst[n - 1] != ' ' && *s != ' ' && *s != 0 && n < cap - 1) {
		dst[n++] = ' ';
	}
	for (; *s && n < cap - 1; s++) {
		dst[n++] = *s;
	}
	dst[n] = 0;
	return n;
}

/*
 * A core of the last kernel the firmware still says is on (the check at the end of run_kernel()): it runs that kernel's
 * code in the window the next kernel would be copied into, and would run the new one's bytes as its own. No kernel is
 * started in this session of the loader again: the phone is restarted first (tools/bench fresh, tools/bench reload).
 */
static int cores_left_on;

/*
 * The payload's boot logo ("bootlogo": Darwin OpenCore's Kernel > BootLogo, made by its OcBootLogoLib):
 * "HKLOGO2\0", u32 width, u32 height, then the pixels as the framebuffer takes them, rows from the top. The screen made
 * black, the picture in its middle, and the loader's own lines kept off the screen from here on: what the phone shows
 * until the window server's first frame. The row under it where the kernel's progress bar goes (boot-arg
 * darwin_bar_y); 0 when nothing was shown (no logo, a verbose boot, no screen, or a picture that does not fit).
 */
static uint32_t
show_boot_logo(const uint8_t *logo, uint32_t size)
{
	uint32_t w, h, x0, y0;
	uint8_t *fb = (uint8_t *)(uintptr_t)SCREEN.base;

	if (logo == NULL || size < 16 || memcmp(logo, "HKLOGO2", 8) != 0 || SCREEN.base == 0) {
		return 0;
	}
	memcpy(&w, logo + 8, 4);
	memcpy(&h, logo + 12, 4);
	if (w == 0 || h == 0 || w > SCREEN.width || h * 2 > SCREEN.height || (uint64_t)w * h * 4 > size - 16) {
		print("the boot logo (%dx%d) does not fit the screen: the log stays\n", (uint64_t)w, (uint64_t)h);
		return 0;
	}
	x0 = (SCREEN.width - w) / 2;
	y0 = (SCREEN.height - h) / 2;
	screen_quiet = 1;
	for (uint32_t y = 0; y < SCREEN.height; y++) {
		memset(fb + (uint64_t)y * SCREEN.stride, 0, (size_t)SCREEN.width * 4);
	}
	for (uint32_t y = 0; y < h; y++) {
		memcpy(fb + (uint64_t)(y0 + y) * SCREEN.stride + (uint64_t)x0 * 4, logo + 16 + (uint64_t)y * w * 4, (size_t)w * 4);
	}
	flush_dcache(SCREEN.base, SCREEN.base + (uint64_t)SCREEN.stride * SCREEN.height);
	return y0 + h + h / 3;
}
static int
run_kernel(int have_checkpoint, uint64_t checkpoint)
{
	static uint8_t map_buf[65536] __attribute__((aligned(16)));    /* (read as efi_memory_descriptor) */
	uint64_t map_size, map_key, desc_size;
	uint32_t desc_ver;
	struct payload_info pi;

	if (cores_left_on) {
		print("a core of the last kernel is still running: no kernel is started over it (restart the phone: tools/bench fresh)\n");
		return 0;
	}
	if (!parse_payload(&pi, 1) || pi.kernel == NULL) {
		print("no kernel in payload\n");
		return 0;
	}
	platform_choose(&pi, SCREEN.base);
	if (!have_checkpoint) {
		checkpoint = pi.checkpoint;
	}
	const uint8_t *kernel = pi.kernel;
	const struct mach_header_64 *mh = (const struct mach_header_64 *)kernel;

	/* --- kernel extent (and every load command checked: payload.c's kernel_layout()) -------------------- */
	uint64_t vm_lo = ~0ULL, vm_hi = 0, entry_va = 0;
	const struct load_command *lc;
	if (!kernel_layout(kernel, pi.kernel_size, &vm_lo, &vm_hi, &entry_va)) {
		return 0;
	}
	print("kernel va %x..%x entry %x\n", vm_lo, vm_hi, entry_va);
	if (vm_lo < KERNEL_VIRT_BASE + KERNEL_LINK_OFFSET || entry_va == 0) {
		print("unexpected kernel layout\n");
		return 0;
	}
	if (!choose_window(&pi)) {
		return 0;
	}

	uint64_t phys_base = win_base;
	uint64_t slide = phys_base - KERNEL_VIRT_BASE; /* pa = va + slide */
	uint64_t kern_lo = vm_lo + slide, kern_hi = (vm_hi + slide + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
	/* The ramdisk must sit inside the kernel's static mapping, i.e. below topOfKernelData. */
	uint64_t rd_pa = kern_hi;
	uint64_t rd_size = (pi.ramdisk_size + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);
	int rd_resident = 0;
	/* A resident image next to a payload ramdisk: two disks (which is which is decided where the device tree is written). */
	uint64_t rd1_pa = 0, rd1_size = 0;

	if (pi.resident_rd != 0) {
		/* (the payload's word for a root image already in memory, QEMU's: it lies inside the RAM given to the kernel, or the
		 * kernel would be told of one past it -- and the USB commands that read and patch it would go there too) */
		if (pi.resident_rd > win_size || RESIDENT_RD_OFFSET + pi.resident_rd > win_size) {
			print("rdres %x: past the RAM given to the kernel (%x bytes): not started\n", pi.resident_rd, win_size);
			return 0;
		}
		resident_rd_size = pi.resident_rd;
	}
	if (pi.resident != NULL) {
		/* (the resident image in the payload: copied where one sent over USB would lie, then the same as one) */
		if (pi.resident_rd != 0) {
			print("a payload with both rdres and a resident image: not started\n");
			return 0;
		}
		if (RESIDENT_RD_OFFSET + (uint64_t)pi.resident_size > win_size) {
			print("resident image %x: past the RAM given to the kernel (%x bytes): not started\n",
			    (uint64_t)pi.resident_size, win_size);
			return 0;
		}
		memcpy((void *)(phys_base + RESIDENT_RD_OFFSET), pi.resident, pi.resident_size);
		resident_rd_size = pi.resident_size;
		print("resident image from the payload: %x bytes\n", (uint64_t)pi.resident_size);
	}
	if (resident_rd_size != 0) {
		uint64_t res_pa = phys_base + RESIDENT_RD_OFFSET;
		uint64_t res_size = (resident_rd_size + PAGE_SIZE_MAX - 1) & ~(PAGE_SIZE_MAX - 1);

		if (kern_hi + rd_size > res_pa) {
			print("kernel and ramdisk overlap the resident image\n");
			return 0;
		}
		if (rd_size == 0) {
			rd_pa = res_pa;
			rd_size = res_size;
			rd_resident = 1;
		} else {
			rd1_pa = res_pa;
			rd1_size = res_size;
		}
	}
	/* everything up to topOfKernelData is the kernel's static region: it must cover both images */
	uint64_t dt_pa = rd1_size != 0 ? rd1_pa + rd1_size : rd_pa + rd_size;
	uint64_t dt_max = 0x10000;
	uint64_t ba_pa = dt_pa + dt_max;
	uint64_t top = ba_pa + PAGE_SIZE_MAX;

	if (win_size < top - phys_base + 0x4000000ULL) {
		print("not enough contiguous RAM\n");
		return 0;
	}

	/* --- load segments -------------------------------------------------- */
	lc = (const struct load_command *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
		const struct segment_command_64 *sg = (const void *)lc;
		if (lc->cmd != LC_SEGMENT_64 || sg->vmsize == 0) {
			continue;
		}
		memset((void *)(sg->vmaddr + slide), 0, sg->vmsize);
		memcpy((void *)(sg->vmaddr + slide), kernel + sg->fileoff, sg->filesize);
	}
	print("kernel loaded at pa %x..%x\n", kern_lo, kern_hi);
	kernel_pac_setup(kernel, pi.kernel_size, mh, slide, kern_lo, kern_hi);
	if (rd_resident) {
		print("resident ramdisk at pa %x size %x\n", rd_pa, rd_size);
	} else if (rd_size != 0) {
		memset((void *)rd_pa, 0, rd_size);
		memcpy((void *)rd_pa, pi.ramdisk, pi.ramdisk_size);
		print("ramdisk at pa %x size %x\n", rd_pa, rd_size);
	}
	if (rd1_size != 0) {
		print("resident image at pa %x size %x: it is the root (md0), the payload ramdisk is md1\n", rd1_pa, rd1_size);
	}

	/* "bootcpu=N" among the kernel's arguments: run it on core N (see run_on_other_cpu) */
	uint64_t this_mpidr = READ_SYSREG(MPIDR_EL1) & 0xFFFFFF, kernel_mpidr = this_mpidr;
	/* "cpus=N" or "cpumask=M" there too: the kernel may have more cores than the one it starts on */
	int more_cores = 0, battery_requested = 0, ufs_requested = 0;
	/* "torch=N" (not 0) there too: the phone's flashlight is the kernel's (bsd/dev/board/video/torch.c) */
	int torch_requested = 0;
	/* "cam=5" there too: the phone's wide camera is Darwin's (bsd/dev/board/media/camera.c) */
	int camera_requested = 0;
	/* "modem=1" / "modem=0" or UEFI FDT modem presence: publish /baseband and cellular capability */
	int modem_requested = 0, modem_disabled = 0;
	/* (the loader stays for run after run: what the last run's arguments said must not hold for this one) */
	gamut_p3 = 0;
	/* a run that does not ask for writes does not get them, whatever an earlier run of this
	 * loader asked for (the loader stays resident across runs) */
	block_write_requested = 0;
	block_write_part = -1;
	block_probe_requested = 0;      /* (ufs_probe=, ufs_native=: as asked for this run, not the one before) */
	hc_requested = 0;
	for (const char *c = pi.cmdline; *c; c++) {
		if (starts_with(c, "bootcpu=") && (c == pi.cmdline || c[-1] == ' ') && c[8] >= '0' && c[8] <= '7') {
			kernel_mpidr = (uint64_t)(c[8] - '0') << PLAT->core_shift;
		}
		more_cores |= (starts_with(c, "cpus=") || starts_with(c, "cpumask=")) && (c == pi.cmdline || c[-1] == ' ');
		battery_requested |= starts_with(c, "battery=1") && (c == pi.cmdline || c[-1] == ' ') &&
		    (c[9] == 0 || c[9] == ' ');
		torch_requested |= starts_with(c, "torch=") && (c == pi.cmdline || c[-1] == ' ') && c[6] >= '1' && c[6] <= '9';
		camera_requested |= starts_with(c, "cam=5") && (c == pi.cmdline || c[-1] == ' ') && (c[5] == 0 || c[5] == ' ');
		modem_requested |= starts_with(c, "modem=1") && (c == pi.cmdline || c[-1] == ' ') && (c[7] == 0 || c[7] == ' ');
		modem_disabled |= starts_with(c, "modem=0") && (c == pi.cmdline || c[-1] == ' ') && (c[7] == 0 || c[7] == ' ');
		gamut_p3 |= starts_with(c, "gamut=p3") && (c == pi.cmdline || c[-1] == ' ');
		if (starts_with(c, "ufs=") && (c == pi.cmdline || c[-1] == ' ') && c[4] >= '1' && c[4] <= '2' &&
		    (c[5] == 0 || c[5] == ' ')) {
			ufs_requested = c[4] - '0';
		}
		block_probe_requested |= starts_with(c, "ufs_probe=1") && (c == pi.cmdline || c[-1] == ' ');
		block_write_requested |= starts_with(c, "ufs_write=1") && (c == pi.cmdline || c[-1] == ' ') &&
		    (c[11] == 0 || c[11] == ' ');
		hc_requested |= starts_with(c, "ufs_native=") && (c == pi.cmdline || c[-1] == ' ') && c[11] >= '1' &&
		    c[11] <= '9';
	}
	if (PLAT == &platform_uefi) {
		if (!cmd_has_arg(pi.cmdline, "bootcpu=") && PLAT->cores > 1) {
			for (int cand = (int)PLAT->cores - 1; cand >= 1; cand--) {
				uint64_t cand_mpidr = (uint64_t)cand << PLAT->core_shift;

				if (cand_mpidr != this_mpidr &&
				    psci_call(PSCI_AFFINITY_INFO, cand_mpidr, 0, 0) == 1) {
					kernel_mpidr = cand_mpidr;
					break;
				}
			}
		}
		if (!more_cores && PLAT->cores > 1 && !cmd_has_arg(pi.cmdline, "more_cores=0")) {
			more_cores = 1;
		}
		if (!cmd_has_arg(pi.cmdline, "ufs=") && ufs_requested == 0) {
			ufs_requested = 2;
		}
		if (!cmd_has_arg(pi.cmdline, "battery=") && PLAT->uefi_charger) {
			battery_requested = 1;
		}
		if (!cmd_has_arg(pi.cmdline, "torch=") && !torch_requested && uefi_fdt.torch_flash != 0) {
			torch_requested = 1;
		}
		if (!modem_disabled && !modem_requested && uefi_fdt.has_modem) {
			modem_requested = 1;
		}
	}
	if (battery_requested) {
		charger_start();
	}
	if (PLAT == &platform_uefi && kernel_mpidr != this_mpidr &&
	    (cmd_has_arg(pi.cmdline, "touch_uefi=1") ||
	     (!cmd_has_arg(pi.cmdline, "touch_uefi=0") &&
	      ((uefi_fdt.touch_kind == 0 && !uefi_fdt.has_touch_i2c) || cmd_has_arg(pi.cmdline, "touchscreen=0"))))) {
		(void)touch_uefi_start();
	}
	if (ufs_requested >= 2) {
		hc_init();              /* (ufs_native=: UEFI's transfer list kept, before anything reads) */
	}
	if (ufs_requested == 1) {
		ufs_survey();           /* (ufs=1 only: with the block service its 30 KB would fill the log before the run) */
	}
	if (ufs_requested >= 2) {
		block_start();
	}
	if (checkpoint == CHECKPOINT_SELFTEST) {
		kernel_mpidr = this_mpidr;
	}

	/* where the kernel will show its signs of life, and how long it has said it will run */
	const struct kernel_live *kernel_live = NULL;
	uint64_t kernel_budget = 0;
	for (uint64_t *q = (uint64_t *)kern_lo; q < (uint64_t *)kern_hi; q++) {
		if (*q == KERNEL_LIVE_MAGIC) {
			kernel_live = (const struct kernel_live *)q;
			break;
		}
	}
	for (const char *c = pi.cmdline; *c; c++) {
		if (starts_with(c, "loader_return_after=")) {
			for (c += 20; *c >= '0' && *c <= '9'; c++) {
				kernel_budget = kernel_budget * 10 + (uint64_t)(*c - '0');
			}
			break;
		}
	}

	/* Give the kernel the address of our return stub and the checkpoint to stop at. */
	for (uint64_t *q = (uint64_t *)kern_lo; q < (uint64_t *)kern_hi; q++) {
		if (*q == 0x545352444C554E58ULL /* "XNULDRST" */) {
			q[1] = kernel_mpidr != this_mpidr ? (uint64_t)(uintptr_t)&other_cpu_return_stub :
			    (uint64_t)(uintptr_t)&loader_return_stub;
			q[2] = checkpoint;
			q[3] = slide;
			print("return slot patched at %x, checkpoint %d\n", (uint64_t)(uintptr_t)q, checkpoint);
			break;
		}
	}

	/* --- boot_args ------------------------------------------------------ */
	struct boot_args *ba = (struct boot_args *)ba_pa;
	memset(ba, 0, PAGE_SIZE_MAX);   /* the whole page: whatever layout the kernel reads, nothing left from before (see BOOT_LINE_LENGTH) */
	ba->revision = 2;
	ba->version = 2;
	ba->virtBase = KERNEL_VIRT_BASE;
	ba->physBase = phys_base;
	ba->memSize = win_size - PANIC_LOG_RESERVE;
	ba->memSizeActual = win_size - PANIC_LOG_RESERVE;
	ba->topOfKernelData = top;
	/* any display the firmware has set up: the phone's panel, or QEMU's ramfb */
	uint32_t bar_y = 0;             /* the row of the boot screen's bar, under the boot logo; 0: no logo shown */
	if (SCREEN.base != 0) {
		/*
		 * v_display is how iBoot says "graphics mode": the kernel then keeps
		 * its text off the screen. A verbose boot (-v) wants the text.
		 */
		int verbose = 0;
		for (const char *c = pi.cmdline; *c; c++) {
			verbose |= starts_with(c, "-v") && (c[2] == ' ' || c[2] == 0) && (c == pi.cmdline || c[-1] == ' ');
		}
		if (!verbose) {
			bar_y = show_boot_logo(pi.logo, pi.logo_size);
		}
		ba->video.v_baseAddr = SCREEN.base;
		ba->video.v_display = verbose ? 0 : 1;
		ba->video.v_rowBytes = SCREEN.stride;
		ba->video.v_width = SCREEN.width;
		ba->video.v_height = SCREEN.height;
		ba->video.v_depth = 32;
	}
	/*
	 * No "-v" by default: on the phone the verbose console is a text
	 * framebuffer that scrolls 10 MB per line and slows boot to a crawl.
	 * The log comes back through the loader instead. Add -v via the
	 * payload's cmdline entry to watch the boot on screen.
	 */
	/*
	 * serial=3 sends the console to the UART. Where there is none it would
	 * only silence the screen; and a "serial=" in the payload's own
	 * arguments must win, which means ours must not come first.
	 */
	int own_serial = 0;
	for (const char *c = pi.cmdline; *c; c++) {
		own_serial |= starts_with(c, "serial=");
	}
	const char *base_cmdline = (PLAT->uart != 0 && !own_serial) ? "debug=0x8 serial=3 " : "debug=0x8 ";
	uint32_t n = 0;
	{
		const char *c = base_cmdline;

		for (; *c && n < BOOT_LINE_LENGTH - 1; c++) {
			ba->commandLine[n++] = *c;
		}
		/* (said, not cut in silence: the arguments past the end are not the kernel's -- the last of them, a run's wifi_mac,
		 * once left the radio without an address and the phone without a network, and nothing said why) */
		if (*c) {
			uint32_t lost = 0;

			while (c[lost]) {
				lost++;
			}
			print("THE BOOT LINE IS TOO LONG: %d bytes of the payload's arguments do not fit in the kernel's %d; from \"%s\" on "
			    "they are left out\n", (uint64_t)lost, (uint64_t)BOOT_LINE_LENGTH, c);
		}
	}
	if (low_dma != 0) {
		char text[48] = "lowdma=0x";
		int k = 9;
		for (int shift = 28; shift >= 0; shift -= 4) {
			text[k++] = "0123456789abcdef"[(low_dma >> shift) & 0xF];
		}
		/* and how much: a kernel must not assume more than the loader it came from kept */
		for (const char *m = " lowdma_mb="; *m; m++) {
			text[k++] = *m;
		}
		if ((LOW_DMA_SIZE >> 20) >= 100) {
			text[k++] = (char)('0' + (LOW_DMA_SIZE >> 20) / 100);
		}
		text[k++] = (char)('0' + (LOW_DMA_SIZE >> 20) / 10 % 10);
		text[k++] = (char)('0' + (LOW_DMA_SIZE >> 20) % 10);
		text[k++] = ' ';
		text[k] = 0;
		for (const char *c = text; *c && n < BOOT_LINE_LENGTH - 1; c++) {
			ba->commandLine[n++] = *c;
		}
	}
	/* the boot logo on the screen: where the kernel's bar goes under it (osfmk/console/video_console.c) */
	if (bar_y != 0) {
		char text[32];

		format_into(text, sizeof(text), "darwin_bar_y=%d ", (uint64_t)bar_y);
		for (const char *c = text; *c && n < BOOT_LINE_LENGTH - 1; c++) {
			ba->commandLine[n++] = *c;
		}
	}
	/* one processor unless the payload asks for more (of two "cpus=" the kernel takes the first) */
	if (!more_cores) {
		for (const char *c = "cpus=1 "; *c && n < BOOT_LINE_LENGTH - 1; c++) {
			ba->commandLine[n++] = *c;
		}
	}
	/* the root is the first RAM disk unless the payload says otherwise */
	int own_root = 0;
	for (const char *c = pi.cmdline; *c; c++) {
		own_root |= starts_with(c, "rd=") && (c == pi.cmdline || c[-1] == ' ');
	}
	if (rd_size != 0 && !own_root) {
		for (const char *c = "rd=md0 "; *c && n < BOOT_LINE_LENGTH - 1; c++) {
			ba->commandLine[n++] = *c;
		}
	}
	if (wdt_armed) {
		for (const char *c = "hv_wdt_pet=1 "; *c && n < BOOT_LINE_LENGTH - 1; c++) {
			ba->commandLine[n++] = *c;
		}
	}
	if (block_enabled) {
		static const char prefix[] = "ufs_shared_pa=0x";
		static const char hex[] = "0123456789abcdef";
		uint64_t address = (uint64_t)(uintptr_t)&block_shared;

		for (const char *c = prefix; *c && n < BOOT_LINE_LENGTH - 1; c++) {
			ba->commandLine[n++] = *c;
		}
		for (int shift = 60; shift >= 0 && n < BOOT_LINE_LENGTH - 1; shift -= 4) {
			ba->commandLine[n++] = hex[(address >> shift) & 0xf];
		}
		if (n < BOOT_LINE_LENGTH - 1) ba->commandLine[n++] = ' ';
	}
	if (battery_requested) {
		static const char prefix[] = "battery_shared_pa=0x";
		static const char hex[] = "0123456789abcdef";
		uint64_t address = (uint64_t)(uintptr_t)&charger_shared;

		for (const char *c = prefix; *c && n < BOOT_LINE_LENGTH - 1; c++) {
			ba->commandLine[n++] = *c;
		}
		for (int shift = 60; shift >= 0 && n < BOOT_LINE_LENGTH - 1; shift -= 4) {
			ba->commandLine[n++] = hex[(address >> shift) & 0xf];
		}
		if (n < BOOT_LINE_LENGTH - 1) ba->commandLine[n++] = ' ';
	}
	if (PLAT == &platform_uefi) {
		if (block_enabled && !cmd_has_arg(pi.cmdline, "ufs=")) {
			n = cmd_append_str(ba->commandLine, n, BOOT_LINE_LENGTH, "ufs=2 ");
		}
		if (charger_enabled && !cmd_has_arg(pi.cmdline, "battery=")) {
			n = cmd_append_str(ba->commandLine, n, BOOT_LINE_LENGTH, "battery=1 ");
		}
		if (touch_uefi_enabled) {
			static const char prefix[] = "uefi_touch_shared_pa=0x";
			static const char hex[] = "0123456789abcdef";
			uint64_t address = (uint64_t)(uintptr_t)&touch_uefi_shared;

			for (const char *c = prefix; *c && n < BOOT_LINE_LENGTH - 1; c++) {
				ba->commandLine[n++] = *c;
			}
			for (int shift = 60; shift >= 0 && n < BOOT_LINE_LENGTH - 1; shift -= 4) {
				ba->commandLine[n++] = hex[(address >> shift) & 0xf];
			}
			if (n < BOOT_LINE_LENGTH - 1) ba->commandLine[n++] = ' ';
		} else if ((uefi_fdt.touch_kind != 0 || uefi_fdt.has_touch_i2c) && !cmd_has_arg(pi.cmdline, "touchscreen=") &&
		    !cmd_has_arg(pi.cmdline, "touch_uefi=")) {
			n = cmd_append_str(ba->commandLine, n, BOOT_LINE_LENGTH, "touchscreen=1 ");
		}
		if ((uefi_fdt.has_scmi || uefi_fdt.cpufreq_epss != 0) && !cmd_has_arg(pi.cmdline, "cpufreq=")) {
			n = cmd_append_str(ba->commandLine, n, BOOT_LINE_LENGTH, "cpufreq=1 ");
		}
		if ((uefi_fdt.backlight_dsi != 0 || SCREEN.base != 0) && !cmd_has_arg(pi.cmdline, "backlight=")) {
			n = cmd_append_str(ba->commandLine, n, BOOT_LINE_LENGTH, "backlight=1 ");
		}
		if ((uefi_fdt.buttons_pon != 0 || uefi_fdt.buttons_vol_up != 0) && !cmd_has_arg(pi.cmdline, "buttons=")) {
			n = cmd_append_str(ba->commandLine, n, BOOT_LINE_LENGTH, "buttons=1 ");
		}
		if ((uefi_fdt.has_bt_uart || uefi_fdt.has_bt_wcn6750) && !cmd_has_arg(pi.cmdline, "bt=")) {
			n = cmd_append_str(ba->commandLine, n, BOOT_LINE_LENGTH, "bt=1 ");
		}
		if (uefi_fdt.gpu_auto && !cmd_has_arg(pi.cmdline, "adreno=") && !cmd_has_arg(pi.cmdline, "gpu=")) {
			n = cmd_append_str(ba->commandLine, n, BOOT_LINE_LENGTH, "adreno=23 gpu=1 ");
			/* (and iOS is told of its Metal: a GPU started and named to nobody draws nothing) */
			if (!cmd_has_arg(pi.cmdline, "metal=")) {
				n = cmd_append_str(ba->commandLine, n, BOOT_LINE_LENGTH, "metal=1 ");
			}
		}
		if (uefi_fdt.has_wifi && !cmd_has_arg(pi.cmdline, "wifi=")) {
			n = cmd_append_str(ba->commandLine, n, BOOT_LINE_LENGTH, "wifi=1 ");
		}
		if (uefi_fdt.has_adsp && !cmd_has_arg(pi.cmdline, "adsp=")) {
			n = cmd_append_str(ba->commandLine, n, BOOT_LINE_LENGTH, "adsp=1 ");
		}
		if (uefi_fdt.has_modem && !cmd_has_arg(pi.cmdline, "modem=")) {
			n = cmd_append_str(ba->commandLine, n, BOOT_LINE_LENGTH, "modem=1 ");
		}
		if (uefi_fdt.has_haptic && !cmd_has_arg(pi.cmdline, "haptic=")) {
			n = cmd_append_str(ba->commandLine, n, BOOT_LINE_LENGTH, "haptic=1 ");
		}
		if (uefi_fdt.has_speaker_pins && !cmd_has_arg(pi.cmdline, "speaker_probe=")) {
			n = cmd_append_str(ba->commandLine, n, BOOT_LINE_LENGTH, "speaker_probe=1 ");
		}
		if (n > 0 && ba->commandLine[n - 1] != ' ' && n < BOOT_LINE_LENGTH - 1) {
			ba->commandLine[n++] = ' ';
		}
	}
	{
		const char *c = pi.cmdline;

		for (; *c && n < BOOT_LINE_LENGTH - 1; c++) {
			ba->commandLine[n++] = *c;
		}
		if (*c != 0) {
			/*
			 * (what the loader decided from the whole line -- rd=, cpus=, ufs=, battery= -- the kernel would not be told past
			 * the cut: a run that starts on a line it does not have is no run to read the log of)
			 */
			print("the boot arguments are %u characters past the %u the kernel takes, from \"%s\": not started\n",
			    (unsigned)str_len(c), BOOT_LINE_LENGTH - 1, c);
			return 0;
		}
	}

	/* --- device tree ---------------------------------------------------- */
	const struct platform *plat = PLAT;
	struct dt_writer w = { .base = (uint8_t *)dt_pa, .cur = (uint8_t *)dt_pa, .end = (uint8_t *)dt_pa + dt_max, .depth = 0 };
	uint64_t cntfrq = READ_SYSREG(CNTFRQ_EL0);
	uint64_t ranges[3] = { 0, plat->io_base, plat->io_size };
	uint64_t reg2[2];
	/* Darwin 26 (xnu-12377) asks the bootloader for 4*SHA512 = 256 entropy bytes (prng_random.c);
	 * xnu-8796 only read the first 64, so a larger seed stays compatible with both. */
	uint8_t seed[256];
	struct unit_identity unit;
	uint64_t unit_seed = 0;
	int unit_given = unit_seed_from_args(pi.cmdline, &unit_seed);

	entropy(seed, sizeof(seed));
	if (!unit_given) {
		entropy((uint8_t *)&unit_seed, sizeof(unit_seed));
	}
	unit_from_seed(unit_seed, &unit);
	print("identity: serial number %s, ECID %x%s\n", unit.serial, unit.ecid,
	    unit_given ? "" : " (a random one: another device at every boot; identity= keeps one, tools/identity.py)");
	struct identity_view id;

	identity_choose(pi.identity, pi.identity_size, &id);

	dt_begin(&w, "device-tree");
	/*
	 * The identity is the iPhone's (model, compatible, target-type ...): Darwin user space looks
	 * its device up by these, and its files -- the dyld shared cache to begin with -- are
	 * those of that phone. XNU itself does not care; the hardware is described further down.
	 */
	dt_identity(&w, id.root.props, id.root.count, id.root.data);
	dt_prop_str(&w, "platform-name", id.platform);  /* the iPhone's SoC (identity.h or the payload's, from its /arm-io) */
	/* what iBoot takes from the factory configuration of a real phone; fixed size fields */
	dt_prop_padded(&w, "serial-number", unit.serial, 32);
	dt_prop_padded(&w, "mlb-serial-number", unit.mlb, 32);
	dt_prop_padded(&w, "model-number", "MQAC2", 32);
	dt_prop_padded(&w, "region-info", "LL/A", 32);
	dt_prop_padded(&w, "regulatory-model-number", "A1865", 32);
	dt_prop_u32(&w, "#address-cells", 2);
	dt_prop_u32(&w, "#size-cells", 2);

	dt_begin(&w, "chosen");
	dt_prop(&w, "random-seed", seed, sizeof(seed));
	dt_prop_u64(&w, "dram-base", phys_base);
	dt_prop_u64(&w, "dram-size", win_size);
	dt_prop_u32(&w, "debug-enabled", 1);
	/*
	 * The iPhone's screen (identity.h, from its /product): what MobileGestalt answers "main screen scale" from,
	 * and the size the kernel's display reports (MiniIOMobileFramebuffer), whatever the panel really is
	 */
	dt_prop_u32(&w, "display-scale", id.scale);
	{
		uint32_t size[2] = { id.width, id.height };
		dt_prop(&w, "display-size", size, sizeof(size));
	}
	dt_prop_u32(&w, "display-rotation", 0);
	/* how the kernel is to ask the firmware for more cores (PSCI) */
	dt_prop_str(&w, "psci-method", plat->psci_hvc ? "hvc" : "smc");
	/*
	 * which machine this is, for the kernel (bsd/dev/board/core/board.c finds the board's row by it): a board
	 * the kernel has no row for gets no access to anything of a phone
	 */
	dt_prop_str(&w, "darwin-board", plat->name);
	if (plat == &platform_given && pi.board != NULL) {
		dt_prop(&w, "opencore-board", pi.board, pi.board_size);
	} else if (plat == &platform_uefi && uefi_board_text_len > 0) {
		dt_prop(&w, "opencore-board", uefi_board_text, uefi_board_text_len);
	}
	dt_prop_u32(&w, "uefi-fdt-found", uefi_fdt.found ? 1u : 0u);
	if (SCREEN.base != 0) {
		dt_prop_u32(&w, "uefi-fb-present", 1u);
		dt_prop_u64(&w, "uefi-fb-base", SCREEN.base);
		dt_prop_u32(&w, "uefi-fb-width", SCREEN.width);
		dt_prop_u32(&w, "uefi-fb-height", SCREEN.height);
		dt_prop_u32(&w, "uefi-fb-stride", SCREEN.stride);
	}
	if (plat->uefi_charger || uefi_fdt.has_charger || charger_enabled) {
		dt_prop_u32(&w, "uefi-charger", 1u);
	}
	if (plat->ufs != 0) {
		dt_prop_u64(&w, "uefi-ufs-base", plat->ufs);
	}
	if (plat->ufs_irq != 0) {
		dt_prop_u32(&w, "uefi-ufs-irq", plat->ufs_irq);
	}
	if (uefi_fdt.found) {
		if (uefi_fdt.board_name[0] != 0) {
			dt_prop_str(&w, "uefi-board-name", uefi_fdt.board_name);
		}
		if (uefi_fdt.model[0] != 0) {
			dt_prop_str(&w, "uefi-board-desc", uefi_fdt.model);
		}
		if (uefi_fdt.soc[0] != 0) {
			dt_prop_str(&w, "uefi-soc", uefi_fdt.soc);
		}
		if (uefi_fdt.cpufreq_epss != 0) {
			dt_prop_u32(&w, "uefi-cpufreq-epss", (uint32_t)uefi_fdt.cpufreq_epss);
		}
		if (uefi_fdt.tlmm != 0) {
			dt_prop_u32(&w, "uefi-tlmm", (uint32_t)uefi_fdt.tlmm);
		}
		if (uefi_fdt.virtio_mmio != 0) {
			dt_prop_u32(&w, "uefi-virtio-mmio", (uint32_t)uefi_fdt.virtio_mmio);
			dt_prop_u32(&w, "uefi-virtio-transports",
			    uefi_fdt.virtio_transports ? uefi_fdt.virtio_transports : 32u);
		}
	}
	/*
	 * where the kernel is to start its other cores: the PAC keys first (secondary_cpu_entry), when the
	 * kernel has keys (kernel_pac_setup()). Without, its own reset vector: a core without pointer
	 * authentication (QEMU's cortex-a76) takes the keys' instructions for undefined ones.
	 */
	if (g_probe_keys_pa != 0) {
		dt_prop_u64(&w, "darwin,secondary-entry", (uint64_t)(uintptr_t)&secondary_cpu_entry);
	}
	/* the time now, by the firmware's clock (the kernel has no real-time clock driver) */
	uint64_t epoch = firmware_epoch();
	if (epoch != 0) {
		dt_prop_u64(&w, "boot-epoch", epoch);
	}
	/*
	 * More of what iBoot reports about the phone. MobileGestalt builds the device identifier
	 * (UDID) from the serial number, the chip ID and the two addresses; when one is missing it
	 * asks its helper for the factory data, is refused and waits forever (and lsd with it).
	 * This unit's own (unit.c): from the seed of identity=, or a random one.
	 */
	static const uint8_t no_behavior[16];
	dt_prop_u64(&w, "unique-chip-id", unit.ecid);
	dt_prop_u32(&w, "chip-id", 0x8015);
	dt_prop_u32(&w, "board-id", 0x06);
	dt_prop(&w, "mac-address-wifi0", unit.wifi_address, sizeof(unit.wifi_address));
	dt_prop(&w, "mac-address-bluetooth0", unit.bluetooth_address, sizeof(unit.bluetooth_address));
	if ((modem_requested || uefi_fdt.has_modem) && !modem_disabled) {
		dt_prop_u32(&w, "cellular-capable", 1u);
	}
	dt_prop(&w, "boot-manifest-hash", unit.manifest_hash, sizeof(unit.manifest_hash));
	dt_prop(&w, "software-behavior", no_behavior, sizeof(no_behavior));
	dt_prop_str(&w, "firmware-version", "iBoot-8422.100.650");
	dt_prop_u32(&w, "certificate-production-status", 1);
	dt_prop_u32(&w, "certificate-security-mode", 1);
	dt_prop_u32(&w, "effective-production-status-ap", 1);
	dt_prop_u32(&w, "effective-security-mode-ap", 1);
	dt_prop_u32(&w, "secure-boot", 1);
	/*
	 * The digest the boot chain uses and the security domain it is fused for, as iBoot reports them for the iPhone
	 * (A13: SHA2-384; 1, the production domain). libimage4 chooses its chip by them (_darwin_el0_query_chip): without
	 * the method it stopped every program linked with it, "non-sensical crypto hash method" -- cryptexd at each start.
	 */
	dt_prop_str(&w, "crypto-hash-method", "sha2-384");
	dt_prop_u32(&w, "security-domain", 1);
	dt_prop_u32(&w, "production-cert", 1);
	dt_prop_u32(&w, "development-cert", 0);
	dt_prop_u32(&w, "embedded-panic-log-size", PANIC_LOG_SIZE);
	/* An empty but well-formed NVRAM image: IOKit refuses to start without it. */
	static uint8_t nvram_image[NVRAM_BANK_SIZE];
	build_nvram_image(nvram_image);
	dt_prop_u32(&w, "nvram-bank-size", NVRAM_BANK_SIZE);
	dt_prop_u32(&w, "nvram-bank-count", 1);
	dt_prop_u32(&w, "nvram-current-bank", 0);
	dt_prop(&w, "nvram-proxy-data", nvram_image, sizeof(nvram_image));
	/*
	 * Where iBoot puts the properties of the boot manifest it booted with (its MANP). libimage4 opens the node as it
	 * starts (_darwin_el0_init: /chosen, /product, /defaults, /chosen/manifest-properties, in that order, each a panic
	 * if it is not there), so every program linked with it -- cryptexd first -- stopped with SIGTRAP before main, and
	 * launchd started it again, over and over. There is no manifest here: the node is there, with nothing in it, and
	 * a property asked of it is "not present", which libimage4 takes as it is (it asks for each one by name).
	 */
	dt_begin(&w, "manifest-properties");
	dt_end(&w);
	dt_begin(&w, "memory-map");
	/*
	 * "RAMDisk" becomes /dev/md0, the root (the kernel and launchd treat
	 * only md0 as a RAM disk boot); "RAMDisk1" becomes /dev/md1. With both
	 * images present the big resident one is the root and the payload's
	 * small one is the second disk.
	 */
	if (rd_size != 0 || rd1_size != 0) {
		uint64_t first[2] = { rd1_size != 0 ? rd1_pa : rd_pa, rd1_size != 0 ? rd1_size : rd_size };
		dt_prop(&w, "RAMDisk", first, sizeof(first));
	}
	if (rd_size != 0 && rd1_size != 0) {
		uint64_t second[2] = { rd_pa, rd_size };
		dt_prop(&w, "RAMDisk1", second, sizeof(second));
	}
	dt_end(&w);
	if (more_cores && plat->timeout_scale != 0) {
		/* multiplies every "machine timeout" of the kernel (machine_timeout_init_with_suffix()) */
		dt_begin(&w, "machine-timeouts");
		dt_prop_u32(&w, "global-scale", plat->timeout_scale);
		dt_end(&w);
	}
	dt_end(&w);

	/*
	 * What iBoot's device tree tells the kernel to do unless told otherwise. The compressor: an
	 * embedded kernel left to itself keeps it for the freezer alone, and with nothing being
	 * compressed the memory is gone twice as fast (2 = VM_PAGER_COMPRESSOR_NO_SWAP, as on a phone).
	 */
	dt_begin(&w, "defaults");
	dt_prop_u32(&w, "kern.vm_compressor", 2);
	if (plat->uart != 0) {
		dt_prop_u32(&w, "serial-device", UART_PHANDLE);    /* the console: the UART below (pe_serial.c) */
	}
	dt_end(&w);

	/* the product: screen class, artwork scale, name ... as on the real phone */
	dt_begin(&w, "product");
	dt_identity(&w, id.product.props, id.product.count, id.product.data);
	/*
	 * and its haptics: "closed-loop" (MobileGestalt's DeviceSupportsClosedLoopHaptics) makes Darwin play
	 * its vibrations and feedbacks as waveforms on the "Actuator" audio device (the audio plug-in
	 * hands them to the kernel's motor driver); without it Darwin looks for an IOKit vibration motor
	 * that the iPhone X does not have, and nothing vibrates.
	 */
	dt_begin(&w, "haptics");
	dt_identity(&w, id.haptics.props, id.haptics.count, id.haptics.data);
	dt_end(&w);
	/*
	 * and of its camera what is here: with torch=N the flash (MobileGestalt's camera-flash; without
	 * it Control Center has no flashlight); with cam=5 the node itself, for a camera there is (with it
	 * MobileGestalt's video-camera). The rest of the iPhone's camera is not here, nor said to be.
	 */
	if (torch_requested || camera_requested) {
		dt_begin(&w, "camera");
		if (torch_requested) {
			dt_identity_one(&w, id.camera.props, id.camera.count, id.camera.data, "flash");
		}
		dt_end(&w);
	}
	dt_end(&w);

	/*
	 * The buttons, as the iPhone 17 Pro's own device tree has them (DeviceTree.v53ap): home-button-type 2,
	 * no home button but the gesture -- MobileGestalt's HomeButtonType. Without the node Darwin 26 took the
	 * phone for one with a home button ("Press home to open" on the lock screen, instead of swiping up).
	 * No compatible: no driver matches it; the phone's real keys are the kernel's (bsd/dev/board/input/buttons.c).
	 */
	dt_begin(&w, "buttons");
	dt_prop_u32(&w, "home-button-type", 2);
	dt_prop_u32(&w, "opposed-power-vol-buttons", 1);
	dt_end(&w);

	/* IOKit publishes its NVRAM object on this node; without it IOKit asserts. */
	dt_begin(&w, "options");
	dt_end(&w);

	/* Panic log region: the last MB of the window, kept out of XNU's memory (memSize above). */
	uint64_t pram_reg[2] = { PANIC_LOG_BASE, PANIC_LOG_SIZE };
	memset((void *)PANIC_LOG_BASE, 0, PANIC_LOG_SIZE);
	dt_begin(&w, "pram");
	dt_prop(&w, "reg", pram_reg, sizeof(pram_reg));
	dt_end(&w);

	/*
	 * The processors. The first is the one the kernel starts on. With "cpus=N" in its
	 * arguments the kernel takes that one and the next N-1 of this list and starts them
	 * itself (PSCI CPU_ON); "cpumask=M" picks by position, bit 0 being the first. So the
	 * order matters: after the boot core come those whose numbers are nearest to its own
	 * (on the phone, where the kernel boots on the biggest core, 7: the other big ones
	 * 6, 5, 4, then the small ones 3, 2, 1). Only cores that are off are listed: the one
	 * this loader stays on while it watches is not the kernel's, nor any the firmware runs.
	 */
	uint64_t cpu_mpidr[8] = { kernel_mpidr };
	int cpu_count = 1, boot_core = (int)(kernel_mpidr >> plat->core_shift);

	if (more_cores) {
		for (int distance = 1; distance < plat->cores; distance++) {
			for (int side = 0; side < 2; side++) {
				int core = side == 0 ? boot_core + distance : boot_core - distance;
				uint64_t mpidr = (uint64_t)core << plat->core_shift;
				int64_t state;

				if (core < 0 || core >= plat->cores || mpidr == this_mpidr) {
					continue;
				}
				state = psci_call(PSCI_AFFINITY_INFO, mpidr, 0, 0);
				if (state == 1 || state == PSCI_NOT_SUPPORTED) {
					cpu_mpidr[cpu_count++] = mpidr;
				} else if (state >= 0) {
					print("core %x is not off (the firmware says %d): not the kernel's to take\n", mpidr, (uint64_t)state);
				}
			}
		}
		print("cores for the kernel, in the order it takes them:");
		for (int i = 0; i < cpu_count; i++) {
			print(" %x", cpu_mpidr[i]);
		}
		print("\n");
	}

	dt_begin(&w, "cpus");
	for (int i = 0; i < cpu_count; i++) {
		char name[5] = { 'c', 'p', 'u', (char)('0' + i), 0 };

		dt_begin(&w, name);
		dt_prop_str(&w, "device_type", "cpu");
		dt_prop_str(&w, "state", i == 0 ? "running" : "waiting");
		dt_prop_u32(&w, "reg", (uint32_t)cpu_mpidr[i]);
		dt_prop_u32(&w, "cpu-id", (uint32_t)i);
		dt_prop_u64(&w, "timebase-frequency", cntfrq);
		dt_prop_u64(&w, "fixed-frequency", cntfrq);
		dt_prop_u64(&w, "clock-frequency", 1800000000ULL);
		dt_prop_u64(&w, "bus-frequency", 100000000ULL);
		dt_prop_u64(&w, "memory-frequency", 100000000ULL);
		dt_prop_u64(&w, "peripheral-frequency", 24000000ULL);
		/* the kernel's Edge scheduler places threads by the cluster type: E for the slower cores, P for the rest
		 * (XNU's ml_parse_cpu_topology reads it as a number, 'E' or 'P') */
		if (plat->small_cores & (1u << ((cpu_mpidr[i] >> plat->core_shift) & 31))) {
			dt_prop_u32(&w, "small-core", 1);
			dt_prop_u32(&w, "cluster-type", 'E');
		} else {
			dt_prop_u32(&w, "cluster-type", 'P');
		}
		dt_end(&w);
	}
	dt_end(&w);

	dt_begin(&w, "arm-io");
	dt_prop_str(&w, "device_type", plat->name);
	dt_prop(&w, "ranges", ranges, sizeof(ranges));
	dt_prop_u32(&w, "#address-cells", 2);
	dt_prop_u32(&w, "#size-cells", 2);
	/*
	 * With cam=5, where MobileGestalt looks for the cameras (IODeviceTree:/arm-io/isp, its still-camera and
	 * rear-facing-camera, by which SpringBoard shows Camera.app): the iPhone's ISP node, of its
	 * properties only the camera at the back. Neither a compatible nor a device_type: no driver matches it.
	 */
	if (camera_requested) {
		dt_begin(&w, "isp");
		dt_prop_u32(&w, "camera-rear", 1);
		dt_end(&w);
	}
	dt_begin(&w, "gic");
	dt_prop_str(&w, "device_type", "interrupt-controller");
	dt_prop_str(&w, "compatible", "arm,gic-v3");
	uint64_t gic_reg[4] = { plat->gic_dist - plat->io_base, 0x10000, plat->gic_redist - plat->io_base,
	    plat->gic_redist_size ? plat->gic_redist_size : 0x100000 };
	dt_prop(&w, "reg", gic_reg, sizeof(gic_reg));
	if (plat->gic_redist_stride != 0) {
		dt_prop_u64(&w, "redistributor-stride", plat->gic_redist_stride);
	}
	dt_end(&w);
	if (plat->uart != 0) {
		dt_begin(&w, "uart0");
		dt_prop_str(&w, "device_type", "uart");
		dt_prop_str(&w, "compatible", "arm,pl011");
		dt_prop_u32(&w, "AAPL,phandle", UART_PHANDLE);
		reg2[0] = plat->uart - plat->io_base;
		reg2[1] = 0x1000;
		dt_prop(&w, "reg", reg2, sizeof(reg2));
		dt_prop_u32(&w, "boot-console", 1);
		dt_end(&w);
	}
	dt_end(&w);

	if ((modem_requested || uefi_fdt.has_modem) && !modem_disabled) {
		dt_begin(&w, "baseband");
		dt_prop_str(&w, "compatible", "apple,baseband-qcom");
		dt_prop(&w, "local-mac-address", unit.wifi_address, sizeof(unit.wifi_address));
		dt_end(&w);
	}

	dt_end(&w);

	if (w.overflow) {
		/* (boot_args are right after its room: a tree that went on would have written over them) */
		print("the device tree does not fit its %x bytes: the kernel is not started\n", dt_max);
		return 0;
	}
	uint32_t dt_len = (uint32_t)(w.cur - w.base);
	ba->deviceTreeP = dt_pa - slide;
	ba->deviceTreeLength = dt_len;
	print("device tree %x len %x, boot_args %x, top %x\n", dt_pa, (uint64_t)dt_len, ba_pa, top);
	print("cmdline: %s\n", ba->commandLine);
	if (kernel_mpidr != this_mpidr) {
		print("the kernel will run on core %x (this is core %x)\n", kernel_mpidr, this_mpidr);
	}
	print("jumping to %x\n", entry_va + slide);
	flush_log();
	/* From here on the kernel feeds the watchdog (boot-arg hv_wdt_pet, see loader_return.c in XNU). */
	wdt_set_ms(60000);

	/* --- hand off (UEFI is left resident, see loader_save_ctx) ------------ */
	if (loader_save_ctx() == 0) {
		/*
		 * On real hardware (under the Qualcomm hypervisor) dirty data-cache
		 * lines do not survive the MMU-off round trip. UEFI stays resident,
		 * so everything it owns must be written back to RAM first: clean
		 * every allocated region in the memory map, then this stack again.
		 */
		map_size = sizeof(map_buf);
		if (!EFI_ERROR(BS->get_memory_map(&map_size, map_buf, &map_key, &desc_size, &desc_ver))) {
			for (uint64_t off = 0; off < map_size; off += desc_size) {
				efi_memory_descriptor *d = (efi_memory_descriptor *)(map_buf + off);
				/* loader/boot-services/runtime code and data, ACPI tables; XNU's own window is handled below */
				if (d->phys_start >= win_base && d->phys_start < win_base + win_size) {
					continue;
				}
				if ((d->type >= 1 && d->type <= 6) || d->type == 9 || d->type == 10) {
					clean_mapped_dcache(d->phys_start, d->phys_start + (d->pages << 12));
				}
			}
		}
		uint64_t sp_now = (uint64_t)(uintptr_t)__builtin_frame_address(0);
		clean_dcache(sp_now - 0x2000, sp_now + 0x2000);
		flush_dcache(phys_base, top);
		if (checkpoint == CHECKPOINT_SELFTEST) {
			/* Do not enter the kernel at all: exercise only the return path. */
			jump_to_kernel((uint64_t)(uintptr_t)&loader_return_stub, 0);
		}
		if (kernel_mpidr != this_mpidr) {
			int64_t status = run_on_other_cpu(kernel_mpidr, entry_va + slide, ba_pa, kernel_live, slide, kernel_budget);

			wdt_set_ms(WDT_BITE_MS);
			if (status != 0) {
				/* a kernel that hung may have left its own transfer list in the controller */
				hc_take_back(status == OTHER_CPU_HUNG ? "the kernel hung" : "the kernel did not start");
			}
			if (status == OTHER_CPU_HUNG) {
				/* the kernel still has that core; what it logged can be had all the same */
				print("THE KERNEL HUNG on core %x: no sign of life for %d seconds; its log follows\n", kernel_mpidr,
				    (uint64_t)SILENCE_SECONDS);
				set_result("hung", loader_ctx[CTX_LOG_LEN], 0);
				write_logs((const char *)loader_ctx[CTX_LOG_PA], loader_ctx[CTX_LOG_LEN]);
				cores_left_on = 1;
				return 1;
			} else if (status != 0) {
				/* the kernel was told it would be on that core (return path, device tree): no second try */
				if (status == OTHER_CPU_NOT_STARTED) {
					print("core %x was started but never arrived\n", kernel_mpidr);
					cores_left_on = 1;      /* (it may yet: into a window the next kernel would be copied into) */
				} else {
					print("core %x did not start: PSCI error %d\n", kernel_mpidr, (uint64_t)-status);
				}
				set_result("no-such-core", (uint64_t)(status < 0 ? -status : status), 0);
				write_logs(NULL, 0);
				return 1;
			}
		} else {
			jump_to_kernel(entry_va + slide, ba_pa);
		}
	}

	/* --- the kernel came back ------------------------------------------- */
	touch_uefi_stop();
	wdt_set_ms(WDT_BITE_MS);
	hc_take_back("the kernel came back");   /* before anything here touches the storage */
	if (hc_known) {
		flush_dcache((uint64_t)(uintptr_t)&block_shared.kernel_native,
		    (uint64_t)(uintptr_t)&block_shared.kernel_native + sizeof(block_shared.kernel_native));
		print("ufs: the kernel put its own list in %d times and took it out %d times\n",
		    (uint64_t)block_shared.kernel_native.switched_in, (uint64_t)block_shared.kernel_native.switched_out);
	}
	if (block_write_requested) {
		print("ufs: %d writes into darwin, %d bytes, read back the same; %d refused\n", block_writes,
		    block_write_bytes, block_writes_refused);
	}
	/* ... and its other cores should all be off again: the next kernel cannot start one that is not -- the core it ran on as
	 * well, when that was not this one (it turns itself off after it has come back: a moment is given to it) */
	if (kernel_mpidr != this_mpidr) {
		int64_t state = 0;

		for (int tries = 0; tries < 100; tries++) {
			state = psci_call(PSCI_AFFINITY_INFO, kernel_mpidr, 0, 0);
			if (state == 1 || state == PSCI_NOT_SUPPORTED) {
				break;
			}
			BS->stall(1000);
		}
		if (state != 1 && state != PSCI_NOT_SUPPORTED) {
			print("THE KERNEL LEFT ITS OWN CORE %x RUNNING (the firmware says %d): restart before running another\n",
			    kernel_mpidr, (uint64_t)state);
			cores_left_on = 1;
		}
	}
	for (int i = 1; i < cpu_count; i++) {
		int64_t state = psci_call(PSCI_AFFINITY_INFO, cpu_mpidr[i], 0, 0);

		if (state != 1 && state != PSCI_NOT_SUPPORTED) {
			print("THE KERNEL LEFT CORE %x RUNNING (the firmware says %d): restart before running another\n", cpu_mpidr[i],
			    (uint64_t)state);
			cores_left_on = 1;
		}
	}
	/*
	 * What the kernel left is believed only where it can be: a word of its own inside its image, a buffer inside the RAM it
	 * was given (not the panic log at the top) -- a kernel that scribbled over its data must not have the loader read UEFI's
	 * memory, or fault, on the way back (and the log with it lost)
	 */
	uint64_t ram_lo = win_base, ram_size = win_size - PANIC_LOG_RESERVE;
#define KERNEL_WORDS(p, n)      ((p) >= kern_lo && (p) <= kern_hi && (n) <= kern_hi - (p))
#define IN_RAM(pa, n)           ((pa) >= ram_lo && (n) <= ram_size && (pa) - ram_lo <= ram_size - (n))
	recording_data = NULL;
	recording_len = 0;
	if (kernel_live != NULL && kernel_live->recording != 0 && checkpoint != CHECKPOINT_SELFTEST &&
	    KERNEL_WORDS(kernel_live->recording + slide, 16)) {
		const uint64_t *recording = (const uint64_t *)(kernel_live->recording + slide);

		if (recording[0] != 0 && recording[1] > 24 && recording[1] <= (1ULL << 30) && IN_RAM(recording[0], recording[1])) {
			recording_data = (const char *)recording[0];
			recording_len = recording[1];
			print("the kernel left a screen recording: %d bytes at %x\n", recording_len, recording[0]);
		}
	}
	sound_data = NULL;
	sound_len = 0;
	if (kernel_live != NULL && kernel_live->magic2 == KERNEL_LIVE_MAGIC2 && kernel_live->sound != 0 &&
	    checkpoint != CHECKPOINT_SELFTEST && KERNEL_WORDS(kernel_live->sound + slide, 16)) {
		const uint64_t *sound = (const uint64_t *)(kernel_live->sound + slide);

		if (sound[0] != 0 && sound[1] > 24 && sound[1] <= (1ULL << 30) && IN_RAM(sound[0], sound[1])) {
			sound_data = (const char *)sound[0];
			sound_len = sound[1];
			print("the kernel left a sound recording: %d bytes at %x\n", sound_len, sound[0]);
		}
	}
	const char *klog = (const char *)loader_ctx[CTX_LOG_PA];
	uint64_t klog_len = loader_ctx[CTX_LOG_LEN];
	uint64_t reason = loader_ctx[CTX_REASON];
	if (checkpoint == CHECKPOINT_SELFTEST) {
		print("return-path self test passed\n");
		set_result("selftest-ok", 0, 0);
		klog = NULL;
		klog_len = 0;
	} else {
		print("kernel returned: log at %x, %d bytes\n", (uint64_t)(uintptr_t)klog, klog_len);
		if (reason == 2) {
			print("STOPPED AT CHECKPOINT %d\n", loader_ctx[CTX_ESR]);
			set_result("checkpoint", loader_ctx[CTX_ESR], 0);
		} else if (reason == 1) {
			print("EARLY KERNEL EXCEPTION: esr=%x elr=%x far=%x lr=%x sp=%x\n", loader_ctx[CTX_ESR], loader_ctx[CTX_ELR],
			    loader_ctx[CTX_FAR], loader_ctx[CTX_LR], loader_ctx[CTX_KSP]);
			print("  (pa-va slide %x: subtract it from physical addresses to symbolicate)\n", slide);
			set_result("early-exception", 0, loader_ctx[CTX_ELR]);
			klog_len = klog_len > (1u << 20) ? 0 : klog_len;
		} else {
			set_result("returned", klog_len, 0);
		}
		if (klog != NULL && !IN_RAM((uint64_t)(uintptr_t)klog, klog_len)) {
			print("the kernel's log (%x, %x bytes) is not inside the RAM it was given: not read\n", (uint64_t)(uintptr_t)klog,
			    klog_len);
			klog = NULL;
			klog_len = 0;
		}
	}
#undef KERNEL_WORDS
#undef IN_RAM
	write_logs(klog, klog_len);
	return 1;
}
