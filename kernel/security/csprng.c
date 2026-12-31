#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <panic.h>
#include <spinlock.h>
#include <common.h>
#include <timer.h>
#include <arch.h>

#define CHACHA20_KEY_SIZE    32u
#define CHACHA20_BLOCK_SIZE  64u
#define CHACHA20_NONCE_SIZE  12u
#define CHACHA20_COUNTER_MAX UINT32_MAX

enum chacha20_status
{
	CHACHA20_OK = 0,
	CHACHA20_ERR_INVALID_ARGUMENT,
	CHACHA20_ERR_COUNTER_RANGE,
	CHACHA20_ERR_COUNTER_EXHAUSTED,
	CHACHA20_ERR_INVALID_STATE
};

struct chacha20_context
{
	uint32_t _chacha20_state[16];
	uint8_t _chacha20_keystream[CHACHA20_BLOCK_SIZE];
	size_t _chacha20_position;
	uint32_t _chacha20_magic;
	uint8_t _chacha20_exhausted;
};

#define CHACHA20_CONTEXT_MAGIC UINT32_C(0x84390001)

static uint32_t rotl32(uint32_t value, unsigned int count)
{
	return (value << count) | (value >> (32u - count));
}

static uint32_t load32_le(const uint8_t bytes[4])
{
	return ((uint32_t)bytes[0]) |
	       ((uint32_t)bytes[1] << 8) |
	       ((uint32_t)bytes[2] << 16) |
	       ((uint32_t)bytes[3] << 24);
}

static void store32_le(uint8_t bytes[4], uint32_t value)
{
	bytes[0] = (uint8_t)value;
	bytes[1] = (uint8_t)(value >> 8);
	bytes[2] = (uint8_t)(value >> 16);
	bytes[3] = (uint8_t)(value >> 24);
}

static void quarter_round(
	uint32_t words[16], unsigned int a, unsigned int b,
	unsigned int c, unsigned int d)
{
	words[a] += words[b];
	words[d] = rotl32(words[d] ^ words[a], 16);
	words[c] += words[d];
	words[b] = rotl32(words[b] ^ words[c], 12);
	words[a] += words[b];
	words[d] = rotl32(words[d] ^ words[a], 8);
	words[c] += words[d];
	words[b] = rotl32(words[b] ^ words[c], 7);
}

static uint64_t current_counter(const struct chacha20_context *ctx)
{
	return ctx->_chacha20_state[12];
}

static int context_is_valid(const struct chacha20_context *ctx)
{
	if (ctx->_chacha20_magic != CHACHA20_CONTEXT_MAGIC ||
	    ctx->_chacha20_position > CHACHA20_BLOCK_SIZE ||
	    ctx->_chacha20_exhausted > 1u)
	{
		return 0;
	}

	if (ctx->_chacha20_exhausted != 0u &&
	    current_counter(ctx) != CHACHA20_COUNTER_MAX)
	{
		return 0;
	}

	return 1;
}

static void advance_counter(struct chacha20_context *ctx)
{
	if (current_counter(ctx) == CHACHA20_COUNTER_MAX)
	{
		ctx->_chacha20_exhausted = 1u;
		return;
	}

	ctx->_chacha20_state[12]++;
}

static void generate_block(struct chacha20_context *ctx)
{
	uint32_t working[16];
	unsigned int i;

	memcpy(working, ctx->_chacha20_state, sizeof(working));

	for (i = 0; i < 10u; ++i)
	{
		quarter_round(working, 0, 4, 8, 12);
		quarter_round(working, 1, 5, 9, 13);
		quarter_round(working, 2, 6, 10, 14);
		quarter_round(working, 3, 7, 11, 15);
		quarter_round(working, 0, 5, 10, 15);
		quarter_round(working, 1, 6, 11, 12);
		quarter_round(working, 2, 7, 8, 13);
		quarter_round(working, 3, 4, 9, 14);
	}

	/* ChaCha20 output is little-endian; casts or memcpy use host byte order. */
	for (i = 0; i < 16u; ++i)
	{
		working[i] += ctx->_chacha20_state[i];
		store32_le(ctx->_chacha20_keystream + (i * 4u), working[i]);
	}

	advance_counter(ctx);
	ctx->_chacha20_position = 0u;
}

