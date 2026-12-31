#include <common.h>
#include <obj.h>
#include <string.h>
#include <heap.h>
#include <phys.h>
#include <errno.h>
#include <fcntl.h>
#include <aio.h>
#include <file.h>
#include <vfs.h>
#include <vnode.h>
#include <transfer.h>
#include <syscall.h>
#include <userfile.h>

/*
 * The longest path that will be looked at (what KeOpenFile() allows; a path that is this long or longer is ENAMETOOLONG).
 * The buffer has room for a terminator and one more, so that one that is too long can be told from one that just fits.
 */
#define USER_PATH_MAX       2000

/*
 * Reads and writes are done through a buffer in the kernel, a piece at a time: what answers a request is a filesystem's
 * own thread, which has the kernel's address space, not the program's, so it couldn't be given the program's buffer to
 * copy to or from. The pieces are this big (or less, for a smaller read or write).
 */
#define USER_FILE_CHUNK     4096

#define USER_OPEN_FLAGS     (O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_APPEND | O_NONBLOCK)

static size_t KeFileFail(int err) {
    KeSetLastUserError(err);
    return (size_t) err;
}

/* Gets what the user wrote for a path in a new kernel buffer (free with FreeHeap), or the error. */
static int KeReadUserPath(size_t user_ptr, char** out) {
    size_t size = USER_PATH_MAX + 2;
    char* path = KeAllocHeap(size);
    if (path == NULL) {
        return ENOMEM;
    }
    int res = KeReadStringFromUsermode(path, (const char*) user_ptr, size);
    if (res == 0 && strlen(path) >= USER_PATH_MAX) {
        res = ENAMETOOLONG;
    }
    if (res != 0) {
        FreeHeap(path);
        return res;
    }
    *out = path;
    return 0;
}

static struct file* KeUserFileFromHandle(size_t handle) {
    return KeValidateUserObjectAndAtomicallyRef((void*) handle, OBJ_FILE);
}

/* Does one transfer of the kernel's (to or from the file, at `offset`), and waits for it. Gives how much of it was done. */
static int KeUserFileChunk(struct file* file, void* kernel_buffer, size_t length, size_t offset, bool write, size_t* done) {
    struct aio aio;
    struct transfer tr = KeCreateKernelTransfer(kernel_buffer, length, offset, write ? TRANSFER_WRITE : TRANSFER_READ);
    KeCreateIO(&aio, file, tr, NULL, NULL);
    int res = (write ? KeWriteFile : KeReadFile)(&aio);
    if (res == 0) {
        res = KeWaitIO(&aio, TIMEOUT_INFINITE);
    }
    /* (Everything below the transfer is copied back into the one in the aio once it is done.) */
    *done = res == 0 ? length - (size_t) aio.transfer.length_remaining : 0;
    return res;
}

/* Says how much was done to the user, if they asked. */
static int KeUserFileReportDone(size_t done_ptr, size_t done) {
    if (done_ptr == 0) {
        return 0;
    }
    return KeWriteWordToUsermode((size_t*) done_ptr, done);
}

/*
 * The one that does both ReadFile and WriteFile. The position is held (with the lock) from the first piece to the last, so
 * that two threads using one handle each get a stretch of their own.
 */
