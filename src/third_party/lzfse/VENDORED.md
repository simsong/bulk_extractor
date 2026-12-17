# Vendored source provenance

These files are the decoder half of Apple's reference LZFSE library, used by
the `lzfse` and `decmpfs` scanners through `src/lzfse_decoder.c`.

- Upstream: https://github.com/lzfse/lzfse
- Revision: `e634ca58b4821d9f3d560cdc6df5dec02ffc93fd` (2017-05-22, the latest
  commit; lzfse-1.0 plus a documentation change)
- License: BSD-3-Clause, Copyright (c) 2015-2016 Apple Inc. (`LICENSE`)

Only the files the decoder needs are copied: `lzfse.h`, `lzfse_internal.h`,
`lzfse_fse.h`, `lzfse_tunables.h`, `lzvn_decode_base.h`,
`lzfse_decode_base.c`, `lzfse_fse.c` and `lzvn_decode_base.c`. The encoder,
the command-line tool and `lzfse_decode.c` (`lzfse_decode_buffer()`, which
`src/lzfse_decoder.c` does not use) are left out.

## Local changes

- `lzfse_fse.h`, `fse_in_checked_flush64()`: return before the refill when no
  bits are needed. Otherwise the 8-byte load reads one byte past the end of the
  input. This is the change in upstream pull request 66 (open, not merged).
- `lzfse_fse.h`, `fse_in_checked_flush32()`: load the 4 bytes with `memcpy()`,
  as `fse_in_checked_flush64()` does. They need not be aligned, so loading them
  through a cast pointer is undefined behavior (upstream issue 43). This is the
  bit reader for platforms that the decoder does not know to be 64-bit, which
  include Linux on arm64.
- `lzfse_fse.h`, `fse_in_checked_init64()` and `fse_in_checked_init32()`: return
  an error for a positive bit count before adding 64 or 32 to it. A `bvx1` block
  has its bit counts in the header as 32-bit numbers, so the sum could overflow,
  which is undefined behavior. Positive counts failed the check after it anyway.
- `lzvn_decode_base.c`, `lzvn_decode()`: check the distance of every match.
  The opcodes `sml_m` and `lrg_m`, which reuse the previous match distance,
  skipped the check, and that distance is 0 until a match gives one (literals
  do not), so data whose first match was one of them "decoded" to whatever was
  in the output buffer before. Such data now does not decode. The upstream
  encoder never writes it: it uses these opcodes only for a match at the
  previous distance, and its first match has none.
- `lzvn_decode_base.c`, `lzvn_decode()`: store the position before a cut-off
  end marker and before an undefined opcode, as before every other opcode.
  Otherwise the opcode before it is missing from what `src/lzfse_decoder.c`
  reports, and the scanners count that. If the output is exactly full there,
  `src/lzfse_decoder.c` now reports that instead of an error, as it does at
  other opcodes.
- `lzfse_decode_base.c`, `lzfse_decode_lmd()`, and `lzvn_decode_base.c`,
  `lzvn_decode()`: the match copies index the output as `dst[i - D]` with an
  unsigned `i`, which wraps below zero when `i < D`. That is an undefined
  pointer overflow, which UBSan reports on ordinary data (upstream issue 53,
  for the first file, which its reporter closed with no change upstream). The
  copies now read from a pointer to the start of the match, in the same order,
  so overlapping matches still repeat the bytes as before.
- `lzfse_decode_base.c`, `lzfse_decode_lmd()`: on an error, store how far the
  output got, as the function does when it returns without one. Otherwise the
  output of a block that fails partway is missing from what
  `src/lzfse_decoder.c` reports, and the scanners count that output.
- `lzfse_decode_base.c`, `lzfse_decode()`, and `lzfse_internal.h`: count the
  literals and matches of the compressed blocks, and stop before a block that
  brings them to more than two per byte of output space, plus one block. The
  upstream encoder writes at most one literal and one match per byte of output
  (and up to three literals per block as padding), but a 40-byte block can have
  40,000 literals that it does not use and 10,000 empty matches, and 1 MB of
  such blocks takes more than a second to decode and writes nothing.
- For an embedded LZVN block, the wrapper reports a capacity stop when the
  child decoder has literal or match bytes left to emit. An incomplete
  opcode after the last complete output byte is a decoding error.
- The block decoder and FSE table initializers now bound
  literal copies by the current block's declared literal count. Track the
  initialized entries in each decoding table and check the state before a
  lookup. An underfilled table can still decode a block that uses only its
  initialized entries. A V2 block that omits tables reuses both the preceding
  tables and their bounds. An invalid reference ends decoding under the
  scanners' existing error-handling rules.

The distance check, the limit on literals and matches, and the saved position
before an invalid or incomplete LZVN opcode can also change which damaged
streams decode.

To see the changes, compare this directory with the upstream revision above.
