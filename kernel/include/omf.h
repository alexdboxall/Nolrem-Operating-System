#pragma once

struct cpz_image;

/*
 * A file that is mapped into memory, all of it, for reading. Once it is open it never changes, so any number of threads
 * can read it at the same time. Where in it each of them is reading is not part of it: that is an omf_cursor, which the
 * reader makes for itself (KeOmfInitCursor()), as a variable on its stack, and which nobody else can see. So readers don't
 * disturb each other, and there is nothing to lock.
 *
 * KeOmfClose() has to be done by the last one that uses it. (Cursors don't hold a reference: they are for the time
 * that something is reading, not for keeping the file open.)
 */
struct open_mapped_file {
    struct file* f;
    struct cpz_image* cpz;
    void* ptr;                  /* NULL if it isn't open */
    off_t len;
};

/*
 * A place in an open_mapped_file, and whether reading from it has gone wrong (anything that goes outside the file does
 * that, and from then on every read gives 0 and an error, until the cursor is made again). It belongs to whoever made it, and
 * is not safe to share between threads.
 */
struct omf_cursor {
    struct open_mapped_file* omf;
    off_t cursor;
    bool error;
};

#define OMF_TRANSPARENT_DECOMPRESS  (1 << 0)

int KeOpenAndMapFile(const char* path, int flags, struct open_mapped_file* out);

/* DOUBLE CLOSE IS ALLOWED! */
void KeOmfClose(struct open_mapped_file* omf); 

/* A cursor at the start of the file. It has the error flag set if the file isn't open. */
void KeOmfInitCursor(struct omf_cursor* cur, struct open_mapped_file* omf);

void KeOmfAdvance(struct omf_cursor* cur, size_t amount);
void KeOmfJump(struct omf_cursor* cur, size_t offset);
uint8_t KeOmfRead8(struct omf_cursor* cur);
uint8_t KeOmfRead8AndAdvance(struct omf_cursor* cur);

uint16_t KeOmfRead16BE(struct omf_cursor* cur);
uint32_t KeOmfRead32BE(struct omf_cursor* cur);
uint16_t KeOmfRead16AndAdvanceBE(struct omf_cursor* cur);
uint32_t KeOmfRead32AndAdvanceBE(struct omf_cursor* cur);
uint16_t KeOmfRead16LE(struct omf_cursor* cur);
uint32_t KeOmfRead32LE(struct omf_cursor* cur);
uint16_t KeOmfRead16AndAdvanceLE(struct omf_cursor* cur);
uint32_t KeOmfRead32AndAdvanceLE(struct omf_cursor* cur);

int KeOmfCopyOut(struct omf_cursor* cur, uint8_t* out, size_t bytes);
