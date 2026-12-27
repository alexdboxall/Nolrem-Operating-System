OUTPUT_FORMAT("elf32-i386")

/*
 * Programs for usermode: the same as userdll.ld (see that), except that they are linked to be at 4MiB, which is where the
 * kernel puts them (and doesn't move them from): the addresses in the image are the ones it has when it runs. It is
 * still made as a shared object (so the linker writes the relocations for what it imports, which is what the kernel does
 * as it loads the pages). The ones for where it is are there too (R_386_RELATIVE), and as it is always loaded at the
 * address it is linked for, they add 0.
 *
 * 0x100000 is PF_PAGEABLE and 0x400000 is PF_USERIMAGE (which is what makes a module one that is for usermode; it is on
 * every segment). Flags: 1 = X, 2 = W, 4 = R. The code can be run and not written, and what is read is not run.
 */
PHDRS
{
	executable	PT_LOAD FLAGS(0x500005);
	pageable	PT_LOAD FLAGS(0x500004);
	data		PT_LOAD FLAGS(0x400006);
	dynamic		PT_DYNAMIC FLAGS(6);
}

SECTIONS
{
	/* Where a program is loaded, always (ARCH_USER_APP_BASE in config.h). */
	. = 0x400000;
	
	.text BLOCK(4096) : ALIGN(4096)
	{
		/* Nothing may be at address 0: the kernel takes a symbol with that address to be no symbol (it can't tell
		   it from one that isn't defined), so if the first function in the image was exported, it wouldn't be found. */
		LONG(0xCCCCCCCC)
		*(.text .text.*)
		*(.pageable)
		*(.pageablekuser)
		. = ALIGN(4096);
	} :executable

	.rodata BLOCK(4096) : ALIGN(4096)
	{
		*(.pageablerodata .pageablerodata.*)
		*(.pageablekuserrodata)
		*(.rodata .rodata.*)
	} :pageable

	.gnu.hash	: { *(.gnu.hash) } :pageable
	.dynsym		: { *(.dynsym) } :pageable
	.dynstr		: { *(.dynstr) } :pageable
	.rel.dyn	: { *(.rel.dyn) } :pageable

	.dynamic BLOCK(4096) : ALIGN(4096)
	{
		*(.dynamic)
	} :data :dynamic

	/* All writable, so they share pages: this is pinned memory, and a page each for .dynamic, .data and .bss would be
	   three pages for what is often a few hundred bytes. (The loader zeroes whatever of the last page the file doesn't
	   fill, and .bss is not in the file.) */
	.data :
	{
		*(.data .data.*)
	} :data
	
	/*
	 * The address of each place the compiler has left 4 bytes at the start of a function that is called indirectly
	 * (the 'indirect' macro in common.h). They are in the data (the loader gives each one its address, as it does for
	 * every pointer in the data), and a section of their own as the compiler links each one to the function's section.
	 * It must be KEEP, as nothing in the module refers to it. The kernel finds it by the two symbols (so they are not hidden),
	 * to put in what is read in from the file after the pad is wanted: see KeLoadModuleIndirectEntries() in dynlib/module.c.
	 */
	__patchable_function_entries ALIGN(4) :
	{
		__start___patchable_function_entries = .;
		KEEP(*(__patchable_function_entries))
		__stop___patchable_function_entries = .;
	} :data

	.bss :
	{
		*(COMMON)
		*(.bss .bss.*)
		*(.bootstrap_stack)
	} :data
		
	/DISCARD/ :
    {
        *(.comment)
        *(.note.GNU-stack)
        /* Nothing unwinds the stack. A driver gets this from libgcc (e.g. the 64 bit division that ACPICA uses), and as the
           script doesn't place it, the linker would put it after .text, in the same pages as .pageable. */
        *(.eh_frame)
    }
}
