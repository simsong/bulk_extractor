#ifndef LZFSE_DECODER_H
#define LZFSE_DECODER_H

/* lzfse_decoder.c
 *
 * Decode LZFSE streams and raw LZVN streams with the reference decoder in
 * third_party/lzfse. The scanners use these functions rather than
 * lzfse_decode_buffer() because they need to know where the stream ended and
 * whether it ended properly, which that function does not report.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef HAVE_SYS_CDEFS_H
#include <sys/cdefs.h>
#endif

#ifndef __BEGIN_DECLS
#if defined(__cplusplus)
#define __BEGIN_DECLS   extern "C" {
#define __END_DECLS     }
#else
#define __BEGIN_DECLS
#define __END_DECLS
#endif
#endif

enum lzfse_decoder_status {
    LZFSE_DECODER_OK = 0,        /* the stream ended: bvx$ for LZFSE, the end-of-stream opcode for LZVN */
    LZFSE_DECODER_DST_FULL = 1,  /* the output buffer filled before the stream ended, or see *symbols below */
    LZFSE_DECODER_SRC_EMPTY = 2, /* LZFSE only: the input ended inside the stream (inside the data of an LZVN block, ERROR) */
    LZFSE_DECODER_ERROR = 3,     /* invalid data, or for LZVN also an input that ended inside the stream */
    LZFSE_DECODER_NOMEM = 4      /* LZFSE only: no memory for the decoder's state; callers throw std::bad_alloc */
};

/* The kinds of block that lzfse_decoder_block() finds */
enum lzfse_decoder_block_kind {
    LZFSE_DECODER_BLOCK_NONE = 0,   /* not a known magic number, or a header cut off by the end of the input */
    LZFSE_DECODER_BLOCK_END = 1,    /* bvx$, the end of the stream */
    LZFSE_DECODER_BLOCK_STORED = 2, /* bvx-, stored uncompressed */
    LZFSE_DECODER_BLOCK_LZVN = 3,   /* bvxn */
    LZFSE_DECODER_BLOCK_LZFSE = 4   /* bvx1 or bvx2 */
};

__BEGIN_DECLS
/* Each function decodes one stream from src into dst and returns a lzfse_decoder_status.
 * *src_used is set to the number of input bytes read (through the end marker on success),
 * *dst_used to the number of bytes written. Bytes after the end of the stream are ignored.
 * If LZVN data does not decode, *dst_used can leave out the literals of its last opcode, at most 3 bytes.
 *
 * *symbols is set to the number of literals and matches in the LZFSE blocks that were decoded. They
 * take time even if they write nothing: a block need not use its literals, and a match can be empty.
 * An encoder writes at most one literal and one match per byte of output (and a few literals as padding),
 * so a stream with more than two per byte of dst, plus one block, is cut off: LZFSE_DECODER_DST_FULL.
 */
int lzfse_decoder_lzfse(const uint8_t *src, size_t src_size, uint8_t *dst, size_t dst_size,
                        size_t *src_used, size_t *dst_used, uint64_t *symbols);
int lzfse_decoder_lzvn(const uint8_t *src, size_t src_size, uint8_t *dst, size_t dst_size,
                       size_t *src_used, size_t *dst_used);

/* Reads the header of the LZFSE block at src without decoding the block, and returns a
 * lzfse_decoder_block_kind. *block_size is set to the size of the block with its header,
 * from the sizes in the header (0 for NONE). It can be more than src_size.
 */
int lzfse_decoder_block(const uint8_t *src, size_t src_size, uint64_t *block_size);
__END_DECLS

#endif