static enum chacha20_status ChaCha20Rfc8439InitContext(
	struct chacha20_context *ctx,
	const uint8_t key[CHACHA20_KEY_SIZE],
	const uint8_t nonce[CHACHA20_NONCE_SIZE],
	uint64_t counter)
{
	static const uint8_t constants[] = "expand 32-byte k";
	unsigned int i;

	if (ctx == NULL)
	{
		return CHACHA20_ERR_INVALID_ARGUMENT;
	}

	/* Every failed initialization leaves a deterministically invalid context. */
	memset(ctx, 0, sizeof(*ctx));

	if (key == NULL || nonce == NULL)
	{
		return CHACHA20_ERR_INVALID_ARGUMENT;
	}
	if (counter > CHACHA20_COUNTER_MAX)
	{
		return CHACHA20_ERR_COUNTER_RANGE;
	}
	for (i = 0; i < 4u; ++i)
	{
		ctx->_chacha20_state[i] = load32_le(constants + (i * 4u));
	}
	for (i = 0; i < 8u; ++i)
	{
		ctx->_chacha20_state[4u + i] = load32_le(key + (i * 4u));
	}

	ctx->_chacha20_state[12] = (uint32_t)counter;
	ctx->_chacha20_state[13] = load32_le(nonce);
	ctx->_chacha20_state[14] = load32_le(nonce + 4u);
	ctx->_chacha20_state[15] = load32_le(nonce + 8u);
	ctx->_chacha20_position = CHACHA20_BLOCK_SIZE;
	ctx->_chacha20_magic = CHACHA20_CONTEXT_MAGIC;
	return CHACHA20_OK;
}

static enum chacha20_status ChaCha20Rfc8439Xor(
	struct chacha20_context *ctx,
	uint8_t *bytes,
	size_t n_bytes)
{
	size_t cached_bytes;
	size_t bytes_requiring_blocks;
	size_t blocks_needed;
	size_t offset = 0u;

	if (ctx == NULL)
	{
		return CHACHA20_ERR_INVALID_ARGUMENT;
	}
	if (!context_is_valid(ctx))
	{
		return CHACHA20_ERR_INVALID_STATE;
	}
	if (n_bytes == 0u)
	{
		return CHACHA20_OK;
	}
	if (bytes == NULL)
	{
		return CHACHA20_ERR_INVALID_ARGUMENT;
	}

	cached_bytes = CHACHA20_BLOCK_SIZE - ctx->_chacha20_position;
	bytes_requiring_blocks = n_bytes > cached_bytes
		? n_bytes - cached_bytes
		: 0u;
	blocks_needed = bytes_requiring_blocks / CHACHA20_BLOCK_SIZE;
	if ((bytes_requiring_blocks % CHACHA20_BLOCK_SIZE) != 0u)
	{
		blocks_needed++;
	}

	/* Preflight the complete request before changing the context or output. */
	if (blocks_needed != 0u)
	{
		uint64_t counter = current_counter(ctx);

		if (ctx->_chacha20_exhausted != 0u ||
		    blocks_needed - 1u > CHACHA20_COUNTER_MAX - counter)
		{
			return CHACHA20_ERR_COUNTER_EXHAUSTED;
		}
	}

	while (offset < n_bytes)
	{
		size_t available;
		size_t chunk;
		size_t i;

		if (ctx->_chacha20_position == CHACHA20_BLOCK_SIZE)
		{
			generate_block(ctx);
		}

		available = CHACHA20_BLOCK_SIZE - ctx->_chacha20_position;
		chunk = n_bytes - offset;
		if (chunk > available)
		{
			chunk = available;
		}

		for (i = 0; i < chunk; ++i)
		{
			bytes[offset + i] ^=
				ctx->_chacha20_keystream[ctx->_chacha20_position + i];
		}

		ctx->_chacha20_position += chunk;
		offset += chunk;
	}

	return CHACHA20_OK;
}



#define POOL_WORDS 16

static secure struct spinlock csprng_lock;
static secure uint8_t csprng_key[CHACHA20_KEY_SIZE];
static secure uint32_t pool[POOL_WORDS];
static secure size_t pool_left;              /* words still to hand out */
static secure size_t mix_pos;

