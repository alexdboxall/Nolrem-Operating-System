#include <common.h>
#include <errno.h>
#include <arch.h>
#include <panic.h>
#include <assert.h>
#include <heap.h>
#include <string.h>

#define CACHE_SIZE  16

static size_t ClzWord(size_t v) {
    if (v == 0) {
        /* __builtin_clz(0) is undefined. A zero length region has a bit length of zero. */
        return sizeof(size_t) * 8;
    }
    if (sizeof(size_t) == 4) {
        return __builtin_clz(v);
    } else {
        return __builtin_clzll(v);
    }
}

struct emit_context {
    size_t partial;
    size_t* in;
    size_t in_idx;
    size_t out_idx;
    uint8_t bits_used;
    uint8_t dry_run     : 1;
    uint8_t num_cached  : 8;
    size_t cache[CACHE_SIZE];
};

#define SIZE_T_BITS ((int) (sizeof(size_t) * 8))
#define PAGE_WORDS  (PAGE_SIZE / sizeof(size_t))

static int Output(struct emit_context* ec, size_t val) {
    /* We can only write over words that we have already read. */
    if (ec->out_idx >= ec->in_idx) {
        return EOVERFLOW;
    }
    if (!ec->dry_run) {
        ec->in[ec->out_idx] = val;
    }
    ec->out_idx++;
    return 0;
}

static size_t ReadNext(struct emit_context* ec) {
    assert(ec->in_idx != PAGE_WORDS);
    return ec->in[ec->in_idx++];
}

static int KeEmitCompressedStackBits(struct emit_context* ec, size_t val, int bits) {
    if (bits > SIZE_T_BITS) {
        return EOVERFLOW;
    }

    /* Only keep the bits we were asked for, so that they can't leak into the next field. */
    if (bits < SIZE_T_BITS) {
        val &= (((size_t) 1) << bits) - 1;
    }

    if (ec->dry_run) {
        /* Speed it up on dry run by not bothering to calculate the values. */
        int total = ec->bits_used + bits;
        if (total >= SIZE_T_BITS) {
            /* Advance index and check overflow - don't write anything (dry). */
            int res = Output(ec, 0);
            if (res != 0) {
                return res;
            }
        }
        ec->bits_used = (uint8_t) (total & (SIZE_T_BITS - 1));
        return 0;
    }

    ec->partial |= (val << ec->bits_used);
    if (bits + ec->bits_used < SIZE_T_BITS) {
        ec->bits_used += bits;

    } else if (bits + ec->bits_used == SIZE_T_BITS) {
        int res = Output(ec, ec->partial);
        if (res != 0) {
            return res;
        }
        ec->bits_used = 0;
        ec->partial = 0;

    } else {
        int first_part = SIZE_T_BITS - ec->bits_used;
        int second_part = bits - first_part;
        int res = Output(ec, ec->partial);
        if (res != 0) {
            return res;
        }
        ec->bits_used = (uint8_t) second_part;
        ec->partial = val >> first_part;
    }
    return 0;
}

/*
 * The last word is rarely full, so write out what is left of it.
 */
static int KeFlushCompressedStackBits(struct emit_context* ec) {
    if (ec->bits_used == 0) {
        return 0;
    }
    int res = Output(ec, ec->partial);
    if (res != 0) {
        return res;
    }
    ec->bits_used = 0;
    ec->partial = 0;
    return 0;
}

