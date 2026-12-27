OUTPUT_FORMAT("elf32-i386")

/*
 * Drivers (and other modules) are linked as shared objects from address 0, and the kernel relocates them as their
 * pages are read in from the file (see dynlib/module.c and arch/x86/elf/modinfo.c).
 *
 * As in the kernel, what a driver has is locked in memory unless it says otherwise: the 'pageable' and
 * 'pageablerodata' macros (common.h) put code and read only data in .pageable and .pageablerodata, and those are
 * together in a region of their own, which starts and ends on a page, so that no page has both. The rest of
 * the code and read only data (.text, .rodata) is what stays in memory. ('export' needs nothing here: it is the
 * symbol's visibility, which the linker keeps in the symbol table, and that is where the kernel finds what a
 * driver offers, e.g. InitDriver().)
 *
 * The locked and the pageable code are in segments of their own (PHDRS below), and the pageable one is marked with
 * PF_PAGEABLE (an OS specific ELF flag, see elf.h). That is how the kernel tells them apart when it loads the module: it
 * reads in and pins everything that isn't marked, because that is what 'locked' means, and it has to be there before
 * it is needed (an interrupt handler can't wait for a page to come off the disk). The things that the linker makes
 * for the loader to read (the symbol table, the hash, the relocations) are never used from memory, so they are put in the
 * pageable segment, where they cost nothing.
 *
 * Each group of sections starts on its own page, so no page has two sets of permissions. The sections that the
 * linker makes for a shared object that are only read (.dynsym, .dynstr, .hash, .rel.dyn) aren't mentioned, and
 * the linker puts them after the code. .dynamic is written to, so it is with the data (the kernel will not load
 * a segment that can be both written to and run).
 *
 * The kernel's loader wants it linked with --build-id=none, and the relocations in .rel.dyn: that is what a shared
 * object has for code that isn't position independent, which is what a driver is (it is relocated as it is loaded,
 * so the link is made with '-z notext').
 */
/*
 * 0x100000 is PF_PAGEABLE, 0x200000 is PF_USEREXEC. Flags: 1 = X, 2 = W, 4 = R.
 *
 * What usermode may run (pageableuserexec, pageableuserrodata) is a segment of its own, as it is mapped a second time, into
 * every user address space that uses the driver (see 'Usermode' in module.h). The driver's own mapping of it is the kernel's
 * (not a user page: a CPU with SMEP won't let the kernel run from one), so it can't be in the pages of anything else.
 */
PHDRS
{
	locked		PT_LOAD FLAGS(5);
	pageable	PT_LOAD FLAGS(0x100005);
	userexec	PT_LOAD FLAGS(0x300005);
	data		PT_LOAD FLAGS(6);
	dynamic		PT_DYNAMIC FLAGS(6);
}

SECTIONS
{
	. = 0x0;	
	
	.text BLOCK(4096) : ALIGN(4096)
	{
		/* Nothing may be at address 0: the kernel takes a symbol with that address to be no symbol (it can't tell
		   it from one that isn't defined), so if the first function in the image was exported, it wouldn't be found. */
		LONG(0xCCCCCCCC)
		*(.text .text.*)
		*(.rodata .rodata.*)
		/* The next segment is on a page of its own even when there is no .pageable (that section is then empty, which
		   leaves what follows it, the hash and relocations, right after the end of this one: the loader would then see
		   two segments in one page and refuse the module). The last page of this segment is whole pages in memory anyway. */
		. = ALIGN(4096);
	} :locked

	.pageable BLOCK(4096) : ALIGN(4096)
	{
		*(.pageable)
		*(.pageablerodata .pageablerodata.*)
	} :pageable

	.gnu.hash	: { *(.gnu.hash) } :pageable
	.dynsym		: { *(.dynsym) } :pageable
	.dynstr		: { *(.dynstr) } :pageable
	.rel.dyn	: { *(.rel.dyn) } :pageable

	/* Code that usermode runs (pageableuserexec), and what it reads (pageableuserrodata): pages of their own, at the end of
	   the part that is not written to. (It is after the tables for the loader, as a segment has to be all in one piece.) */
	.userexec BLOCK(4096) : ALIGN(4096)
	{
		*(.pageablekuser)
		*(.pageablekuserrodata)
	} :userexec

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
