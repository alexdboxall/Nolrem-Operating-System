#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>

/*
 * Files and directories for usermode. The system call numbers are in syscall.h, and the implementations in
 * syscall/userfile.c, on top of the kernel's own (vfs.h).
 *
 * An open file is an object like any other, so the handle that OpenFile() gives back is closed with Deref()
 * (uobj.h) when you have finished with it (and a Ref() of it is another handle to the same open file, which shares
 * its seek position, as a dup() would). GetObjectType() of it is OBJ_FILE, and is the same for a directory.
 *
 * Everything but OpenFile() returns 0 or an error number (which is also set as the last error, see GetLastError()).
 * OpenFile() returns the handle, or NULL with the last error set. The errors that are common to them all:
 *
 *      EINVAL          not a handle to an open file (or one that has been closed), or a bad argument
 *      EFAULT/EINVAL   a pointer that isn't to memory that the program can use
 *      ENOMEM          out of memory
 *      ENAMETOOLONG    a path of 2000 characters or more
 *
 * and the rest are what the filesystem says (ENOENT, ENOTDIR, EEXIST, ENOSPC, EIO, ...).
 *
 * PATHS are absolute, in the form `drv0:/dir/file.txt`: the name of the mounted filesystem, a colon, then the path
 * within it. There are no relative paths yet, as there is no working directory.
 *
 * OFFSETS and sizes are 32 bit (the filesystems' are too). Nothing past 4GB - 1 can be read or written.
 *
 * There is no checking of who may open what. Any program can open anything that the kernel has mounted.
 */

struct file_handle;
typedef struct file_handle* file_t;

#ifndef SEEK_SET
#define SEEK_SET    0
#define SEEK_CUR    1
#define SEEK_END    2
#endif

/*
 * Opens (and with O_CREAT makes) the file or directory at `path`. `flags` are those of fcntl.h: one of O_RDONLY,
 * O_WRONLY and O_RDWR, with any of O_CREAT, O_EXCL, O_TRUNC, O_APPEND and O_NONBLOCK. Anything else is EINVAL.
 * `mode` is only looked at with O_CREAT (and the filesystems at the moment ignore it).
 *
 * A directory can only be opened to read (EISDIR if not). The seek position starts at 0.
 *
 * Returns NULL with the last error set on failure: ENOENT (no such file, or with a missing part of the path),
 * EEXIST (O_CREAT with O_EXCL), EISDIR, ENODEV (no filesystem called that).
 */
file_t OpenFile(const char* path, int flags, mode_t mode);

/*
 * Reads up to `size` bytes from the seek position, which moves on by what was read, and puts how many that was
 * in `*done` (which can be NULL if it isn't wanted). Reading from the end of the file (or past it) is not an error:
 * it reads 0 bytes, and a read that starts before it but goes past gives what there is. Anything short of `size` means that.
 *
 * If something goes wrong part of the way through, then what had been read up to there is returned as a success, and
 * the error is returned by the read that follows. EBADF if the file wasn't opened to read.
 *
 * Reading a DIRECTORY gives one struct dirent (dirent.h) for each 256 bytes of `size`, though at most one comes
 * back for each call at the moment, and 0 bytes when there are no more. So read with a size of sizeof(struct dirent).
 */
int ReadFile(file_t file, void* buffer, size_t size, size_t* done);

/*
 * Writes `size` bytes at the seek position (or at the end of the file, with O_APPEND), which moves on by what was written,
 * and puts how many that was in `*done`. Writing past the end makes the file longer (with zeros between, if there was a gap).
 * A write that doesn't all go (the disk is full) writes what it can, and the error is returned by the one after.
 * EBADF if the file wasn't opened to write, EFBIG if it would go over the largest size there is.
 */
int WriteFile(file_t file, const void* buffer, size_t size, size_t* done);

/*
 * Moves the seek position to `offset` bytes from the start (SEEK_SET), from where it is now (SEEK_CUR), or from the end
 * of the file (SEEK_END), and puts where it ended up in `*new_position` (which can be NULL). `offset` is signed, so
 * it is limited to 2GB either way. EINVAL if that would be before the start (or `whence` is wrong), EOVERFLOW if it would
 * be past 4GB - 1. Going past the end is allowed: a write there makes the file longer.
 * (For a directory, the position is in bytes, and has to be a multiple of sizeof(struct dirent).)
 */
int SeekFile(file_t file, int whence, int offset, uint32_t* new_position);

/* Gets the details of what is open (its size, type, ...) into `*info`. */
int StatFile(file_t file, struct stat* info);

/*
 * Makes the file `size` bytes long, cutting off the end or adding zeros. The seek position isn't moved. EBADF if the file
 * wasn't opened to write, EISDIR for a directory, and what the filesystem says if it can't (EINVAL for one that can't).
 */
int SetFileSize(file_t file, size_t size);

/* Deletes a file (EISDIR for a directory) or an empty directory (ENOTDIR for a file, and the filesystem's error if the directory is not empty). */
int RemoveFile(const char* path);
int RemoveDirectory(const char* path);
