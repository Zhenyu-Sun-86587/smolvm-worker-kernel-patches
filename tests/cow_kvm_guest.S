/* SPDX-License-Identifier: GPL-2.0-only */
	.section .rodata
	.code16
	.globl cow_guest_write, cow_guest_read, cow_guest_end

/* BX points into the data memslot. AL supplies a store value. */
cow_guest_write:
	movb %al, (%bx)
cow_guest_read:
	movb (%bx), %al
	outb %al, $0xe9
	hlt
cow_guest_end:
	.section .note.GNU-stack,"",@progbits
