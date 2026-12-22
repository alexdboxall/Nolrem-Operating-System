/*
 * core/prof.c - Boot/runtime profiler. See include/prof.h.
 *
 * Events go into one of two halves of a ring buffer. When the half being filled is full, filling carries on in the
 * other one and the full one is printed (by whoever recorded the event that filled it, outside the lock). If
 * both are busy, events are dropped and counted, rather than waiting.
 */

#include <common.h>
#include <prof.h>
#include <log.h>
#include <arch.h>
#include <spinlock.h>
#include <thread.h>
#include <string.h>

#if !KE_PROFILE
pageable void KeInitProf(void) {
}

export void KeProfEvent(int tag, uint32_t a, uint32_t b) {
    (void) tag; (void) a; (void) b;
}

export void KeProfFlush(bool all) {
    (void) all;
}
#else

#ifndef PROF_HALF
#define PROF_HALF       256     /* events per half of the buffer (20 bytes each, two halves) */
#endif
#define PROF_MAX_THREADS 24

struct prof_event {
    uint32_t t;         /* performance counter >> shift, 31 bits (the analyser unwraps it) */
    uint32_t a;
    uint32_t b;
    uint16_t tag;
    uint16_t tid;       /* index into threads[] */
};

static const char* const tag_names[PROF_NUM_TAGS] = {
#define PROF_NAME_ENTRY(id, name) [PROF_##id] = name,
    PROF_TAGS(PROF_NAME_ENTRY)
#undef PROF_NAME_ENTRY
};

static struct spinlock lock;
static bool ready = false;
static unsigned shift = 0;
static uint32_t effective_hz = 0;

static struct prof_event ring[2][PROF_HALF];
static uint32_t count[2];
static bool printing[2];
static int cur = 0;
static uint32_t dropped = 0;
static uint32_t total_recorded = 0;
static bool headers_done = false;
static bool flushing = false;

static struct thread* threads[PROF_MAX_THREADS];
static int num_threads = 0;
static int printed_threads = 0;

pageable void KeInitProf(void) {
    KeInitSpinlock(&lock);
    uint64_t hz = ArchGetPerformanceCounterFrequency();
    if (hz == 0) {
        hz = 1000000;
    }
    shift = 0;
    while ((hz >> shift) > 2000000) {
        shift++;
    }
    effective_hz = (uint32_t) (hz >> shift);
    ready = true;
}

/* With the lock held. Thread numbers start at 1; 0 is 'no thread' and 'too many threads'. */
static int ThreadNumber(struct thread* thr) {
    if (thr == NULL) {
        return 0;
    }
    for (int i = 0; i < num_threads; ++i) {
        if (threads[i] == thr) {
            return i + 1;
        }
    }
    if (num_threads == PROF_MAX_THREADS) {
        return 0;
    }
    threads[num_threads++] = thr;
    return num_threads;
}

export void KeProfEvent(int tag, uint32_t a, uint32_t b) {
    if (!ready || tag < 0 || tag >= PROF_NUM_TAGS) {
        return;
    }

    uint64_t now = ArchGetPerformanceCounter();
    struct thread* thr = KeGetCurrentThread();

    bool need_flush = false;
    KeAcquireSpinlock(&lock);
    if (count[cur] == PROF_HALF) {
        dropped++;      /* both halves are full or being printed */
    } else {
        struct prof_event* ev = &ring[cur][count[cur]++];
        ev->t = ((uint32_t) (now >> shift)) & 0x7FFFFFFF;
        ev->a = a;
        ev->b = b;
        ev->tag = (uint16_t) tag;
        ev->tid = (uint16_t) ThreadNumber(thr);
        total_recorded++;

        if (count[cur] == PROF_HALF) {
            int other = cur ^ 1;
            if (!printing[other] && count[other] == 0) {
                cur = other;
            }
            need_flush = true;
        }
    }
    KeReleaseSpinlock(&lock);

    if (need_flush) {
        KeProfFlush(false);
    }
}

/* Printed once per batch, so that a log that is cut off anywhere still has what is needed to read it. */
static void PrintHeaders(void) {
    uint32_t log_calls, log_chars, log_ticks;
    KeGetLogStats(&log_calls, &log_chars, &log_ticks);

    if (!headers_done) {
        headers_done = true;
        for (int i = 0; i < PROF_NUM_TAGS; ++i) {
            KeLogPrintf("PT %d %s\n", i, (char*) tag_names[i]);
        }
    }
    for (; printed_threads < num_threads; ++printed_threads) {
        KeLogPrintf("PH %d %X\n", printed_threads + 1, (size_t) threads[printed_threads]);
    }

    /* hz is of the times below; log_ticks is in the same units; dropped and total are for the whole run so far. */
    KeLogPrintf("PI %d %d %d %d %d %d\n", (int) effective_hz, (int) dropped, (int) total_recorded,
        (int) log_calls, (int) log_chars, (int) (log_ticks >> shift));
}

/* Picks a half that has something worth printing, and claims it. -1 if none. With the lock held. */
static int ClaimHalf(bool all) {
    for (int pass = 0; pass < 2; ++pass) {
        int h = pass == 0 ? cur ^ 1 : cur;      /* the one that isn't being filled goes first */
        if (printing[h] || count[h] == 0) {
            continue;
        }
        if (h == cur) {
            /* Only the one being filled, and only if asked, and only if filling can move over to the other. */
            int other = cur ^ 1;
            if (!all || printing[other] || count[other] != 0) {
                continue;
            }
            cur = other;
        } else if (!all && count[h] != PROF_HALF) {
            continue;
        }
        printing[h] = true;
        return h;
    }
    return -1;
}

export void KeProfFlush(bool all) {
    if (!ready) {
        return;
    }

    KeAcquireSpinlock(&lock);
    if (flushing) {
        KeReleaseSpinlock(&lock);
        return;
    }
    flushing = true;
    KeReleaseSpinlock(&lock);

    /*
     * 'all' only applies to what was recorded before the call: printing a batch records events of its own (dump), and
     * going on to print those too would never end.
     */
    bool include_partial = all;
    while (true) {
        KeAcquireSpinlock(&lock);
        int h = ClaimHalf(include_partial);
        include_partial = false;
        uint32_t n = h >= 0 ? count[h] : 0;
        KeReleaseSpinlock(&lock);
        if (h < 0) {
            break;
        }

        /* The batch is printed with the log unmuted, and recorded so that its cost can be taken out afterwards. */
        PROF(dump_b, n, 0);
        bool was_muted = KeLogSetMuted(false);
        PrintHeaders();
        for (uint32_t i = 0; i < n; ++i) {
            const struct prof_event* e = &ring[h][i];
            KeLogPrintf("P %d %d %d %d %d\n", (int) e->t, (int) e->tid, (int) e->tag, (int) e->a, (int) e->b);
        }
        KeLogSetMuted(was_muted);
        PROF(dump_e, n, 0);

        KeAcquireSpinlock(&lock);
        count[h] = 0;
        printing[h] = false;
        KeReleaseSpinlock(&lock);
    }

    KeAcquireSpinlock(&lock);
    flushing = false;
    KeReleaseSpinlock(&lock);
}

#endif /* KE_PROFILE */
