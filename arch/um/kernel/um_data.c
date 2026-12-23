/*
 * Darwin arch/um: the variables the machine's boot code (arm_init.c, arm_vm_init.c, start.s) and its pmap
 * define for the rest of the kernel, which the machine configuration UM does not build (its pmap it does:
 * osfmk/arm/pmap). um_start.c sets them.
 */
/*
 * (No kernel headers: the types are those the users of each declare, some of them differently from one
 * another; what matters is the size.)
 */
#include <stdint.h>
#include <stdbool.h>

typedef unsigned long vm_offset_t;
typedef uint64_t pmap_paddr_t;
typedef uint32_t ppnum_t;

/* arm_init.c (const_boot_args and BootArgs: um_start.c) */
int             debug_task;
bool            static_kernelcache = false;
uint64_t        xcall_ack_timeout_abstime;
bool            serial_console_enabled = false;
unsigned int    page_shift_user32;
uint64_t        gDramBase, gDramSize;
ppnum_t         pmap_first_pnum;
int             pc_trace_buf[1024];
int             pc_trace_cnt = 1024;

/* arm_vm_init.c */
vm_offset_t     gVirtBase, gPhysBase, gPhysSize;
unsigned long   mem_size, mem_actual, sane_size;
uint64_t        max_mem, max_mem_actual;
vm_offset_t     physmap_base, physmap_end, static_memory_end;
pmap_paddr_t    avail_start, avail_end, first_avail;
vm_offset_t     segTEXTEXECB, segLINKB, segLOWESTTEXT, segPRELINKTEXTB;
unsigned long   segSizeTEXTEXEC, segSizePRELINKTEXT;
vm_offset_t     vm_kernel_slide, vm_kernel_slid_base, vm_kernel_slid_top, vm_kernel_stext;
vm_offset_t     vm_kext_base;
vm_offset_t     vm_kernel_builtinkmod_text, vm_kernel_builtinkmod_text_end;
pmap_paddr_t    arm_vm_kernelcache_phys_start, arm_vm_kernelcache_phys_end;
int             PAGE_SHIFT_CONST;


/* the Darwin loader's (loader_return.c), whose answers here are "no loader" */
uint64_t        loader_recording[3];
uint64_t        loader_sound[3];