static size_t KeUserFileTransfer(size_t handle, size_t buffer, size_t size, size_t done_ptr, bool write) {
    if (size != 0 && buffer == 0) {
        return KeFileFail(EINVAL);
    }
    if (KeIsOutOfMemory()) {
        return KeFileFail(ENOMEM);
    }
    struct file* file = KeUserFileFromHandle(handle);
    if (file == NULL) {
        return KeFileFail(EINVAL);
    }
    if (write ? !file->can_write : !file->can_read) {
        KeDerefObject(file);
        return KeFileFail(EBADF);
    }

    size_t chunk = size < USER_FILE_CHUNK ? size : USER_FILE_CHUNK;
    uint8_t* bounce = chunk == 0 ? NULL : KeAllocHeap(chunk);
    if (chunk != 0 && bounce == NULL) {
        KeDerefObject(file);
        return KeFileFail(ENOMEM);
    }

    int res = KeAcquireMutex(&file->pos_lock, TIMEOUT_INFINITE);
    if (res != 0) {
        FreeHeap(bounce);
        KeDerefObject(file);
        return KeFileFail(res);
    }
    size_t total = 0;
    while (total < size) {
        if (write && (file->flags & O_APPEND)) {
            file->seek_position = (size_t) file->node->stat.st_size;
        }

        size_t position = file->seek_position;
        size_t want = size - total < chunk ? size - total : chunk;
        if (position > UINT32_MAX - want) {
            /* Not past what an offset can be (it would wrap round to the start). */
            want = UINT32_MAX - position;
            if (want == 0) {
                res = EFBIG;
                break;
            }
        }

        size_t moved = 0;
        if (write) {
            struct transfer from_user = KeCreateTransferReadingFromUser((const void*) (buffer + total), want, 0);
            res = KePerformTransfer(bounce, &from_user, want);
            if (res == 0) {
                res = KeUserFileChunk(file, bounce, want, position, true, &moved);
            }
        } else {
            res = KeUserFileChunk(file, bounce, want, position, false, &moved);
            if (res == 0 && moved != 0) {
                struct transfer to_user = KeCreateTransferWritingToUser((void*) (buffer + total), moved, 0);
                res = KePerformTransfer(bounce, &to_user, moved);
                if (res != 0) {
                    moved = 0;      /* never got to them, so the position doesn't move over it */
                }
            }
        }

        file->seek_position = position + moved;
        total += moved;
        if (res != 0 || moved < want) {
            /* An error, or the end of the file (or the end of the disk): that is as much as there is. */
            break;
        }
    }
    KeReleaseMutex(&file->pos_lock);
    if (bounce != NULL) {
        FreeHeap(bounce);
    }
    KeDerefObject(file);

    /* What was done before a failure is a success, and the failure is for the next call to find. */
    if (total != 0) {
        res = 0;
    }
    int report = KeUserFileReportDone(done_ptr, total);
    if (res == 0) {
        res = report;
    }
    return res == 0 ? 0 : KeFileFail(res);
}

indirect pageable size_t SysOpenFile(size_t path_ptr, size_t flags, size_t mode, size_t) {
    if ((flags & ~(size_t) USER_OPEN_FLAGS) != 0 || (flags & O_ACCMODE) == O_ACCMODE) {
        KeFileFail(EINVAL);
        return 0;
    }
    if (KeIsOutOfMemory()) {
        KeFileFail(ENOMEM);
        return 0;
    }
    char* path;
    int res = KeReadUserPath(path_ptr, &path);
    if (res != 0) {
        KeFileFail(res);
        return 0;
    }

    struct file* file = NULL;
    res = KeOpenFile(path, (int) flags, (mode_t) (mode & (S_IRWXU | S_IRWXG | S_IRWXO)), &file);
    FreeHeap(path);
    if (res != 0) {
        KeFileFail(res);
        return 0;
    }

    /* The handle takes our reference to the file (and gives it up itself if it can't be made). */
    size_t handle = (size_t) KeCreateUserRef(file);
    if (handle == 0) {
        KeSetLastUserError(ENOMEM);
    }
    return handle;
}

indirect pageable size_t SysReadFile(size_t handle, size_t buffer, size_t size, size_t done_ptr) {
    return KeUserFileTransfer(handle, buffer, size, done_ptr, false);
}

indirect pageable size_t SysWriteFile(size_t handle, size_t buffer, size_t size, size_t done_ptr) {
    return KeUserFileTransfer(handle, buffer, size, done_ptr, true);
}

indirect pageable size_t SysSeekFile(size_t handle, size_t whence, size_t offset, size_t position_ptr) {
    if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) {
        return KeFileFail(EINVAL);
    }
    struct file* file = KeUserFileFromHandle(handle);
    if (file == NULL) {
        return KeFileFail(EINVAL);
    }

    /* The offset is a signed 32 bit number, whatever the size of a word is. */
    int64_t delta = (int32_t) (uint32_t) offset;
    int res = KeAcquireMutex(&file->pos_lock, TIMEOUT_INFINITE);
    if (res != 0) {
        KeDerefObject(file);
        return KeFileFail(res);
    }
    int64_t base = whence == SEEK_SET ? 0 : (whence == SEEK_CUR ? (int64_t) file->seek_position : (int64_t) file->node->stat.st_size);
    int64_t target = base + delta;
    if (target < 0) {
        res = EINVAL;
    } else if (target > (int64_t) UINT32_MAX) {
        res = EOVERFLOW;
    } else {
        file->seek_position = (size_t) target;
    }
    KeReleaseMutex(&file->pos_lock);
    KeDerefObject(file);

    if (res == 0 && position_ptr != 0) {
        res = KeWriteWordToUsermode((size_t*) position_ptr, (size_t) target);
    }
    return res == 0 ? 0 : KeFileFail(res);
}

