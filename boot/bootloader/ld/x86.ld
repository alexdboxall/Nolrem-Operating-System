OUTPUT_FORMAT("binary")

SECTIONS
{
	. = 0x8000;	
	
	.text BLOCK(4096) : ALIGN(4096)
	{
		*(.entrypoint)
		*(.text)
		*(.rodata)
	}
	
	.data BLOCK(4096) : ALIGN(4096)
	{
		*(.data)
	}

	.lockedtext BLOCK(4096) : ALIGN(4096)
	{
		*(.lockedtext)
		*(.lockedrodata)
	}
	
	.lockeddata BLOCK(4096) : ALIGN(4096)
	{
		*(.lockeddata)
	}
	
	.bss BLOCK(4096) : ALIGN(4096)
	{
		*(COMMON)
		*(.bss)
		*(.bootstrap_stack)
	}

	/*
	 * The kernel reclaims the page at 0xA000 at the end of its memory setup, and counts on the boot information
	 * (and everything that it points to in here: the video modes) to be in it. Nothing else is saved from this
	 * file, and BIOS.SYS is next at 0xC000.
	 */
	ASSERT(kboot_info == 0xA000, "kboot_info has to be the first thing at 0xA000")
	ASSERT(. <= 0xB000, "The bootloader's data no longer fits in the page at 0xA000")
		
	/DISCARD/ :
    {
        *(.comment)
    }
}