#ifndef SCAN_DECMPFS_H
#define SCAN_DECMPFS_H

#include <cstddef>
#include <functional>
#include <utility>
#include <vector>

class sbuf_t;
struct PrintOptions;

/* Find the decmpfs compressed files that start in the page of sbuf and decode
 * them, in order of position, until decmpfs_max_uncompr_total bytes were
 * decoded. found is called with an sbuf of each one's decoded data, and must
 * free it. After found returns successfully, the ranges [first, second) of sbuf
 * are appended to used when supplied: an attribute's header and data, or
 * a fork's chunk table and the data of each chunk up to the end of its stream.
 * The bytes after that, up to the next chunk, are not part of the file.
 * With replay options, decode only the object at zero within the request budget.
 * When both scanners run, scan_lzfse uses one DECMPFS pass to submit children
 * and skip the corresponding source ranges when scanning for standalone streams.
 */
void decmpfs_decode_page(const sbuf_t &sbuf, const std::function<void(sbuf_t *decoded)> &found,
                         std::vector<std::pair<size_t, size_t>> *used = nullptr, const PrintOptions *replay = nullptr);

#endif
