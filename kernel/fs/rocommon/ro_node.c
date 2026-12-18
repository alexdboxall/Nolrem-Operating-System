/*
* ro_node.c - files as lists of extents, and reading them
*/

#include <common.h>
#include <errno.h>
#include <string.h>
#include <heap.h>
#include <assert.h>
#include <transfer.h>
#include <fs/rocommon/ro_common.h>

struct ro_node* RoNodeCreate(struct ro_vol* vol, enum ro_kind kind, uint32_t ino) {
    struct ro_node* node = AllocHeap(sizeof(struct ro_node));
    if (node == NULL) {
        return NULL;
    }
    memset(node, 0, sizeof(*node));
    node->vol = vol;
    node->kind = kind;
    node->ino = ino;
    return node;
}

/*
* The node's own reference to its parent is given back here, which is why a directory is never
* freed while something inside it is alive.
*/
void RoNodeFree(struct ro_node* node) {
    if (node == NULL) {
        return;
    }
    if (node->extents != NULL) {
        FreeHeap(node->extents);
    }
    if (node->inline_data != NULL) {
        FreeHeap(node->inline_data);
    }
    if (node->parent != NULL) {
        KeDerefObject(node->parent);
    }
    FreeHeap(node);
}

int RoNodeAddExtent(struct ro_node* node, uint64_t disk_byte, uint64_t length) {
    if (length == 0) {
        return 0;
    }

    /* Carries straight on from the last one? (Both zeros, or the next bytes on the disk.) */
    if (node->extent_count != 0) {
        struct ro_extent* last = &node->extents[node->extent_count - 1];
        bool joins;
        if (disk_byte == RO_SPARSE) {
            joins = last->disk_byte == RO_SPARSE;
        } else {
            joins = last->disk_byte != RO_SPARSE && last->disk_byte + last->length == disk_byte;
        }
        if (joins) {
            last->length += length;
            node->mapped += length;
            return 0;
        }
    }

    if (node->extent_count == node->extent_capacity) {
        if (node->extent_count >= RO_MAX_EXTENTS) {
            return EFBIG;
        }
        uint32_t new_capacity = node->extent_capacity == 0 ? 4 : node->extent_capacity * 2;
        struct ro_extent* bigger = AllocHeap(new_capacity * sizeof(struct ro_extent));
        if (bigger == NULL) {
            return ENOMEM;
        }
        if (node->extents != NULL) {
            memcpy(bigger, node->extents, node->extent_count * sizeof(struct ro_extent));
            FreeHeap(node->extents);
        }
        node->extents = bigger;
        node->extent_capacity = new_capacity;
    }

    struct ro_extent* e = &node->extents[node->extent_count++];
    e->file_start = node->mapped;
    e->disk_byte = disk_byte;
    e->length = length;
    node->mapped += length;
    return 0;
}

void RoNodeSetInline(struct ro_node* node, uint8_t* data, uint64_t size) {
    if (node->inline_data != NULL) {
        FreeHeap(node->inline_data);
    }
    node->inline_data = data;
    node->size = size;
}

/*
* The extent that has the byte at 'offset' in it, or NULL if it's past the last. (Binary search; the extents
* are in order and have no gaps.)
*/
static const struct ro_extent* RoFindExtent(const struct ro_node* node, uint64_t offset) {
    if (node->extent_count == 0 || offset >= node->mapped) {
        return NULL;
    }

    uint32_t low = 0;
    uint32_t high = node->extent_count - 1;
    while (low < high) {
        uint32_t mid = low + (high - low + 1) / 2;
        if (node->extents[mid].file_start <= offset) {
            low = mid;
        } else {
            high = mid - 1;
        }
    }
    return &node->extents[low];
}

static const uint8_t ro_zeros[256];

static int RoTransferZeros(struct transfer* io, uint64_t count) {
    while (count != 0) {
        uint64_t chunk = MIN((uint64_t) sizeof(ro_zeros), count);
        uint64_t before = io->length_remaining;

        int status = KePerformTransfer((void*) ro_zeros, io, chunk);
        if (status != 0) {
            return status;
        }
        if (io->length_remaining == before) {
            return 0;       /* nowhere left to put any more */
        }
        count -= chunk;
    }
    return 0;
}

