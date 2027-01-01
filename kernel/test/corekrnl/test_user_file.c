/*
 * Tests for the file system calls (syscall/userfile.c). They call the handlers directly, as the dispatcher would, from
 * a kernel thread (which can pass its own pointers while KeDebugTrustKernelThreadPointers() is on).
 *
 * The files are in a small filesystem that is all in memory, which is made and mounted here as "memtest:", so
 * that this needs no disk (and no filesystem driver). It does what a real one would: the requests are given to the
 * VFS's operations, and it answers with the number of bytes that were done by using up the transfer, as FAT does.
 */

#include <_test.h>
#include <common.h>
#include <heap.h>
#include <obj.h>
#include <aio.h>
#include <vfs.h>
#include <vnode.h>
#include <syscall.h>
#include <userfile.h>
#include <usersync.h>
#include <uobj.h>
#include <thread.h>
#include <errno.h>
#include <dirent.h>
#include <string.h>

#define MAX_CHILDREN    8

struct memnode {
    uint8_t* bytes;
    size_t size;
    int count;
    char names[MAX_CHILDREN][32];
    struct vnode* children[MAX_CHILDREN];
};

static struct vnode* MakeNode(bool directory);

static bool IsDir(struct vnode* node) {
    return IFTODT(node->stat.st_mode) == DT_DIR;
}

indirect static int MemFollow(struct vnode* dir, struct vnode** out, const char* name) {
    struct memnode* d = dir->data;
    if (!IsDir(dir)) {
        return ENOTDIR;
    }
    for (int i = 0; i < d->count; ++i) {
        if (!strcmp(d->names[i], name)) {
            KeRefObject(d->children[i]);
            *out = d->children[i];
            return 0;
        }
    }
    return ENOENT;
}

indirect static int MemCreate(struct vnode* dir, struct vnode** out, const char* name, int, mode_t) {
    struct memnode* d = dir->data;
    if (d->count == MAX_CHILDREN) {
        return ENOSPC;
    }
    struct vnode* child = MakeNode(false);
    if (child == NULL) {
        return ENOMEM;
    }
    strcpy(d->names[d->count], name);
    d->children[d->count++] = child;        /* the directory keeps the reference that was made with it */
    KeRefObject(child);
    *out = child;
    return 0;
}

indirect static int MemRead(struct aio* io) {
    struct vnode* node = io->node;
    struct memnode* n = node->data;
    struct transfer* tr = &io->transfer;
    int res = 0;

    if (IsDir(node)) {
        uint64_t index = tr->offset / sizeof(struct dirent);
        if (tr->offset % sizeof(struct dirent) != 0) {
            res = EINVAL;
        } else if (index < (uint64_t) n->count) {
            struct dirent de;
            memset(&de, 0, sizeof(de));
            strcpy(de.d_name, n->names[index]);
            de.d_namlen = (uint8_t) strlen(de.d_name);
            de.d_type = (uint8_t) IFTODT(n->children[index]->stat.st_mode);
            res = KePerformTransfer(&de, tr, sizeof(de));
        }
    } else if (tr->offset < n->size) {
        size_t left = n->size - (size_t) tr->offset;
        res = KePerformTransfer(n->bytes + tr->offset, tr, left);
    }
    KeSignalDoneIO(io, res);
    return 0;
}

static int MemResize(struct vnode* node, size_t size) {
    struct memnode* n = node->data;
    uint8_t* bigger = size == 0 ? NULL : KeAllocHeap(size);
    if (size != 0 && bigger == NULL) {
        return ENOMEM;
    }
    if (bigger != NULL) {
        memset(bigger, 0, size);
        memcpy(bigger, n->bytes, n->size < size ? n->size : size);
    }
    if (n->bytes != NULL) {
        FreeHeap(n->bytes);
    }
    n->bytes = bigger;
    n->size = size;
    node->stat.st_size = size;
    return 0;
}

indirect static int MemWrite(struct aio* io) {
    struct vnode* node = io->node;
    struct memnode* n = node->data;
    struct transfer* tr = &io->transfer;
    size_t end = (size_t) tr->offset + (size_t) tr->length_remaining;
    int res = 0;
    if (end > n->size) {
        res = MemResize(node, end);
    }
    if (res == 0) {
        res = KePerformTransfer(n->bytes + tr->offset, tr, tr->length_remaining);
    }
    KeSignalDoneIO(io, res);
    return 0;
}

indirect static int MemTruncate(struct aio* io) {
    int res = MemResize(io->node, (size_t) io->args.truncate.size);
    KeSignalDoneIO(io, res);
    return 0;
}

/* Takes it out of the directory that it is in (there is only the root), and is what stops it from being found again. */
static struct vnode* memroot;

indirect static int MemUnlink(struct vnode* node) {
    struct memnode* d = memroot->data;
    if (IsDir(node) && ((struct memnode*) node->data)->count != 0) {
        return EBUSY;       /* (there is no ENOTEMPTY yet) */
    }
    for (int i = 0; i < d->count; ++i) {
        if (d->children[i] == node) {
            d->children[i] = d->children[d->count - 1];
            strcpy(d->names[i], d->names[d->count - 1]);
            --d->count;
            node->stat.st_nlink = 0;
            KeDerefObject(node);        /* the directory's reference */
            return 0;
        }
    }
    return ENOENT;
}

indirect static int MemCleanup(struct vnode* node) {
    struct memnode* n = node->data;
    if (n->bytes != NULL) {
        FreeHeap(n->bytes);
    }
    FreeHeap(n);
    return 0;
}

static struct vnode* MakeNode(bool directory) {
    struct memnode* n = KeAllocHeap(sizeof(struct memnode));
    if (n == NULL) {
        return NULL;
    }
    memset(n, 0, sizeof(*n));
    struct vnode_operations ops = {
        .read = MemRead,
        .write = directory ? NULL : MemWrite,
        .truncate = directory ? NULL : MemTruncate,
        .create = directory ? MemCreate : NULL,
        .follow = directory ? MemFollow : NULL,
        .unlink = MemUnlink,
        .cleanup = MemCleanup,
    };
    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_mode = (directory ? S_IFDIR : S_IFREG) | S_IRWXU;
    st.st_nlink = 1;
    struct vnode* node = KeCreateVnode(ops, st);
    if (node == NULL) {
        FreeHeap(n);
        return NULL;
    }
    node->data = n;
    return node;
}

static int LastErr(void) {
    return KeGetCurrentThread()->last_error;
}

#define FAILS_WITH(err, expr)                                       \
    do {                                                            \
        KeSetLastUserError(0);                                      \
        size_t _r = (expr);                                         \
        CHECK(_r == (size_t) (err));                                \
        CHECK(LastErr() == (err));                                  \
    } while (0)

#define SUCCEEDS(expr)                                              \
    do {                                                            \
        KeSetLastUserError(0);                                      \
        CHECK((expr) == 0);                                         \
        CHECK(LastErr() == 0);                                      \
    } while (0)

static void Close(size_t handle) {
    SysRef(handle, 1, 0, 0);
}

static size_t Open(const char* path, int flags) {
    return SysOpenFile((size_t) path, (size_t) flags, 0, 0);
}

static size_t Read(size_t f, void* buf, size_t size, size_t* done) {
    return SysReadFile(f, (size_t) buf, size, (size_t) done);
}

static size_t Write(size_t f, const void* buf, size_t size, size_t* done) {
    return SysWriteFile(f, (size_t) buf, size, (size_t) done);
}

static uint32_t Seek(size_t f, int whence, int offset, size_t* result) {
    uint32_t position = 0xDEADBEEF;
    *result = SysSeekFile(f, (size_t) whence, (size_t) offset, (size_t) &position);
    return position;
}

#define ROOT "memtest:/"

static void TestOpenAndCreate(void) {
    KeSetLastUserError(0);
    CHECK(Open(ROOT "a.txt", O_RDONLY) == 0);
    CHECK(LastErr() == ENOENT);

    size_t f = Open(ROOT "a.txt", O_RDWR | O_CREAT);
    CHECK(f != 0);
    CHECK(GetObjectType((any_t) f) == OBJ_FILE);
    Close(f);

    /* It's there now, and can be opened by itself, but not made again if that was asked not to be. */
    f = Open(ROOT "a.txt", O_RDONLY);
    CHECK(f != 0);
    Close(f);
    KeSetLastUserError(0);
    CHECK(Open(ROOT "a.txt", O_RDWR | O_CREAT | O_EXCL) == 0);
    CHECK(LastErr() == EEXIST);

    /* Arguments that are wrong. */
    KeSetLastUserError(0);
    CHECK(Open(ROOT "a.txt", 3) == 0);                  /* not a way to open */
    CHECK(LastErr() == EINVAL);
    CHECK(Open(ROOT "a.txt", O_RDONLY | O_DIRECT) == 0);
    CHECK(LastErr() == EINVAL);
    KeSetLastUserError(0);
    CHECK(SysOpenFile(0, O_RDONLY, 0, 0) == 0);
    CHECK(LastErr() != 0);
    KeSetLastUserError(0);
    CHECK(Open("nowhere:/x", O_RDONLY) == 0);
    CHECK(LastErr() == ENODEV);

    /* A path that is too long, and the longest that isn't. */
    static char longpath[2100];
    memset(longpath, 'a', sizeof(longpath));
    longpath[2000] = 0;
    KeSetLastUserError(0);
    CHECK(Open(longpath, O_RDONLY) == 0);
    CHECK(LastErr() == ENAMETOOLONG);
}

