/*
 * Darwin GSI: what the launcher (gsi/host) hands the kernel, and the layout both of them keep to
 * (doc/gsi/gsi-internals.md). Included by the launcher too: plain C, no kernel headers.
 */
#ifndef _GSI_BOOT_H_
#define _GSI_BOOT_H_

#include <stdint.h>

/*
 * The kernel's part of every process's address space (osfmk/mach/arm/vm_param.h: VM_MIN/MAX_KERNEL_ADDRESS):
 * the physical aperture, then the static region, then the kernel's own virtual memory to the end. (Below the
 * static region is what the VM leaves alone: kernel_map reserves all of it.)
 */
#define GSI_PHYSMAP_BASE        0x1000000000ULL         /* the physical aperture: all of the memory (64 GB at most) */
#define GSI_KERNEL_BASE         0x2000000000ULL         /* gVirtBase: where the memory's first page is in the static region */
#define GSI_KERNEL_LINK         0x2000004000ULL         /* the image's first segment (one page after: the low globals' page) */
#define GSI_KERNEL_END          0x6000000000ULL         /* VM_MAX_KERNEL_ADDRESS + 1: the kernel's own memory ends here */
#define GSI_DYNAMIC_END         GSI_KERNEL_END

/* the physical address of the memory's first byte (an offset into the memory file, as the kernel sees it) */
#define GSI_PHYS_BASE           0x80000000ULL

#define GSI_BOOT_MAGIC          0x31544f4f425347ULL     /* "GSBOOT1" */
#define GSI_HWCAP_ATOMICS       (1u << 8)               /* gsi_boot.hwcap: ARMv8.1's atomics (LSE) */

/* the descriptors every process of the system has (the stub's and the launcher's alike) */
#define GSI_FD_RAM              3                       /* the physical memory: a memfd */
#define GSI_FD_LOG              4                       /* the kernel's console */
#define GSI_FD_GPU              5                       /* the GPU's region, where there is one: a memfd (gsi_gpu.h) */
#define GSI_FD_SCANOUT          6                       /* the display's memory, where there is any: a dma-buf (struct gsi_display) */
/* the launcher's alone (close-on-exec): the disks it was given, the first here and the others after it (bsd/dev/gsi/gsi_disk.c) */
#define GSI_FD_DISK0            8
#define GSI_DISKS_MAX           8

/* the launcher's exit status when the kernel asks for the machine to be restarted (psci_system_reset()) */
#define GSI_EXIT_RESET          82

/* the host's signal that says a processor has an interrupt pending (osfmk/gsi/gsi_cpu.c): a real-time one Bionic leaves alone */
#define GSI_SIG_IRQ             40

struct gsi_boot {
	uint64_t magic;
	uint64_t boot_args;             /* (VA) the boot_args, in the static region, as iBoot's */
	uint64_t phys_base;             /* GSI_PHYS_BASE */
	uint64_t ram_size;              /* the memory file's size: the machine's memory */
	uint64_t virt_base;             /* GSI_KERNEL_BASE */
	uint64_t physmap_base;          /* GSI_PHYSMAP_BASE */
	uint64_t gate_start, gate_end;  /* (VA) the kernel's own system calls to Linux come from here alone */
	uint64_t stub_path;             /* (VA, a string) the program every process of the system starts as */
	uint32_t ncpus;                 /* the processors the kernel is given (the host's, as many as it has) */
	uint32_t host_page_size;
	int32_t ram_fd, log_fd;         /* the launcher's descriptors (GSI_FD_RAM, GSI_FD_LOG) */
	int32_t launcher_pid;
	uint32_t hwcap;                 /* Linux's AT_HWCAP (its low half): what the processors have (gsi_atomics.s: LSE) */
	uint64_t fault_report;          /* (in the launcher's process) void (*)(int sig, void *siginfo, void *ucontext): a fault
	                                 * the kernel cannot take, reported with the image's symbols, and the end */
	uint64_t fb_phys, fb_size;      /* the framebuffer (boot_args' Video): memory of the file past the machine's, 0 if none */
	uint64_t fb_ctl;                /* (in the launcher's process) its struct gsi_display */
	uint64_t gpu_phys, gpu_size;    /* the GPU's region (gsi_gpu.h): memory of GSI_FD_GPU, 0 if none */
	uint64_t scanout_phys, scanout_size;    /* the display's memory (struct gsi_display): of GSI_FD_SCANOUT, 0 if none */
	uint64_t midr;                  /* the first processor's MIDR_EL1, as Linux's sysfs or /proc/cpuinfo say it, 0 if
	                                 * they do not: what an MRS of it reads where Linux does not answer one (before 4.11) */
	uint64_t errata;                /* GSI_ERRATA_*: what some processor of the host is (gsi/host/midr.h) */
};

