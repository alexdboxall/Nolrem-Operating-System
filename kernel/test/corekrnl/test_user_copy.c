/*
 * Tests for the checks on user pointers (KeCheckUserRange(), and what KePerformTransfer() does with a user pointer
 * that fails them).
 *
 * There is no user address space to test with yet, so the page checks are done on the kernel's own, with pages made
 * with the flags a user mapping would have. KeCheckUserRange() doesn't look at where the range is (that is
 * KeValidateCopy()'s job), so it is the same code either way.
 */

#include <_test.h>
#include <common.h>
#include <vmm.h>
#include <transfer.h>
#include <arch.h>
#include <errno.h>

#define PAGES   3

static void TestCheckUserRange(void) {
    size_t base_user_rw = (size_t) KeAllocAnonMemory(PAGES * PAGE_SIZE, VP_WRITE | VP_USER);
    size_t base_user_ro = (size_t) KeAllocAnonMemory(PAGES * PAGE_SIZE, VP_USER);
    size_t base_kern_rw = (size_t) KeAllocAnonMemory(PAGES * PAGE_SIZE, VP_WRITE);
    CHECK(base_user_rw != 0 && base_user_ro != 0 && base_kern_rw != 0);

    /* A user page that can be written to is fine for both. Nothing has touched it, so it isn't even there yet. */
    CHECK(KeCheckUserRange(base_user_rw, PAGES * PAGE_SIZE, false) == 0);
    CHECK(KeCheckUserRange(base_user_rw, PAGES * PAGE_SIZE, true) == 0);
    CHECK(KeCheckUserRange(base_user_rw + 5, 1, true) == 0);
    CHECK(KeCheckUserRange(base_user_rw + PAGE_SIZE - 1, 2, true) == 0);        /* across a page boundary */

    /* Nothing to touch, nothing to check. */
    CHECK(KeCheckUserRange(0, 0, true) == 0);
    CHECK(KeCheckUserRange(base_kern_rw, 0, true) == 0);

    /* Read only: reading is fine, writing isn't. */
    CHECK(KeCheckUserRange(base_user_ro, PAGES * PAGE_SIZE, false) == 0);
    CHECK(KeCheckUserRange(base_user_ro, 1, true) == EFAULT);
    CHECK(KeCheckUserRange(base_user_ro + 2 * PAGE_SIZE, PAGE_SIZE, true) == EFAULT);

    /* Not a user page: neither is fine, even though the kernel can use it. */
    CHECK(KeCheckUserRange(base_kern_rw, 1, false) == EFAULT);
    CHECK(KeCheckUserRange(base_kern_rw, 1, true) == EFAULT);
    CHECK(KeCheckUserRange(base_kern_rw + PAGE_SIZE, PAGE_SIZE, false) == EFAULT);

    /* Not mapped at all, and the wrapping round of the address space. */
    CHECK(KeCheckUserRange(0x10000000, 4, false) == EFAULT);
    CHECK(KeCheckUserRange(0, 1, false) == EFAULT);
    CHECK(KeCheckUserRange((size_t) -1, 2, false) == EFAULT);
    CHECK(KeCheckUserRange(base_user_rw, (size_t) -1, false) == EFAULT);

    /* Once it is freed, it is no longer something a user can pass. */
    KeFreeMemory((void*) base_user_rw, PAGES * PAGE_SIZE);
    CHECK(KeCheckUserRange(base_user_rw, 1, false) == EFAULT);
    CHECK(KeCheckUserRange(base_user_rw + 2 * PAGE_SIZE, 1, false) == EFAULT);

    KeFreeMemory((void*) base_user_ro, PAGES * PAGE_SIZE);
    KeFreeMemory((void*) base_kern_rw, PAGES * PAGE_SIZE);
}

/* Does a transfer to or from a user address, with something in the buffer so it is clear if it is copied. */
static int UserTransfer(size_t user_addr, size_t length, bool to_user) {
    char buffer[16] = {0};
    struct transfer tr = to_user
        ? KeCreateTransferWritingToUser((void*) user_addr, length, 0)
        : KeCreateTransferReadingFromUser((const void*) user_addr, length, 0);
    return KePerformTransfer(buffer, &tr, length);
}

static void TestTransferChecks(void) {
    /* Outside the user area altogether: the kernel's own memory must not be reachable. */
    CHECK(UserTransfer(ARCH_USER_AREA_LIMIT, 1, false) == EINVAL);
    CHECK(UserTransfer(ARCH_USER_AREA_LIMIT + 0x1000, 1, true) == EINVAL);
    CHECK(UserTransfer(ARCH_USER_AREA_BASE - 1, 1, false) == EINVAL);
    CHECK(UserTransfer(0, 1, false) == EINVAL);
    int on_the_stack = 0;
    CHECK(UserTransfer((size_t) &on_the_stack, 1, false) == EINVAL);

    /* Starts in the user area and leaves it, or wraps around. */
    CHECK(UserTransfer(ARCH_USER_AREA_LIMIT - 1, 2, false) == EINVAL);
    CHECK(UserTransfer(ARCH_USER_AREA_LIMIT - 8, 16, true) == EINVAL);

    /* In the user area, but with nothing there: an error, and not a fault. */
    CHECK(UserTransfer(ARCH_USER_AREA_BASE, 4, false) == EFAULT);
    CHECK(UserTransfer(0x10000000, 4, true) == EFAULT);
    CHECK(UserTransfer(ARCH_USER_AREA_LIMIT - 1, 1, false) == EFAULT);      /* the last byte is allowed in range */

    /* A NULL transfer, or one with a NULL address, is rejected rather than read from. */
    CHECK(KePerformTransfer(NULL, NULL, 1) == EINVAL);
    struct transfer tr = KeCreateTransferReadingFromUser(NULL, 4, 0);
    char buffer[4];
    CHECK(KePerformTransfer(buffer, &tr, 4) == EINVAL);

    /* Nothing to transfer needs no checking. */
    CHECK(UserTransfer(0x10000000, 0, false) == 0);
}

void RunUserCopyTests(void) {
    RUN_TEST(TestCheckUserRange);
    RUN_TEST(TestTransferChecks);

    TRACE("user copy tests: ALL PASSED\n");
}
