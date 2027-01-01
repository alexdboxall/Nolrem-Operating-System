/*
 * Tests for the file system calls (syscall/userfile.c) on a real FAT volume: the one that the system was loaded from, as
 * "drv0:". This needs the disk, the FAT driver's thread and a volume that can be written to (it leaves an empty file behind if the filesystem can't delete), so it is not part of RunTestSuite(): call RunUserFileFatTests() from a thread when the system has
 * started (anything that can block, so not from an interrupt, will do). It is only in a debug build, or a release build
 * made with KE_KEEP_TESTS (see test_export in common.h). It leaves the pointer checks off for the
 * time that it runs (KeDebugTrustKernelThreadPointers()), so that the handlers can be given pointers of its own.
 *
 * Failures are logged and counted (rather than asserted) so that this also reports on a release build.
 */

#include <common.h>
#include <heap.h>
#include <obj.h>
#include <log.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <transfer.h>
#include <thread.h>
#include <syscall.h>
#include <userfile.h>

static int failures;

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            ++failures;                                                         \
            KeLogPrintf("FAT FILE TEST FAILED: %s (line %d)\n", #cond, __LINE__); \
        }                                                                       \
    } while (0)

#define TEST_FILE   "drv0:/TESTFILE.TXT"

static int LastErr(void) {
    return KeGetCurrentThread()->last_error;
}

static void Close(size_t handle) {
    struct user_obj_ref* ref = KeValidateUserRefAndAtomicallyRef((void*) handle);
    if (ref != NULL) {
        KeUserDeref(ref);
        KeDerefObject(ref);
    }
}

static size_t Open(const char* path, int flags) {
    return SysOpenFile((size_t) path, (size_t) flags, 0, 0);
}

static size_t FileSize(size_t f) {
    struct stat st;
    memset(&st, 0, sizeof(st));
    CHECK(SysStatFile(f, (size_t) &st, 0, 0) == 0);
    return (size_t) st.st_size;
}

/* All of a file, read in pieces of `piece` bytes into `out` (which has to be big enough), and how long it was. */
static size_t ReadAll(size_t f, uint8_t* out, size_t capacity, size_t piece) {
    size_t total = 0;
    CHECK(SysSeekFile(f, SEEK_SET, 0, 0) == 0);
    while (total < capacity) {
        size_t done = 0;
        size_t want = capacity - total < piece ? capacity - total : piece;
        if (SysReadFile(f, (size_t) (out + total), want, (size_t) &done) != 0 || done == 0) {
            break;
        }
        total += done;
    }
    return total;
}

static void TestReadExisting(void) {
    size_t f = Open("drv0:/SYSTEM/KERNEL.EXE", O_RDONLY);
    CHECK(f != 0);
    if (f == 0) {
        return;
    }
    size_t size = FileSize(f);
    KeLogPrintf("KERNEL.EXE is %d bytes\n", (int) size);
    CHECK(size > 1000);

    uint8_t* a = KeAllocHeap(size);
    uint8_t* b = KeAllocHeap(size);
    CHECK(a != NULL && b != NULL);
    if (a != NULL && b != NULL) {
        /* The same file whatever size the pieces are (and so, wherever the boundaries of the 16K ones fall). */
        CHECK(ReadAll(f, a, size, 16384) == size);
        CHECK(ReadAll(f, b, size, 1000) == size);
        CHECK(memcmp(a, b, size) == 0);
        CHECK(ReadAll(f, b, size, 513) == size);
        CHECK(memcmp(a, b, size) == 0);
        CHECK(ReadAll(f, b, size, 100000) == size);
        CHECK(memcmp(a, b, size) == 0);

        /* An ELF file, and the end of it is where the seek says. */
        CHECK(a[0] == 0x7F && a[1] == 'E' && a[2] == 'L' && a[3] == 'F');
        uint8_t tail[8];
        uint32_t pos = 0;
        size_t done = 0;
        CHECK(SysSeekFile(f, SEEK_END, -8, (size_t) &pos) == 0);
        CHECK(pos == size - 8);
        CHECK(SysReadFile(f, (size_t) tail, 8, (size_t) &done) == 0);
        CHECK(done == 8 && memcmp(tail, a + size - 8, 8) == 0);
        CHECK(SysReadFile(f, (size_t) tail, 8, (size_t) &done) == 0);
        CHECK(done == 0);
    }
    if (a != NULL) FreeHeap(a);
    if (b != NULL) FreeHeap(b);

    /* It was opened to read. */
    size_t done;
    CHECK(SysWriteFile(f, (size_t) "x", 1, (size_t) &done) == EBADF);
    Close(f);
}

