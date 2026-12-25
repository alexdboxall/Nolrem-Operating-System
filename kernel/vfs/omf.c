#include <common.h>
#include <vmm.h>
#include <vfs.h>
#include <fcntl.h>
#include <omf.h>
#include <cpz.h>
#include <errno.h>
#include <unaligned.h>

/*
 * Opens 'path' read-only and maps all of it at out->ptr, out->len bytes.
 *
 * Reading what is mapped is done with a cursor (see omf.h), which each reader makes for itself.
 *
 * flags:
 *   OMF_TRANSPARENT_DECOMPRESS   if the file starts with the CPZ signature it is opened as a CPZ image and what is
 *                                mapped is the DECOMPRESSED data: out->ptr / out->len / every KeOmfRead*() see the
 *                                original file's contents and size, as if it had never been compressed. Pages are
 *                                expanded on demand as they are touched. out->f is still the file on disk.
 *                                A file that has the signature but is not a sound CPZ image is an error (EINVAL),
 *                                not a plain file that happens to start with those letters.
 *   0                            the file is mapped as it is, CPZ or not.
 */
export pageable int KeOpenAndMapFile(const char* path, int flags, struct open_mapped_file* out) {
    if (out == NULL) {
        return EINVAL;
    }
    out->f = NULL;
    out->cpz = NULL;
    out->ptr = NULL;
    out->len = 0;
    if (path == NULL || (flags & ~OMF_TRANSPARENT_DECOMPRESS) != 0) {
        return EINVAL;
    }
    int res = KeOpenFile(path, O_RDONLY, 0, &out->f);
    if (res != 0) {
        out->f = NULL;
        return res;
    }
    off_t full_size = out->f->node->stat.st_size;
    size_t len = (size_t) full_size;
    if (full_size <= 0 || (uintmax_t) len != (uintmax_t) full_size) {
        KeOmfClose(out);
        return EINVAL;
    }

    /*
     * A CPZ image takes its own reference on the file, so there is no need to close and reopen it: the file we
     * already have open IS the one the image reads its pages from, and nothing can swap it for another in between.
     */
    bool is_cpz = false;
    if (flags & OMF_TRANSPARENT_DECOMPRESS) {
        res = KeCheckCpzSignature(out->f, &is_cpz);
        if (res != 0) {                 /* couldn't even look: don't guess "plain file" and hand back compressed bytes */
            KeOmfClose(out);
            return res;
        }
    }
    if (is_cpz) {
        out->cpz = KeOpenCpzImage(out->f);
        if (out->cpz == NULL) {
            KeOmfClose(out);
            return EINVAL;
        }
        len = KeGetCpzImageSize(out->cpz);
        /* TODO: lock the file as below; for a CPZ image it matters more, the page table was read once at open. */
        out->ptr = KeAllocCompressedFileMemory(out->cpz, 0, len, 0);
    } else {
        /* TODO: we also want to lock the file so that no-one can modify it under
         * us if a part of it gets paged out. */
        out->ptr = KeAllocFileMemory(out->f, 0, len, 0, 0);
    }
    if (out->ptr == NULL) {
        KeOmfClose(out);
        return ENOMEM;
    }
    out->len = len;
    return 0;
}

/* DOUBLE CLOSE IS ALLOWED! */
export pageable void KeOmfClose(struct open_mapped_file* omf) {
    if (omf == NULL) {
        return;
    }
    if (omf->ptr != NULL) {
        KeFreeMemory(omf->ptr, omf->len);
        omf->ptr = NULL;
    }
    if (omf->cpz != NULL) {
        KeDerefObject(omf->cpz);
        omf->cpz = NULL;
    }
    if (omf->f != NULL) {
        KeDerefObject(omf->f);
        omf->f = NULL;
    }
    omf->len = 0;
}

export pageable void KeOmfInitCursor(struct omf_cursor* cur, struct open_mapped_file* omf) {
    cur->omf = omf;
    cur->cursor = 0;
    cur->error = (omf == NULL || omf->ptr == NULL);
}

