/*
 * Tests for the heap (mem/heapex.c), mostly of ReallocHeapEx(): that a block that shrinks gives back what it doesn't
 * need, that one that grows into a free neighbour doesn't move, and that nothing is lost or overwritten by either.
 * They run on a heap of their own (InitHeapEx() lets the memory come from anywhere), so that what is next to what
 * can be known, and the kernel's heap isn't touched.
 */

#include <_test.h>
#include <common.h>
#include <heap.h>
#include <heapex.h>
#include <string.h>

#ifndef NDEBUG

#define ARENA_SIZE      (128 * 1024)
#define CHUNK           4096

static uint8_t* raw;            /* what came from the kernel heap, and is given back at the end */
static uint8_t* arena;
static size_t arena_used;
static struct heap test_heap;

static void* TestGetMemory(size_t* size) {
    size_t want = (*size + CHUNK - 1) & ~((size_t) CHUNK - 1);
    if (arena_used + want > ARENA_SIZE) {
        return NULL;
    }
    void* p = arena + arena_used;
    arena_used += want;
    *size = want;
    return p;
}

static void TestReturnMemory(void* ptr, size_t size) {
    (void) ptr;
    (void) size;
}

static void SetUpHeap(void) {
    /* Aligned up, as the chunks have to be. */
    CHECK(raw != NULL);
    arena = (uint8_t*) (((size_t) raw + 63) & ~((size_t) 63));
    arena_used = 0;
    memset(&test_heap, 0, sizeof(test_heap));
    InitHeapEx(&test_heap, TestGetMemory, TestReturnMemory);
}

static void Fill(uint8_t* p, size_t n, uint8_t seed) {
    for (size_t i = 0; i < n; i++) {
        p[i] = (uint8_t) (seed + i * 7);
    }
}

static bool Verify(const uint8_t* p, size_t n, uint8_t seed) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] != (uint8_t) (seed + i * 7)) {
            return false;
        }
    }
    return true;
}

static void TestShrinkGivesBack(void) {
    SetUpHeap();
    uint8_t* p = AllocHeapEx(&test_heap, 1000, 0);
    uint8_t* guard = AllocHeapEx(&test_heap, 64, 0);       /* so that p isn't at the end of anything free */
    CHECK(p != NULL && guard != NULL);
    Fill(p, 1000, 3);

    size_t before = test_heap.outstanding_allocated_memory;
    uint8_t* r = ReallocHeapEx(&test_heap, p, 100);
    CHECK(r == p);
    CHECK(Verify(r, 100, 3));
    CHECK(GetAllocationSizeEx(&test_heap, r) == 104);
    CHECK(test_heap.outstanding_allocated_memory < before - 800);

    /* What was given back can be allocated again. */
    uint8_t* s = AllocHeapEx(&test_heap, 800, 0);
    CHECK(s != NULL);
    CHECK(s + 800 <= r || s >= r + 104);

    FreeHeapEx(&test_heap, s);
    FreeHeapEx(&test_heap, r);
    FreeHeapEx(&test_heap, guard);
    CHECK(test_heap.outstanding_allocated_memory == 0);
}

static void TestShrinkTooSmallToSplit(void) {
    SetUpHeap();
    uint8_t* p = AllocHeapEx(&test_heap, 100, 0);
    uint8_t* guard = AllocHeapEx(&test_heap, 64, 0);
    size_t before = test_heap.outstanding_allocated_memory;
    size_t size_before = GetAllocationSizeEx(&test_heap, p);

    /* 96 bytes is 8 less than the block is, and 8 is not enough to be a free block. */
    uint8_t* r = ReallocHeapEx(&test_heap, p, 96);
    CHECK(r == p);
    CHECK(GetAllocationSizeEx(&test_heap, r) == size_before);
    CHECK(test_heap.outstanding_allocated_memory == before);

    FreeHeapEx(&test_heap, r);
    FreeHeapEx(&test_heap, guard);
    CHECK(test_heap.outstanding_allocated_memory == 0);
}

