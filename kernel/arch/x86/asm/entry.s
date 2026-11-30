
;
; x86/asm/entry.s - Kernel Entry Point
;
; Provides the entry point to the kernel '_start', which gets jumped to by the
; bootloader.
;
	
; The initial kernel stack.
section .bss

; We need temporary bootstrap paging structures so we can get the kernel into
; high memory. With the below, we can map 4MB of memory, so the kernel can be 
; 3MB at most as it gets loaded at 1MB). We will replace and free these paging
; structures later in the kernel proper. 
align 4096
global boot_page_directory
global boot_page_table1
boot_page_directory: resb 4096
boot_page_table1: resb 4096
global stack_bottom
global stack_top
stack_bottom:
resb 8 * 1024
stack_top:

; The start of the kernel itself - this will be called by the bootloader.
; This is loaded at 1MB, not at 0xC0000000 + 1MB, so it must go in a special
; section. Information from the bootloader is in EBX, so we must preserve it!
section .lowram.text
extern KeInitKernel
extern _kernel_end
global _start
_start:
	cli
	cld	

	; Bootloader info table
	mov ebx, [esp + 4]
	add ebx, 0xC0000000
	
	; Map the low 4MB of phys to 0xC0000000.
	
	; Set up a loop to fill in the page table.
	mov edi, boot_page_table1 - 0xC0000000
	xor esi, esi
	mov ecx, 1024

.mapNextPage:
	mov edx, esi
	or edx, 0x103			; make the page present and writable
							; we set 'global' too, later we can set a bit in CR4
							; for this to take effect. note the i486 doesn't
							; support the global flag, but it ignores this bit
							; anyway so it's fine to set here.
.keep:
	mov [edi], edx

.incrementPage:
	add esi, 4096
	add edi, 4
	loop .mapNextPage

.endMapping:
	; Identity map and put the mappings at 0xC0000000. This way we won't page 
	; fault before we jump over to the kernel in high memory (we're at 1MB)
	mov [boot_page_directory - 0xC0000000 + 0], dword boot_page_table1 - 0xC0000000 + 3 + 256
	mov [boot_page_directory - 0xC0000000 + 768 * 4], dword boot_page_table1 - 0xC0000000 + 3 + 256

	; Set the page directory
	mov ecx, boot_page_directory - 0xC0000000
	mov cr3, ecx

	; Enable paging
	mov ecx, cr0
	or ecx, (1 << 31)
	or ecx, (1 << 16)		; enforce read-only pages in ring 0
	mov cr0, ecx

	lea ecx, KernelEntryPoint
	jmp ecx
.end:

section .data

global vesa_pitch
global vesa_width
global vesa_height
global vesa_depth
global vesa_framebuffer

vesa_depth db 0
vesa_framebuffer dd 0
vesa_width dw 0
vesa_height dw 0
vesa_pitch dw 0

section .pageable

; The proper entry point of the kernel. Assumes the kernel is mapped into memory
; at 0xC0010000.
KernelEntryPoint:
	; Remove the identity paging and flush the TLB so the changes take effect
	mov [boot_page_directory], dword 0
	mov ecx, cr3
	mov cr3, ecx
	
	; On x86, we'll store the current CPU number in the DR3 register (so user 
	; code cannot modify it). Set it correctly now.
	xor eax, eax
	mov dr7, eax
	mov dr3, eax

	; Set the stack to the one we defined
	mov esp, stack_top

	call IsIntel386
	jc Fail386

	; Call the kernel main function, passing it in the table given to us by the
	; bootloader.
	push ebx
	call KeInitKernel

	; We should never get here, but halt just in case
	cli
	hlt
	jmp $
	
global IsIntel386
IsIntel386:
    pushfd                      ; Save original EFLAGS
    pushfd                      ; Push EFLAGS again to read into EAX
    pop eax                     ; Get EFLAGS into EAX
    
    mov ecx, eax                ; Save original EFLAGS in ECX for comparison
    xor eax, 0x00040000         ; Flip the AC bit (Bit 18: 0x40000)
    
    push eax                    ; Push modified EFLAGS onto stack
    popfd                       ; Load modified value into EFLAGS register
    
    pushfd                      ; Push current EFLAGS back onto stack
    pop eax                     ; Get current EFLAGS into EAX
    
    popfd                       ; Restore the CPU's original state
    
    xor eax, ecx                ; XOR original and modified EFLAGS
    and eax, 0x00040000         ; Check if the AC bit actually changed
    
    jnz .is_i486
    
.is_i386:
    stc
    ret

.is_i486:
	clc
    ret

Fail386:
	mov edi, 0xC00B8000
	mov ax, 0x0F00
	mov ecx, 4000
	rep stosb

	mov ebx, 0xC00B8000 / 2 + 82
	mov esi, fail_386_msg
.again:
	lodsb
	test al, al
	jz short $
	mov [ebx + ebx], ax
	inc ebx
	jmp short .again

fail_386_msg db "Nolrem requires an i486 or later processor", 0


section .text

global ArchGetBootThreadStackBase
global ArchGetBootThreadStackSize

ArchGetBootThreadStackBase:
	mov eax, stack_bottom
	ret

ArchGetBootThreadStackSize:
	mov eax, stack_top
	sub eax, stack_bottom
	ret
