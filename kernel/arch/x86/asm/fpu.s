;
; x86/asm/fpu.s - x87 FPU (and MMX, which shares its registers)
;
; Only call these once the CPU has been checked for the feature in question (see cpu/fpu.c): on a CPU without it
; they would raise an exception.
;
section .text

global x86ProbeX87
global x86InitX87
global x86InitMmx
global x86FnSave
global x86FrStor

; bool x86ProbeX87(void)
;       Whether there is an x87 FPU. This has to work with no CPUID, so it is the classic test: initialise it,
;       and see if a status word and control word that only an FPU would write come back. CR0.EM and CR0.TS
;       must both be clear when this is called, or the instructions fault rather than being ignored.
x86ProbeX87:
    fninit
    mov eax, 0x5A5A5A5A
    fnstsw ax                       ; with no FPU this leaves AX alone
    test al, al                     ; after FNINIT the status word is 0
    jnz short .none

    sub esp, 4
    mov dword [esp], 0x5A5A5A5A
    fnstcw [esp]                    ; likewise, this leaves the memory alone
    mov eax, [esp]
    add esp, 4
    and eax, 0x103F                 ; after FNINIT the control word is 0x037F
    cmp eax, 0x003F
    jne short .none

    mov eax, 1
    ret
.none:
    xor eax, eax
    ret

; void x86InitX87(void)
;       Back to the power on state: all exceptions masked, extended precision, and an empty register stack.
x86InitX87:
    fninit
    ret

; void x86InitMmx(void)
;       Marks the (shared with x87) registers as empty, in case something left them looking like MMX state.
x86InitMmx:
    emms
    ret

; void x86FnSave(void* area)
;       Saves the x87/MMX state in the old 108 byte format, which doesn't need to be aligned. This also
;       initialises the FPU afterwards.
x86FnSave:
    mov eax, [esp + 4]
    fnsave [eax]
    ret

; void x86FrStor(void* area)
x86FrStor:
    mov eax, [esp + 4]
    frstor [eax]
    ret
