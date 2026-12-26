/*
 * Darwin GSI: the one place a process of the system may make a system call of Linux's (gsi_linux.h).
 * The launcher reads this section's bounds from the image and the stub's seccomp filter lets through only
 * what comes from them.
 */
	.section	__TEXT_EXEC,__gsi_gate,regular,pure_instructions
	.p2align	14
	.globl	_gsi_linux_syscall
_gsi_linux_syscall:
	mov	x8, x0
	mov	x0, x1
	mov	x1, x2
	mov	x2, x3
	mov	x3, x4
	mov	x4, x5
	mov	x5, x6
	svc	#0
	ret

/* rt_sigreturn from the frame at x0: the way back from the kernel to the code a signal interrupted */
	.globl	_gsi_sigreturn
_gsi_sigreturn:
	mov	sp, x0
	mov	x8, #139
	svc	#0
	brk	#0

/*
 * long gsi_clone_thread(void *stack, void (*fn)(void *), void *arg): a thread of this process on stack (its
 * top), sharing everything (CLONE_VM | FS | FILES | SIGHAND | THREAD | SYSVSEM), which runs fn(arg) and
 * exits when it returns. The parent gets the thread's id, or -errno. (Not Bionic's pthread_create(): the
 * kernel's threads are no libc's, and their thread pointer is the kernel's.)
 */
	.globl	_gsi_clone_thread
_gsi_clone_thread:
	and	x0, x0, #~15
	stp	x1, x2, [x0, #-16]!
	mov	x1, x0
	mov	x0, #0x0f00
	movk	x0, #0x5, lsl #16
	mov	x2, xzr
	mov	x3, xzr
	mov	x4, xzr
	mov	x8, #220
	svc	#0
	cbz	x0, 1f
	ret
1:	ldp	x9, x0, [sp], #16
	mov	x29, xzr
	mov	x30, xzr
	msr	TPIDR_EL0, xzr
	blr	x9
	mov	x0, xzr
	mov	x8, #93
	svc	#0
	brk	#0

/*
 * long gsi_spawn(const char *path, char *const argv[], char *const envp[], void *stack): a process of its own that
 * runs path (osfmk/gsi/gsi_user.c: the stub). clone(CLONE_VM | CLONE_VFORK | SIGCHLD): the child shares this memory
 * on stack (its top) until it has called execve, and the parent waits until then. The child's pid, or -errno.
 */
	.globl	_gsi_spawn
_gsi_spawn:
	and	x3, x3, #~15
	stp	x0, x1, [x3, #-32]!
	str	x2, [x3, #16]
	mov	x1, x3
	mov	x0, #0x4111
	mov	x2, xzr
	mov	x3, xzr
	mov	x4, xzr
	mov	x8, #220
	svc	#0
	cbz	x0, 1f
	ret
1:	ldp	x0, x1, [sp]
	ldr	x2, [sp, #16]
	mov	x8, #221
	svc	#0
	mov	x0, #127
	mov	x8, #94
	svc	#0
	brk	#1

/*
 * void gsi_run_on(void *sp, void (*fn)(a, b, c, d), a, b, c, d): fn(a, b, c, d) on the stack sp (its top), with
 * no frame above it -- what was on the stack before is forgotten. fn does not return.
 */
	.globl	_gsi_run_on
_gsi_run_on:
	and	x0, x0, #~15
	mov	sp, x0
	mov	x29, xzr
	mov	x30, xzr
	mov	x16, x1
	mov	x0, x2
	mov	x1, x3
	mov	x2, x4
	mov	x3, x5
	blr	x16
	brk	#1

/*
 * void gsi_kstack_exit(uint32_t *gone): the end of a kernel stack's thread (gsi_thread.c), which says it is done
 * with the stack, and touches it no more: the stack may be freed the moment *gone is 1.
 */
	.globl	_gsi_kstack_exit
_gsi_kstack_exit:
	mov	w1, #1
	stlr	w1, [x0]
	mov	x0, xzr
	mov	x8, #93
	svc	#0
	brk	#1

/* the handlers' restorer (SA_RESTORER): Linux's own would come from the vDSO, outside the gate */
	.globl	_gsi_restorer
_gsi_restorer:
	mov	x8, #139
	svc	#0
	brk	#0
	.p2align	14
	.globl	_gsi_gate_end
_gsi_gate_end:
