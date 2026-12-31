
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

; The same for PAE (see x86/vmm/virt.c), if the CPU can do that and has NX. PAE's page tables only cover 2MB, so
; mapping the 4MB needs two of them, and it has four directories (the one for the kernel is the last).
global boot_pae_pdpt
global boot_pae_pd
global boot_pae_pt
boot_pae_pdpt: resb 4096
boot_pae_pd: resb 4096 * 4
boot_pae_pt: resb 4096 * 2

; 1 if the above are what is in use.
global x86_pae_enabled
x86_pae_enabled: resd 1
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
extern x86EarlyCpuInit
extern _kernel_end
global _start
_start:
	cli
	cld	

	; Bootloader info table. (CPUID clobbers EBX, so it is kept in EBP until the end.)
	mov ebp, [esp + 4]
	add ebp, 0xC0000000

	; Does the CPU have CPUID (can the ID flag in EFLAGS be changed), and PAE, and NX? Then (and only then) paging 
	; is PAE: NX is all that it is for here. This is the same as x86HasCpuid() and so on, which can't be called yet.
	pushfd
	pushfd
	pop eax
	mov ecx, eax
	xor eax, 0x00200000
	push eax
	popfd
	pushfd
	pop eax
	popfd
	xor eax, ecx
	test eax, 0x00200000
	jz .classic

	xor eax, eax
	cpuid
	cmp eax, 1
	jb .classic
	mov eax, 1
	cpuid
	test edx, (1 << 6)			; PAE
	jz .classic
	mov eax, 0x80000000
	cpuid
	cmp eax, 0x80000001
	jb .classic
	mov eax, 0x80000001
	cpuid
	test edx, (1 << 20)			; NX
	jz .classic

	; ---- PAE ----
	; Map the low 4MB of phys, as below: 2 tables of 512 entries, which are 8 bytes each (the upper half staying 0
	; as only addresses under 4GB are used).
	mov edi, boot_pae_pt - 0xC0000000
	xor esi, esi
	mov ecx, 1024

.paeMapNextPage:
	mov edx, esi
	or edx, 0x103			; present, writable, global
	mov [edi], edx
	add esi, 4096
	add edi, 8
	loop .paeMapNextPage

	; Identity map (in PD0), and put the mappings at 0xC0000000 (in PD3), for the same reason as below.
	mov [boot_pae_pd - 0xC0000000 + 0 * 4096 + 0 * 8], dword boot_pae_pt - 0xC0000000 + 3
	mov [boot_pae_pd - 0xC0000000 + 0 * 4096 + 1 * 8], dword boot_pae_pt - 0xC0000000 + 4096 + 3
	mov [boot_pae_pd - 0xC0000000 + 3 * 4096 + 0 * 8], dword boot_pae_pt - 0xC0000000 + 3
	mov [boot_pae_pd - 0xC0000000 + 3 * 4096 + 1 * 8], dword boot_pae_pt - 0xC0000000 + 4096 + 3

	; The entries of the pointer table can only have the present bit and an address.
	mov [boot_pae_pdpt - 0xC0000000 + 0 * 8], dword boot_pae_pd - 0xC0000000 + 0 * 4096 + 1
	mov [boot_pae_pdpt - 0xC0000000 + 1 * 8], dword boot_pae_pd - 0xC0000000 + 1 * 4096 + 1
	mov [boot_pae_pdpt - 0xC0000000 + 2 * 8], dword boot_pae_pd - 0xC0000000 + 2 * 4096 + 1
	mov [boot_pae_pdpt - 0xC0000000 + 3 * 8], dword boot_pae_pd - 0xC0000000 + 3 * 4096 + 1

	; PAE can only be turned on while paging is off, and NX has to be on in EFER before any entry has the bit.
	mov eax, cr4
	or eax, (1 << 5)
	mov cr4, eax

	mov ecx, 0xC0000080			; EFER
	rdmsr
	or eax, (1 << 11)			; NXE
	wrmsr

	mov [x86_pae_enabled - 0xC0000000], dword 1

	mov ecx, boot_pae_pdpt - 0xC0000000
	jmp .setDirectory

.classic:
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

	mov ecx, boot_page_directory - 0xC0000000

.setDirectory:
	; Set the page directory (or the pointer table, with PAE)
	mov cr3, ecx

	; Enable paging
	mov ecx, cr0
	or ecx, (1 << 31)
	or ecx, (1 << 16)		; enforce read-only pages in ring 0
	mov cr0, ecx

	mov ebx, ebp			; the info from the bootloader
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
	; Remove the identity paging and flush the TLB so the changes take effect. (With PAE, reloading CR3 also
	; reloads the pointer table's entries. The identity mapping is the first two entries of the first directory.)
	cmp [x86_pae_enabled], dword 0
	jne .removeIdentityPae
	mov [boot_page_directory], dword 0
	jmp .identityRemoved
.removeIdentityPae:
	mov [boot_pae_pd + 0 * 8], dword 0
	mov [boot_pae_pd + 1 * 8], dword 0
.identityRemoved:
	mov ecx, cr3
	mov cr3, ecx
	
	; Set the stack to the one we defined
	mov esp, stack_top

	call IsIntel386
	jc Fail386

	; The first CPU needs its per-CPU segment (FS), as the spinlocks and so on use it from the start. EBX has
	; the info from the bootloader, and is preserved by the C calling convention.
	call x86EarlyCpuInit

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
