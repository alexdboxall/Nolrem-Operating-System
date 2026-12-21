;
; x86/asm/sse.s - SSE, and the FXSAVE format that holds x87, MMX and SSE state together
;
; CR4.OSFXSR must be set before any of these (see cpu/fpu.c), and the CPU must have been checked for FXSR/SSE.
;
section .text

global x86InitSse
global x86FxSave
global x86FxRstor

; void x86InitSse(void)
;       Sets MXCSR to the power on state, which is all SIMD exceptions masked, and round to nearest.
x86InitSse:
    sub esp, 4
    mov dword [esp], 0x1F80
    ldmxcsr [esp]
    add esp, 4
    ret

; void x86FxSave(void* area)
;       'area' must be 16 byte aligned, and 512 bytes.
x86FxSave:
    mov eax, [esp + 4]
    fxsave [eax]
    ret

; void x86FxRstor(void* area)
x86FxRstor:
    mov eax, [esp + 4]
    fxrstor [eax]
    ret
