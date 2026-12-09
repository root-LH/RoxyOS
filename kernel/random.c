#include "include/random.h"
#include "include/string.h"
#include "include/cpu.h"
#include "include/rtc.h"
#include "include/pit.h"

static uint32_t key[8];
static uint32_t pool[8];
static uint32_t pool_pos;
static uint64_t counter;

static inline uint32_t rotl(uint32_t v, int n)
{
    return (v << n) | (v >> (32 - n));
}

static inline uint64_t rdtsc(void)
{
    uint32_t lo, hi;

    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

#define QR(a, b, c, d) \
    a += b; d ^= a; d = rotl(d, 16); \
    c += d; b ^= c; b = rotl(b, 12); \
    a += b; d ^= a; d = rotl(d, 8);  \
    c += d; b ^= c; b = rotl(b, 7)

/* One 64-byte ChaCha20 block of key, counter and a 64-bit nonce. */
static void chacha_block(uint32_t out[16], uint64_t nonce)
{
    uint32_t in[16] =
    {
        0x61707865, 0x3320646e, 0x79622d32, 0x6b206574,     /* "expand 32-byte k" */
        key[0], key[1], key[2], key[3], key[4], key[5], key[6], key[7],
        (uint32_t)counter, (uint32_t)(counter >> 32),
        (uint32_t)nonce, (uint32_t)(nonce >> 32),
    };
    uint32_t x[16];

    memcpy(x, in, sizeof(x));

    for (int i = 0; i < 10; i++)
    {
        QR(x[0], x[4], x[8],  x[12]);
        QR(x[1], x[5], x[9],  x[13]);
        QR(x[2], x[6], x[10], x[14]);
        QR(x[3], x[7], x[11], x[15]);
        QR(x[0], x[5], x[10], x[15]);
        QR(x[1], x[6], x[11], x[12]);
        QR(x[2], x[7], x[8],  x[13]);
        QR(x[3], x[4], x[9],  x[14]);
    }

    for (int i = 0; i < 16; i++)
        out[i] = x[i] + in[i];

    counter++;
}

void random_add(uint32_t value)
{
    uint32_t flags = irq_save();
    uint32_t i = pool_pos++ & 7;

    /* Spread it: each input also stirs its neighbour. */
    pool[i] = rotl(pool[i], 7) ^ value ^ (uint32_t)rdtsc();
    pool[(i + 1) & 7] += rotl(value, 13) * 0x9E3779B9u;

    irq_restore(flags);
}

void random_get(void *buf, uint32_t len)
{
    uint8_t *out = buf;
    uint32_t block[16];
    uint32_t flags = irq_save();

    /* The pool's new entropy goes into the key first. */
    for (int i = 0; i < 8; i++)
    {
        key[i] ^= pool[i];
        pool[i] = 0;
    }

    uint64_t nonce = rdtsc();

    while (len > 0)
    {
        uint32_t n = len < sizeof(block) ? len : sizeof(block);

        chacha_block(block, nonce);
        memcpy(out, block, n);
        out += n;
        len -= n;

        /* Long requests: let interrupts in between blocks. */
        irq_restore(flags);
        flags = irq_save();
    }

    /* Fast key erasure: the next key is output nobody saw. */
    chacha_block(block, nonce);
    memcpy(key, block, sizeof(key));
    memset(block, 0, sizeof(block));

    irq_restore(flags);
}

void random_init(void)
{
    uint64_t t = rdtsc();

    key[0] = (uint32_t)t;
    key[1] = (uint32_t)(t >> 32);
    key[2] = rtc_now();
    key[3] = pit_get_ticks();

    for (int i = 0; i < 4; i++)
        random_add((uint32_t)rdtsc());
}