static void TestDirectory(void) {
    size_t d = Open("drv0:/SYSTEM", O_RDONLY);
    CHECK(d != 0);
    if (d == 0) {
        return;
    }
    bool found_kernel = false;
    int entries = 0;
    for (; entries < 200; ++entries) {
        struct dirent de;
        size_t done = 0;
        CHECK(SysReadFile(d, (size_t) &de, sizeof(de), (size_t) &done) == 0);
        if (done != sizeof(de)) {
            break;
        }
        KeLogPrintf("  drv0:/SYSTEM/%s (%s)\n", de.d_name, de.d_type == DT_DIR ? "dir" : "file");
        if (!strcmp(de.d_name, "KERNEL.EXE")) {
            found_kernel = true;
            CHECK(de.d_type == DT_REG);
        }
    }
    CHECK(found_kernel);
    CHECK(entries > 3);
    Close(d);
}

static void TestWriteAndRemove(void) {
    /* The FAT driver can't delete yet (it has no unlink), so a file left by a run before this one may be there: it is emptied below. */
    const size_t size = 40000;
    uint8_t* data = KeAllocHeap(size * 2);
    CHECK(data != NULL);
    if (data == NULL) {
        return;
    }
    for (size_t i = 0; i < size; ++i) {
        data[i] = (uint8_t) (i * 13 + (i >> 8));
    }

    size_t f = Open(TEST_FILE, O_RDWR | O_CREAT | O_TRUNC);
    CHECK(f != 0);
    if (f == 0) {
        FreeHeap(data);
        return;
    }
    CHECK(Open(TEST_FILE, O_RDWR | O_CREAT | O_EXCL) == 0 && LastErr() == EEXIST);

    size_t done = 0;
    CHECK(SysWriteFile(f, (size_t) data, size, (size_t) &done) == 0);
    CHECK(done == size);
    CHECK(FileSize(f) == size);
    Close(f);

    /* Closed and opened again, it's all there. */
    f = Open(TEST_FILE, O_RDONLY);
    CHECK(f != 0);
    if (f != 0) {
        CHECK(FileSize(f) == size);
        memset(data + size, 0, size);
        CHECK(ReadAll(f, data + size, size, 4096) == size);
        CHECK(memcmp(data, data + size, size) == 0);
        Close(f);
    }

    /* Appending, and a gap. */
    f = Open(TEST_FILE, O_WRONLY | O_APPEND);
    CHECK(f != 0);
    if (f != 0) {
        CHECK(SysSeekFile(f, SEEK_SET, 5, 0) == 0);
        CHECK(SysWriteFile(f, (size_t) "tail", 4, (size_t) &done) == 0 && done == 4);
        CHECK(FileSize(f) == size + 4);
        CHECK(SysSeekFile(f, SEEK_SET, (size_t) (size + 100), 0) == 0);
        CHECK(SysWriteFile(f, (size_t) "!", 1, (size_t) &done) == 0 && done == 1);   /* O_APPEND: goes to the end instead */
        CHECK(FileSize(f) == size + 5);
        Close(f);
    }

    /* Making it shorter and longer. */
    f = Open(TEST_FILE, O_RDWR);
    CHECK(f != 0);
    if (f != 0) {
        CHECK(SysSetFileSize(f, 100, 0, 0) == 0);
        CHECK(FileSize(f) == 100);
        uint8_t back[100];
        CHECK(ReadAll(f, back, sizeof(back), 64) == 100);
        CHECK(memcmp(back, data, 100) == 0);
        CHECK(SysSetFileSize(f, 300, 0, 0) == 0);
        CHECK(FileSize(f) == 300);
        uint8_t more[300];
        CHECK(ReadAll(f, more, sizeof(more), 300) == 300);
        CHECK(memcmp(more, data, 100) == 0);
        bool zeros = true;
        for (int i = 100; i < 300; ++i) {
            zeros = zeros && more[i] == 0;
        }
        CHECK(zeros);
        Close(f);
    }

    f = Open(TEST_FILE, O_RDWR | O_TRUNC);
    CHECK(f != 0);
    if (f != 0) {
        CHECK(FileSize(f) == 0);
        Close(f);
    }

    /* Taking it away is for the filesystem to do. FAT can't yet, and says so (the file is left, empty). */
    CHECK(SysRemoveDirectory((size_t) TEST_FILE, 0, 0, 0) == ENOTDIR);
    size_t removed = SysRemoveFile((size_t) TEST_FILE, 0, 0, 0);
    if (removed == 0) {
        KeSetLastUserError(0);
        CHECK(Open(TEST_FILE, O_RDONLY) == 0);
        CHECK(LastErr() == ENOENT);
        CHECK(SysRemoveFile((size_t) TEST_FILE, 0, 0, 0) == ENOENT);
    } else {
        KeLogPrintf("RemoveFile on FAT: error %d (not supported by the driver)\n", (int) removed);
        CHECK(removed == ENOTSUP);
    }
    FreeHeap(data);
}

test_export void RunUserFileFatTests(void) {
    failures = 0;
    KeDebugTrustKernelThreadPointers(true);
    TestReadExisting();
    TestDirectory();
    TestWriteAndRemove();
    KeDebugTrustKernelThreadPointers(false);
    if (failures == 0) {
        KeLogPrintf("user file FAT tests: ALL PASSED\n");
    } else {
        KeLogPrintf("user file FAT tests: %d FAILED\n", failures);
    }
}
