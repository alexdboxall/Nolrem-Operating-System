# Makes vectors.s: the entry points that the IDT points to, for vectors 0 up to and including 0x61 (97). That is the
# last of what is used: the exceptions, the IRQs (32 onwards), and the system call (0x60) and its return (0x61).
# The IDT stops there too (IDT_VECTORS in idt.c, which must be the same), so any other vector is a general protection fault.
#
# Each of them starts with 4 NOP bytes, which are the room for an ENDBR32. With indirect branch tracking on, the CPU
# wants an ENDBR at the start of anything that an interrupt, exception or system call (they all come through the IDT)
# goes to, as it does at the target of an indirect call. See x86/cpu/indirect.c, which fills in what is there (and,
# as it is the same for all of them, it is told where they are the same way as it is for functions: by the address
# of each being in the __patchable_function_entries section, which is what 'indirect' in common.h is for).
#
# As they are not all the same size or in a regular pattern, the address of each is in a table (isr_vectors), and
# that is what is used to fill in the IDT.
#
# A vector that doesn't have an error code from the CPU has one pushed for it (the same as the vector number), so
# they all look the same to InterruptCommonHandler: [error code] [vector number] are on the stack. The ones that
# do are 8 (double fault), 10 - 14 (invalid TSS, segment not present, stack fault, general protection fault,
# page fault), 17 (alignment check), 21 (control protection) and 30 (security exception).

VECTORS = 0x62
GROUP = 8       # how many entries are before the code that they all share (that has to be within a short jump)

has_error_code = lambda i: i in (8, 10, 11, 12, 13, 14, 17, 21, 30)

output = '; Do not edit - this file was generated automatically!\n\n'
output += 'section .pageable\n'
output += 'global isr_vectors\n'
output += 'isr_vectors:\n'
for i in range(VECTORS):
    output += '    dd isrx{}\n'.format(i)

output += '\nsection .text\n'
output += 'extern InterruptCommonHandler\n\n'

for i in range(VECTORS):
    output += 'isrx{}:\n'.format(i)
    output += '    times 4 nop\n'
    output += '    push byte {}\n'.format(i if i < 128 else i - 256)
    last_of_group = i % GROUP == GROUP - 1 or i == VECTORS - 1
    if has_error_code(i):
        output += '    jmp InterruptCommonHandler\n\n'
    elif not last_of_group:
        output += '    jmp short thunk{}\n\n'.format(i // GROUP)
    else:
        # the last one of a group (or the last one there is) falls through to the code that is next
        output += '\n'

    if last_of_group:
        output += 'thunk{}:\n'.format(i // GROUP)
        # we were sneaky, and in the isrx handlers just pushed the INT num,
        # but we needed to push an error code before it. the sneaky trick
        # is we don't care what the error code is, so we can just push the
        # same value *again!*. this gives error code = INT num both on the
        # stack.
        output += '    push dword [esp]\n'
        output += '    jmp InterruptCommonHandler\n\n'

# Where the 4 bytes at the start of each are, as for the functions that the compiler does this for.
output += 'section __patchable_function_entries progbits alloc write noexec align=4\n'
for i in range(VECTORS):
    output += '    dd isrx{}\n'.format(i)

open('vectors.s', 'w').write(output)
