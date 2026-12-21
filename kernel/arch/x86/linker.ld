ENTRY(_start)
OUTPUT_FORMAT("elf32-i386")

SECTIONS
{
	. = 0x10000;
	.lowram.text : {
		*(.lowram.text)
	}
	
	. += 0xC0000000;
	
	.text ALIGN(16) : AT (ADDR (.text) - 0xC0000000)
	{
		*(.text .text.*)
	
		. = ALIGN(8);
		
		start_ctors = .;
        *(SORT(.ctors*))  	/* Note the "SORT" */
        end_ctors = .;

		*(.dtors)

		*(.rodata)
		*(.data)

		*(.cold_text)

		. = ALIGN(4096);
		__start_ksecuredata = .;
		*(.ksecuredata)
		__end_ksecuredata = .;

		. = ALIGN(4096);
		__start_kuser = .;
		*(.kuser)
		*(.kuserrodata)
		__end_kuser = .;

		. = ALIGN(4096);
		__start_pageable = .;
		*(.pageable)
		*(.pageablerodata)
		__end_pageable = .;

		. = ALIGN(4096);
		__start_pageablekuser = .;
		*(.pageablekuser)
		*(.pageablekuserrodata)
		__end_pageablekuser = .;

		. = ALIGN(4096);
		__start_peruserdata = .;
		*(.kperuserdata)
		__end_peruserdata = .;

		. = ALIGN(4096);
	}
	
	/*
	 * The address of each place the compiler has left 4 bytes at the start of a function that is called indirectly
	 * (the 'indirect' macro in common.h). It is a section of its own as the compiler links each entry to the
	 * function's section, which the linker can only keep track of if the whole output section is like that.
	 * Nothing refers to it yet, so it must be KEEP (and so the symbols are for whatever will go through it).
	 */
	__patchable_function_entries ALIGN(4) : AT (ADDR (__patchable_function_entries) - 0xC0000000)
	{
		__start___patchable_function_entries = .;
		KEEP(*(__patchable_function_entries))
		__stop___patchable_function_entries = .;
	}

	.bss ALIGN(4096) : AT (ADDR (.bss) - 0xC0000000)
	{
		*(COMMON)
		*(.bss)
		*(.bootstrap_stack)
	}
	
	_kernel_end = .;
	
	/DISCARD/ :
    {
        *(.comment)
    }
}