indirect pageable size_t SysStatFile(size_t handle, size_t stat_ptr, size_t, size_t) {
    struct file* file = KeUserFileFromHandle(handle);
    if (file == NULL) {
        return KeFileFail(EINVAL);
    }
    struct stat info = file->node->stat;
    KeDerefObject(file);

    struct transfer to_user = KeCreateTransferWritingToUser((void*) stat_ptr, sizeof(struct stat), 0);
    int res = KePerformTransfer(&info, &to_user, sizeof(struct stat));
    return res == 0 ? 0 : KeFileFail(res);
}

indirect pageable size_t SysSetFileSize(size_t handle, size_t size, size_t, size_t) {
    if (KeIsOutOfMemory()) {
        return KeFileFail(ENOMEM);
    }
    struct file* file = KeUserFileFromHandle(handle);
    if (file == NULL) {
        return KeFileFail(EINVAL);
    }
    if (!file->can_write) {
        KeDerefObject(file);
        return KeFileFail(EBADF);
    }
    if (IFTODT(file->node->stat.st_mode) != DT_REG) {
        KeDerefObject(file);
        return KeFileFail(IFTODT(file->node->stat.st_mode) == DT_DIR ? EISDIR : EINVAL);
    }

    /* Done between reads and writes, not part of one. */
    int res = KeAcquireMutex(&file->pos_lock, TIMEOUT_INFINITE);
    if (res == 0) {
        struct aio aio;
        res = KeCreateTruncateIO(&aio, file->node, (off_t) size, NULL, NULL);
        if (res == 0) {
            res = VnodeTruncate(&aio);
            if (res != 0) {
                /* Never queued, so nothing will signal it: finish it here to give back what it holds (as KeOpenFile does). */
                KeSignalDoneIO(&aio, res);
                KeWaitIO(&aio, TIMEOUT_INFINITE);
            } else {
                res = KeWaitIO(&aio, TIMEOUT_INFINITE);
            }
        }
        KeReleaseMutex(&file->pos_lock);
    }
    KeDerefObject(file);
    return res == 0 ? 0 : KeFileFail(res);
}

static size_t KeUserRemove(size_t path_ptr, bool directory) {
    if (KeIsOutOfMemory()) {
        return KeFileFail(ENOMEM);
    }
    char* path;
    int res = KeReadUserPath(path_ptr, &path);
    if (res != 0) {
        return KeFileFail(res);
    }
    res = KeRemoveFileOrDirectory(path, directory);
    FreeHeap(path);
    return res == 0 ? 0 : KeFileFail(res);
}

indirect pageable size_t SysRemoveFile(size_t path_ptr, size_t, size_t, size_t) {
    return KeUserRemove(path_ptr, false);
}

indirect pageable size_t SysRemoveDirectory(size_t path_ptr, size_t, size_t, size_t) {
    return KeUserRemove(path_ptr, true);
}

export pageableuserexec file_t OpenFile(const char* path, int flags, mode_t mode) {
    return (file_t) SystemCall4(SYS_OpenFile, (size_t) path, (size_t) flags, (size_t) mode);
}

export pageableuserexec int ReadFile(file_t file, void* buffer, size_t size, size_t* done) {
    return (int) SystemCall(SYS_ReadFile, (size_t) file, (size_t) buffer, size, (size_t) done);
}

export pageableuserexec int WriteFile(file_t file, const void* buffer, size_t size, size_t* done) {
    return (int) SystemCall(SYS_WriteFile, (size_t) file, (size_t) buffer, size, (size_t) done);
}

export pageableuserexec int SeekFile(file_t file, int whence, int offset, uint32_t* new_position) {
    return (int) SystemCall(SYS_SeekFile, (size_t) file, (size_t) whence, (size_t) offset, (size_t) new_position);
}

export pageableuserexec int StatFile(file_t file, struct stat* info) {
    return (int) SystemCall3(SYS_StatFile, (size_t) file, (size_t) info);
}

export pageableuserexec int SetFileSize(file_t file, size_t size) {
    return (int) SystemCall3(SYS_SetFileSize, (size_t) file, size);
}

export pageableuserexec int RemoveFile(const char* path) {
    return (int) SystemCall2(SYS_RemoveFile, (size_t) path);
}

export pageableuserexec int RemoveDirectory(const char* path) {
    return (int) SystemCall2(SYS_RemoveDirectory, (size_t) path);
}
