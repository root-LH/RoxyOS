#ifndef USER_GZ_H
#define USER_GZ_H

#include <deflate.h>
#include <string.h>

/* The gzip file format (RFC 1952) around DEFLATE data, for gzip and tar. */

/* ---- Reading ------------------------------------------------------- */

typedef struct
{
    const char *error;          /* once gz_read gave -1 */
    int garbage;                /* what came after the last member was not gzip data */

    int inside, members;
    uint32_t crc, size;         /* of the member so far */
    unsigned long overhead;     /* bytes of headers and trailers */
    inflate_t z;
} gz_reader_t;

static inline void gz_open(gz_reader_t *r, inflate_read_fn read, void *arg)
{
    r->error = NULL;
    r->garbage = r->inside = r->members = 0;
    r->overhead = 0;
    inflate_init(&r->z, read, arg);
}

static inline int gz_byte(gz_reader_t *r)
{
    int c = inflate_byte(&r->z);

    r->overhead += c >= 0;
    return c;
}

/* A little-endian number of n bytes; -1 at the end of the input. */
static inline long long gz_number(gz_reader_t *r, int n)
{
    long long value = 0;

    for (int i = 0; i < n; i++)
    {
        int c = gz_byte(r);

        if (c < 0)
            return -1;

        value |= (long long)c << (8 * i);
    }

    return value;
}

/* Goes past the header of the next member. Returns 1, 0 if there is none, -1 on error. */
static inline int gz_header(gz_reader_t *r)
{
    int c = gz_byte(r);

    /* Tapes and the like fill the last block with zeros. */
    while (r->members && c == 0)
        c = gz_byte(r);

    if (r->members && c < 0)
        return 0;

    int c2 = c < 0 ? -1 : gz_byte(r);

    if (c != 0x1f || c2 != 0x8b)
    {
        if (r->members)
        {
            r->garbage = 1;
            return 0;
        }

        r->error = c < 0 || (c == 0x1f && c2 < 0) ? "unexpected end of file" : "not in gzip format";
        return -1;
    }

    int method = gz_byte(r), flags = gz_byte(r);

    /* The time, compression level and system do not matter here. */
    if (gz_number(r, 6) < 0)
        goto truncated;

    if (method != 8 || (flags & 0xe0))
    {
        r->error = "unknown compression method";
        return -1;
    }

    if (flags & 4)      /* extra field */
    {
        long long n = gz_number(r, 2);

        if (n < 0)
            goto truncated;

        while (n-- > 0)
        {
            if (gz_byte(r) < 0)
                goto truncated;
        }
    }

    for (int text = 8; text <= 16; text *= 2)       /* file name, comment */
    {
        if (!(flags & text))
            continue;

        while ((c = gz_byte(r)) != 0)
        {
            if (c < 0)
                goto truncated;
        }
    }

    if ((flags & 2) && gz_number(r, 2) < 0)         /* checksum of the header */
        goto truncated;

    inflate_restart(&r->z);
    r->crc = 0;
    r->size = 0;
    r->members++;
    return 1;

truncated:
    r->error = "unexpected end of file";
    return -1;
}

/* Fills buf with uncompressed data. Returns less than size at the end, -1 (see r->error) on error. */
static inline long gz_read(gz_reader_t *r, void *buf, size_t size)
{
    size_t done = 0;

    while (done < size && !r->error)
    {
        if (!r->inside)
        {
            if (r->garbage || gz_header(r) <= 0)
                break;

            r->inside = 1;
        }

        long n = inflate_read(&r->z, (char *)buf + done, size - done);

        if (n < 0)
        {
            r->error = r->z.error;
            break;
        }

        r->crc = crc32(r->crc, (char *)buf + done, (size_t)n);
        r->size += (uint32_t)n;
        done += (size_t)n;

        /* Less than wanted: damaged (the next inflate_read says so) or complete. */
        if (done < size && !r->z.error)
        {
            long long crc = gz_number(r, 4), length = gz_number(r, 4);

            r->inside = 0;

            if (length < 0)
                r->error = "unexpected end of file";
            else if (crc != r->crc)
                r->error = "invalid compressed data--crc error";
            else if (length != r->size)
                r->error = "invalid compressed data--length error";
        }
    }

    return r->error && done == 0 ? -1 : (long)done;
}

/* ---- Writing ------------------------------------------------------- */

typedef struct
{
    uint32_t crc, size;
    deflate_t z;
} gz_writer_t;

static inline void gz_put_number(unsigned char *p, uint32_t value)
{
    for (int i = 0; i < 4; i++)
        p[i] = (unsigned char)(value >> (8 * i));
}

/* name (may be NULL) and mtime (0 = none) of the original file go into the header. */
static inline int gz_begin(gz_writer_t *w, int level, const char *name, uint32_t mtime,
                           deflate_write_fn write, void *arg)
{
    unsigned char header[10] = { 0x1f, 0x8b, 8, name ? 8 : 0 };

    gz_put_number(header + 4, mtime);
    header[8] = level == 9 ? 2 : level == 1 ? 4 : 0;
    header[9] = 3;      /* Unix */
    w->crc = w->size = 0;
    deflate_init(&w->z, level, write, arg);

    if (write(arg, header, sizeof(header)) != 0 || (name && write(arg, name, strlen(name) + 1) != 0))
        return -1;

    return 0;
}

static inline int gz_write(gz_writer_t *w, const void *buf, size_t size)
{
    w->crc = crc32(w->crc, buf, size);
    w->size += (uint32_t)size;
    return deflate_write(&w->z, buf, size);
}

static inline int gz_end(gz_writer_t *w)
{
    unsigned char trailer[8];

    gz_put_number(trailer, w->crc);
    gz_put_number(trailer + 4, w->size);

    return deflate_finish(&w->z) != 0 ? -1 : w->z.write(w->z.arg, trailer, sizeof(trailer));
}

#endif
