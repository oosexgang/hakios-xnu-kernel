/*
 * Darwin arch/um: the kernel's atomics, for a processor with ARMv8.1's (LSE) and one without (ARMv8.0: a Cortex-A53,
 * A72 or A73, the Snapdragon 410 to 835).
 *
 * The kernel is compiled for ARMv8.2 without LSE and with -moutline-atomics (MACHINE_FLAGS_ARM64_UM, makedefs): each
 * atomic read-modify-write is a call of one of these, by the name and arguments LLVM gives them (compiler-rt's lse.S
 * has the same) --
 *
 *   __aarch64_casN_M(expected, desired, ptr)            N 1, 2, 4, 8: the old value
 *   __aarch64_cas16_M(expected lo, hi, desired lo, hi, ptr)
 *   __aarch64_swpN_M(value, ptr), __aarch64_ldaddN_M, _ldclrN_M, _ldeorN_M, _ldsetN_M
 *
 * with M relax, acq, rel or acq_rel. Where the processor has LSE (__aarch64_have_lse_atomics, set by um_start() from
 * the launcher's AT_HWCAP) a call is the one instruction; elsewhere the load-exclusive and store-exclusive loop an
 * ARMv8.0 compiler makes. Only x15, x16, x17 and the flags are changed besides the result.
 */

	.arch_extension lse

	.data
	.globl ___aarch64_have_lse_atomics
___aarch64_have_lse_atomics:
	.byte	0

	.text

/* (x16: whether to take the instruction) */
.macro LSE_OR_LOOP
	adrp	x16, ___aarch64_have_lse_atomics@PAGE
	ldrb	w16, [x16, ___aarch64_have_lse_atomics@PAGEOFF]
	cbz	w16, 1f
.endm

/* LD<op>: the old value in w0/x0, the operand in x0, the memory at x1 */
.macro RMW op, alu, size, bh, r, model, lsfx, ld, st
	.globl	___aarch64_\op\size\()_\model
	.p2align 3
___aarch64_\op\size\()_\model:
	LSE_OR_LOOP
	\op\lsfx\bh	\r\()0, \r\()0, [x1]
	ret
1:	mov	x16, x0
2:	\ld\bh	\r\()0, [x1]
	\alu	\r\()17, \r\()0, \r\()16
	\st\bh	w15, \r\()17, [x1]
	cbnz	w15, 2b
	ret
.endm

.macro SWP size, bh, r, model, lsfx, ld, st
	.globl	___aarch64_swp\size\()_\model
	.p2align 3
___aarch64_swp\size\()_\model:
	LSE_OR_LOOP
	swp\lsfx\bh	\r\()0, \r\()0, [x1]
	ret
1:	mov	x16, x0
2:	\ld\bh	\r\()0, [x1]
	\st\bh	w15, \r\()16, [x1]
	cbnz	w15, 2b
	ret
.endm

/* CAS: expected in x0 (the old value back there), desired in x1, the memory at x2; prep makes expected the access's
 * width (uxtb, uxth or mov), for the comparison with what the load zero-extends */
.macro CAS size, bh, r, prep, model, lsfx, ld, st
	.globl	___aarch64_cas\size\()_\model
	.p2align 3
___aarch64_cas\size\()_\model:
	LSE_OR_LOOP
	cas\lsfx\bh	\r\()0, \r\()1, [x2]
	ret
1:	\prep	\r\()16, \r\()0
2:	\ld\bh	\r\()0, [x2]
	cmp	\r\()0, \r\()16
	b.ne	3f
	\st\bh	w17, \r\()1, [x2]
	cbnz	w17, 2b
3:	ret
.endm

/* CASP: expected in x0:x1 (the old value back there), desired in x2:x3, the memory at x4. The pair read is written
 * back when it is not the one expected: a pair read alone is not single-copy atomic, the store that succeeds says it
 * was */
.macro CAS16 model, lsfx, ldp, stp
	.globl	___aarch64_cas16_\model
	.p2align 3
___aarch64_cas16_\model:
	LSE_OR_LOOP
	casp\lsfx	x0, x1, x2, x3, [x4]
	ret
1:	mov	x16, x0
	mov	x17, x1
2:	\ldp	x0, x1, [x4]
	cmp	x0, x16
	ccmp	x1, x17, #0, eq
	b.ne	3f
	\stp	w15, x2, x3, [x4]
	cbnz	w15, 2b
	ret
3:	\stp	w15, x0, x1, [x4]
	cbnz	w15, 2b
	ret
.endm

/* each memory order: the LSE instruction's suffix, and the loop's load and store */
.macro ORDERS kind, args:vararg
	\kind \args, relax, , ldxr, stxr
	\kind \args, acq, a, ldaxr, stxr
	\kind \args, rel, l, ldxr, stlxr
	\kind \args, acq_rel, al, ldaxr, stlxr
.endm

.macro RMW_SIZES op, alu
	ORDERS RMW, \op, \alu, 1, b, w
	ORDERS RMW, \op, \alu, 2, h, w
	ORDERS RMW, \op, \alu, 4, , w
	ORDERS RMW, \op, \alu, 8, , x
.endm

	RMW_SIZES ldadd, add
	RMW_SIZES ldclr, bic
	RMW_SIZES ldeor, eor
	RMW_SIZES ldset, orr

	ORDERS SWP, 1, b, w
	ORDERS SWP, 2, h, w
	ORDERS SWP, 4, , w
	ORDERS SWP, 8, , x

	ORDERS CAS, 1, b, w, uxtb
	ORDERS CAS, 2, h, w, uxth
	ORDERS CAS, 4, , w, mov
	ORDERS CAS, 8, , x, mov

	CAS16 relax, , ldxp, stxp
	CAS16 acq, a, ldaxp, stxp
	CAS16 rel, l, ldxp, stlxp
	CAS16 acq_rel, al, ldaxp, stlxp
