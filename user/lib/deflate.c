#include <deflate.h>
#include <string.h>

/*
 * DEFLATE compression: repeated strings are found through chains of
 * positions with the same hash of three bytes. A match is held back for one
 * byte, in case a longer one starts there. Each block is written in the
 * smallest of the three ways: stored, with the fixed codes, or with its own.
 */

#define MIN_MATCH 3
#define MAX_MATCH 258
#define LOOKAHEAD (MAX_MATCH + MIN_MATCH + 1)       /* kept in the window while there is more input */
#define MAX_DIST  (DEFLATE_WINDOW - LOOKAHEAD)
#define FAR_AWAY  4096      /* three bytes from further back cost more than as literals */

#define LIT_CODES  286
#define DIST_CODES 30
#define END_BLOCK  256

/* ---- Output bits --------------------------------------------------- */

static void flush_out(deflate_t *z)
{
    if (z->out_len && !z->error && z->write(z->arg, z->out, z->out_len) != 0)
        z->error = 1;

    z->out_len = 0;
}

static void put_byte(deflate_t *z, unsigned int c)
{
    z->out[z->out_len++] = (unsigned char)c;

    if (z->out_len == sizeof(z->out))
        flush_out(z);
}

/* The lowest n (at most 16) bits of value. */
static void put_bits(deflate_t *z, unsigned int value, int n)
{
    z->hold |= (uint32_t)value << z->bits;
    z->bits += n;

    for (; z->bits >= 8; z->bits -= 8, z->hold >>= 8)
        put_byte(z, z->hold & 0xff);
}

static void align(deflate_t *z)
{
    if (z->bits > 0)
        put_byte(z, z->hold & 0xff);

    z->hold = 0;
    z->bits = 0;
}

/* ---- Huffman codes ------------------------------------------------- */

typedef struct
{
    uint16_t bits[288];         /* ready to be written: the first bit is the lowest */
    unsigned char length[288];
} code_t;

/* The codes that go with the lengths. */
static void assign_bits(code_t *code, int symbols)
{
    unsigned int next[17] = { 0 }, count[17] = { 0 };

    for (int i = 0; i < symbols; i++)
        count[code->length[i]]++;

    count[0] = 0;

    for (int len = 1; len < 16; len++)
        next[len + 1] = (next[len] + count[len]) << 1;

    for (int i = 0; i < symbols; i++)
    {
        int len = code->length[i];
        unsigned int bits = len ? next[len]++ : 0, reversed = 0;

        for (int k = 0; k < len; k++, bits >>= 1)
            reversed = reversed << 1 | (bits & 1);

        code->bits[i] = (uint16_t)reversed;
    }
}

/* The best code for symbols with these frequencies in which none is longer than max_len bits. */
static void make_code(code_t *code, const uint16_t *freq, int symbols, int max_len)
{
    int order[288], used = 0;
    unsigned int weight[2 * 288];
    int parent[2 * 288], depth[2 * 288];
    int count[33] = { 0 };

    memset(code->length, 0, sizeof(code->length));

    /* Sorted by frequency, rarest first */
    for (int i = 0; i < symbols; i++)
    {
        if (!freq[i])
            continue;

        int k = used++;

        for (; k > 0 && freq[order[k - 1]] > freq[i]; k--)
            order[k] = order[k - 1];

        order[k] = i;
    }

    /* Some decoders want two codes at least, needed or not. */
    if (used < 2)
    {
        int only = used ? order[0] : 0;

        code->length[only] = 1;
        code->length[only ? 0 : 1] = 1;
        assign_bits(code, symbols);
        return;
    }

    /*
     * Joins the two lightest nodes until one is left. The joined ones come
     * out in order of weight, so the lightest is always the first of the
     * symbols (leaf) or the first of the joined nodes (joined).
     */
    int leaf = 0, joined = used, nodes = used;

    for (int i = 0; i < used; i++)
        weight[i] = freq[order[i]];

    for (; nodes < 2 * used - 1; nodes++)
    {
        weight[nodes] = 0;

        for (int k = 0; k < 2; k++)
        {
            int light = leaf < used && (joined == nodes || weight[leaf] <= weight[joined]) ? leaf++ : joined++;

            weight[nodes] += weight[light];
            parent[light] = nodes;
        }
    }

    depth[nodes - 1] = 0;

    for (int i = nodes - 2; i >= 0; i--)
    {
        depth[i] = depth[parent[i]] + 1;

        if (i < used)
            count[depth[i] < max_len ? depth[i] : max_len]++;
    }

    /* Shortening the longest ones gave too many: lengthens others until there is room. */
    long total = 0;

    for (int len = 1; len <= max_len; len++)
        total += (long)count[len] << (max_len - len);

    for (; total > 1L << max_len; total--)
    {
        int len = max_len - 1;

        while (!count[len])
            len--;

        count[max_len]--;
        count[len]--;
        count[len + 1] += 2;
    }

    for (int i = 0, len = max_len; i < used; i++)
    {
        while (!count[len])
            len--;

        code->length[order[i]] = (unsigned char)len;
        count[len]--;
    }

    assign_bits(code, symbols);
}

