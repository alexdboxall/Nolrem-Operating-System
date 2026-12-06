extern KeRegisterLowSideEntry
extern KeProcessResumeHighSide

section .text

global ArchCallOnLowSide
ArchCallOnLowSide:
	push ebx
	push esi
	push edi
	push ebp

	mov ebx, [esp + 4 * 4 + 4]	; Address
	mov ecx, [esp + 4 * 4 + 8]	; User ESP
	mov edx, [esp + 4 * 4 + 12]	; Context
	mov esi, [esp + 4 * 4 + 16]	; Current thr
	
	push dword [esi + 8]		; old kernel stack top

	; after the IRETD, the kernel stack will be the same as it is here
	; we want the stack to go back to this afterward
	mov eax, esp

	push ecx	;preserve
	push edx	;preserve
	push eax	;arg 
	call KeRegisterLowSideEntry
	add esp, 4	;arg
	pop edx		;restore
	pop ecx		;restore
	test eax, eax
	jnz short .fail

	cli

	mov ax, 0x23
	mov ds, ax
	mov es, ax
	mov fs, ax
	mov gs, ax

	push 0x23
	push ecx
	push 0x202
	push 0x1B
	push ArchLowSideEntry

	iretd

.fail:
	add esp, 4	; old kernel stack top
	pop ebp
	pop edi
	pop esi
	pop ebx
	ret

section .kuser
ArchLowSideEntry:
	push edx
	call ebx
	add esp, 4
	int 0x61		; return to high side (should never return)
	int3			; die

section .text

; This is already on the high side, but it resumes from where it was
; 	`current_thr`, `retv` as argument
; A bit sketch, given it abandons the current stack frame - so must be at the 
; tail of whatever path it's called on (as it completely abandons the normal resume). 
global ArchResumeHighSide
ArchResumeHighSide:
	mov ebx, [esp + 4]		; EBX = curr thread
	mov edi, [esp + 8]		; EDI = retv (can't be in EAX yet due to the `CALL`)
	mov esp, [ebx + 8]		; ESP = kernel_stack_top

	; old kernel stack top acts is next on stack, acts as arg.
	call KeProcessResumeHighSide
	add esp, 4

	mov eax, edi			; move return value over now that EAX is safe to use
	pop ebp
	pop edi
	pop esi
	pop ebx
	ret
    
