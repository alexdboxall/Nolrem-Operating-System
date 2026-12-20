
global x86GetRDRAND

; Assumed that caller has already checked RDRAND exists.

; uint64_t x86GetRDRAND(void)
;       Low 32 bits of result have the rand.
;       High 32 bits have success flag. Bit 32 set on success, clear on fail.
x86GetRDRAND:
    xor edx, edx
    mov ecx, 100
.retry:
    rdrand eax
    jc short .success
    loop .retry 
.fail:
    ret
.success:
    inc edx
    ret