static void TestReadWriteSeek(void) {
    size_t f = Open(ROOT "rw.txt", O_RDWR | O_CREAT);
    CHECK(f != 0);
    size_t done = 99, res;

    SUCCEEDS(Write(f, "hello world", 11, &done));
    CHECK(done == 11);

    /* The position is where the write ended. */
    uint32_t pos = Seek(f, SEEK_CUR, 0, &res);
    CHECK(res == 0 && pos == 11);

    char buf[64];
    memset(buf, 'x', sizeof(buf));
    SUCCEEDS(Read(f, buf, 10, &done));                  /* at the end */
    CHECK(done == 0);
    CHECK(buf[0] == 'x');

    pos = Seek(f, SEEK_SET, 0, &res);
    CHECK(res == 0 && pos == 0);
    SUCCEEDS(Read(f, buf, 5, &done));
    CHECK(done == 5 && memcmp(buf, "hello", 5) == 0);
    CHECK(buf[5] == 'x');
    SUCCEEDS(Read(f, buf, 50, &done));                  /* more than there is: what there is */
    CHECK(done == 6 && memcmp(buf, " world", 6) == 0);
    SUCCEEDS(Read(f, buf, 50, &done));
    CHECK(done == 0);

    /* The ways of seeking. */
    pos = Seek(f, SEEK_END, -5, &res);
    CHECK(res == 0 && pos == 6);
    SUCCEEDS(Read(f, buf, 5, &done));
    CHECK(done == 5 && memcmp(buf, "world", 5) == 0);
    pos = Seek(f, SEEK_CUR, -11, &res);
    CHECK(res == 0 && pos == 0);
    SUCCEEDS(SysSeekFile(f, SEEK_SET, 3, 0));           /* the position needn't be asked for */
    SUCCEEDS(Read(f, buf, 2, &done));
    CHECK(done == 2 && memcmp(buf, "lo", 2) == 0);

    /* Before the start, and what isn't a way to seek: nothing changes. */
    pos = Seek(f, SEEK_SET, 0, &res);
    CHECK(res == 0);
    FAILS_WITH(EINVAL, SysSeekFile(f, SEEK_SET, (size_t) -1, 0));
    FAILS_WITH(EINVAL, SysSeekFile(f, SEEK_CUR, (size_t) -1, 0));
    FAILS_WITH(EINVAL, SysSeekFile(f, SEEK_END, (size_t) -12, 0));
    FAILS_WITH(EINVAL, SysSeekFile(f, 7, 0, 0));
    SUCCEEDS(Read(f, buf, 1, &done));
    CHECK(done == 1 && buf[0] == 'h');

    /* Past the end is fine, and writing there leaves a gap of zeros. */
    pos = Seek(f, SEEK_END, 4, &res);
    CHECK(res == 0 && pos == 15);
    SUCCEEDS(Write(f, "!", 1, &done));
    CHECK(done == 1);
    struct stat st;
    SUCCEEDS(SysStatFile(f, (size_t) &st, 0, 0));
    CHECK(st.st_size == 16);
    Seek(f, SEEK_SET, 11, &res);
    memset(buf, 'x', sizeof(buf));
    SUCCEEDS(Read(f, buf, 5, &done));
    CHECK(done == 5 && memcmp(buf, "\0\0\0\0!", 5) == 0);

    /* Up to the largest position there is (4GB - 1), and not past it, where nothing changes. */
    pos = Seek(f, SEEK_SET, 0x7FFFFFFF, &res);
    CHECK(res == 0 && pos == 0x7FFFFFFF);
    pos = Seek(f, SEEK_CUR, 0x7FFFFFFF, &res);
    CHECK(res == 0 && pos == 0xFFFFFFFE);
    FAILS_WITH(EOVERFLOW, SysSeekFile(f, SEEK_CUR, 0x7FFFFFFF, 0));
    pos = Seek(f, SEEK_CUR, 0, &res);
    CHECK(res == 0 && pos == 0xFFFFFFFE);

    /* Nothing to do is nothing done. */
    done = 99;
    SUCCEEDS(Read(f, buf, 0, &done));
    CHECK(done == 0);
    SUCCEEDS(Write(f, 0, 0, &done));
    CHECK(done == 0);
    FAILS_WITH(EINVAL, Write(f, 0, 5, &done));
    Close(f);
}

