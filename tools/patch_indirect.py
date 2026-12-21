#!/usr/bin/env python3
"""
Turns the 4 NOPs at the start of every 'indirect' function into one 4 byte NOP, in a linked ELF file (the kernel, or a
driver), so that the CPU only has to run one instruction there.

The 'indirect' macro (kernel/include/common.h) has the compiler leave 4 bytes of NOPs (90 90 90 90) at the start of a
function that is called indirectly, and put the address of each in a section called __patchable_function_entries. It is
the room for an ENDBR32 (F3 0F 1E FB), which the kernel patches in at boot if (and only if) the CPU has indirect branch
tracking. The 486 and Pentium would fault on an ENDBR32, so for every other CPU the bytes are left as they are in the
file, and this is what makes them a single instruction that the 486 can run: LEA ESI, [ESI + 0] (8D 74 26 00).

    patch_indirect.py FILE [FILE...]

Each file is changed in place. It has to be the plain ELF file (a driver is compressed afterwards, not before), and
it can have been stripped, as only the section headers and program headers are used. Entries are the addresses as the
file is linked (for a driver, they are from the start of the module, which is how the kernel's loader reads them too).

A pad that is already the single NOP (or is an ENDBR32) is left alone, so running it twice is harmless. A pad that has
anything else in it is an error, as that is not a place that the compiler left for this, and nothing is changed in
that file. A file with no such section has nothing to do.

Exit status is 0 if every file was fine, and 1 if not.
"""

import struct
import sys

SECTION_NAME = b'__patchable_function_entries'
COMPILER_PAD = bytes([0x90, 0x90, 0x90, 0x90])
SINGLE_NOP = bytes([0x8D, 0x74, 0x26, 0x00])        # LEA ESI, [ESI + 0], which is in the 486's instruction set
ENDBR32 = bytes([0xF3, 0x0F, 0x1E, 0xFB])
PT_LOAD = 1


class PatchError(Exception):
    pass


def read_elf(data):
    if data[:4] != b'\x7fELF':
        raise PatchError('not an ELF file (a driver has to be done before it is compressed)')
    if data[4] != 1 or data[5] != 1:
        raise PatchError('only 32 bit little endian ELF files are supported')

    (e_type, e_machine, e_version, e_entry, e_phoff, e_shoff, e_flags, e_ehsize, e_phentsize, e_phnum, e_shentsize,
     e_shnum, e_shstrndx) = struct.unpack_from('<HHIIIIIHHHHHH', data, 16)
    if e_machine != 3:
        raise PatchError('not an x86 file')

    loads = []
    for i in range(e_phnum):
        p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = \
            struct.unpack_from('<IIIIIIII', data, e_phoff + i * e_phentsize)
        if p_type == PT_LOAD:
            loads.append((p_vaddr, p_offset, p_filesz))

    sections = []
    for i in range(e_shnum):
        sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size, sh_link, sh_info, sh_addralign, sh_entsize = \
            struct.unpack_from('<IIIIIIIIII', data, e_shoff + i * e_shentsize)
        sections.append((sh_name, sh_type, sh_addr, sh_offset, sh_size))
    if e_shnum == 0 or e_shstrndx >= e_shnum:
        return loads, None

    strtab_offset = sections[e_shstrndx][3]
    found = None
    for sh_name, sh_type, sh_addr, sh_offset, sh_size in sections:
        name_at = strtab_offset + sh_name
        name = data[name_at:data.index(b'\0', name_at)]
        if name == SECTION_NAME:
            found = (sh_offset, sh_size)
    return loads, found


def file_offset_of(loads, vaddr, length):
    for p_vaddr, p_offset, p_filesz in loads:
        if p_vaddr <= vaddr and vaddr + length <= p_vaddr + p_filesz:
            return p_offset + (vaddr - p_vaddr)
    return None


def patch_file(path):
    with open(path, 'rb') as f:
        data = bytearray(f.read())

    loads, table = read_elf(data)
    if table is None:
        print('{}: no {} section, so nothing to do'.format(path, SECTION_NAME.decode()))
        return

    table_offset, table_size = table
    if table_size % 4 != 0:
        raise PatchError('the table is not a whole number of 4 byte entries')

    patched = 0
    already = 0
    for i in range(table_size // 4):
        vaddr = struct.unpack_from('<I', data, table_offset + i * 4)[0]
        offset = file_offset_of(loads, vaddr, 4)
        if offset is None:
            raise PatchError('entry {} (0x{:X}) is not in the file'.format(i, vaddr))

        current = bytes(data[offset:offset + 4])
        if current == COMPILER_PAD:
            data[offset:offset + 4] = SINGLE_NOP
            patched += 1
        elif current == SINGLE_NOP or current == ENDBR32:
            already += 1
        else:
            raise PatchError('entry {} (0x{:X}) has {} where the compiler leaves 4 NOPs'
                             .format(i, vaddr, current.hex(' ').upper()))

    if patched != 0:
        with open(path, 'wb') as f:
            f.write(data)
    print('{}: {} entry points made a 4 byte NOP{}'.format(path, patched,
                                                           ', {} already were'.format(already) if already else ''))


def main(paths):
    if not paths:
        print(__doc__)
        return 1
    ok = True
    for path in paths:
        try:
            patch_file(path)
        except (PatchError, OSError, struct.error, ValueError) as e:
            print('{}: {}'.format(path, e), file=sys.stderr)
            ok = False
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
