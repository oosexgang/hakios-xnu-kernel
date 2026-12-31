/*
 * Darwin GSI: the kernel's own memory read and written with a recovery, as machine_routines_asm.s's copyio
 * does on a phone: an access that faults (a zone's freed memory, say) returns EFAULT instead of panicking --
 * sleh.c's handle_kernel_abort() finds where it faulted in copyio_recover_table, and goes on at copyio_error
 * with x0 = EFAULT. gsi_copyio.c calls these for an address of the kernel's: the kernel's threads have it
 * mapped as the phone's TTBR1 maps it. (A process's memory is another process's, which gsi_copyio.c copies
 * through the process's pmap.)
 */
#include <machine/asm.h>
#include <arm64/asm.h>
#include <sys/errno.h>
#include <kern/ticket_lock.h>

.macro COPYIO_RECOVER_TABLE_SYM 	sym_name
	.align 3
	.pushsection __TEXT, __copyio_vectors, regular
	.private_extern EXT(\sym_name)
	.globl EXT(\sym_name)
LEXT(\sym_name)
	.popsection
.endmacro

.macro COPYIO_RECOVER_RANGE end_addr, recovery_addr = copyio_error
	.align	3
	.pushsection __TEXT, __copyio_vectors, regular
	.quad	Lcre_start_\@  - _copyio_recover_table
	.quad	\end_addr      - _copyio_recover_table
	.quad	\recovery_addr - _copyio_recover_table
	.popsection
Lcre_start_\@:
.endmacro

	COPYIO_RECOVER_TABLE_SYM	copyio_recover_table

	.text
	.align 2
copyio_error:
	POP_FRAME                       // (x0: the error, the exception's handler's)
	ARM64_STACK_EPILOG

/* int gsi_kcopy(const char *src, char *dst, vm_size_t len) */
	.text
	.align 2
	.globl EXT(gsi_kcopy)
LEXT(gsi_kcopy)
	ARM64_STACK_PROLOG
	PUSH_FRAME
	COPYIO_RECOVER_RANGE 2f
	cbz		x2, 2f
1:
	ldrb	w3, [x0], #1
	strb	w3, [x1], #1
	subs	x2, x2, #1
	b.ne	1b
2:
	mov		x0, #0
	POP_FRAME
	ARM64_STACK_EPILOG

/* int gsi_kload32(const uint32_t *src, uint32_t *dst) */
	.text
	.align 2
	.globl EXT(gsi_kload32)
LEXT(gsi_kload32)
	ARM64_STACK_PROLOG
	PUSH_FRAME
	COPYIO_RECOVER_RANGE 1f
	ldr		w8, [x0]
1:
	str		w8, [x1]
	mov		x0, #0
	POP_FRAME
	ARM64_STACK_EPILOG

/* int gsi_kload64(const uint64_t *src, uint64_t *dst) */
	.text
	.align 2
	.globl EXT(gsi_kload64)
LEXT(gsi_kload64)
	ARM64_STACK_PROLOG
	PUSH_FRAME
	COPYIO_RECOVER_RANGE 1f
	ldr		x8, [x0]
1:
	str		x8, [x1]
	mov		x0, #0
	POP_FRAME
	ARM64_STACK_EPILOG

/* int gsi_kstore32(uint32_t v, uint32_t *dst) */
	.text
	.align 2
	.globl EXT(gsi_kstore32)
LEXT(gsi_kstore32)
	ARM64_STACK_PROLOG
	PUSH_FRAME
	COPYIO_RECOVER_RANGE 1f
	str		w0, [x1]
1:
	mov		x0, #0
	POP_FRAME
	ARM64_STACK_EPILOG

/* int gsi_kstore64(uint64_t v, uint64_t *dst) */
	.text
	.align 2
	.globl EXT(gsi_kstore64)
LEXT(gsi_kstore64)
	ARM64_STACK_PROLOG
	PUSH_FRAME
	COPYIO_RECOVER_RANGE 1f
	str		x0, [x1]
1:
	mov		x0, #0
	POP_FRAME
	ARM64_STACK_EPILOG

/* int gsi_kwait32_if_equals(const uint32_t *src, uint32_t value): _copyin_atomic32_wait_if_equals()'s */
	.text
	.align 2
	.globl EXT(gsi_kwait32_if_equals)
LEXT(gsi_kwait32_if_equals)
	ARM64_STACK_PROLOG
	PUSH_FRAME
	COPYIO_RECOVER_RANGE 2f
	ldxr	w8, [x0]
2:
	cmp		w8, w1
	mov		x0, ESTALE
	b.ne	1f
	mov		x0, #0
	wfe
1:
	clrex
	POP_FRAME
	ARM64_STACK_EPILOG

/*
 * hw_lck_ticket_t hw_lck_ticket_reserve_orig_allow_invalid(hw_lck_ticket_t *lck): machine_routines_asm.s's -- a ticket
 * taken from a lock in memory that may have been freed meanwhile (a zone's element, read under SMR): the lock's word
 * as it was, or 0 when it is not a valid lock or its memory is gone (the recovery).
 */
	.text
	.align 2
	.globl EXT(hw_lck_ticket_reserve_orig_allow_invalid)
LEXT(hw_lck_ticket_reserve_orig_allow_invalid)
	ARM64_STACK_PROLOG
	PUSH_FRAME
	COPYIO_RECOVER_RANGE 7f, 9f
	mov		x8, x0
	mov		w9, #HW_LCK_TICKET_LOCK_INC_WORD
1:
	ldaxr	w0, [x8]
	tbz		w0, #HW_LCK_TICKET_LOCK_VALID_BIT, 9f
	add		w11, w0, w9
	stxr	w12, w11, [x8]
	cbnz	w12, 1b
7:
	POP_FRAME
	ARM64_STACK_EPILOG
9:
	clrex
	mov		w0, #0
	POP_FRAME
	ARM64_STACK_EPILOG

	/* (last in this file: the table's end) */
	COPYIO_RECOVER_TABLE_SYM	copyio_recover_table_end