/*
 * Bit-packed, lowest bit first. After the header there is a stream of:
 *
 *      ZERO        000                                     3 bits
 *      ONE         001 <1: 0 = 1, 1 = -1>                  4
 *      LITERAL     010 <whole word>                        35
 *      RUN         011 <5: repeat the previous word n times, 1 to 31>      8
 *      CACHE       100 <4: index>                          7
 *      SMALL       101 0 <5: val - 2>                      9       val is 2 to 33
 *      SMALL       101 1 <12: val>                         16      val is 0 to 4095 (cached)
 *      STACK       110 <8: slot index>                     11
 *      PTR         111 <1: 0 = heap, 1 = exec> <width>     4 + width
 *
 * The header is: the dead zone in words, then exec_bits (4), then heap_bits (4).
 * The width of a region is its bits + 8.
 *
 * For the decompressor:
 *  - The dead zone decompresses to zeros.
 *  - The previous word (for RUN) starts as zero.
 *  - STACK is the number of words past `current_sp`, which is the slot *after* the
 *    one being decoded (in_page + (index + 1) * sizeof(size_t)).
 *  - PTR heap is heap_base + index * 4. PTR exec is exec_base + offset.
 *  - The cache starts empty. A hit moves the entry to the front. Anything that goes
 *    through CheckCache and misses is put at the front (the last entry falls off).
 *    That is everything except ZERO, ONE, RUN and the short SMALL.
 */
#define CMD_ZERO        0b000
#define CMD_ONE         0b001
#define CMD_LITERAL     0b010
#define CMD_RUN         0b011
#define CMD_CACHE       0b100
#define CMD_SMALL       0b101
#define CMD_STACK       0b110
#define CMD_PTR         0b111

#define RUN_MAX         31
#define RUN_COST_BITS   (3 + 5)

#define EMIT(expr, bits) if ((res = KeEmitCompressedStackBits(ec, (expr), (bits)))) { return res; }

/* If in cache, emits the cache entry, sets *hit and brings it to the front.
 * Otherwise doesn't emit anything, clears *hit and adds it to the front. */
static int CheckCache(struct emit_context* ec, size_t val, bool* hit) {
    int res;
    int cache_index = -1;

    for (int i = 0; i < ec->num_cached; ++i) {
        if (ec->cache[i] == val) {
            cache_index = i;
            break;
        }
    }

    if (cache_index != -1) {
        EMIT(CMD_CACHE, 3);
        EMIT(cache_index, 4);

        /* Bring to the front for next time. */
        for (int i = cache_index; i > 0; --i) {
            ec->cache[i] = ec->cache[i - 1];
        }
        ec->cache[0] = val;

    } else {
        /* Shuffle the others down (the last one falls off), and put it at the front. */
        int last = (ec->num_cached == CACHE_SIZE) ? (CACHE_SIZE - 1) : ec->num_cached++;
        for (int i = last; i > 0; --i) {
            ec->cache[i] = ec->cache[i - 1];
        }
        ec->cache[0] = val;
    }

    *hit = (cache_index != -1);
    return 0;
}

/*
 * How many bits it takes to encode `val` again, straight after it was last encoded
 * (so if it needs the cache at all, it's right at the front).
 */
static int RepeatCostBits(size_t val) {
    if (val == 0) {
        return 3;
    } else if (val == 1 || val == (size_t) -1) {
        return 4;
    } else if (val - 2 <= 0x1F) {
        return 9;
    } else {
        return 3 + 4;
    }
}

/*
 * Returns 0 if (for a dry run: if it would) fit and save at least 1/8th of the page.
 * Anything else is an error, or not being worth it.
 */
