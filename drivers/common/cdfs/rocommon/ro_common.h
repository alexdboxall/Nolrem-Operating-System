#pragma once

#include <dirent.h>

/*
* Shared code for the read-only filesystems of optical discs (ISO 9660 and UDF).
*
* Both of them are, once you get past their on-disk formats, the same thing:
* a tree of directories and files, where every file's data is a list of
* extents (a stretch of the disk, or a stretch of zeros), and nothing ever
* changes. So this file system independent part owns everything to do with
* getting bytes off the disk and into the VFS, and each filesystem only has to
* provide two things (struct ro_fs_ops):
*
*   lookup    find a name in a directory and say what it is (and so how to read it)
*   read_dir  give the Nth entry of a directory
*
* What's in here:
*
*   ro_disk.c    synchronous reads from the underlying disk, at any byte offset
*                (the disk can only be read in whole blocks)
*   ro_node.c    struct ro_node (the extent list of a file), reading its data, and
*                a small cache of a directory's bytes for walking through it
*   ro_vnode.c   the VFS glue, the filesystem thread, and mounting
*   ro_util.c    UTF-8 conversion, time conversion, directory entries
*
* Threading is the same as the FAT driver's: finding a name in a directory
* runs on the caller's thread, but reading (files and directories) is queued for
* the volume's own thread, as that's the one that is allowed to wait for the disk.
*
* Everything here is read only. Nothing in a volume or a node changes after it
* has been set up (apart from the readdir hint, which only that thread uses), so
* none of it needs locking.
*
* None of this uses 64-bit division (there's no libgcc in the kernel): block
* sizes are all powers of two and are shifted by.
*/

#include <common.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <vfs.h>
#include <vnode.h>
#include <transfer.h>

struct aio;
struct dirent;
struct file;
struct msgbox;
struct ro_vol;
struct ro_node;

/*
* The disk is read in units of its own block size (2048 for a CD). That's
* power of two, no smaller than 512 and no bigger than this.
*/
#define RO_MAX_DEV_BLOCK 4096

/* The most extents one file can have. (24 bytes each.) */
#define RO_MAX_EXTENTS 65536

/* A name can't be longer than a struct dirent can hold. */
#define RO_NAME_MAX 255

/*
* The longest name that a struct dirent can hold (it has to be that, and a terminator, in d_name, which is a bit
* shorter than a name can be on these discs). A longer name can still be looked up and opened, but it isn't listed.
*/
#define RO_DIRENT_NAME_MAX (sizeof(((struct dirent*) 0)->d_name) - 1)

/* As the 'disk_byte' of an extent, it means "this stretch reads as zeros". */
#define RO_SPARSE 0xFFFFFFFFFFFFFFFFULL

enum ro_kind {
    RO_FILE,
    RO_DIR,
    RO_SYMLINK,     /* its data is the target path */
    RO_SPECIAL,     /* devices, pipes, sockets: there is nothing to read */
};

struct ro_extent {
    uint64_t file_start;    /* offset in the file of the first byte of this extent */
    uint64_t disk_byte;     /* where it is on the disk, or RO_SPARSE */
    uint64_t length;
};

/*
* A file, directory or symbolic link. This is the 'data' of its vnode.
*/
struct ro_node {
    struct ro_vol* vol;
    enum ro_kind kind;

    /* If this isn't zero, then reading fails with it (e.g. ENOTSUP for a compressed file). */
    int error;

    uint32_t ino;
    uint64_t size;          /* the length of the data */

    /*
    * Where the data is. Either it is all in 'inline_data' (UDF can keep short files inside the
    * file's descriptor, and a symbolic link's target is made up here), or it is the extents,
    * which are in order, with no gaps, from offset 0. If the file is longer than the extents
    * cover, the rest reads as zeros.
    */
    uint8_t* inline_data;
    struct ro_extent* extents;
    uint32_t extent_count;
    uint32_t extent_capacity;
    uint64_t mapped;        /* the total length of the extents */

    /*
    * Directories only: the directory that this is in, which we hold a reference to (so that ".."
    * can always be answered). NULL for the root.
    */
    struct vnode* parent;

    /*
    * Directories only: where the last entry that was read from it ended, so that reading
    * the entries one after another doesn't start from the beginning every time. Only used by
    * the volume's thread.
    */
    uint32_t hint_index;    /* the number of the entry that starts at hint_pos */
    uint64_t hint_pos;
};

/*
* The result of looking a name up in a directory. Exactly one of these is
* set on success: 'existing' if there already is a vnode for it (in which case it holds a
* reference for the caller), or otherwise 'node' and 'st', which is what's needed
* to make one. (This is so that finding something that's open already doesn't mean reading
* everything about it again. 'st.st_ino' must be set, but not 'st_dev'.)
*/
struct ro_lookup {
    struct vnode* existing;
    struct ro_node* node;
    struct stat st;
};

struct ro_fs_ops {
    const char* name;

    /*
    * Runs on the caller's thread, so it can wait for the disk. Returns ENOENT if the name isn't
    * there. The name is never "." or "..".
    */
    int (*lookup)(struct ro_node* dir, const char* name, struct ro_lookup* out);

    /*
    * Reads the entry that the transfer's offset is at (see RoReadDirEntryNumber) into the
    * transfer, or transfers nothing if there aren't that many. Runs on the volume's thread.
    */
    int (*read_dir)(struct ro_node* dir, struct transfer* io);
};