static void TestGrowInPlace(void) {
    SetUpHeap();
    /* Blocks are made from the end of the free space downwards, so `b` is below `a`: a is what follows b. */
    uint8_t* a = AllocHeapEx(&test_heap, 200, 0);
    uint8_t* b = AllocHeapEx(&test_heap, 200, 0);
    CHECK(a != NULL && b != NULL);
    CHECK(b < a);
    Fill(b, 200, 9);

    /* While a is in use it can't. */
    size_t before = test_heap.outstanding_allocated_memory;
    uint8_t* moved = ReallocHeapEx(&test_heap, b, 350);
    CHECK(moved != NULL && moved != b);
    CHECK(Verify(moved, 200, 9));
    CHECK(GetAllocationSizeEx(&test_heap, moved) >= 350);
    (void) before;
    FreeHeapEx(&test_heap, moved);

    /* Once it's free, it does. */
    uint8_t* c = AllocHeapEx(&test_heap, 200, 0);
    uint8_t* d = AllocHeapEx(&test_heap, 200, 0);
    CHECK(d < c);
    Fill(d, 200, 21);
    FreeHeapEx(&test_heap, c);
    uint8_t* grown = ReallocHeapEx(&test_heap, d, 350);
    CHECK(grown == d);
    CHECK(Verify(grown, 200, 21));
    CHECK(GetAllocationSizeEx(&test_heap, grown) >= 350);

    /* ... and when it is a lot bigger than needed, the rest goes back. */
    uint8_t* e = AllocHeapEx(&test_heap, 100, 0);
    uint8_t* f = AllocHeapEx(&test_heap, 3000, 0);
    uint8_t* g = AllocHeapEx(&test_heap, 100, 0);
    CHECK(g < f && f < e);
    FreeHeapEx(&test_heap, f);
    Fill(g, 100, 40);
    size_t out_before = test_heap.outstanding_allocated_memory;
    uint8_t* g2 = ReallocHeapEx(&test_heap, g, 200);
    CHECK(g2 == g);
    CHECK(Verify(g2, 100, 40));
    CHECK(test_heap.outstanding_allocated_memory < out_before + 200);          /* not the whole 3000 */
    uint8_t* h = AllocHeapEx(&test_heap, 2000, 0);
    CHECK(h != NULL && h > g2 && h < e);

    FreeHeapEx(&test_heap, h);
    FreeHeapEx(&test_heap, g2);
    FreeHeapEx(&test_heap, e);
    FreeHeapEx(&test_heap, grown);
    FreeHeapEx(&test_heap, a);
    CHECK(test_heap.outstanding_allocated_memory == 0);
}

static uint32_t rng_state = 1;
static uint32_t Rand(void) {
    rng_state = rng_state * 1664525u + 1013904223u;
    return rng_state >> 8;
}