/* ---- Lengths and distances ----------------------------------------- */

static int top_bit(unsigned int x)
{
    int n = 0;

    while (x >>= 1)
        n++;

    return n;
}

/* The symbol for a match length - 3, its extra bits (the lowest of len) counted in *extra. */
static int length_symbol(unsigned int len, int *extra)
{
    *extra = 0;

    if (len < 8)
        return 257 + (int)len;

    if (len == MAX_MATCH - MIN_MATCH)
        return 285;

    int top = top_bit(len);

    *extra = top - 2;
    return 257 + 4 * (top - 1) + (int)(len >> (top - 2) & 3);
}

/* The same for a distance - 1. */
static int dist_symbol(unsigned int dist, int *extra)
{
    *extra = 0;

    if (dist < 4)
        return (int)dist;

    int top = top_bit(dist);

    *extra = top - 1;
    return 2 * top + (int)(dist >> (top - 1) & 1);
}

/* ---- Blocks -------------------------------------------------------- */

typedef struct
{
    unsigned char symbol[LIT_CODES + DIST_CODES];   /* 0..15 a length, 16..18 repeats */
    unsigned char extra[LIT_CODES + DIST_CODES];
    int count;
    int lits, dists, order_count;                   /* how many of each code are sent */
    code_t code;
} lengths_t;

