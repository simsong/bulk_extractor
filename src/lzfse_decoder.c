/*
 * lzfse_decoder.c:
 *
 * Decode LZFSE streams and raw LZVN streams with the reference decoder in
 * third_party/lzfse. See lzfse_decoder.h.
 */

#include "config.h"
#include "lzfse_decoder.h"

#include <stdlib.h>
#include <string.h>

#include "third_party/lzfse/lzfse_internal.h"
#include "third_party/lzfse/lzvn_decode_base.h"

int lzfse_decoder_lzfse(const uint8_t *src, size_t src_size, uint8_t *dst, size_t dst_size,
                        size_t *src_used, size_t *dst_used, uint64_t *symbols)
{
    *src_used = 0;
    *dst_used = 0;
    *symbols = 0;
    /* lzfse_decode() needs a zeroed state, which is too large (about 46 KiB) for a thread's stack */
    lzfse_decoder_state *s = calloc(1, sizeof(*s));
    if (s == NULL) {
        return LZFSE_DECODER_NOMEM;
    }
    s->src = src;
    s->src_begin = src;
    s->src_end = src + src_size;
    s->dst = dst;
    s->dst_begin = dst;
    s->dst_end = dst + dst_size;
    int status = lzfse_decode(s);
    *src_used = (size_t)(s->src - src);
    *dst_used = (size_t)(s->dst - dst);
    *symbols = s->n_symbols;
    free(s);
    switch (status) {
    case LZFSE_STATUS_OK:        return LZFSE_DECODER_OK;
    /* lzfse_decode() also returns DST_FULL when an LZVN block stops early, on invalid
     * or cut-off data, as if it needed more output space to go on */
    case LZFSE_STATUS_DST_FULL:  return *dst_used == dst_size ? LZFSE_DECODER_DST_FULL : LZFSE_DECODER_ERROR;
    case LZFSE_STATUS_TOO_MANY_SYMBOLS: return LZFSE_DECODER_DST_FULL;
    case LZFSE_STATUS_SRC_EMPTY: return LZFSE_DECODER_SRC_EMPTY;
    default:                     return LZFSE_DECODER_ERROR;
    }
}

int lzfse_decoder_lzvn(const uint8_t *src, size_t src_size, uint8_t *dst, size_t dst_size,
                       size_t *src_used, size_t *dst_used)
{
    /* Set up as lzfse_decode() does for an LZVN block */
    lzvn_decoder_state s;
    memset(&s, 0, sizeof(s));
    s.src = src;
    s.src_end = src + src_size;
    s.dst_begin = dst;
    s.dst = dst;
    s.dst_end = dst + dst_size;
    /* Stops at the first end-of-stream opcode, so bytes after it are ignored */
    lzvn_decode(&s);
    *src_used = (size_t)(s.src - src);
    *dst_used = (size_t)(s.dst - dst);
    if (s.end_of_stream) {
        return LZFSE_DECODER_OK;
    }
    if (s.dst == s.dst_end) {
        return LZFSE_DECODER_DST_FULL;
    }
    return LZFSE_DECODER_ERROR;
}

int lzfse_decoder_block(const uint8_t *src, size_t src_size, uint64_t *block_size)
{
    /* The header sizes and fields are those that lzfse_decode() checks and reads */
    *block_size = 0;
    if (src_size < 4) {
        return LZFSE_DECODER_BLOCK_NONE;
    }
    switch (load4(src)) {
    case LZFSE_ENDOFSTREAM_BLOCK_MAGIC:
        *block_size = 4;
        return LZFSE_DECODER_BLOCK_END;
    case LZFSE_UNCOMPRESSED_BLOCK_MAGIC:
        if (src_size < sizeof(uncompressed_block_header)) {
            return LZFSE_DECODER_BLOCK_NONE;
        }
        *block_size = sizeof(uncompressed_block_header) +
                      (uint64_t)load4(src + offsetof(uncompressed_block_header, n_raw_bytes));
        return LZFSE_DECODER_BLOCK_STORED;
    case LZFSE_COMPRESSEDLZVN_BLOCK_MAGIC:
        if (src_size < sizeof(lzvn_compressed_block_header)) {
            return LZFSE_DECODER_BLOCK_NONE;
        }
        *block_size = sizeof(lzvn_compressed_block_header) +
                      (uint64_t)load4(src + offsetof(lzvn_compressed_block_header, n_payload_bytes));
        return LZFSE_DECODER_BLOCK_LZVN;
    case LZFSE_COMPRESSEDV1_BLOCK_MAGIC:
        if (src_size < sizeof(lzfse_compressed_block_header_v1)) {
            return LZFSE_DECODER_BLOCK_NONE;
        }
        *block_size = sizeof(lzfse_compressed_block_header_v1) +
                      (uint64_t)load4(src + offsetof(lzfse_compressed_block_header_v1, n_literal_payload_bytes)) +
                      load4(src + offsetof(lzfse_compressed_block_header_v1, n_lmd_payload_bytes));
        return LZFSE_DECODER_BLOCK_LZFSE;
    case LZFSE_COMPRESSEDV2_BLOCK_MAGIC: {
        if (src_size < offsetof(lzfse_compressed_block_header_v2, freq)) {
            return LZFSE_DECODER_BLOCK_NONE;
        }
        const uint8_t *packed = src + offsetof(lzfse_compressed_block_header_v2, packed_fields);
        /* header_size, n_literal_payload_bytes and n_lmd_payload_bytes, as lzfse_decode_v1() unpacks them */
        *block_size = (load8(packed + 16) & 0xffffffff) + ((load8(packed) >> 20) & 0xfffff) +
                      ((load8(packed + 8) >> 40) & 0xfffff);
        return LZFSE_DECODER_BLOCK_LZFSE;
    }
    default:
        return LZFSE_DECODER_BLOCK_NONE;
    }
}
