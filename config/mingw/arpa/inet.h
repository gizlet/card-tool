/*
 * MinGW-w64 has no <arpa/inet.h>. e2fsprogs' journal code (jfs_compat.h,
 * debugfs/journal.c) only needs the byte order conversions, and Windows on
 * x86_64 is little-endian.
 */
#ifndef GIZLET_CARD_ARPA_INET_H
#define GIZLET_CARD_ARPA_INET_H

#include <stdint.h>

#define htonl(x) __builtin_bswap32((uint32_t) (x))
#define ntohl(x) __builtin_bswap32((uint32_t) (x))
#define htons(x) __builtin_bswap16((uint16_t) (x))
#define ntohs(x) __builtin_bswap16((uint16_t) (x))

#endif
