#ifndef _SHA256_H
#define _SHA256_H

#include <stddef.h>
#include <stdint.h>

/* SHA-256 (FIPS 180-4), user/lib/sha256.c. */

#define SHA256_SIZE  32     /* bytes of the digest */
#define SHA256_BLOCK 64

typedef struct
{
    uint32_t state[8];
    uint64_t length;                    /* bytes so far */
    unsigned char block[SHA256_BLOCK];  /* the last, incomplete one */
} sha256_t;

void sha256_init(sha256_t *s);
void sha256_update(sha256_t *s, const void *data, size_t len);
void sha256_final(sha256_t *s, unsigned char digest[SHA256_SIZE]);

#endif
