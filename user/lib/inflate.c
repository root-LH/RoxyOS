#include <deflate.h>
#include <string.h>

/*
 * DEFLATE decompression. The caller asks for output, so what is in progress
 * (a stored block, a repeated string) is kept in the struct between calls.
 */

enum { BLOCK_START, STORED, CODED, DONE, FAILED };

uint32_t crc32(uint32_t crc, const void *data, size_t len)
{
    static uint32_t table[256];
    const unsigned char *p = data;

    if (!table[1])
    {
        for (uint32_t i = 0; i < 256; i++)
        {
            uint32_t c = i;

            for (int k = 0; k < 8; k++)
                c = c & 1 ? c >> 1 ^ 0xedb88320 : c >> 1;

            table[i] = c;
        }
    }

    crc = ~crc;

    while (len--)
        crc = table[(crc ^ *p++) & 0xff] ^ crc >> 8;

    return ~crc;
}

static long fail(inflate_t *z, const char *why)
{
    z->error = why;
    z->state = FAILED;
    return -1;
}

/* ---- Input bits ---------------------------------------------------- */

/* Has at least n (at most 25) bits in hold, if the input goes on that long. */
static int fill(inflate_t *z, int n)
{
    while (z->bits < n)
    {
        if (z->in_pos == z->in_len)
        {
            long got = z->in_end ? 0 : z->read(z->arg, z->in, sizeof(z->in));

            if (got <= 0)
            {
                z->in_end = 1;
                return 0;
            }

            z->in_pos = 0;
            z->in_len = (size_t)got;
        }

        z->hold |= (uint32_t)z->in[z->in_pos++] << z->bits;
        z->bits += 8;
    }

    return 1;
}

static void drop(inflate_t *z, int n)
{
    z->hold >>= n;
    z->bits -= n;
}

/* The next n (0..16) bits, or -1 at the end of the input. */
static long take(inflate_t *z, int n)
{
    if (!fill(z, n))
        return fail(z, "unexpected end of file");

    long value = (long)(z->hold & ((1u << n) - 1));

    drop(z, n);
    return value;
}

/* ---- Huffman codes ------------------------------------------------- */

/* The code in which symbol i has length[i] bits (0 = not used). Returns -1 if there is none. */
static int make_code(inflate_code_t *code, const unsigned char *length, int symbols)
{
    int first[16], left = 1, max = 0;
    uint16_t start[16];

    memset(code, 0, sizeof(*code));

    for (int i = 0; i < symbols; i++)
        code->count[length[i]]++;

    code->count[0] = 0;
    first[0] = start[0] = 0;

    for (int len = 1; len < 16; len++)
    {
        first[len] = (first[len - 1] + code->count[len - 1]) << 1;
        start[len] = (uint16_t)(start[len - 1] + code->count[len - 1]);
        left = 2 * left - code->count[len];

        if (left < 0)
            return -1;

        if (code->count[len])
            max = len;
    }

    /* Bit strings without a symbol are allowed only where one symbol is all there is. */
    if (left > 0 && max > 1)
        return -1;

    for (int i = 0; i < symbols; i++)
    {
        int len = length[i];

        if (!len)
            continue;

        int bits = first[len]++, reversed = 0;

        code->symbol[start[len]++] = (uint16_t)i;

        for (int k = 0; k < len; k++)
            reversed |= (bits >> k & 1) << (len - 1 - k);

        if (len <= INFLATE_FAST)
        {
            for (int k = reversed; k < 1 << INFLATE_FAST; k += 1 << len)
                code->fast[k] = (uint16_t)(i << 4 | len);
        }
    }

    return 0;
}

/* The next symbol, or -1. */
static int decode(inflate_t *z, const inflate_code_t *code)
{
    /* Near the end there may be fewer bits than this, but still a whole code. */
    if (z->bits < 15)
        fill(z, 15);

    int entry = code->fast[z->hold & ((1 << INFLATE_FAST) - 1)];
    int len = entry & 15, symbol = entry >> 4;

    if (!entry)
    {
        /* Codes of one length are consecutive numbers, first to last symbol. */
        int bits = 0, first = 0, index = 0;

        for (len = 1; len < 16; len++)
        {
            int count = code->count[len];

            bits |= (int)(z->hold >> (len - 1) & 1);

            if (bits - first < count)
                break;

            index += count;
            first = (first + count) << 1;
            bits <<= 1;
        }

        if (len == 16)
            return (int)fail(z, z->bits < 15 ? "unexpected end of file" : "invalid compressed data");

        symbol = code->symbol[index + bits - first];
    }

    if (len > z->bits)
        return (int)fail(z, "unexpected end of file");

    drop(z, len);
    return symbol;
}

/* ---- Blocks -------------------------------------------------------- */

static int fixed_codes(inflate_t *z)
{
    unsigned char length[288];

    memset(length, 8, 144);
    memset(length + 144, 9, 112);
    memset(length + 256, 7, 24);
    memset(length + 280, 8, 8);
    make_code(&z->lit_code, length, 288);

    memset(length, 5, 32);
    make_code(&z->dist_code, length, 32);

    return 0;
}

