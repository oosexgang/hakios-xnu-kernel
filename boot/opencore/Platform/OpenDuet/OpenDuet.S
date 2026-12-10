/*
 * OpenDuet's start: an arm64 Linux image, as a Qualcomm phone's ABL boots one with `fastboot boot`.
 *
 * ABL decompresses the image, finds the device tree appended to it, puts its own values in that tree (the memory,
 * the command line, the reserved regions) and jumps to the image's first instruction with x0 = the tree, the MMU
 * and the data cache off, at EL1 (EL2 where there is no hypervisor; this then drops to EL1). What follows: the image
 * relocated to where it was put, its bss emptied, a stack, and C (OpenDuet.c), which never returns.
 */
	.section .text.head, "ax"
	.global _head
_head:
	b	start                   /* code0 */
	.long	0                       /* code1 */
	.quad	0                       /* text_offset */
	.quad	_image_end - _head      /* image_size: OpenCore makes it cover the payload behind the image */
	.quad	0xa                     /* flags: little endian, 4K pages, anywhere in RAM */
	.quad	0, 0, 0                 /* res2, res3, res4 */
	.ascii	"ARM\x64"               /* magic */
	.long	0                       /* res5 */

	/* 0x40: what OpenCore writes into the image when it packs it (OpenDuet.c, struct duet_config) */
	.global duet_config
duet_config:
	.ascii	"ODCF"
	.long	1                       /* version */
	.space	0xb8, 0

	.balign	0x100
start:
	msr	daifset, #0xf
	mov	x20, x0                 /* the device tree */
	mrs	x1, CurrentEL
	lsr	x1, x1, #2
	cmp	x1, #2
	b.ne	at_el1
	/* EL2: the kernel and the loader run at EL1. Its timers open to EL1, EL1 in AArch64, then down. */
	mrs	x1, cnthctl_el2
	orr	x1, x1, #3
	msr	cnthctl_el2, x1
	msr	cntvoff_el2, xzr
	mov	x1, #(1 << 31)
	msr	hcr_el2, x1
	ldr	x1, =0x30d00800         /* SCTLR_EL1: its RES1 bits, the MMU and caches off */
	msr	sctlr_el1, x1
	mov	x1, #0x3c5              /* EL1h, every interrupt masked */
	msr	spsr_el2, x1
	adr	x1, at_el1
	msr	elr_el2, x1
	eret

at_el1:
	ldr	x1, =0x30d00800
	msr	sctlr_el1, x1
	isb
	mov	x1, #(3 << 20)          /* CPACR_EL1.FPEN: floating point and SIMD for C and for the loader */
	msr	cpacr_el1, x1
	isb
	adr	x21, _head              /* where ABL put the image */

	/* relocated: every R_AARCH64_RELATIVE of the image made absolute */
	adrp	x2, __rela_start
	add	x2, x2, :lo12:__rela_start
	adrp	x3, __rela_end
	add	x3, x3, :lo12:__rela_end
1:	cmp	x2, x3
	b.hs	2f
	ldp	x4, x5, [x2]            /* offset, info */
	ldr	x6, [x2, #16]           /* addend */
	add	x2, x2, #24
	cmp	w5, #1027               /* R_AARCH64_RELATIVE */
	b.ne	1b
	add	x6, x6, x21
	str	x6, [x21, x4]
	b	1b
2:
	/* the bss emptied (it is in the image file too: the payload behind the image is never under it) */
	adrp	x2, __bss_start
	add	x2, x2, :lo12:__bss_start
	adrp	x3, __bss_end
	add	x3, x3, :lo12:__bss_end
3:	cmp	x2, x3
	b.hs	4f
	str	xzr, [x2], #8
	b	3b
4:
	adrp	x1, __stack_top
	add	x1, x1, :lo12:__stack_top
	mov	sp, x1
	adrp	x1, vectors
	add	x1, x1, :lo12:vectors
	msr	vbar_el1, x1
	isb
	mov	x0, x20
	mov	x1, x21
	bl	duet_main
5:	wfe
	b	5b

	.ltorg

/* the exception vectors: any fault of OpenDuet's ends in duet_fault (a red screen, the registers on the UART) */
	.balign	0x800
vectors:
	.irp	n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
	.balign	0x80
	mov	x0, #\n
	mrs	x1, esr_el1
	mrs	x2, elr_el1
	mrs	x3, far_el1
	b	duet_fault
	.endr

/* the loader's entry, called as UEFI calls a program: x0 the image's handle, x1 the system table */
	.text
	.global duet_call_image
duet_call_image:
	stp	x29, x30, [sp, #-16]!
	mov	x29, sp
	mov	x16, x2
	blr	x16
	ldp	x29, x30, [sp], #16
	ret

/* the MMU on: x0 the table, x1 TCR, x2 MAIR */
	.global duet_mmu_on
duet_mmu_on:
	msr	mair_el1, x2
	msr	tcr_el1, x1
	msr	ttbr0_el1, x0
	isb
	tlbi	vmalle1
	dsb	sy
	isb
	mrs	x0, sctlr_el1
	orr	x0, x0, #(1 << 0)       /* M */
	orr	x0, x0, #(1 << 2)       /* C */
	orr	x0, x0, #(1 << 12)      /* I */
	bic	x0, x0, #(1 << 1)       /* A: unaligned accesses allowed, as UEFI has them */
	msr	sctlr_el1, x0
	isb
	ic	iallu
	dsb	sy
	isb
	ret

/* the call to the firmware below: PSCI, by SMC or HVC as the tree says */
	.global duet_smc
duet_smc:
	smc	#0
	ret
	.global duet_hvc
duet_hvc:
	hvc	#0
	ret