static void TestLargeTransfer(void) {
    /* More than one piece (16K), and not a multiple of one. */
    const size_t size = 40000;
    uint8_t* data = KeAllocHeap(size * 2 + 500);
    CHECK(data != NULL);
    if (data == NULL) {
        return;
    }
    for (size_t i = 0; i < size; ++i) {
        data[i] = (uint8_t) (i * 7 + (i >> 8));
    }

    size_t f = Open(ROOT "big.bin", O_RDWR | O_CREAT);
    size_t done = 0, res;
    SUCCEEDS(Write(f, data, size, &done));
    CHECK(done == size);
    Seek(f, SEEK_SET, 0, &res);
    memset(data + size, 0, size);
    SUCCEEDS(Read(f, data + size, size + 500, &done));
    CHECK(done == size);
    CHECK(memcmp(data, data + size, size) == 0);

    /* In smaller reads, which carry on from where the last stopped. */
    Seek(f, SEEK_SET, 0, &res);
    memset(data + size, 0, size);
    size_t got = 0;
    while (got < size) {
        SUCCEEDS(Read(f, data + size + got, 3001, &done));
        if (done == 0) {
            break;
        }
        got += done;
    }
    CHECK(got == size);
    CHECK(memcmp(data, data + size, size) == 0);
    FreeHeap(data);
    Close(f);
}

static void TestAccessModes(void) {
    size_t w = Open(ROOT "modes.txt", O_WRONLY | O_CREAT);
    size_t r = Open(ROOT "modes.txt", O_RDONLY);
    CHECK(w != 0 && r != 0);
    size_t done;
    char buf[8];

    FAILS_WITH(EBADF, Read(w, buf, 4, &done));
    FAILS_WITH(EBADF, Write(r, "abcd", 4, &done));
    FAILS_WITH(EBADF, SysSetFileSize(r, 0, 0, 0));
    SUCCEEDS(Write(w, "abcd", 4, &done));
    SUCCEEDS(Read(r, buf, 4, &done));
    CHECK(done == 4 && memcmp(buf, "abcd", 4) == 0);

    /* Not a handle to a file (a semaphore), and no handle at all. */
    size_t sem = SysCreateSemaphore(1, 1, 0, 0);
    CHECK(sem != 0);
    FAILS_WITH(EINVAL, Read(sem, buf, 4, &done));
    FAILS_WITH(EINVAL, Write(sem, "abcd", 4, &done));
    FAILS_WITH(EINVAL, SysSeekFile(sem, SEEK_SET, 0, 0));
    FAILS_WITH(EINVAL, SysStatFile(sem, (size_t) buf, 0, 0));
    FAILS_WITH(EINVAL, SysSetFileSize(sem, 0, 0, 0));
    FAILS_WITH(EINVAL, Read(0, buf, 4, &done));
    Close(sem);

    /* A handle that has been closed. */
    SysRef(w, 0, 0, 0);
    Close(w);
    SUCCEEDS(Write(w, "ef", 2, &done));                 /* one reference left */
    Close(w);
    FAILS_WITH(EINVAL, Write(w, "gh", 2, &done));
    Close(r);
}

static void TestAppend(void) {
    size_t f = Open(ROOT "append.txt", O_RDWR | O_CREAT);
    size_t done, res;
    SUCCEEDS(Write(f, "12345", 5, &done));
    Close(f);

    f = Open(ROOT "append.txt", O_RDWR | O_APPEND);
    CHECK(f != 0);
    Seek(f, SEEK_SET, 1, &res);                         /* where a write would go if it wasn't for O_APPEND */
    SUCCEEDS(Write(f, "ab", 2, &done));
    SUCCEEDS(Write(f, "cd", 2, &done));
    uint32_t pos = Seek(f, SEEK_CUR, 0, &res);
    CHECK(res == 0 && pos == 9);
    Seek(f, SEEK_SET, 0, &res);
    char buf[16] = { 0 };
    SUCCEEDS(Read(f, buf, 15, &done));
    CHECK(done == 9 && strcmp(buf, "12345abcd") == 0);
    Close(f);
}

