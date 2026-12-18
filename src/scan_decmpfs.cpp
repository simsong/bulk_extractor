/*
 * scan_decmpfs:
 *
 * Decode files that macOS stores compressed with LZVN or LZFSE (decmpfs, also
 * called HFS+ compression, and used on APFS too), and recurse into the decoded
 * data. A compressed file's data is in one of two places:
 *
 * - Types 7 (LZVN) and 11 (LZFSE): in the com.apple.decmpfs extended
 *   attribute, after its 16-byte header: "fpmc", the type (32 bits) and the
 *   uncompressed size (64 bits), little-endian.
 * - Types 8 (LZVN) and 12 (LZFSE): in the resource fork, which starts with a
 *   table of little-endian 32-bit offsets. The first offset is the size of the
 *   table, and each pair of offsets bounds a chunk that decodes to 64 KiB, or
 *   to the rest of the file for the last chunk. The attribute only holds the
 *   header, and it is stored apart from the fork, so the fork is found by its
 *   table, which is looked for at every position.
 *
 * Inline data or a chunk that starts with 0x06 (LZVN) or 0xFF (LZFSE) is
 * stored uncompressed after that byte. An LZVN stream may be followed by
 * other bytes; decoding stops at its end-of-stream opcode.
 */

#include "config.h"

#include <algorithm>
#include <cstring>
#include <exception>
#include <memory>
#include <new>

#include "be20_api/scanner_params.h"
#include "be20_api/path_printer.h"
#include "bulk_extractor_scanners.h"
#include "lzfse_decoder.h"
#include "scan_decmpfs.h"

namespace {
uint32_t decmpfs_max_uncompr_size = 256 * 1024 * 1024; // don't decode more of a file than this, in whole chunks
uint64_t decmpfs_max_uncompr_total = 1024 * 1024 * 1024; // once this much was decoded in a buffer, stop

const size_t HEADER_SIZE = 16;
const size_t MAX_XATTR_SIZE = 3802;          // MAX_DECMPFS_XATTR_SIZE in xnu's decmpfs.h
const size_t CHUNK_SIZE = 65536;
/* A stored chunk is one byte longer than its data. The reference lzfse encoder
 * makes 64 KiB of random bytes up to 799 bytes longer as LZFSE and 647 as LZVN
 * (200 samples of each), and 1024 leaves room for other encoders.
 */
const size_t MAX_CHUNK_SIZE = CHUNK_SIZE + 1024;

enum : uint32_t { TYPE_LZVN_ATTR = 7, TYPE_LZVN_RSRC = 8, TYPE_LZFSE_ATTR = 11, TYPE_LZFSE_RSRC = 12 };

const uint8_t LZVN_STORED = 0x06;
const uint8_t LZFSE_STORED = 0xFF;

using found_t = std::function<void(sbuf_t *decoded)>;
using ranges_t = std::vector<std::pair<size_t, size_t>>;

/* Append [start, end) to *used, if used is not nullptr, joining it to the last range if they touch */
void add_range(ranges_t *used, size_t start, size_t end)
{
    if (used == nullptr) {
        return;
    }
    if (!used->empty() && used->back().second == start) {
        used->back().second = end;
    } else {
        used->emplace_back(start, end);
    }
}

/* Call lzfse_decoder_lzvn() or lzfse_decoder_lzfse(), and return its status. Adds
 * what was decoded to *total, also if it does not decode: the bytes written, or
 * the bytes read or the symbols (literals and matches) if there are more.
 */
int decode(bool lzvn, const uint8_t *src, size_t src_size, uint8_t *dst, size_t dst_size, size_t *src_used,
           size_t *dst_used, uint64_t *total)
{
    uint64_t symbols = 0;               // LZFSE only
    const int status = lzvn ? lzfse_decoder_lzvn(src, src_size, dst, dst_size, src_used, dst_used)
                            : lzfse_decoder_lzfse(src, src_size, dst, dst_size, src_used, dst_used, &symbols);
    if (status == LZFSE_DECODER_NOMEM) {
        throw std::bad_alloc();
    }
    *total += std::max<uint64_t>({*src_used, *dst_used, symbols});
    return status;
}

/* Decode one inline value or chunk from src (src_size bytes) into dst (dst_size bytes).
 * If exact is true, it must decode to exactly dst_size bytes.
 * Returns the number of bytes written, or 0 if it does not decode. Sets *src_used
 * to the number of input bytes it used. Adds what was decoded to *total, as decode() does.
 */
size_t decode_unit(bool lzvn, const uint8_t *src, size_t src_size, uint8_t *dst, size_t dst_size, bool exact,
                   size_t *src_used, uint64_t *total)
{
    *src_used = 0;
    if (src_size == 0) {
        return 0;
    }
    if (src[0] == (lzvn ? LZVN_STORED : LZFSE_STORED)) {
        /* Stored: an inline value has its size in the header, a chunk is the rest of its bytes */
        const size_t n = exact ? dst_size : src_size - 1;
        if (n == 0 || n > dst_size || n > src_size - 1) {
            return 0;
        }
        memcpy(dst, src + 1, n);
        *src_used = 1 + n;
        *total += n;
        return n;
    }
    size_t dst_used = 0;
    const int status = decode(lzvn, src, src_size, dst, dst_size, src_used, &dst_used, total);
    if (status != LZFSE_DECODER_OK || dst_used == 0 || (exact && dst_used != dst_size)) {
        return 0;
    }
    return dst_used;
}

/* A decmpfs attribute with inline data at pos: decode it and pass it to found.
 * If it is larger than scratch (CHUNK_SIZE bytes), it must fill scratch, or have
 * more symbols than that much output needs, before room is made for it: a page
 * can hold a million headers that each ask for decmpfs_max_uncompr_size bytes,
 * with data that does not decode.
 * Returns the number of bytes used, or 0.
 */
size_t decode_attribute(const sbuf_t &sbuf, size_t pos, uint8_t *scratch, const found_t &found, ranges_t *used,
                        uint64_t *total, const PrintOptions *replay)
{
    if (pos + HEADER_SIZE >= sbuf.bufsize || sbuf.memcmp(reinterpret_cast<const uint8_t *>("fpmc"), pos, 4) != 0) {
        return 0;
    }
    const uint32_t type = sbuf.get32u(pos + 4);
    const uint64_t size = sbuf.get64u(pos + 8);
    /* The data must decode to exactly size bytes, so a file over the limit is skipped, not cut like a fork */
    if ((type != TYPE_LZVN_ATTR && type != TYPE_LZFSE_ATTR) || size == 0 || size > decmpfs_max_uncompr_size) {
        return 0;
    }
    const size_t data_size = std::min(sbuf.bufsize - (pos + HEADER_SIZE), MAX_XATTR_SIZE - HEADER_SIZE);
    const uint8_t *data = sbuf.get_buf() + pos + HEADER_SIZE;
    const bool lzvn = type == TYPE_LZVN_ATTR;
    size_t src_used = 0;
    size_t dst_used = 0;
    if (size > CHUNK_SIZE && decode(lzvn, data, data_size, scratch, CHUNK_SIZE, &src_used, &dst_used, total) !=
                                 LZFSE_DECODER_DST_FULL) {
        return 0;
    }
    if (replay) replay->require_output_space(size);
    std::unique_ptr<sbuf_t> decoded(sbuf_t::sbuf_malloc(sbuf.pos0 + pos + "DECMPFS", size, size));
    if (decode_unit(lzvn, data, data_size, static_cast<uint8_t *>(decoded->malloc_buf()), size, true, &src_used,
                    total) == 0) {
        return 0;
    }
    found(decoded.release());
    add_range(used, pos, pos + HEADER_SIZE + src_used);
    return HEADER_SIZE + src_used;      // the inline data is not searched again
}

/* The offsets in a chunk table increase, and no chunk is longer than
 * MAX_CHUNK_SIZE. A run of 32-bit numbers that meets this looks like the start
 * of a table at each of its positions, so table_runs remembers how far such a
 * run is known to go, for each position modulo 4, and checks each pair in a run
 * once. The positions passed to good() must not decrease.
 */
class table_runs {
public:
    explicit table_runs(const sbuf_t &sbuf_) : sbuf(sbuf_) {}

    /* Whether each of the n offsets after the one at pos is 1 to MAX_CHUNK_SIZE
     * more than the offset before it. The offsets must be in the buffer.
     */
    bool good(size_t pos, size_t n)
    {
        const size_t need = pos + 4 * n;  // the offsets at pos up to need - 4 start a pair to check
        size_t &x = run_end[pos % 4];
        x = std::max(x, pos);             // the pairs from pos up to x are known to be good
        for (; x < need; x += 4) {
            const uint32_t a = sbuf.get32u(x);
            const uint32_t b = sbuf.get32u(x + 4);
            if (b <= a || b - a > MAX_CHUNK_SIZE) {
                return false;
            }
        }
        return true;
    }

private:
    const sbuf_t &sbuf;
    size_t run_end[4] {0, 0, 0, 0};       // where the run checked last ends, for each position modulo 4
};

/* A resource fork whose chunk table starts at pos: decode it and pass it to found.
 * Chunks are decoded in order until one fails, is cut off by the end of the
 * buffer or reaches decmpfs_max_uncompr_size, as long as the first one decodes.
 * The first chunk is decoded into scratch (CHUNK_SIZE bytes) before room is
 * made for the whole file.
 * Returns the number of bytes from pos to the end of the last chunk decoded, or 0.
 */
size_t decode_fork(const sbuf_t &sbuf, size_t pos, table_runs &runs, uint8_t *scratch, const found_t &found,
                   ranges_t *used, uint64_t *total, const PrintOptions *replay)
{
    if (pos + 8 > sbuf.bufsize) {
        return 0;
    }
    const uint32_t table_size = sbuf.get32u(pos);
    if (table_size < 8 || table_size % 4 != 0 || pos + table_size > sbuf.bufsize) {
        return 0;
    }
    const size_t nchunks = table_size / 4 - 1;
    if (!runs.good(pos, nchunks)) {
        return 0;
    }
    const size_t first_end = sbuf.get32u(pos + 4);
    const size_t first_size = first_end - table_size;
    if (pos + first_end > sbuf.bufsize) {
        return 0;                       // the first chunk is cut off
    }

    /* The first chunk says which codec the file uses */
    const uint8_t *buf = sbuf.get_buf();
    const uint8_t *first = buf + pos + table_size;
    const bool lzvn = !(first[0] == LZFSE_STORED ||
                        (first_size >= 3 && first[0] == 'b' && first[1] == 'v' && first[2] == 'x'));
    size_t first_used = 0;
    const size_t first_n = decode_unit(lzvn, first, first_size, scratch, CHUNK_SIZE, nchunks > 1, &first_used, total);

    /* A file is only stored compressed if that saves space, so a fork with one
     * chunk decodes to more bytes than the chunk takes, and its chunk is never
     * stored uncompressed. Small arrays of 32-bit integers can otherwise look
     * like a table with a stored chunk.
     */
    if (first_n == 0 || (nchunks == 1 && first_n <= first_size)) {
        return 0;
    }

    const size_t max_chunks = (decmpfs_max_uncompr_size + CHUNK_SIZE - 1) / CHUNK_SIZE;
    const size_t ndecode = std::min(nchunks, max_chunks);
    if (ndecode == 0) {
        return 0;
    }
    const size_t capacity = nchunks == 1 ? first_n : ndecode * CHUNK_SIZE;
    if (replay) replay->require_output_space(capacity);
    std::unique_ptr<sbuf_t> decoded(sbuf_t::sbuf_malloc(sbuf.pos0 + pos + "DECMPFS", capacity, capacity));
    uint8_t *dst = static_cast<uint8_t *>(decoded->malloc_buf());
    memcpy(dst, scratch, first_n);
    size_t written = first_n;
    size_t fork_used = first_end;       // the table and the chunks decoded
    ranges_t chunks;
    if (used) add_range(&chunks, pos, pos + table_size + first_used);
    for (size_t k = 1; k < ndecode; k++) {
        const size_t start = sbuf.get32u(pos + 4 * k);
        const size_t end = sbuf.get32u(pos + 4 * (k + 1));
        if (pos + end > sbuf.bufsize) {
            break;                      // the rest of the fork is past the end of the buffer
        }
        const bool last = (k + 1 == nchunks);
        size_t src_used = 0;
        const size_t n = decode_unit(lzvn, buf + pos + start, end - start, dst + written, CHUNK_SIZE, !last, &src_used,
                                     total);
        if (n == 0) {
            break;
        }
        written += n;
        fork_used = end;
        if (used) add_range(&chunks, pos + start, pos + start + src_used);
    }
    if (written < capacity) decoded->realloc(written);
    found(decoded.release());
    for (const auto &[start, end] : chunks) add_range(used, start, end);
    return fork_used;
}
}

/* One pass in order of position, so that a forensic path that starts at an
 * attribute or a fork decodes that object first when it is printed.
 */
void decmpfs_decode_page(const sbuf_t &sbuf, const found_t &found, ranges_t *used, const PrintOptions *replay)
{
    const uint8_t *buf = sbuf.get_buf();
    const size_t end = std::min(replay ? size_t{1} : sbuf.pagesize, sbuf.bufsize);
    table_runs runs(sbuf);
    std::unique_ptr<uint8_t[]> scratch(new uint8_t[CHUNK_SIZE]);
    uint64_t total = 0;                 // bytes decoded
    std::exception_ptr allocation_failure;
    for (size_t pos = 0; pos < end && total < decmpfs_max_uncompr_total;) {
        size_t n = 0;
        try {
            n = decode_fork(sbuf, pos, runs, scratch.get(), found, used, &total, replay);
            if (n == 0 && buf[pos] == 'f') {
                n = decode_attribute(sbuf, pos, scratch.get(), found, used, &total, replay);
            }
        } catch (const std::bad_alloc &) {
            if (replay || allocation_failure) throw;
            // Continue looking for later objects after a single transient failure.
            allocation_failure = std::current_exception();
        }
        pos += std::max<size_t>(n, 1);
    }
    if (allocation_failure) std::rethrow_exception(allocation_failure);
}

extern "C"
void scan_decmpfs(scanner_params &sp)
{
    switch (sp.phase) {
    case scanner_params::PHASE_INIT:
        sp.check_version();
        sp.info->set_name("decmpfs");
        sp.info->author = "David Gary";
        sp.info->description = "Decodes macOS compressed files (decmpfs) that use LZVN or LZFSE";
        sp.info->scanner_version = "1.0";
        sp.info->scanner_flags.recurse = true;
        sp.get_scanner_config("decmpfs_max_uncompr_size", &decmpfs_max_uncompr_size,
                              "maximum size for decoding a decmpfs compressed file");
        sp.get_scanner_config("decmpfs_max_uncompr_total", &decmpfs_max_uncompr_total,
                              "stop decoding decmpfs compressed files in a buffer once this many bytes were decoded");
        return;

    case scanner_params::PHASE_SCAN:
        // When both are enabled, scan_lzfse runs this pass and uses its delivered ranges.
        if (!sp.pp && sp.ss->is_scanner_enabled(scan_lzfse)) return;
        decmpfs_decode_page(*sp.sbuf, [&sp](sbuf_t *decoded) {
            sp.recurse(decoded);        // recurse frees the sbuf
        }, nullptr, sp.pp_po);
        return;

    case scanner_params::PHASE_INIT2:
    case scanner_params::PHASE_SHUTDOWN:
    case scanner_params::PHASE_CLEANUP:
        return;

    default:
        return;
    }
}