static const unsigned char length_order[19] =
{
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

static int repeat_bits(int symbol)
{
    return symbol == 16 ? 2 : symbol == 17 ? 3 : symbol == 18 ? 7 : 0;
}

/* Prepares the description of a block's own codes. Returns its size in bits. */
static long pack_lengths(lengths_t *l, const code_t *lit, const code_t *dist)
{
    unsigned char all[LIT_CODES + DIST_CODES];
    uint16_t freq[19] = { 0 };

    for (l->lits = LIT_CODES; l->lits > 257 && !lit->length[l->lits - 1]; l->lits--)
        ;
    for (l->dists = DIST_CODES; l->dists > 1 && !dist->length[l->dists - 1]; l->dists--)
        ;

    int total = l->lits + l->dists;

    memcpy(all, lit->length, (size_t)l->lits);
    memcpy(all + l->lits, dist->length, (size_t)l->dists);
    l->count = 0;

    for (int i = 0; i < total; )
    {
        int run = 1, symbol = all[i], extra = 0;

        while (i + run < total && all[i + run] == all[i])
            run++;

        if (all[i] == 0 && run >= 3)
        {
            run = run > 138 ? 138 : run;
            symbol = run > 10 ? 18 : 17;
            extra = run - (run > 10 ? 11 : 3);
        }
        else if (i > 0 && all[i] == all[i - 1] && run >= 3)
        {
            run = run > 6 ? 6 : run;
            symbol = 16;
            extra = run - 3;
        }
        else
            run = 1;

        l->symbol[l->count] = (unsigned char)symbol;
        l->extra[l->count++] = (unsigned char)extra;
        freq[symbol]++;
        i += run;
    }

    make_code(&l->code, freq, 19, 7);

    for (l->order_count = 19; l->order_count > 4 && !l->code.length[length_order[l->order_count - 1]]; l->order_count--)
        ;

    long bits = 14 + 3 * l->order_count;

    for (int i = 0; i < 19; i++)
        bits += freq[i] * (l->code.length[i] + repeat_bits(i));

    return bits;
}

/* Bits for the block's symbols, without the extra bits (the same in every code). */
static long coded_size(const deflate_t *z, const code_t *lit, const code_t *dist)
{
    long bits = 0;

    for (int i = 0; i < LIT_CODES; i++)
        bits += (long)z->lit_freq[i] * lit->length[i];

    for (int i = 0; i < DIST_CODES; i++)
        bits += (long)z->dist_freq[i] * dist->length[i];

    return bits;
}

static void write_tokens(deflate_t *z, const code_t *lit, const code_t *dist)
{
    for (unsigned int i = 0; i < z->tokens; i++)
    {
        unsigned int value = z->token_byte[i], back = z->token_dist[i];
        int extra;

        if (!back)
        {
            put_bits(z, lit->bits[value], lit->length[value]);
            continue;
        }

        int symbol = length_symbol(value, &extra);

        put_bits(z, lit->bits[symbol], lit->length[symbol]);
        put_bits(z, value & ((1u << extra) - 1), extra);

        back--;
        symbol = dist_symbol(back, &extra);
        put_bits(z, dist->bits[symbol], dist->length[symbol]);
        put_bits(z, back & ((1u << extra) - 1), extra);
    }

    put_bits(z, lit->bits[END_BLOCK], lit->length[END_BLOCK]);
}

static void end_block(deflate_t *z, int last)
{
    code_t lit, dist, fixed_lit, fixed_dist;
    lengths_t lengths;

    z->lit_freq[END_BLOCK] = 1;
    make_code(&lit, z->lit_freq, LIT_CODES, 15);
    make_code(&dist, z->dist_freq, DIST_CODES, 15);

    memset(fixed_lit.length, 8, 144);
    memset(fixed_lit.length + 144, 9, 112);
    memset(fixed_lit.length + 256, 7, 24);
    memset(fixed_lit.length + 280, 8, 8);
    assign_bits(&fixed_lit, 288);
    memset(fixed_dist.length, 5, 32);
    assign_bits(&fixed_dist, 32);

    long own = pack_lengths(&lengths, &lit, &dist) + coded_size(z, &lit, &dist);
    long fixed = coded_size(z, &fixed_lit, &fixed_dist);
    long best = own < fixed ? own : fixed;

    /* Stored only if the bytes are all still in the window (they are, unless they compressed well). */
    unsigned int behind = z->block_len + (unsigned int)z->pending;

    if (behind <= z->pos && z->block_len <= 65535 && 8 * (long)z->block_len + 32 + 7 <= best)
    {
        const unsigned char *p = z->window + z->pos - behind;

        put_bits(z, (unsigned int)last, 3);
        align(z);
        put_bits(z, z->block_len, 16);
        put_bits(z, z->block_len ^ 0xffff, 16);

        for (unsigned int i = 0; i < z->block_len; i++)
            put_byte(z, p[i]);
    }
    else if (fixed <= own)
    {
        put_bits(z, 1u << 1 | (unsigned int)last, 3);
        write_tokens(z, &fixed_lit, &fixed_dist);
    }
    else
    {
        put_bits(z, 2u << 1 | (unsigned int)last, 3);
        put_bits(z, (unsigned int)lengths.lits - 257, 5);
        put_bits(z, (unsigned int)lengths.dists - 1, 5);
        put_bits(z, (unsigned int)lengths.order_count - 4, 4);

        for (int i = 0; i < lengths.order_count; i++)
            put_bits(z, lengths.code.length[length_order[i]], 3);

        for (int i = 0; i < lengths.count; i++)
        {
            int symbol = lengths.symbol[i];

            put_bits(z, lengths.code.bits[symbol], lengths.code.length[symbol]);
            put_bits(z, lengths.extra[i], repeat_bits(symbol));
        }

        write_tokens(z, &lit, &dist);
    }

    z->tokens = 0;
    z->block_len = 0;
    memset(z->lit_freq, 0, sizeof(z->lit_freq));
    memset(z->dist_freq, 0, sizeof(z->dist_freq));
}

/* ---- Finding repeated strings -------------------------------------- */

static void literal(deflate_t *z, unsigned char c)
{
    z->token_byte[z->tokens] = c;
    z->token_dist[z->tokens++] = 0;
    z->lit_freq[c]++;
    z->block_len++;
}

static void match(deflate_t *z, unsigned int len, unsigned int dist)
{
    int extra;

    z->token_byte[z->tokens] = (uint8_t)(len - MIN_MATCH);
    z->token_dist[z->tokens++] = (uint16_t)dist;
    z->lit_freq[length_symbol(len - MIN_MATCH, &extra)]++;
    z->dist_freq[dist_symbol(dist - 1, &extra)]++;
    z->block_len += len;
}

/* Enters the string at pos in its chain. Returns the last position with the same hash, 0 = none. */
static unsigned int insert(deflate_t *z, unsigned int pos)
{
    const unsigned char *p = z->window + pos;

    if (z->end - pos < MIN_MATCH)
        return 0;

    uint32_t key = p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16;
    unsigned int hash = key * 2654435761u >> 17;
    unsigned int before = z->head[hash];

    z->prev[pos % DEFLATE_WINDOW] = (uint16_t)before;
    z->head[hash] = (uint16_t)pos;

    return before;
}

/* The longest match for the string at pos, if longer than best; else 0. from: where to start looking. */
static unsigned int find_match(deflate_t *z, unsigned int from, unsigned int best, unsigned int *dist)
{
    const unsigned char *p = z->window + z->pos;
    unsigned int limit = z->pos > MAX_DIST ? z->pos - MAX_DIST : 0;
    unsigned int max = z->end - z->pos < MAX_MATCH ? z->end - z->pos : MAX_MATCH;
    unsigned int found = 0;

    if (best < MIN_MATCH - 1)
        best = MIN_MATCH - 1;

    for (int chain = z->chain; from > limit && chain > 0 && best < max; chain--)
    {
        const unsigned char *q = z->window + from;

        if (q[best] == p[best] && q[0] == p[0] && q[1] == p[1])
        {
            unsigned int len = 2;

            while (len < max && q[len] == p[len])
                len++;

            if (len > best)
            {
                best = found = len;
                *dist = z->pos - from;

                if (len >= (unsigned int)z->nice)
                    break;
            }
        }

        from = z->prev[from % DEFLATE_WINDOW];
    }

    return found == MIN_MATCH && *dist > FAR_AWAY ? 0 : found;
}

/* Compresses the window, but for the last LOOKAHEAD bytes unless this is the end of the input. */
static void compress(deflate_t *z, int finish)
{
    while (z->end - z->pos >= (finish ? 1 : LOOKAHEAD))
    {
        unsigned int from = insert(z, z->pos), len = 0, dist = 0;

        if (from && z->match_len < (unsigned int)z->lazy)
            len = find_match(z, from, z->match_len, &dist);

        if (z->match_len >= MIN_MATCH && len <= z->match_len)
        {
            /* The match that began one byte ago it is. */
            match(z, z->match_len, z->match_dist);

            for (unsigned int n = z->match_len - 2; n > 0; n--)
                insert(z, ++z->pos);

            z->pos++;
            z->pending = 0;
            z->match_len = 0;
        }
        else
        {
            if (z->pending)
                literal(z, z->window[z->pos - 1]);

            z->pending = 1;
            z->match_len = len;
            z->match_dist = dist;
            z->pos++;
        }

        if (z->tokens == DEFLATE_TOKENS)
            end_block(z, 0);
    }

    if (finish && z->pending)
    {
        z->pending = 0;
        literal(z, z->window[z->pos - 1]);
    }
}

/* Drops the older half of the window. */
static void slide(deflate_t *z)
{
    memcpy(z->window, z->window + DEFLATE_WINDOW, z->end - DEFLATE_WINDOW);
    z->pos -= DEFLATE_WINDOW;
    z->end -= DEFLATE_WINDOW;

    for (size_t i = 0; i < sizeof(z->head) / sizeof(z->head[0]); i++)
        z->head[i] = z->head[i] > DEFLATE_WINDOW ? (uint16_t)(z->head[i] - DEFLATE_WINDOW) : 0;

    for (size_t i = 0; i < DEFLATE_WINDOW; i++)
        z->prev[i] = z->prev[i] > DEFLATE_WINDOW ? (uint16_t)(z->prev[i] - DEFLATE_WINDOW) : 0;
}

int deflate_write(deflate_t *z, const void *data, size_t len)
{
    const unsigned char *p = data;

    while (len > 0 && !z->error)
    {
        size_t room = sizeof(z->window) - z->end;

        if (room == 0)
        {
            /* All but LOOKAHEAD bytes are done, so what is dropped is out of reach. */
            slide(z);
            continue;
        }

        size_t n = len < room ? len : room;

        memcpy(z->window + z->end, p, n);
        z->end += (unsigned int)n;
        p += n;
        len -= n;
        compress(z, 0);
    }

    return z->error ? -1 : 0;
}

int deflate_finish(deflate_t *z)
{
    compress(z, 1);
    end_block(z, 1);
    align(z);
    flush_out(z);

    return z->error ? -1 : 0;
}

void deflate_init(deflate_t *z, int level, deflate_write_fn write, void *arg)
{
    /* lazy: a match this long is taken without looking at the next byte.
       nice: one this long ends the search. chain: how many places to try. */
    static const uint16_t effort[9][3] =
    {
        { 4, 8, 4 },     { 5, 16, 8 },     { 6, 32, 32 },
        { 4, 16, 16 },   { 16, 32, 32 },   { 16, 128, 128 },
        { 32, 128, 256 }, { 128, 258, 1024 }, { 258, 258, 4096 },
    };

    level = level < 1 ? 1 : level > 9 ? 9 : level;
    memset(z, 0, sizeof(*z));
    z->write = write;
    z->arg = arg;
    z->lazy = effort[level - 1][0];
    z->nice = effort[level - 1][1];
    z->chain = effort[level - 1][2];
}
