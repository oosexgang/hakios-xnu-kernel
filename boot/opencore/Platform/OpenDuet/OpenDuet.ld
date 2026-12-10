/* OpenDuet: one image from address 0, position independent (OpenDuet.S applies its relocations). */
ENTRY(_head)
SECTIONS
{
	. = 0;
	.text : {
		KEEP(*(.text.head))
		*(.text .text.*)
	}
	. = ALIGN(16);
	.rodata : { *(.rodata .rodata.*) }
	. = ALIGN(8);
	.data.rel.ro : { *(.data.rel.ro .data.rel.ro.*) }
	.got : { *(.got .got.*) }
	.data : { *(.data .data.*) }
	. = ALIGN(8);
	.rela.dyn : {
		__rela_start = .;
		*(.rela .rela.*)
		__rela_end = .;
	}
	. = ALIGN(4096);
	/* zeros in the file too (OpenCore puts the payload right behind the image, never under its bss) */
	.bss : {
		__bss_start = .;
		*(.bss .bss.* COMMON)
		. = ALIGN(16);
		. = . + 0x10000;
		__stack_top = .;
		__bss_end = .;
	}
	. = ALIGN(4096);
	_image_end = .;
	/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.dynsym) *(.dynstr) *(.hash) *(.gnu.hash) *(.dynamic) *(.interp) }
}
