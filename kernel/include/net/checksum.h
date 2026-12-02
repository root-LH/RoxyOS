#ifndef NET_CHECKSUM_H
#define NET_CHECKSUM_H

#include "../types.h"

/*
 * Internet checksum (RFC 1071): one's complement of the one's complement
 * sum of the data as big-endian 16-bit words.
 *
 * To checksum several pieces (a pseudo header, then the segment), add
 * them with inet_csum_add and finish with inet_csum_fold. Every piece but
 * the last must have an even length.
 *
 * The result is a host-order number: store it with put_be16. Checking a
 * packet whose checksum field is filled in gives 0 when it is correct.
 */
uint32_t inet_csum_add(uint32_t sum, const void *data, uint32_t len);
uint16_t inet_csum_fold(uint32_t sum);
uint16_t inet_checksum(const void *data, uint32_t len);

#endif
