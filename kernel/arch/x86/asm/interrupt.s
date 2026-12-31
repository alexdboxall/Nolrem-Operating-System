
;
; x86/asm/interrupt.s - Interrupt Handling
;
; Provides the common handler function for all of the different interrupts the
; CPU will receive. The specific handlers are generated in x86/cpu/vectors.py.
;

section .text
extern x86HandleInterrupt

global InterruptCommonHandler
InterruptCommonHandler:
    pushad
	push ds
    push es
    push fs
    push gs

    mov ax, 0x10
	mov ds, ax
    mov es, ax
	mov ax, 0x30        ; reload per-CPU segment - user might have changed it
	mov fs, ax

	; Everything that enters the kernel here (all the gates are interrupt gates) has had IF cleared by the CPU, so
	; count it as one more thing that is holding the interrupts off. That keeps 'IF is set exactly when
	; irq_disable_counter is 0' true for all of the C code below, and is what lets KeReleaseIrqPrevent() know
	; whether it should turn them back on without having to remember what they were. (16 is the offset of
	; irq_disable_counter in struct cpu_data, which is checked in cpu.c.)
	inc dword [fs:16]

	; Clear alignment check and single step flags.
	pushf
	and dword [esp], ~0x00040100    ; Clear bit 8 (TF) and bit 18 (AC)
	popf
	
    ; Do NOT enable interrupts here - let the Irql stuff work its magic. Unholy
    ; demons will haunt you if you do (e.g. corrupting `cr2` if a timer 
    ; interrupt happens to switch one page-faulting thread to another one which
    ; is just about to page fault (when it switches back to the first, `cr2`
    ; would have been overwritten with the one for the second). 
	
    push esp
	cld
    call x86HandleInterrupt
    add esp, 4

    ; The matching decrement. (FS is still the per-CPU segment, of the CPU we are on now, which is not necessarily
    ; the one we entered on if the thread was switched away and then resumed elsewhere. The counter is swapped
    ; with the thread, so it has this frame's increment in it wherever it is.) The IRET restores IF from the frame.
    dec dword [fs:16]

    pop gs
    pop fs
    pop es
    pop ds
    popad

    ; Skip over the error code and interrupt number (we can't pop them
    ; anywhere, as the registers have already been restored)
    add esp, 8
    iretd

