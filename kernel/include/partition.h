#pragma once

#include <stdint.h>
#include <stddef.h>

struct file;
struct vnode;

struct file* KeCreatePartition(struct file* disk, uint64_t start, uint64_t length, int id, int sector_size, int media_type, bool boot);
/* disk_type is one of the DISKUTIL_TYPE_ values. Returns NULL if the disk has no partitions (is to be used whole). */
struct file** KeGetPartitionsForDisk(struct file* disk, int disk_type);