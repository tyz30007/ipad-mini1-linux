ENTRY(_start)
SECTIONS
{
	. = 0x80000000;
	.text : {
		*(.text.start)
		*(.text*)
	}
	.rodata : ALIGN(4) {
		*(.rodata*)
	}
	.data : ALIGN(4) {
		*(.data*)
	}
	. = ALIGN(4);
	__bss_start = .;
	.bss : {
		*(.bss*)
		*(COMMON)
	}
	. = ALIGN(4);
	__bss_end = .;

	/* Must stay under 0x8000 bytes so zImage loads cleanly at 0x80008000 */
	ASSERT(. <= 0x80008000, "p105-stage1 exceeds 32 KiB limit")
}
