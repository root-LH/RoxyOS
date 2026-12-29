#ifndef _DEFLATE_H
#define _DEFLATE_H

#include <stddef.h>
#include <stdint.h>

/*
 * DEFLATE (RFC 1951), the compression in gzip, zip and png files:
 * user/lib/inflate.c and user/lib/deflate.c. The structs are large (45 KB
 * and 300 KB): static or malloc'ed, not on the stack.
 */

#define DEFLATE_WINDOW 32768    /* how far back a repeated string may be */

/* The CRC-32 of gzip and zip, continued from crc (0 at the start). */
uint32_t crc32(uint32_t crc, const void *data, size_t len);

/* ---- Decompression ------------------------------------------------- */

/* Gives up to size bytes of compressed data. Returns their number, 0 at the end, -1 on error. */
typedef long (*inflate_read_fn)(void *arg, void *buf, size_t size);

#define INFLATE_FAST 10         /* codes up to this long are looked up in one step */

typedef struct
{
    uint16_t fast[1 << INFLATE_FAST];   /* symbol << 4 | length, 0 = longer or no code */
    uint16_t count[16];                 /* codes of each length */
    uint16_t symbol[288];               /* in the order of their codes */
} inflate_code_t;

typedef struct
{
    const char *error;          /* what was wrong, once inflate_read gave -1 */

    inflate_read_fn read;
    void *arg;
    unsigned char in[4096];
    size_t in_pos, in_len;
    int in_end;                 /* read gave 0 or -1 */
    uint32_t hold;              /* bits taken from in but not used, lowest first */
    int bits;

    int state, last;            /* last: this is the final block */
    unsigned int left;          /* bytes to come of a stored block or a repeated string */
    unsigned int dist;
    inflate_code_t lit_code, dist_code;

    uint32_t pos;               /* bytes given out so far (modulo 2^32) */
    unsigned int have;          /* of those, how many are in window */
    unsigned char window[DEFLATE_WINDOW];
} inflate_t;

void inflate_init(inflate_t *z, inflate_read_fn read, void *arg);

/* Fills buf. Returns less than size only at the end of the data, -1 (see z->error) if it is damaged. */
long inflate_read(inflate_t *z, void *buf, size_t size);

/*
 * For what surrounds the compressed data in a file: the next byte before
 * the first inflate_read or after the last, -1 at the end of the input.
 */
int inflate_byte(inflate_t *z);

/* Compressed data starts (again) at the next byte. */
void inflate_restart(inflate_t *z);

/* ---- Compression --------------------------------------------------- */

/* Takes size bytes of compressed data. Returns 0, or -1 on error. */
typedef int (*deflate_write_fn)(void *arg, const void *buf, size_t size);

#define DEFLATE_TOKENS 16384    /* literals and matches in a block, at most */

typedef struct
{
    int error;                  /* write failed */

    deflate_write_fn write;
    void *arg;
    unsigned char out[4096];
    size_t out_len;
    uint32_t hold;              /* bits not yet in out, lowest first */
    int bits;

    int lazy, nice, chain;      /* how hard to look for matches (the level) */
    unsigned int pos, end;      /* window: next byte to compress, end of the data */
    int pending;                /* the byte before pos waits for a better match at pos */
    unsigned int match_len, match_dist;     /* the match of that byte */

    unsigned int tokens;
    unsigned int block_len;     /* bytes the tokens stand for */
    uint8_t token_byte[DEFLATE_TOKENS];     /* literal, or match length - 3 */
    uint16_t token_dist[DEFLATE_TOKENS];    /* 0 = literal */
    uint16_t lit_freq[288], dist_freq[32];

    uint16_t head[1 << 15];     /* last position with each hash, 0 = none */
    uint16_t prev[DEFLATE_WINDOW];          /* the one before, for each position */
    unsigned char window[2 * DEFLATE_WINDOW];
} deflate_t;

/* level: 1 (fast) ... 9 (small) */
void deflate_init(deflate_t *z, int level, deflate_write_fn write, void *arg);

/* These return 0, or -1 if write failed. */
int deflate_write(deflate_t *z, const void *data, size_t len);
int deflate_finish(deflate_t *z);

#endif