/* gsi_boot's errata: a processor is a Cortex-A53 (or Kryo 2xx Silver): its 843419 and 835769 (gsi_lse.h) */
#define GSI_ERRATA_A53          (1ull << 0)

/* the display's memory's first byte, as the kernel sees it: past the GPU's region and the most it can be (36 GB) */
#define GSI_SCANOUT_PHYS        0x900000000ULL

/*
 * The display (gsi/host/display.c). The framebuffer is memory of the memory file past the machine's, which the
 * kernel has as a phone's boot framebuffer (boot_args' Video: its text console, then its display driver draw on it);
 * a page after it is this, for the two of them. The kernel counts each frame its display driver has drawn in seq and
 * wakes the futex there (gsi_display_frame()); the launcher's display thread puts the picture on the panel.
 *
 * The display's memory, where the launcher has it (gsi_boot's scanout_*): a buffer of Android's display (a dma-buf of
 * ION's) that the panel's own display controller can fetch, every process of the system's memory too (GSI_FD_SCANOUT),
 * and the GPU's (darwin-gpud's kgsl has it for good: gsi_gpu.h's gsi_gpu_kgsl_page). The window server's frames are
 * made there (iokit's MiniIOSurfaceSetScanout()); one that is the whole of a frame is not drawn into the framebuffer at
 * all: the kernel says where it is (scan_*, before seq), and the launcher has the controller show it there, stretched
 * to the panel by its scaler -- as the display driver of a phone of Darwin's own shows it. Until the panel shows the
 * next frame the kernel keeps the window server from drawing into it: the launcher says which frame it has put on the
 * panel
 * (taken: seq's value for it, once its flip is done).
 *
 * Where the picture is a layer of SurfaceFlinger's, the display's memory is one buffer of Android's (darwin-sfshow's
 * AHardwareBuffer, BGRA, scan_row bytes a row) and a frame is shown as a part of it: the layer is given the buffer
 * with the frame's rectangle as its crop. A frame must then lie on the buffer's rows -- its first pixel at most
 * scan_row - 4 * width bytes into a row, and scan_row bytes a row -- which MiniIOSurfaceSetScanout() and the window
 * server's surfaces of the display's size keep to.
 */
struct gsi_display {
	volatile uint32_t seq;          /* frames drawn (a futex) */
	uint32_t width, height, stride; /* the framebuffer's: pixels, rows, bytes a row (32-bit BGRA) */
	uint32_t panel;                 /* 1 if the launcher shows it on a panel, 0 if nothing does */
	uint32_t shown;                 /* frames the launcher has put on the panel */
	uint32_t hz;                    /* the panel's refresh (its DRM mode's), 0 if not known */
	/* the frame seq counts: scan_stride 0, the framebuffer's; else one of the display's memory, at scan_offset in it,
	 * scan_width x scan_height pixels (BGRA), scan_stride bytes a row */
	volatile uint32_t scan_offset, scan_width, scan_height, scan_stride;
	volatile uint32_t taken;        /* (the launcher) seq's value for the frame on the panel now */
	volatile uint32_t scan_refused; /* (the launcher) the controller would not show one: the kernel draws them all again */
	/*
	 * The frame seq counts, where scan_gpu is not 0 (scan_stride 0 then): the window server's IOSurface of that number,
	 * whose picture the GPU holds -- darwin-gpud's OpenGL ES, in a buffer of Android's that darwin-sfshow has been given
	 * (gsi_gles.h's SURFACE): the layer on SurfaceFlinger shows that buffer as it is, and nothing is copied. gpu_show
	 * (the launcher's): 1 if it can show such a frame (a layer of SurfaceFlinger's, and gpud's GPU OpenGL ES).
	 */
	volatile uint32_t scan_gpu;
	uint32_t gpu_show;
	uint32_t scan_row;              /* (the launcher's) the display's memory's rows, which a frame must keep to; 0: any */
	/*
	 * The panel's light, as the kernel's backlight driver (bsd/dev/board/backlight.c, backend "host") wants it: 1 to
	 * 1000 of the panel's range, linear (the driver's curve already applied), 0 dark (the display off). The kernel
	 * writes it, then backlight_seq, and wakes seq's futex; the launcher puts it on the panel -- SurfaceFlinger's
	 * brightness where the picture is its layer, else the backlight's sysfs.
	 */
	volatile uint32_t backlight;
	volatile uint32_t backlight_seq;
	/*
	 * One of the panel's refreshes, in the host's counter (cntvct_el0), and their period in its ticks, as Android's
	 * Choreographer says them (darwin-sfshow, then the launcher); 0 while not known. The kernel times the window
	 * server's vsync by them: a timer of its own at the panel's rate drifts against the panel, and frames are then
	 * shown twice or not at all.
	 */
	volatile uint64_t vsync_at;
	volatile uint32_t vsync_ticks;
};

#endif /* _GSI_BOOT_H_ */
