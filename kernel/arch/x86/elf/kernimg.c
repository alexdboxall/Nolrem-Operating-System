#include <common.h>
#include <elf.h>
#include <vmm.h>
#include <vfs.h>
#include <errno.h>
#include <arch.h>
#include <machine/x86.h>

/*
 * Where a part of the running kernel is in KERNEL.EXE, so that pages of it can be read back in after they have been
 * thrown away.
 *
 * `virt` is an address as the kernel is linked (and so as it is running), and the answer is the offset in the file
 * of the same bytes: found with the program headers, as the file's layout is up to the linker. The range has to be 
 * all in one loaded segment's part of the file, so that it is the same in the file as it is in memory.
 *
 * Returns 0, ENOEXEC if the file isn't one that the kernel could have been loaded from, or if the range isn't 
 * all from it, or ENOMEM.
 */
int ArchLocateInExecutable(struct file* file, size_t virt, size_t bytes, size_t* out_offset) {
    size_t size = (size_t) file->node->stat.st_size;
    if (size < sizeof(struct Elf32_Ehdr) || bytes == 0) {
        return ENOEXEC;
    }

    /* Read only, demand loaded from the file, so only the headers are really read. */
    void* map = KeAllocFileMemory(file, 0, size, 0, 0);
    if (map == NULL) {
        return ENOMEM;
    }

    int res = ENOEXEC;
    const struct Elf32_Ehdr* elf_header = map;
    if (x86IsElfValid((struct Elf32_Ehdr*) elf_header)
            && elf_header->e_phentsize == sizeof(struct Elf32_Phdr)
            && (elf_header->e_phoff & (sizeof(uint32_t) - 1)) == 0
            && (uint64_t) elf_header->e_phoff + (uint64_t) elf_header->e_phnum * sizeof(struct Elf32_Phdr) <= size) {

        const struct Elf32_Phdr* phdrs = (const struct Elf32_Phdr*) ((size_t) map + elf_header->e_phoff);
        for (int i = 0; i < elf_header->e_phnum; ++i) {
            const struct Elf32_Phdr* ph = &phdrs[i];
            if (ph->p_type != PHT_LOAD) {
                continue;
            }
            if (virt >= ph->p_vaddr && (uint64_t) (virt - ph->p_vaddr) + bytes <= ph->p_filesz) {
                uint64_t offset = (uint64_t) ph->p_offset + (virt - ph->p_vaddr);
                if (offset + bytes <= size) {
                    *out_offset = (size_t) offset;
                    res = 0;
                }
                break;
            }
        }
    }

    KeFreeMemory(map, size);
    return res;
}