static int KeRunCompressionOnStackPage(
    struct emit_context* ec,
    int exec_bits,
    int heap_bits,
    size_t exec_base,
    size_t heap_base,
    size_t in_page,
    size_t initial_deadzone
) {
    int res;

    if (initial_deadzone >= PAGE_SIZE) {
        return EINVAL;
    }

    /*
     * If deadzone unaligned, at most we encode an extra 3 bytes of dead data.
     * This rounds down, so safe - we only ever reduce the deadzone.
     */
    initial_deadzone >>= __builtin_ctz(sizeof(size_t));

    /*
     * Don't read the deadzone - also gives the in-place compressor way more
     * wiggle room.
     */
    ec->in_idx = initial_deadzone;

    /* Fine to emit before our first read - as it buffers in the `partial`. */
    EMIT(initial_deadzone, __builtin_ctz(PAGE_SIZE) - __builtin_ctz(sizeof(size_t)) /* the >> above*/);
    EMIT(exec_bits, 4);
    EMIT(heap_bits, 4);

    size_t prev_val = 0;

    while (ec->in_idx < PAGE_WORDS) {
        size_t val = ReadNext(ec);

        if (val == prev_val) {
            /*
             * See how many more follow. They're not read yet, so they're still
             * there, even when compressing in place.
             */
            size_t run = 1;
            while (run < RUN_MAX
                && ec->in_idx + (run - 1) < PAGE_WORDS
                && ec->in[ec->in_idx + (run - 1)] == val) {
                run++;
            }

            /*
             * A RUN isn't free, so for the odd repeat of something that is tiny
             * anyway (like a ZERO), don't bother. Just encode it again below.
             */
            if (run * (size_t) RepeatCostBits(val) >= RUN_COST_BITS) {
                ec->in_idx += run - 1;
                EMIT(CMD_RUN, 3);
                EMIT(run, 5);
                continue;
            }
        }
        prev_val = val;

        /* in_idx has moved on, so this is the slot after the one `val` came from. */
        size_t current_sp = in_page + ec->in_idx * sizeof(size_t);
        bool stack_aligned = (val & (sizeof(size_t) - 1)) == 0;
        bool maybe_stack = stack_aligned && val >= current_sp;
        size_t stack_index = (val - current_sp) / sizeof(size_t);
        bool is_stack = maybe_stack && stack_index <= 255;

        if (val == 0) {
            EMIT(CMD_ZERO, 3);

        } else if (val == 1 || val == (size_t) -1) {
            EMIT(CMD_ONE, 3);
            EMIT((val != 1), 1);

        } else if (val - 2 <= 0x1F) {
            /* 0 and 1 already separately encoded, so can -2. */
            /* Don't pollute cache with these values - they encode in
             * 9 bits versus the cache's 7, and are hardly ever repeated far apart. */
            EMIT(CMD_SMALL, 3);
            EMIT(0, 1);
            EMIT(val - 2, 5);

        } else if (is_stack) {
            bool hit;
            res = CheckCache(ec, val, &hit);
            if (res) {
                return res;
            }
            if (!hit) {
                EMIT(CMD_STACK, 3);
                EMIT(stack_index, 8);
            }

        } else if (val <= 0xFFF) {
            bool hit;
            res = CheckCache(ec, val, &hit);
            if (res) {
                return res;
            }
            if (!hit) {
                EMIT(CMD_SMALL, 3);
                EMIT(1, 1);
                EMIT(val, 12);
            }

        } else {
            /* Heap pointers are 4 byte aligned from the start of the heap (it'd wrap if val was below it). */
            size_t heap_offset = val - heap_base;
            bool heap_aligned = (heap_offset & 3) == 0;
            size_t heap_index = heap_offset >> 2;
            bool heap = heap_aligned && (heap_index < ((size_t) 1 << (heap_bits + 8)));
            bool exec = (val - exec_base) < ((size_t) 1 << (exec_bits + 8));

            bool hit;
            res = CheckCache(ec, val, &hit);
            if (res) {
                return res;
            }
            if (!hit) {
                if (heap) {
                    EMIT(CMD_PTR, 3);
                    EMIT(0, 1);
                    EMIT(heap_index, heap_bits + 8);
                } else if (exec) {
                    EMIT(CMD_PTR, 3);
                    EMIT(1, 1);
                    EMIT(val - exec_base, exec_bits + 8);
                } else {
                    EMIT(CMD_LITERAL, 3);
                    EMIT(val, SIZE_T_BITS);
                }
            }
        }
    }

    res = KeFlushCompressedStackBits(ec);
    if (res != 0) {
        return res;
    }

    int bytes_saved = PAGE_SIZE - ec->out_idx * sizeof(size_t);

    /*
     * If we save less than 1/8th of a page, not worth the decompression and
     * heap overhead cost, so don't bother.
     */
    return (bytes_saved >= PAGE_SIZE / 8) ? 0 : EOVERFLOW;
}