static void WipeBytes(void* p, size_t n) {
    volatile uint8_t* v = p;
    while (n--) *v++ = 0;
}

/* lock held */
static void CsprngRefill(void) {
    uint8_t nonce[CHACHA20_NONCE_SIZE] = { 0 };   /* fine: the key is new every time */
    uint8_t buf[CHACHA20_KEY_SIZE + sizeof(pool)] = { 0 };
    struct chacha20_context ctx;

    if (ChaCha20Rfc8439InitContext(&ctx, csprng_key, nonce, 0) != CHACHA20_OK ||
        ChaCha20Rfc8439Xor(&ctx, buf, sizeof(buf)) != CHACHA20_OK) {
        KePanic(PANIC_ASSERTION_FAILURE);         /* cannot happen with these arguments */
    }

    memcpy(csprng_key, buf, CHACHA20_KEY_SIZE);   /* key erasure */
    memcpy(pool, buf + CHACHA20_KEY_SIZE, sizeof(pool));
    pool_left = POOL_WORDS;
    WipeBytes(buf, sizeof(buf));
}

void KeCsprngAddEntropy(const void* data, size_t len) {
    const uint8_t* p = data;
    KeAcquireSpinlock(&csprng_lock);
    for (size_t i = 0; i < len; ++i) {
        csprng_key[mix_pos++ % CHACHA20_KEY_SIZE] ^= p[i];
    }
    pool_left = 0;                                /* the next output must depend on it */
    KeReleaseSpinlock(&csprng_lock);
}

/* Don't put in the `secure` page - too slow to page in and out on IRQs*/
static uint8_t pending[CHACHA20_KEY_SIZE];
static uint32_t pending_events, pending_pos;

/* no lock: racing updates are harmless as this is only jitter. */
export void KeAddIrqTimeAsCsprngEntropy(void) {
	/* Low 32 is far faster than full 64 bits (as no atomicity loops) - and we
	 * we only using the low 32 bits for this entropy add anyway! */
    uint32_t t = KeGetTimeSinceBootLow32();   

	/* plus PIT counter / TSC if available */
    if (ArchIsPerformanceCounterFastToRead()) {
        t ^= (uint32_t) ArchGetPerformanceCounter();
    }
    pending[pending_pos++ % CHACHA20_KEY_SIZE] ^= (uint8_t) (t ^ (t >> 8));
    pending_events++;
}

static void MaybeReseed(void) {              /* lock held */
    static unsigned needed_count = 64;
    /* We want the initial floppy IRQ times to contribute, but there might not
     * be 128 of them before loading certain modules, so lower it to 64 for the
     * first one. */
    if (pending_events < needed_count) {
        return;        /* wait until it's a lump */
    }
    needed_count = 128;
    for (unsigned i = 0; i < CHACHA20_KEY_SIZE; ++i) {
        csprng_key[i] ^= pending[i];
    }
    WipeBytes(pending, sizeof(pending));
    pending_events = 0;
}

pageable void KeInitCsprng(void) {
    KeInitSpinlock(&csprng_lock);

    uint64_t t = KeGetTimeSinceBoot();
    KeCsprngAddEntropy(&t, sizeof(t));

    t = ArchGetUtcTime(0);
    KeCsprngAddEntropy(&t, sizeof(t));

    t = ArchGetPerformanceCounter();
    KeCsprngAddEntropy(&t, sizeof(t));

    int bits_rand = ArchTryGetHardwareRNG(&t);
    if (bits_rand >= 8) {
        uint8_t buffer[8];
        size_t i = 0;
        while (t && bits_rand >= 0) {
            buffer[i++] = t & 0xFF;
            t >>= 8;
            bits_rand -= 8;
        }
        KeCsprngAddEntropy(buffer, i);
    }
}

uint32_t KeNextCsprng(void) {
    KeAcquireSpinlock(&csprng_lock);
    MaybeReseed();
    if (pool_left == 0) CsprngRefill();
    uint32_t v = pool[--pool_left];
    pool[pool_left] = 0;
    KeReleaseSpinlock(&csprng_lock);
    return v;
}

