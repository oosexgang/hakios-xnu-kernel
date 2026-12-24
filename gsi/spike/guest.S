// A guest that does what Darwin's code does: system calls through svc #0x80 with the number in x16, its own
// TPIDR_EL0, a register of the FP unit kept across them, a stack that is not mapped until it is touched.
	.text
	.globl _start
_start:
	mov	x19, x0
	movz	x9, #0x1234
	msr	tpidr_el0, x9
	fmov	d8, #1.5
1:	mov	x16, #20
	svc	#0x80
	subs	x19, x19, #1
	b.ne	1b
	str	x0, [sp, #-16]!
	adr	x1, msg
	mov	x0, #1
	mov	x2, #(msg_end - msg)
	mov	x16, #4
	svc	#0x80
	mrs	x0, tpidrro_el0
	mrs	x1, tpidr_el0
	fmov	x2, d8
	mov	x16, #1
	svc	#0x80
	brk	#1
msg:	.ascii	"gsi-guest: hello from the guest\n"
msg_end:
