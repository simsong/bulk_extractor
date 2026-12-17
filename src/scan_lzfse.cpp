/*
 * scan_lzfse:
 *
 * Find LZFSE streams by the magic number of their first block, decode them
 * with the reference decoder in third_party/lzfse, and recurse into the
 * decoded data. LZFSE is Apple's compression format.
 */

#include "config.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <utility>
#include <vector>

#include "be20_api/scanner_params.h"
#include "be20_api/scanner_set.h"
#include "lzfse_decoder.h"
#include "be20_api/path_printer.h"
#include "scan_decmpfs.h"

namespace {
uint32_t lzfse_max_uncompr_size = 256 * 1024 * 1024; // don't decode more of a stream than this
uint64_t lzfse_max_uncompr_total = 1024 * 1024 * 1024; // once this much was decoded in a buffer, stop
bool decmpfs_enabled = false;                          // set in PHASE_INIT2

/* Once the streams in a buffer that do not decode have read this many times
 * the buffer's size, the scan goes on from where each next one stopped (see
 * PHASE_SCAN).
 */
const uint64_t FAILED_READ_BUDGET = 4;

const size_t SCRATCH_SIZE = 64 * 1024;  // see decode_stream

/* A stream starts with a block: bvx2 or bvx1 (LZFSE), bvxn (LZVN) or bvx- (stored).
 * A stream that is only bvx$ (end of stream) is empty.
 */
bool is_stream_start(const uint8_t *p)
{
    return p[0] == 'b' && p[1] == 'v' && p[2] == 'x' && (p[3] == '2' || p[3] == '1' || p[3] == 'n' || p[3] == '-');
}

/* The ranges of sbuf that scan_decmpfs decodes, in order. The streams of a
 * macOS compressed file of type 11 or 12 are decoded there as part of the
 * file. A stream found elsewhere in a compressed file is decoded there too
 * when scan_lzfse scans the decoded file, if it is not an accident of the
 * file's compression. Decoding the files again here stops where scan_decmpfs
 * does, at decmpfs_max_uncompr_total, and does not count toward
 * lzfse_max_uncompr_total.
 */
std::vector<std::pair<size_t, size_t>> decmpfs_ranges(const sbuf_t &sbuf)
{
    std::vector<std::pair<size_t, size_t>> ranges;
    decmpfs_decode_page(sbuf, [](sbuf_t *decoded) { delete decoded; }, &ranges);
    return ranges;
}

/* A stream whose first block is stored and does not end in the buffer cannot
 * decode, unless lzfse_max_uncompr_size is smaller than the rest of the buffer.
 * One whose first stored block alone fills lzfse_max_uncompr_size decodes to a
 * copy of the bytes after the block's 8-byte header, which are scanned here
 * anyway. Random bytes that happen to read "bvx-" mostly look like one of these.
 */
bool first_block_is_useless(const sbuf_t &sbuf, size_t pos)
{
    uint64_t size = 0;
    return lzfse_decoder_block(sbuf.get_buf() + pos, sbuf.bufsize - pos, &size) == LZFSE_DECODER_BLOCK_STORED &&
           (size > sbuf.bufsize - pos || size >= uint64_t(lzfse_max_uncompr_size) + 8);
}

/* Decode the stream at pos and recurse into it. Returns whether it decoded, and
 * sets *src_used to the number of input bytes the decoder used. Adds what it
 * decoded to *total, also if the stream does not decode: the bytes written, or
 * the bytes read or the symbols (literals and matches) if there are more.
 * It is first decoded into scratch (SCRATCH_SIZE bytes), and only a stream that
 * fills that, or has more symbols than that much output needs, is decoded again,
 * into a buffer of lzfse_max_uncompr_size bytes: a page can hold millions of
 * things that look like a stream and fail at once.
 */
bool decode_stream(const scanner_params &sp, size_t pos, uint8_t *scratch, size_t *src_used, uint64_t *total)
{
    const sbuf_t &sbuf = *sp.sbuf;
    size_t dst_used = 0;
    const auto decode = [&](uint8_t *dst, size_t dst_size) {
        uint64_t symbols = 0;
        const int status = lzfse_decoder_lzfse(sbuf.get_buf() + pos, sbuf.bufsize - pos, dst, dst_size, src_used,
                                               &dst_used, &symbols);
        if (status == LZFSE_DECODER_NOMEM) {
            throw std::bad_alloc();
        }
        *total += std::max<uint64_t>({*src_used, dst_used, symbols});
        return status;
    };
    std::unique_ptr<sbuf_t> decoded;
    const size_t output_limit = sp.pp_po ? std::min<size_t>(lzfse_max_uncompr_size, sp.pp_po->decoded_bytes_remaining)
                                         : lzfse_max_uncompr_size;
    if (sp.pp_po && output_limit == 0 && lzfse_max_uncompr_size) sp.pp_po->require_output_space(1);
    const size_t scratch_size = std::min(SCRATCH_SIZE, output_limit);
    int status = decode(scratch, scratch_size);
    if (status == LZFSE_DECODER_DST_FULL && scratch_size < output_limit) {
        decoded.reset(sbuf_t::sbuf_malloc(sbuf.pos0 + pos + "LZFSE", output_limit, output_limit));
        status = decode(static_cast<uint8_t *>(decoded->malloc_buf()), output_limit);
    }
    if (status == LZFSE_DECODER_DST_FULL && output_limit < lzfse_max_uncompr_size)
        throw PrintOptions::limit_exceeded("Path replay exceeds decoded buffer limit");
    /* A stream that decodes to more than lzfse_max_uncompr_size is cut there, as
     * scan_gzip does, and so is one with more symbols than that much output needs.
     * A stream must otherwise end in the buffer: nothing checks the size in a
     * stored block's header, so after random bytes that happen to read "bvx-"
     * the decoder would copy out whatever follows.
     */
    if ((status == LZFSE_DECODER_OK || status == LZFSE_DECODER_DST_FULL) && dst_used > 0) {
        if (!decoded) {
            decoded.reset(sbuf_t::sbuf_malloc(sbuf.pos0 + pos + "LZFSE", dst_used, dst_used));
            memcpy(decoded->malloc_buf(), scratch, dst_used);
        }
        decoded->realloc(dst_used);
        sp.recurse(decoded.release()); // recurse frees the sbuf
        return true;
    }
    return false;
}

/* The stream at pos did not decode, and the decoder stopped at stop. Decoding
 * from a later block of it that the decoder passed would read the same blocks
 * up to there with less output before them for matches to refer to, so it
 * would not decode either. (Running out of output space is not what stopped
 * it: a stream that fills the output decodes. If it had too many symbols, the
 * blocks up to stop wrote nothing, and the scan decodes the rest from there.)
 * The starts of those blocks are marked in tried. Returns where the decoder's
 * reading ended: stop, or the end of the LZFSE block it stopped in, which it
 * reads whole.
 */
size_t failed_stream(const sbuf_t &sbuf, size_t pos, size_t stop, std::vector<bool> &tried)
{
    const uint8_t *buf = sbuf.get_buf();
    size_t read_end = stop;
    for (size_t q = pos; q < stop;) {
        uint64_t size = 0;
        const int kind = lzfse_decoder_block(buf + q, sbuf.bufsize - q, &size);
        if (kind == LZFSE_DECODER_BLOCK_NONE) {
            break;
        }
        tried[q] = true;
        if (size > sbuf.bufsize - q) {
            break;
        }
        if (kind == LZFSE_DECODER_BLOCK_LZFSE) {
            read_end = std::max(read_end, q + static_cast<size_t>(size));
        }
        q += static_cast<size_t>(size);
    }
    return read_end;
}
}

extern "C"
void scan_lzfse(scanner_params &sp)
{
    switch (sp.phase) {
    case scanner_params::PHASE_INIT:
        sp.check_version();
        sp.info->set_name("lzfse");
        sp.info->author = "David Gary";
        sp.info->description = "Decodes LZFSE (Apple) compressed streams";
        sp.info->scanner_version = "1.0";
        sp.info->scanner_flags.recurse = true;
        sp.get_scanner_config("lzfse_max_uncompr_size", &lzfse_max_uncompr_size,
                              "maximum size for decoding an LZFSE stream");
        sp.get_scanner_config("lzfse_max_uncompr_total", &lzfse_max_uncompr_total,
                              "stop decoding LZFSE streams in a buffer once this many bytes were decoded");
        return;

    case scanner_params::PHASE_SCAN: {
        const sbuf_t &sbuf = *sp.sbuf;
        if (sbuf.bufsize < 4) {
            return;
        }
        const uint8_t *buf = sbuf.get_buf();
        const size_t end = std::min(sp.pp ? size_t{1} : sbuf.pagesize, sbuf.bufsize - 3); // a stream must start in the page

        /* When scan_decmpfs is enabled, the streams in the ranges that it decodes
         * are left alone here, so that they are not reported twice. That holds
         * within a page: the chunks of a type-12 fork that runs on into the next
         * page are decoded again in that page, where the fork's table is out of
         * view, and so is the inline data of a type-11 attribute whose header
         * is in the last 16 bytes of a page. The ranges are only worked out once
         * a stream is found.
         */
        std::vector<std::pair<size_t, size_t>> skip;
        bool skip_known = sp.pp || !decmpfs_enabled;
        size_t k = 0;                   // skip[k] is the first range that ends after i

        /* A buffer can hold many streams that do not decode, each of which reads
         * on through much of the buffer, such as a chain of stored blocks with no
         * end marker. So that such a buffer does not take time that grows with
         * the square of its size, a useless stored first block is not decoded,
         * the later blocks of a stream that did not decode are not decoded on
         * their own, and once the streams that did not decode have read
         * FAILED_READ_BUDGET times the buffer's size, the scan goes on from where
         * each next one stopped. Only the last can change a result: it can miss
         * a stream that lies inside one that did not decode.
         */
        std::vector<bool> tried;        // block starts of streams that did not decode (sized at the first)
        uint64_t failed_read = 0;       // bytes read by those streams
        uint64_t total = 0;             // bytes decoded, also from those streams
        std::unique_ptr<uint8_t[]> scratch(new uint8_t[SCRATCH_SIZE]);
        for (size_t i = 0; i < end && total < lzfse_max_uncompr_total; i++) {
            const auto *b = static_cast<const uint8_t *>(memchr(buf + i, 'b', end - i));
            if (b == nullptr) {
                break;
            }
            i = static_cast<size_t>(b - buf);
            if (!is_stream_start(b)) {
                continue;
            }
            if (!skip_known) {
                skip = decmpfs_ranges(sbuf);
                skip_known = true;
            }
            while (k < skip.size() && skip[k].second <= i) {
                k++;
            }
            if (k < skip.size() && skip[k].first <= i) {
                i = skip[k].second - 1; // continue after the range
                continue;
            }
            if ((!tried.empty() && tried[i]) || first_block_is_useless(sbuf, i)) {
                continue;
            }
            size_t used = 0;
            if (decode_stream(sp, i, scratch.get(), &used, &total)) {
                i += used - 1;          // continue after the stream
                continue;
            }
            if (tried.empty()) {
                tried.resize(sbuf.bufsize);
            }
            const size_t read_end = failed_stream(sbuf, i, i + used, tried);
            failed_read += read_end - i;
            if (failed_read > FAILED_READ_BUDGET * sbuf.bufsize && read_end > i + 1) {
                i = read_end - 1;       // continue from where it stopped
            }
        }
        return;
    }

    case scanner_params::PHASE_INIT2:
        /* is_scanner_enabled() takes no lock. scanner_set::apply_scanner_commands() holds
         * Mscanner_info_db while it runs this phase, so get_enabled_scanners(), which takes
         * that lock, would deadlock here.
         */
        try {
            decmpfs_enabled = sp.ss->is_scanner_enabled("decmpfs");
        } catch (const scanner_set::NoSuchScanner &) {
            decmpfs_enabled = false;    // scan_decmpfs is not loaded
        }
        return;

    case scanner_params::PHASE_SHUTDOWN:
    case scanner_params::PHASE_CLEANUP:
        return;

    default:
        return;
    }
}