/* The two codes of a dynamic block: their code lengths are themselves compressed. */
static int read_codes(inflate_t *z)
{
    static const unsigned char order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    unsigned char length[288 + 32] = { 0 };
    long header = take(z, 14);

    if (header < 0)
        return -1;

    int lits = (int)(header & 31) + 257, dists = (int)(header >> 5 & 31) + 1, count = (int)(header >> 10) + 4;

    if (lits > 286 || dists > 30)
        return (int)fail(z, "invalid compressed data");

    for (int i = 0; i < count; i++)
    {
        long n = take(z, 3);

        if (n < 0)
            return -1;

        length[order[i]] = (unsigned char)n;
    }

    if (make_code(&z->lit_code, length, 19) != 0)
        return (int)fail(z, "invalid compressed data");

    memset(length, 0, 19);

    for (int i = 0; i < lits + dists; )
    {
        int symbol = decode(z, &z->lit_code);
        unsigned char value = 0;
        long repeat;

        if (symbol < 0)
            return -1;

        if (symbol < 16)
        {
            length[i++] = (unsigned char)symbol;
            continue;
        }

        if (symbol == 16)
        {
            if (i == 0)
                return (int)fail(z, "invalid compressed data");

            value = length[i - 1];
            repeat = take(z, 2) + 3;
        }
        else if (symbol == 17)
            repeat = take(z, 3) + 3;
        else
            repeat = take(z, 7) + 11;

        if (z->state == FAILED)
            return -1;

        if (repeat > lits + dists - i)
            return (int)fail(z, "invalid compressed data");

        while (repeat-- > 0)
            length[i++] = value;
    }

    /* Without a code for 256 the block could not end. */
    if (!length[256] || make_code(&z->lit_code, length, lits) != 0 ||
        make_code(&z->dist_code, length + lits, dists) != 0)
        return (int)fail(z, "invalid compressed data");

    return 0;
}

static int start_block(inflate_t *z)
{
    long header = take(z, 3);

    if (header < 0)
        return -1;

    z->last = (int)(header & 1);

    switch (header >> 1)
    {
        case 0:
        {
            drop(z, z->bits % 8);

            long len = take(z, 16), check = len < 0 ? -1 : take(z, 16);

            if (check < 0)
                return -1;

            if ((len ^ check) != 0xffff)
                return (int)fail(z, "invalid compressed data");

            z->left = (unsigned int)len;
            z->state = STORED;
            return 0;
        }

        case 1:  fixed_codes(z); break;
        case 2:  if (read_codes(z) != 0) return -1; break;
        default: return (int)fail(z, "invalid compressed data");
    }

    z->left = 0;
    z->state = CODED;
    return 0;
}

/* symbol (257..287) and its extra bits are a string length, the next one its distance. */
static int read_match(inflate_t *z, int symbol)
{
    long extra;

    symbol -= 257;

    if (symbol < 8)
        z->left = (unsigned int)symbol + 3;
    else if (symbol == 28)
        z->left = 258;
    else if (symbol > 28)
        return (int)fail(z, "invalid compressed data");
    else
    {
        int n = symbol / 4 - 1;

        if ((extra = take(z, n)) < 0)
            return -1;

        z->left = ((4u + symbol % 4) << n) + 3 + (unsigned int)extra;
    }

    if ((symbol = decode(z, &z->dist_code)) < 0)
        return -1;

    if (symbol < 4)
        z->dist = (unsigned int)symbol + 1;
    else if (symbol >= 30)
        return (int)fail(z, "invalid compressed data");
    else
    {
        int n = symbol / 2 - 1;

        if ((extra = take(z, n)) < 0)
            return -1;

        z->dist = ((2u + symbol % 2) << n) + 1 + (unsigned int)extra;
    }

    if (z->dist > z->have)
        return (int)fail(z, "invalid compressed data");

    return 0;
}

static void put(inflate_t *z, unsigned char c, unsigned char *out)
{
    z->window[z->pos++ % DEFLATE_WINDOW] = c;
    *out = c;

    if (z->have < DEFLATE_WINDOW)
        z->have++;
}

long inflate_read(inflate_t *z, void *buf, size_t size)
{
    unsigned char *out = buf;
    size_t n = 0;

    while (n < size && z->state != DONE && z->state != FAILED)
    {
        if (z->state == BLOCK_START)
        {
            start_block(z);
        }
        else if (z->state == STORED)
        {
            int c;

            for (; z->left && n < size && (c = inflate_byte(z)) >= 0; z->left--)
                put(z, (unsigned char)c, &out[n++]);

            if (z->left && n < size)
                fail(z, "unexpected end of file");
            else if (!z->left)
                z->state = z->last ? DONE : BLOCK_START;
        }
        else if (z->left)
        {
            for (; z->left && n < size; z->left--)
                put(z, z->window[(z->pos - z->dist) % DEFLATE_WINDOW], &out[n++]);
        }
        else
        {
            int symbol = decode(z, &z->lit_code);

            if (symbol > 256)
                read_match(z, symbol);
            else if (symbol == 256)
                z->state = z->last ? DONE : BLOCK_START;
            else if (symbol >= 0)
                put(z, (unsigned char)symbol, &out[n++]);
        }
    }

    /* What came before the damage is given out first. */
    return z->state == FAILED && n == 0 ? -1 : (long)n;
}

int inflate_byte(inflate_t *z)
{
    drop(z, z->bits % 8);

    if (!fill(z, 8))
        return -1;

    int c = (int)(z->hold & 0xff);

    drop(z, 8);
    return c;
}

void inflate_restart(inflate_t *z)
{
    z->error = NULL;
    z->state = BLOCK_START;
    z->left = 0;
    z->pos = 0;
    z->have = 0;
}

void inflate_init(inflate_t *z, inflate_read_fn read, void *arg)
{
    z->read = read;
    z->arg = arg;
    z->in_pos = z->in_len = 0;
    z->in_end = 0;
    z->hold = 0;
    z->bits = 0;
    inflate_restart(z);
}
