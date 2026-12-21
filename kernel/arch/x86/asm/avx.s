;
; x86/asm/avx.s - AVX, and the XSAVE area format used to hold everything that is enabled in XCR0
;
; CR4.OSXSAVE must be set before any of these (see cpu/fpu.c), and the CPU must have been checked for XSAVE/AVX.
;
section .text

global x86InitAvx
global x86GetXcr0
global x86XSave
global x86XRstor

; void x86InitAvx(void)
;       Turns on the x87, SSE and AVX state in XCR0 (AVX can't be on without the other two). Until this is done the
;       CPU faults on any AVX instruction.
x86InitAvx:
    mov eax, 7
    xor edx, edx
    xor ecx, ecx
    xsetbv
    ret

; uint64_t x86GetXcr0(void)
x86GetXcr0:
    xor ecx, ecx
    xgetbv
    ret

; void x86XSave(void* area, uint32_t mask_low, uint32_t mask_high)
;       'area' must be 64 byte aligned. 'mask' is which of the components enabled in XCR0 to save.
x86XSave:
    mov ecx, [esp + 4]
    mov eax, [esp + 8]
    mov edx, [esp + 12]
    xsave [ecx]
    ret

; void x86XRstor(void* area, uint32_t mask_low, uint32_t mask_high)
x86XRstor:
    mov ecx, [esp + 4]
    mov eax, [esp + 8]
    mov edx, [esp + 12]
    xrstor [ecx]
    ret
