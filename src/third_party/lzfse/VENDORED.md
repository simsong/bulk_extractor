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

The files are unchanged.