struct ro_vol {
    struct file* disk;
    dev_t dev;
    uint64_t disk_bytes;

    uint32_t dev_block;             /* the disk's block size */
    uint32_t dev_block_mask;

    /* How much of a directory the reader looks at at a time. */
    uint32_t window;

    const struct ro_fs_ops* ops;
    void* fs;                       /* the filesystem's own volume structure */
    struct msgbox* msgbox;          /* requests for the volume's thread */
};

/* ---- ro_disk.c ---- */

/*
* Sets up the generic part of a volume for a disk, or returns ENOTSUP if the disk can't be used (a block size
* that isn't a power of two between 512 and RO_MAX_DEV_BLOCK).
*/
int RoVolInit(struct ro_vol* vol, struct file* disk, const struct ro_fs_ops* ops, void* fs);

/* Reads exactly 'length' bytes from anywhere on the disk into a kernel buffer. */
int RoDiskReadBytes(struct ro_vol* vol, uint64_t disk_byte, void* buffer, size_t length);

/* Reads 'count' bytes into the transfer (which may be to usermode), advancing it. */
int RoDiskReadToTransfer(struct ro_vol* vol, uint64_t disk_byte, uint64_t count, struct transfer* io);

/* ---- ro_node.c ---- */

struct ro_node* RoNodeCreate(struct ro_vol* vol, enum ro_kind kind, uint32_t ino);
void RoNodeFree(struct ro_node* node);

/*
* Adds a stretch of the file to the end of the node's extents (joining it onto the last one if it carries
* straight on from it). 'disk_byte' can be RO_SPARSE. Fails with ENOMEM, or EFBIG if it has too many extents.
*/
int RoNodeAddExtent(struct ro_node* node, uint64_t disk_byte, uint64_t length);

/* Takes ownership of 'data' (from AllocHeap), which has to be 'size' bytes. */
void RoNodeSetInline(struct ro_node* node, uint8_t* data, uint64_t size);

/* Reads from the node's data into the transfer, from the transfer's offset. Short at the end of the data. */
int RoNodeRead(struct ro_node* node, struct transfer* io);

/*
* The same, into a kernel buffer, from any offset. '*got' is how many bytes there were (less than 'length'
* at the end of the data).
*/
int RoNodeReadBytes(struct ro_node* node, uint64_t offset, void* buffer, size_t length, size_t* got);

/*
* A way to walk along a directory (or any node), without reading the disk for every record. It holds
* a window on the node's data.
*/
struct ro_reader {
    struct ro_node* node;
    uint8_t* buffer;
    uint32_t capacity;
    uint64_t window_start;
    uint32_t window_length;
};

int RoReaderOpen(struct ro_reader* reader, struct ro_node* node);
void RoReaderClose(struct ro_reader* reader);

/*
* Makes the bytes from 'offset' available, as many of 'want' of them as there are (up to the end of the node's data).
* '*avail' is how many that is, '*ptr' points to them, and they stay there until the next call. 'want' can be no
* more than RoReaderMaxWant().
*/
int RoReaderGet(struct ro_reader* reader, uint64_t offset, uint32_t want, const uint8_t** ptr, uint32_t* avail);
uint32_t RoReaderMaxWant(const struct ro_reader* reader);

/* ---- ro_vnode.c ---- */

/*
* Makes the file for the root directory of a volume and starts the volume's thread. The node and the volume are then
* owned by it (even when it fails, in which case the node is freed. The volume is not.)
*/
int RoMount(struct ro_vol* vol, struct ro_node* root, struct stat root_st, struct file** out);

struct ro_request {
    struct aio* aio;
    struct ro_node* node;
};

/* What the volume's thread does with a request. (Not static so it can be tested without the thread.) */
int RoHandleRequest(const struct ro_request* req);

/* Splits a directory transfer's offset into the number of the entry, or EINVAL if it isn't at the start of one. */
int RoReadDirEntryNumber(const struct transfer* io, uint64_t* index);

/*
* Fills in a directory entry and transfers it. Names too long to fit are cut off.
*/
int RoTransferDirEntry(struct ro_vol* vol, struct transfer* io, uint32_t ino, uint8_t type, const char* name);

/*
* Directories list "." and ".." themselves first, which means entry 0 and entry 1 are
* these, and the real ones start at 2. Returns true if it did the entry (and sets *status).
*/
bool RoDoDotEntries(struct ro_node* dir, struct transfer* io, uint64_t index, int* status);

/* ---- ro_util.c ---- */

/* Converts UTF-16BE (as in Joliet and UDF) to UTF-8. Returns the length, or -1 if it didn't fit in 'out_size' (which is a size, not a length). */
int RoUtf16BEToUtf8(const uint8_t* in, size_t in_bytes, char* out, size_t out_size);

/* Converts Latin-1 (one byte per character) to UTF-8, with the same return value. */
int RoLatin1ToUtf8(const uint8_t* in, size_t in_bytes, char* out, size_t out_size);

/* 2 if they're the same, 1 if they're the same apart from the case, 0 if they're different. */
int RoNameMatch(const char* wanted, const char* actual);

/*
* Seconds since 1970 for a date and time, where 'tz_minutes' is the number of minutes that the
* time is ahead of UTC. Dates before 1970 (or nonsense ones) are 0.
*/
uint64_t RoUnixTime(int year, int month, int day, int hour, int minute, int second, int tz_minutes);

/* Cuts a size down to what a stat can say. */
static inline uint32_t RoClampSize(uint64_t size) {
    return size > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t) size;
}
