
#include <transfer.h>
#include <string.h>
#include <errno.h>
#include <arch.h>
#include <log.h>
#include <vmm.h>
#include <thread.h>

/*
 * Checks that [user_addr, user_addr + size) is something a user is allowed to touch: inside the user area, not wrapping,
 * and made of pages that are mapped as USER (and WRITE, if we are going to write to them). Without this, a
 * supervisor-only page that happens to be inside the user area could be read or written through any syscall that
 * takes a pointer, as SMAP only stops the kernel touching *user* pages by accident.
 *
 * What this can't do is stop the mapping going away between here and the copy (another thread unmapping it), so the
 * copy has to be able to survive a fault; that needs a fixup table for the copy routine, and is still to do.
 */
#ifndef NDEBUG
static volatile bool trust_kernel_thread_pointers;
static struct thread* volatile trusted_test_thread;

/*
 * Debug builds only, so that a release build has no way of turning the checks off.
 *
 * For tests, which call the system call handlers directly from a kernel thread, with pointers of their own (which are
 * not in the user area, so they would be refused). While this is on, a thread that has no process doesn't have its pointers
 * checked, and nor does the thread that turned it on, even if a test has put it in a process (to give it the
 * application or handles that the handlers ask for). Other threads of a process never get this, and nothing but a
 * test turns it on. Turn it off when done.
 */
export void KeDebugTrustKernelThreadPointers(bool trust) {
    trusted_test_thread = trust ? KeGetCurrentThread() : NULL;
    trust_kernel_thread_pointers = trust;
}
#endif

static int KeValidateCopy(const void* user_addr, size_t size, bool write) {
    size_t initial_address = (size_t) user_addr;
    size_t final_address = initial_address + size;      /* exclusive */

#ifndef NDEBUG
    /* Only ever on while a test has it on: see KeDebugTrustKernelThreadPointers(). */
    if (trust_kernel_thread_pointers &&
        (KeGetCurrentThread()->process == NULL || KeGetCurrentThread() == trusted_test_thread)) {
        return 0;
    }
#endif

    if (size == 0) {
        return 0;
    }
    if (initial_address < ARCH_USER_AREA_BASE || initial_address >= ARCH_USER_AREA_LIMIT) {
        return EINVAL;
    }
    if (final_address <= initial_address) {             /* Checks for overflow */
        return EINVAL;
    }
    if (final_address > ARCH_USER_AREA_LIMIT) {
        return EINVAL;
    }

    return KeCheckUserRange(initial_address, size, write);
}

static int KeCopyIntoKernel(void* kernel_addr, const void* user_addr, size_t size) {
    int status = KeValidateCopy(user_addr, size, false);
    if (status != 0) {
        return status;
    }

    ArchPermitKernelAccessUsermode();
    memcpy(kernel_addr, user_addr, size);
    ArchRevokeKernelAccessUsermode();
    return 0;
}

static int KeCopyOutOfKernel(const void* kernel_addr, void* user_addr, size_t size) {
    int status = KeValidateCopy(user_addr, size, true);
    if (status != 0) {
        return status;
    }

    ArchPermitKernelAccessUsermode();
    memcpy(user_addr, kernel_addr, size);
    ArchRevokeKernelAccessUsermode();
    return 0;
}

/*
 * Performing a transfer doesn't trash the buffer, so we can revert by 
 * just adjusting the values. Useful if the kernel is doing a `read` transfer
 * as part of a larger operation which fails, in which case the transfer can be
 * reverted so the larger operation can be retried correctly.
 */
pageable int KeRevertTransfer(struct transfer* untrusted, uint64_t amount) {
    untrusted->length_remaining += amount;
    untrusted->offset -= amount;
    untrusted->address = ((uint8_t*) untrusted->address) - amount;
    return 0;
}

/*
 * Does not trash the buffer we copy out from - this is required for
 * KeRevertTransfer to work.
 */
