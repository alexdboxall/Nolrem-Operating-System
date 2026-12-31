extern KeRegisterLowSideEntry
extern KeProcessResumeHighSide

section .text

; int ArchCallOnLowSide(entry, user_stack, ctxt, thr)
;
; Returns 0 once the user function has returned (its return value is left in
; `thr->low_side_result` by the `int 0x61` handler), or an errno if the call
; could not be made (in which case nothing has been changed).
;
; The frame this builds on the kernel stack, which ArchResumeHighSide unwinds:
;
;		[esp + 0]	old `kernel_stack_top`
;		[esp + 4]	saved EBP, EDI, ESI, EBX
;		[esp + 20]	saved EFLAGS (so IF is as the caller left it)
;		[esp + 24]	return address
global ArchCallOnLowSide
ArchCallOnLowSide:
	pushfd
	push ebx
	push esi
	push edi
	push ebp

	mov ebx, [esp + 5 * 4 + 4]	; Address
	mov ecx, [esp + 5 * 4 + 8]	; User ESP
	mov edx, [esp + 5 * 4 + 12]	; Context
	mov esi, [esp + 5 * 4 + 16]	; Current thr
	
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

	; KeRegisterLowSideEntry has pointed the TSS's ESP0 (and the thread's 
	; `kernel_stack_top`) at the stack we just built, so any interrupt, system 
	; call or fault in the user function will build its frame beneath it, 
	; rather than on top of it.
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
	popfd
	ret

section .kuser
ArchLowSideEntry:
	push edx
	call ebx
	add esp, 4
	int 0x61		; return to high side (should never return)
	int3			; die

global TryLowSide
TryLowSide:
	mov eax, 0xAABBCCDD
	jmp $

section .text

; void ArchResumeHighSide(struct thread* current_thr)
;
; This is already on the high side, but it resumes from where 
; ArchCallOnLowSide left off, so it returns 0 to *its* caller. The user 
; function's return value must already be in `thr->low_side_result`.
;
; A bit sketch, given it abandons the current stack frame - so must be at the 
; tail of whatever path it's called on (as it completely abandons the normal resume). 
global ArchResumeHighSide
ArchResumeHighSide:
	mov ebx, [esp + 4]		; EBX = curr thread
	mov esp, [ebx + 8]		; ESP = kernel_stack_top

	; old kernel stack top acts is next on stack, acts as arg.
	; (this also points the TSS's ESP0 back at it)
	call KeProcessResumeHighSide
	add esp, 4

	; We left the interrupt handler without popping its frame, so the segment
	; registers are as the user function had them. Put the kernel ones back (DS,
	; ES and FS were already reloaded by InterruptCommonHandler, but this is the
	; frame of the user function's own interrupt, so it must be FS as well).
	mov ax, 0x30			; the per-CPU segment
	mov fs, ax
	mov ax, 0x10
	mov gs, ax

	; The interrupt frame of the `int 0x61` that brought us here was abandoned, so the matching decrement of
	; irq_disable_counter in InterruptCommonHandler never happens: do it here. (It is back to what it was at the call,
	; and the POPFD below puts IF back to what it was then.)
	dec dword [fs:16]

	xor eax, eax			; success

	pop ebp
	pop edi
	pop esi
	pop ebx
	popfd					; interrupts etc. as they were at the call
	ret
