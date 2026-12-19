#pragma once

#include <common.h>

/*
 * Boot/runtime profiler.
 *
 * PROF(tag, a, b) records "this thread did <tag> at this moment" (with two numbers of the caller's choice) in a small
 * in-memory buffer. It doesn't print anything at that point, so recording an event is cheap (the cost of reading the
 * performance counter, a spinlock and a copy) and doesn't disturb what is being measured. The buffer is printed to the
 * log in batches (when it fills up, when the floppy has been idle for a while, or by KeProfFlush()), as lines like
 *
 *      P <time> <thread> <tag> <a> <b>
 *
 * which tools/profanalyze.py turns into a report. Time is in ticks of the performance counter (the header lines say
 * how many to the second); thread is a small number (the header lines say which thread each is).
 *
 * Tags that end in '+' begin something and the matching '-' ends it: the analyser pairs them up per thread.
 *
 * The whole thing is switched off by building with -DKE_PROFILE=0: PROF() then compiles to nothing.
 *
 * Don't call from an interrupt handler (the batch printing is not for interrupt context).
 */

#ifndef KE_PROFILE
#define KE_PROFILE 1
#endif

/* Names must not contain spaces. */
#define PROF_TAGS(X) \
    X(mark,         "mark")         /* for ad hoc use: a and b are whatever you like */ \
    X(dump_b,       "dump+")        /* printing a batch (a = events): everything inside this is the profiler's own cost */ \
    X(dump_e,       "dump-") \
    X(pf_b,         "pf+")          /* page fault: a = address, b = flags */ \
    X(pf_e,         "pf-") \
    X(origin_b,     "origin+")      /* filling a page from its file origin: a = file offset, b = 1 if it has its own loader */ \
    X(origin_e,     "origin-") \
    X(reloc_b,      "reloc+")       /* loading a page of a module: a = address of the page */ \
    X(reloc_e,      "reloc-") \
    X(cpz_b,        "cpz+")         /* decompressing a page of a CPZ image: a = page index */ \
    X(cpz_e,        "cpz-") \
    X(vgabmp_b,     "vgabmp+")      /* VGA driver rebuilding a page of a bitmap: a = offset */ \
    X(vgabmp_e,     "vgabmp-") \
    X(fatreq_b,     "fatreq+")      /* FAT thread handling a request: a = offset, b = length */ \
    X(fatreq_e,     "fatreq-") \
    X(fatdisk_b,    "fatdisk+")     /* FAT waiting for one disk transfer: a = offset, b = length */ \
    X(fatdisk_e,    "fatdisk-") \
    X(flp_queue,    "flp_queue")    /* request handed to the floppy thread: a = first sector, b = sectors */ \
    X(flp_start,    "flp_start")    /* floppy thread picked it up: a = first sector */ \
    X(flpio_b,      "flp_io+")      /* floppy thread doing a request: a = first sector, b = sectors */ \
    X(flpio_e,      "flp_io-") \
    X(flpspin_b,    "flp_spin+")    /* waiting for the motor to spin up */ \
    X(flpspin_e,    "flp_spin-") \
    X(flpseek_b,    "flp_seek+")    /* seeking: a = cylinder */ \
    X(flpseek_e,    "flp_seek-") \
    X(flpxfer_b,    "flp_xfer+")    /* one DMA transfer: a = first sector, b = sectors */ \
    X(flpxfer_e,    "flp_xfer-") \
    X(flp_idle,     "flp_idle")     /* floppy thread had nothing to do for a while, motor off */ \
    X(dc_hit,       "dc_hit")       /* disk cache hit: a = first block, b = blocks */ \
    X(dc_miss,      "dc_miss")      /* disk cache miss: a = first block, b = blocks */ \
    X(reclaim_b,    "reclaim+")     /* KeReclaimMemory */ \
    X(reclaim_e,    "reclaim-") \
    X(modload_b,    "modload+")     /* loading a module's file */ \
    X(modload_e,    "modload-") \
    X(symload_b,    "symload+")     /* reading a module's symbols */ \
    X(symload_e,    "symload-")

#define PROF_ENUM_ENTRY(id, name) PROF_##id,
enum prof_tag {
    PROF_TAGS(PROF_ENUM_ENTRY)
    PROF_NUM_TAGS
};
#undef PROF_ENUM_ENTRY

/* These exist whether or not KE_PROFILE is set (when it isn't, they do nothing), so drivers can always import them. */
export void KeProfEvent(int tag, uint32_t a, uint32_t b);

/* Prints what has been recorded. 'all' says to print the partly filled buffer too (otherwise only full ones). */
export void KeProfFlush(bool all);

/* Call once, after the scheduler is up. Events before this are ignored. */
void KeInitProf(void);

#if KE_PROFILE
#define PROF(tag, a, b) KeProfEvent(PROF_##tag, (uint32_t) (size_t) (a), (uint32_t) (size_t) (b))
#else
#define PROF(tag, a, b) ((void) 0)
#endif
