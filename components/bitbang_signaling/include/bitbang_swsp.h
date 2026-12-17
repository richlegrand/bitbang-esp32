/*
 * SWSP framing (bitbang-docs swsp.md): every message on the bitBang data
 * channel is an 8-byte header and then its payload.
 *
 *     stream id  4 bytes, little endian   0 is control
 *     flags      2 bytes, little endian   BB_SWSP_SYN | BB_SWSP_FIN ...
 *     length     2 bytes, little endian   the payload's, so 64 KB at most
 *
 * The one place the layout is written down; everything that builds or reads
 * a frame uses these.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BB_SWSP_HEADER  8

#define BB_SWSP_DAT     0x0000  /* data, no flag */
#define BB_SWSP_SYN     0x0001  /* opens a stream */
#define BB_SWSP_MORE    0x0002  /* the message continues in the next frame */
#define BB_SWSP_FIN     0x0004  /* closes it */

#define BB_SWSP_STREAM_CONTROL 0

/* Write a header for `len` payload bytes at `f`. */
static inline void bb_swsp_put_header(uint8_t *f, uint32_t stream,
                                      uint16_t flags, uint16_t len)
{
    f[0] = stream & 0xff;
    f[1] = (stream >> 8) & 0xff;
    f[2] = (stream >> 16) & 0xff;
    f[3] = (stream >> 24) & 0xff;
    f[4] = flags & 0xff;
    f[5] = (flags >> 8) & 0xff;
    f[6] = len & 0xff;
    f[7] = (len >> 8) & 0xff;
}

/* Read the header of a `len`-byte frame. False for a runt with no room for
 * one; the payload length is the header's word and may still be more than
 * the frame holds, which is the caller's to check. */
static inline bool bb_swsp_get_header(const uint8_t *f, size_t len,
                                      uint32_t *stream, uint16_t *flags,
                                      uint16_t *plen)
{
    if (len < BB_SWSP_HEADER) {
        return false;
    }
    if (stream != NULL) {
        *stream = f[0] | (f[1] << 8) | (f[2] << 16) | ((uint32_t) f[3] << 24);
    }
    if (flags != NULL) {
        *flags = (uint16_t) (f[4] | (f[5] << 8));
    }
    if (plen != NULL) {
        *plen = (uint16_t) (f[6] | (f[7] << 8));
    }
    return true;
}