export pageable void KeOmfAdvance(struct omf_cursor* cur, size_t amount) {
    if (cur->cursor + amount < cur->cursor) {
        cur->error = true;
        return;
    }
    cur->cursor += amount;
    if (cur->cursor > cur->omf->len) {
        cur->error = true;
    }
}

export pageable void KeOmfJump(struct omf_cursor* cur, size_t offset) {
    cur->cursor = offset;
    if (cur->cursor > cur->omf->len) {
        cur->error = true;
    }
}

export pageable int KeOmfCopyOut(struct omf_cursor* cur, uint8_t* out, size_t bytes) {
    if (cur->error) {
        return EBADF;
    }

    if (cur->cursor > cur->omf->len || bytes > cur->omf->len - cur->cursor) {
        cur->error = true;
        return EFAULT;
    }

    if (bytes > 0) {
        memcpy(out, AddVoidPtr(cur->omf->ptr, cur->cursor), bytes);
        cur->cursor += bytes;
    }

    return 0;
}

export pageable uint8_t KeOmfRead8(struct omf_cursor* cur) {
    if (cur->error || cur->cursor >= cur->omf->len) {
        cur->error = true;
        return 0;
    }
    return ReadUnaligned8LE(AddVoidPtr(cur->omf->ptr, cur->cursor));
}

export pageable uint16_t KeOmfRead16LE(struct omf_cursor* cur) {
    if (cur->error || cur->omf->len < 2 || (cur->cursor > cur->omf->len - 2)) {
        cur->error = true;
        return 0;
    }
    return ReadUnaligned16LE(AddVoidPtr(cur->omf->ptr, cur->cursor));
}

export pageable uint32_t KeOmfRead32LE(struct omf_cursor* cur) {
    if (cur->error || cur->omf->len < 4 || (cur->cursor > cur->omf->len - 4)) {
        cur->error = true;
        return 0;
    }
    return ReadUnaligned32LE(AddVoidPtr(cur->omf->ptr, cur->cursor));
}

export pageable uint8_t KeOmfRead8AndAdvance(struct omf_cursor* cur) {
    uint8_t rv = KeOmfRead8(cur);
    KeOmfAdvance(cur, 1);
    return rv;
}

export pageable uint16_t KeOmfRead16AndAdvanceLE(struct omf_cursor* cur) {
    uint16_t rv = KeOmfRead16LE(cur);
    KeOmfAdvance(cur, 2);
    return rv;
}

export pageable uint32_t KeOmfRead32AndAdvanceLE(struct omf_cursor* cur) {
    uint32_t rv = KeOmfRead32LE(cur);
    KeOmfAdvance(cur, 4);
    return rv;
}

export pageable uint16_t KeOmfRead16BE(struct omf_cursor* cur) {
    if (cur->error || cur->omf->len < 2 || (cur->cursor > cur->omf->len - 2)) {
        cur->error = true;
        return 0;
    }
    return ReadUnaligned16BE(AddVoidPtr(cur->omf->ptr, cur->cursor));
}

export pageable uint32_t KeOmfRead32BE(struct omf_cursor* cur) {
    if (cur->error || cur->omf->len < 4 || (cur->cursor > cur->omf->len - 4)) {
        cur->error = true;
        return 0;
    }
    return ReadUnaligned32BE(AddVoidPtr(cur->omf->ptr, cur->cursor));
}

export pageable uint16_t KeOmfRead16AndAdvanceBE(struct omf_cursor* cur) {
    uint16_t rv = KeOmfRead16BE(cur);
    KeOmfAdvance(cur, 2);
    return rv;
}

export pageable uint32_t KeOmfRead32AndAdvanceBE(struct omf_cursor* cur) {
    uint32_t rv = KeOmfRead32BE(cur);
    KeOmfAdvance(cur, 4);
    return rv;
}
