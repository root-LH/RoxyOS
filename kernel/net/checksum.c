#include "../include/net/checksum.h"

uint32_t inet_csum_add(uint32_t sum, const void *data, uint32_t len)
{
    const uint8_t *p = data;

    while (len > 1)
    {
        sum += (uint32_t)((p[0] << 8) | p[1]);
        p += 2;
        len -= 2;

        /* Fold early so a long buffer cannot overflow 32 bits. */
        if (sum & 0x80000000u)
            sum = (sum & 0xFFFF) + (sum >> 16);
    }

    /* An odd last byte is padded with a zero on the right. */
    if (len)
        sum += (uint32_t)p[0] << 8;

    return sum;
}

uint16_t inet_csum_fold(uint32_t sum)
{
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);

    return (uint16_t)~sum;
}

uint16_t inet_checksum(const void *data, uint32_t len)
{
    return inet_csum_fold(inet_csum_add(0, data, len));
}
