#pragma once

#include <stddef.h>

struct file;
struct cpz_image;

/*
 * Mapping CPZ files (see cpz.h) into memory with the VMM, decompressing a page at a time when it is touched.
 *
 * This sits entirely on top of the public VMM interface (KeAllocFileMemory + a virt_loader); the VMM itself
 * knows nothing about it.
 *
 *     struct cpz_image* img = KeOpenCpzImage(file);
 *     void* a = KeAllocCompressedFileMemory(img, 0, len, 0);
 *     void* b = KeAllocCompressedFileMemory(img, 2 * PAGE_SIZE, PAGE_SIZE, 0);     // any number of mappings
 *     ...
 *     KeFreeMemory(a, len);
 *     KeFreeMemory(b, PAGE_SIZE);
 *     KeDerefObject(img);                                       // LAST - see below
 *
 * The image is an ordinary refcounted object (OBJ_CPZ_INST) that the caller owns. It holds the file's
 * table and is the loader context of every mapping made from it, so, exactly like the bitmap storage that
 * its reloader hangs off, it MUST outlive them: KeFreeMemory() every mapping first, then drop the image.
 */

/* Call once at boot, after the object system is up. Registers OBJ_CPZ_INST. */
void KeInitCpzImages(void);

/*
 * Reads and validates the header and table of a CPZ file. Takes its own reference on 'file'. Returns an image
 * with one reference (yours), or NULL if it isn't a valid CPZ file, on an IO error or if out of memory.
 * May block. The file must not change while the image, or anything mapped from it, exists.
 */
struct cpz_image* KeOpenCpzImage(struct file* file);

/* Size of the decompressed image in bytes: a whole number of pages, so it includes the zero padding. */
size_t KeGetCpzImageSize(struct cpz_image* image);

int KeCheckCpzSignature(struct file* file, bool* is_cpz);

/*
 * For something that takes either: opens 'file' as CPZ if it is, with a single read of the start of it (where
 * KeCheckCpzSignature() and KeOpenCpzImage() each make their own). Returns 0 with *out = a new image (the caller's one
 * reference) if it is a CPZ file, or 0 with *out = NULL if it isn't one (it hasn't the signature), or an error: EINVAL
 * if it has the signature but isn't sound, ENOMEM, or the read's.
 */
int KeOpenCpzImageIfCpz(struct file* file, struct cpz_image** out);

/*
 * Like KeAllocFileMemory(), but memory reads as the DECOMPRESSED image. Each page is decompressed by the
 * page-fault handler when first touched, and again after a KeDiscardPage(). Nothing is read from the file here.
 *
 * 'offset' and 'bytes' are positions in the decompressed image, not in the file: offset must be page aligned
 * and [offset, offset + bytes) must lie inside KeGetCpzImageSize(). A CPZ file doesn't record the length of the
 * original, so the caller has to know how much of it is real; the padding reads as zeros.
 *
 * Release with KeFreeMemory(ptr, bytes) as usual. Writable mappings work (pages are private) but a page that has
 * been written can't be discarded, as there is no way to write it back.
 *
 * Returns NULL on a bad argument or if out of memory. Does not take ownership of, or a reference to, 'image'.
 */
void* KeAllocCompressedFileMemory(struct cpz_image* image, size_t offset, size_t bytes, int flags);

/*
 * For a loader of your own that has to do something to what it reads (the module loader relocates it), and so can't
 * use KeAllocCompressedFileMemory().
 *
 * KeReadCpzImagePage() expands page 'index' of the decompressed image into 'out' (PAGE_SIZE bytes, all written; zeros
 * if it fails). It allocates nothing, so it can be used where a page is being filled in.
 *
 * KeReadCpzImageBytes() is for the odd few bytes: 'len' bytes from 'offset' in the decompressed image, zeros from
 * where the image ends. It allocates a page to expand into (so ENOMEM is possible).
 */
int KeReadCpzImagePage(struct cpz_image* image, size_t index, void* out);
int KeReadCpzImageBytes(struct cpz_image* image, size_t offset, void* buf, size_t len);