static void KeInitStackCompressContext(struct emit_context* ec, bool dry, size_t* in) {
    ec->dry_run = dry;
    ec->partial = 0;
    ec->bits_used = 0;
    ec->in = in;
    ec->in_idx = 0;
    ec->out_idx = 0;
    ec->num_cached = 0;
}

/* Compresses in place (as we must be low on RAM if we're doing this!)
 * Input buffer must be locked and unmodifiable by anyone else.
 * `initial_deadzone` is in bytes. Returns NULL (and leaves the page alone) if it's
 * not worth compressing, otherwise the compressed data, with its length in bytes
 * put in `out_len`.
 * Set `suitable_for_heap_yield` if the memory behind it was allocated via the
 * standard VMM allocation functions (i.e. can be freed via KeFreeMemory),
 * otherwise the heap purge will choke on a foreign memory type.
 * 
 * Four options for what ends up happening, tried in order:
 * 
 * 1.) Stack page is compressed, and uses an existing small heap block to store
 *     it. This means the frame is freeable.
 * 2.) Stack page is compressed, and the remainder of the page is usable as
 *     free heap memory - in place. Then, hopefully later calls can use such 
 *     memory to let result 1 happen.
 * 3.) Stack page is compressed, and the remainder of the page is usable as
 *     free heap memory - but temporarily we need extra RAM to do a copy.
 * 4.) The stack page is not compressed
 */

export void* KeCompressStackPage(
    size_t* in, size_t in_page, size_t initial_deadzone,
    size_t exec_base, size_t heap_base, size_t exec_len, size_t heap_len,
    size_t* out_len, bool suitable_for_heap_yield, bool* page_consumed_out
) {
    /* Heap pointers are at least 4 byte aligned */
    heap_len >>= 2;

    int exec_bits = SIZE_T_BITS - ClzWord(exec_len);
    int heap_bits = SIZE_T_BITS - ClzWord(heap_len);
    exec_bits = CLAMP(exec_bits - 8, 0, 15);
    heap_bits = CLAMP(heap_bits - 8, 0, 15);

    struct emit_context ec;
    KeInitStackCompressContext(&ec, true, in);

    /* Check if compressible in a dry run - doesn't overwrite the page. */
    int res = KeRunCompressionOnStackPage(&ec, exec_bits, heap_bits, exec_base, heap_base, in_page, initial_deadzone);
    if (res != 0) {
        return NULL;
    }
    
    void* heap_ptr = NULL;
    size_t length = ec.out_idx * sizeof(size_t);

    /* 
     * The best option is always to try stick the stack in EXISTING heap memory,
     * so try that first.
     */
    heap_ptr = KeAllocHeapEx(length, HEAP_NO_REQUEST_MEM);

    if (heap_ptr == NULL && !suitable_for_heap_yield) {
        /*
         * If it doesn't fit in heap, and we can't yield the existing page, we must
         * just accept a new heap allocation.
         */
        heap_ptr = AllocHeap(length);
        if (heap_ptr == NULL) {
            return NULL;
        }
    }

    /* Now we know it fits, do it again but actually compress in place. */
    KeInitStackCompressContext(&ec, false, in);
    res = KeRunCompressionOnStackPage(&ec, exec_bits, heap_bits, exec_base, heap_base, in_page, initial_deadzone);
    if (res != 0) {
        /* Result of the dry run should match the real one (i.e be successful). */
        KePanic(PANIC_ASSERTION_FAILURE);
    }

    *out_len = length;
    if (suitable_for_heap_yield && heap_ptr == NULL) {
        /* Do this if we couldn't fit it into an existing heap block. */
        void* new_ptr;
        int res = KeYieldToHeap(in, length, PAGE_SIZE, &new_ptr);
        if (res != 0) {
            /* We're a bit stuffed if this is the case. But, KeYieldToHeap
             * really shoudln't fail, as we asked for a saving of at least
             * 1/8 * PAGE_SIZE. */
            KePanic(PANIC_ASSERTION_FAILURE);
        }
        *page_consumed_out = true;
        return new_ptr;

    } else {
        memcpy(heap_ptr, in, length);
        *page_consumed_out = false;
        return heap_ptr;
    }
}