int RoNodeRead(struct ro_node* node, struct transfer* io) {
    if (node->error != 0) {
        return node->error;
    }
    if (io->offset >= node->size) {
        return 0;           /* the end: nothing to transfer */
    }

    uint64_t end = io->offset + MIN(io->length_remaining, node->size - io->offset);

    while (io->offset < end) {
        uint64_t position = io->offset;
        uint64_t want = end - position;
        int status;

        if (node->inline_data != NULL) {
            status = KePerformTransfer(node->inline_data + position, io, want);

        } else {
            const struct ro_extent* extent = RoFindExtent(node, position);
            if (extent == NULL) {
                /* The file is longer than what's mapped: that bit is zeros. */
                status = RoTransferZeros(io, want);

            } else {
                uint64_t into = position - extent->file_start;
                uint64_t chunk = MIN(want, extent->length - into);

                if (extent->disk_byte == RO_SPARSE) {
                    status = RoTransferZeros(io, chunk);
                } else {
                    status = RoDiskReadToTransfer(node->vol, extent->disk_byte + into, chunk, io);
                }
            }
        }

        if (status != 0) {
            return status;
        }
        if (io->offset == position) {
            return EIO;     /* no progress */
        }
    }
    return 0;
}

int RoNodeReadBytes(struct ro_node* node, uint64_t offset, void* buffer, size_t length, size_t* got) {
    struct transfer io = KeCreateKernelTransfer(buffer, length, offset, TRANSFER_READ);

    int status = RoNodeRead(node, &io);
    if (got != NULL) {
        *got = (size_t) (length - io.length_remaining);
    }
    return status;
}

/*
* ---------------------------------------------------------------------------
* The reader
* ---------------------------------------------------------------------------
*
* The window always starts on a block of the disk (so the read of it is made of whole blocks, with no buffering) and
* is as big as two blocks at least, so anything that is smaller than a block can be had whole.
*/

int RoReaderOpen(struct ro_reader* reader, struct ro_node* node) {
    reader->node = node;
    reader->capacity = node->vol->window;
    reader->window_start = 0;
    reader->window_length = 0;
    reader->buffer = AllocHeap(reader->capacity);
    return reader->buffer == NULL ? ENOMEM : 0;
}

void RoReaderClose(struct ro_reader* reader) {
    if (reader->buffer != NULL) {
        FreeHeap(reader->buffer);
        reader->buffer = NULL;
    }
}

uint32_t RoReaderMaxWant(const struct ro_reader* reader) {
    /* The window starts up to a block before the offset that's asked for. */
    return reader->capacity - reader->node->vol->dev_block;
}

int RoReaderGet(struct ro_reader* reader, uint64_t offset, uint32_t want, const uint8_t** ptr, uint32_t* avail) {
    struct ro_node* node = reader->node;

    if (want > RoReaderMaxWant(reader)) {
        return EINVAL;
    }
    if (offset >= node->size) {
        *avail = 0;
        *ptr = reader->buffer;
        return 0;
    }

    uint64_t have = MIN((uint64_t) want, node->size - offset);

    bool in_window = reader->window_length != 0
            && offset >= reader->window_start
            && offset + have <= reader->window_start + reader->window_length;

    if (!in_window) {
        uint64_t start = offset & ~(uint64_t) node->vol->dev_block_mask;
        uint64_t length = MIN((uint64_t) reader->capacity, node->size - start);

        size_t got;
        reader->window_length = 0;
        int status = RoNodeReadBytes(node, start, reader->buffer, (size_t) length, &got);
        if (status != 0) {
            return status;
        }
        if (got < length) {
            return EIO;
        }
        reader->window_start = start;
        reader->window_length = (uint32_t) length;
    }

    *ptr = reader->buffer + (uint32_t) (offset - reader->window_start);
    *avail = (uint32_t) have;
    return 0;
}