/* Lots of allocations, reallocations (both ways) and frees, each checked to still have what was put in it. */
static void TestStress(void) {
    SetUpHeap();
    enum { SLOTS = 48, OPS = 6000 };
    static uint8_t* ptr[SLOTS];
    static size_t len[SLOTS];
    static uint8_t seed[SLOTS];
    memset(ptr, 0, sizeof(ptr));
    memset(len, 0, sizeof(len));

    for (int op = 0; op < OPS; op++) {
        int i = (int) (Rand() % SLOTS);
        size_t want = 1 + Rand() % (Rand() % 4 == 0 ? 1500 : 150);

        if (ptr[i] != NULL) {
            CHECK(Verify(ptr[i], len[i], seed[i]));
        }

        switch (Rand() % 4) {
        case 0:
            if (ptr[i] != NULL) {
                FreeHeapEx(&test_heap, ptr[i]);
                ptr[i] = NULL;
                len[i] = 0;
            }
            break;
        default: {
            uint8_t* np = ReallocHeapEx(&test_heap, ptr[i], want);
            if (np == NULL) {
                /* Out of the arena: free everything in this slot and carry on. */
                if (ptr[i] != NULL) {
                    FreeHeapEx(&test_heap, ptr[i]);
                }
                ptr[i] = NULL;
                len[i] = 0;
                break;
            }
            size_t keep = len[i] < want ? len[i] : want;
            CHECK(Verify(np, keep, seed[i]));
            CHECK(GetAllocationSizeEx(&test_heap, np) >= want);
            seed[i] = (uint8_t) Rand();
            Fill(np, want, seed[i]);
            ptr[i] = np;
            len[i] = want;
            break;
        }
        }

        /* Nothing overlaps anything else. (Checked now and again, as it is slow.) */
        if (op % 400 == 0) {
            for (int a = 0; a < SLOTS; a++) {
                for (int b = a + 1; b < SLOTS; b++) {
                    if (ptr[a] == NULL || ptr[b] == NULL) {
                        continue;
                    }
                    CHECK(ptr[a] + len[a] <= ptr[b] || ptr[b] + len[b] <= ptr[a]);
                }
            }
        }
    }

    for (int i = 0; i < SLOTS; i++) {
        if (ptr[i] != NULL) {
            CHECK(Verify(ptr[i], len[i], seed[i]));
            FreeHeapEx(&test_heap, ptr[i]);
        }
    }
    CHECK(test_heap.outstanding_allocated_memory == 0);

    /* Everything given back joined up again: one allocation as big as most of what was taken fits. */
    void* big = AllocHeapEx(&test_heap, arena_used / 2, 0);
    CHECK(big != NULL);
    FreeHeapEx(&test_heap, big);
    CHECK(test_heap.outstanding_allocated_memory == 0);
}

/* HEAP_NO_REQUEST_MEM: uses what the heap already has, but never asks the system for more. */
static void TestNoRequestMemory(void) {
    SetUpHeap();

    /* Nothing yet, so there is nothing to use. */
    CHECK(AllocHeapEx(&test_heap, 100, HEAP_NO_REQUEST_MEM) == NULL);
    CHECK(arena_used == 0);

    /* Asking normally gets a chunk, whose leftovers can then be used. */
    uint8_t* a = AllocHeapEx(&test_heap, 100, 0);
    CHECK(a != NULL);
    size_t used = arena_used;
    CHECK(used > 0);

    uint8_t* b = AllocHeapEx(&test_heap, 200, HEAP_NO_REQUEST_MEM);
    CHECK(b != NULL);
    CHECK(arena_used == used);
    Fill(a, 100, 3);
    Fill(b, 200, 9);

    /* Too big for what is left: refused, rather than getting more. */
    CHECK(AllocHeapEx(&test_heap, CHUNK * 8, HEAP_NO_REQUEST_MEM) == NULL);
    CHECK(arena_used == used);

    /* The same size is fine if it is allowed to ask. */
    uint8_t* c = AllocHeapEx(&test_heap, CHUNK * 8, 0);
    CHECK(c != NULL);
    CHECK(arena_used > used);

    CHECK(Verify(a, 100, 3));
    CHECK(Verify(b, 200, 9));
    FreeHeapEx(&test_heap, a);
    FreeHeapEx(&test_heap, b);
    FreeHeapEx(&test_heap, c);
    CHECK(test_heap.outstanding_allocated_memory == 0);
}

void RunHeapTests(void) {
    raw = AllocHeap(ARENA_SIZE + 64);
    if (raw == NULL) {
        TRACE("  not enough memory for the heap tests, so they are skipped\n");
        return;
    }
    RUN_TEST(TestShrinkGivesBack);
    RUN_TEST(TestShrinkTooSmallToSplit);
    RUN_TEST(TestGrowInPlace);
    RUN_TEST(TestStress);
    RUN_TEST(TestNoRequestMemory);
    FreeHeap(raw);
    raw = NULL;
}

#else

void RunHeapTests(void) {
}

#endif