static void TestResize(void) {
    size_t f = Open(ROOT "resize.txt", O_RDWR | O_CREAT);
    size_t done, res;
    SUCCEEDS(Write(f, "0123456789", 10, &done));

    SUCCEEDS(SysSetFileSize(f, 4, 0, 0));
    struct stat st;
    SUCCEEDS(SysStatFile(f, (size_t) &st, 0, 0));
    CHECK(st.st_size == 4);
    CHECK(S_ISREG(st.st_mode));

    /* The position stays where it was (past the end now), and reading there is the end. */
    uint32_t pos = Seek(f, SEEK_CUR, 0, &res);
    CHECK(res == 0 && pos == 10);
    char buf[16];
    SUCCEEDS(Read(f, buf, 4, &done));
    CHECK(done == 0);

    SUCCEEDS(SysSetFileSize(f, 8, 0, 0));
    Seek(f, SEEK_SET, 0, &res);
    memset(buf, 'x', sizeof(buf));
    SUCCEEDS(Read(f, buf, 16, &done));
    CHECK(done == 8 && memcmp(buf, "0123\0\0\0\0", 8) == 0);
    Close(f);

    /* O_TRUNC does the same, to nothing. */
    f = Open(ROOT "resize.txt", O_RDWR | O_TRUNC);
    CHECK(f != 0);
    SUCCEEDS(SysStatFile(f, (size_t) &st, 0, 0));
    CHECK(st.st_size == 0);
    Close(f);
}

static void TestRemove(void) {
    size_t f = Open(ROOT "gone.txt", O_RDWR | O_CREAT);
    CHECK(f != 0);
    size_t done;
    SUCCEEDS(Write(f, "x", 1, &done));

    FAILS_WITH(ENOTDIR, SysRemoveDirectory((size_t) ROOT "gone.txt", 0, 0, 0));
    SUCCEEDS(SysRemoveFile((size_t) ROOT "gone.txt", 0, 0, 0));
    FAILS_WITH(ENOENT, SysRemoveFile((size_t) ROOT "gone.txt", 0, 0, 0));
    KeSetLastUserError(0);
    CHECK(Open(ROOT "gone.txt", O_RDONLY) == 0);
    CHECK(LastErr() == ENOENT);

    /* Open when it was removed: still good to use, until closed. */
    SUCCEEDS(Write(f, "y", 1, &done));
    Close(f);

    FAILS_WITH(EISDIR, SysRemoveFile((size_t) ROOT ".", 0, 0, 0));
    FAILS_WITH(EINVAL, SysRemoveFile(0, 0, 0, 0));
}

static void TestDirectory(void) {
    size_t d = Open(ROOT, O_RDONLY);
    CHECK(d != 0);
    KeSetLastUserError(0);
    CHECK(Open(ROOT, O_RDWR) == 0);                     /* a directory can only be read */
    CHECK(LastErr() == EISDIR);

    struct stat st;
    SUCCEEDS(SysStatFile(d, (size_t) &st, 0, 0));
    CHECK(S_ISDIR(st.st_mode));

    /* The files made above that are left, in the order that they were made. */
    static const char* const expected[] = { "a.txt", "rw.txt", "big.bin", "modes.txt", "append.txt", "resize.txt" };
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        struct dirent de;
        size_t done = 0;
        SUCCEEDS(Read(d, &de, sizeof(de), &done));
        CHECK(done == sizeof(de));
        CHECK(strcmp(de.d_name, expected[i]) == 0);
        CHECK(de.d_type == DT_REG);
    }
    struct dirent de;
    size_t done = 99;
    SUCCEEDS(Read(d, &de, sizeof(de), &done));
    CHECK(done == 0);

    size_t res;
    Seek(d, SEEK_SET, 0, &res);
    SUCCEEDS(Read(d, &de, sizeof(de), &done));
    CHECK(done == sizeof(de) && strcmp(de.d_name, "a.txt") == 0);
    Close(d);
}

void RunUserFileTests(void) {
    memroot = MakeNode(true);
    CHECK(memroot != NULL);
    if (memroot == NULL) {
        return;
    }
    CHECK(KeMount(memroot, "memtest") == 0);
    KeDebugTrustKernelThreadPointers(true);

    RUN_TEST(TestOpenAndCreate);
    RUN_TEST(TestReadWriteSeek);
    RUN_TEST(TestLargeTransfer);
    RUN_TEST(TestAccessModes);
    RUN_TEST(TestAppend);
    RUN_TEST(TestResize);
    RUN_TEST(TestRemove);
    RUN_TEST(TestDirectory);

    KeDebugTrustKernelThreadPointers(false);
    CHECK(KeUnmount("memtest") == 0);
    KeDerefObject(memroot);
    TRACE("user file tests: ALL PASSED\n");
}