export int KePerformTransfer(void* trusted, struct transfer* untrusted, uint64_t len) { 
    if (untrusted == NULL || untrusted->address == NULL) {
        return EINVAL;
    }
    int direction = untrusted->direction;

    size_t amount = MIN(len, untrusted->length_remaining);
    if (amount == 0) {
        return 0;
    }

    if (untrusted->type == TRANSFER_INTRA_KERNEL) {
        if (direction == TRANSFER_READ) {
            memmove(untrusted->address, trusted, amount);
        
        } else {
            memmove(trusted, untrusted->address, amount);
        } 

    } else {
        int result;

        /*
        * This is from the kernel's perspective of the operations.
        */
        if (direction == TRANSFER_READ) {
            result = KeCopyOutOfKernel((const void*) trusted, untrusted->address, amount);
            
        } else {
            result = KeCopyIntoKernel(trusted, (const void*) untrusted->address, amount);
        }

        if (result != 0) {
            return result;
        }
    }

    untrusted->length_remaining -= amount;
    untrusted->offset += amount;
    untrusted->address = ((uint8_t*) untrusted->address) + amount;

    return 0;
}  

export pageable int KeWriteStringToUsermode(const char* trusted_string, char* untrusted, uint64_t max_length) {
    struct transfer tr = KeCreateTransferWritingToUser(untrusted, max_length, 0);
    int result;

    /*
     * Limit the size of the string by the maximimum length. We use <, and a -1 in the other case,
     * as we need to ensure the null terminator fits.
     */
    uint64_t size = strlen(trusted_string) < max_length ? strlen(trusted_string) : max_length - 1;
    result = KePerformTransfer((void*) trusted_string, &tr, size);

    if (result != 0) {
        return result;
    }
    
    uint8_t zero = 0;
    return KePerformTransfer(&zero, &tr, 1);
}

export pageable int KeReadStringFromUsermode(char* trusted, const char* untrusted, uint64_t max_length) {
    struct transfer tr = KeCreateTransferReadingFromUser(untrusted, max_length, 0);
    size_t i = 0;

    while (max_length-- > 1) {
        char c = 0;
        int result = KePerformTransfer(&c, &tr, 1);
        if (result != 0) {
            return result;
        }
        trusted[i++] = c;
        if (c == 0) {
            break;
        }
    }
    
    trusted[i] = 0;
    return 0;
}

export pageable int KeWriteWordToUsermode(size_t* location, size_t value) {
    struct transfer io = KeCreateTransferWritingToUser(location, sizeof(size_t), 0);
    int res = KePerformTransfer(&value, &io, sizeof(size_t));
    if (io.length_remaining != 0) {
        return EINVAL;
    }
    return res;
}

export pageable int KeWriteU64ToUsermode(uint64_t* location, uint64_t value) {
    struct transfer io = KeCreateTransferWritingToUser(location, sizeof(uint64_t), 0);
    int res = KePerformTransfer(&value, &io, sizeof(uint64_t));
    if (io.length_remaining != 0) {
        return EINVAL;
    }
    return res;
}

export pageable int KeReadWordFromUsermode(size_t* location, size_t* output) {
    struct transfer io = KeCreateTransferReadingFromUser(location, sizeof(size_t), 0);
    int res = KePerformTransfer(output, &io, sizeof(size_t));
    if (io.length_remaining != 0) {
        return EINVAL;
    }
    return res;
}

static struct transfer KeCreateTransfer(
    void* addr, uint64_t length, uint64_t offset, int direction, int type
) {
    return (struct transfer) {
        .address = addr, .direction = direction, .length_remaining = length,
        .offset = offset, .type = type, .blockable = true
    };
}

export struct transfer KeCreateKernelTransfer(void* addr, uint64_t length, uint64_t offset, int direction) {
    return KeCreateTransfer(addr, length, offset, direction, TRANSFER_INTRA_KERNEL);
}

/*
 * When we "write to the user", we are doing so because the user is trying 
 * to *read* from the kernel. i.e. someone is doing an "untrusted read" of 
 * kernel data (i.e. a TRANSFER_READ). Likewise with the vice verse once.
 */
export struct transfer KeCreateTransferWritingToUser(void* addr, uint64_t length, uint64_t offset) {
    return KeCreateTransfer(
        addr, length, offset, TRANSFER_READ, TRANSFER_USERMODE
    );
}

export struct transfer KeCreateTransferReadingFromUser(const void* addr, uint64_t length, uint64_t offset) {
    return KeCreateTransfer(
        (void*) addr, length, offset, TRANSFER_WRITE, TRANSFER_USERMODE
    );
}
