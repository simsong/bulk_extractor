# decmpfs test images

`decmpfs_apfs.raw` (2 MiB, APFS) and `decmpfs_hfs.raw` (512 KiB, HFS+ without
a journal) are the test images for `scan_decmpfs` and `scan_lzfse`. Each holds
the same ten small synthetic files: nine that are compressed the way macOS
compresses files (decmpfs), and one that holds an LZFSE stream. The files are
numbered lines of text, the `example.com` email addresses that the tests look
for, and pseudo-random bytes from a fixed seed. Apart from the file systems'
own metadata, the images contain nothing else.

`decmpfs_images.py` made both images on macOS 26.5.2 with `hdiutil` and
Apple's libcompression. It writes each compressed file the way `afsctool`
does, then mounts the image again read-only and stops unless the kernel, which
decompresses the files, reads each one back as the bytes it was made from.
APFS would not create a file in a 1 MiB volume, so its image is 2 MiB.

| File | Type | Data | Size | SHA-1 |
|---|---|---|---|---|
| `t07_lzvn.txt` | 7 | LZVN in the attribute | 3,000 | `099eb71e5d1b36d84368cc436052cdce4d4b1fa9` |
| `t07_stored.txt` | 7 | stored (`0x06`) in the attribute | 600 | `aee56cd4d74339b139427f4fb57a5cbb0e8fc81c` |
| `t08_lzvn.txt` | 8 | three LZVN chunks; an address spans the first chunk boundary | 150,000 | `fce6800305e2846447aba98b67309bc00d7c60b9` |
| `t08_stored.bin` | 8 | a stored chunk (`0x06`), then an LZVN chunk | 67,536 | `fb1d923f11b34e6f146c9b92270d53c7c2375f19` |
| `t08_slack.txt` | 8 | one LZVN chunk, with an LZFSE stream after its end that is not part of the file | 20,000 | `ded174dac6442e45d26797c1c18dc60c5fbbc46b` |
| `t11_lzfse.txt` | 11 | LZFSE in the attribute | 3,000 | `a4a5d778d4a8eba7e4b2ad17bf2b63d443023e35` |
| `t11_stored.txt` | 11 | stored (`0xFF`) in the attribute | 600 | `8f9fb1af041c8227f78c4700beb56e496ad351a0` |
| `t12_lzfse.txt` | 12 | three LZFSE chunks | 150,000 | `44062b3bf9e4d707afb2768f6836bcfeacd33d86` |
| `t12_stored.bin` | 12 | a stored chunk (`0xFF`), then an LZFSE chunk | 67,536 | `3ed90ee018e05bdf6b1c149ac597dc1db8f327c2` |
| `raw_stream.lzfse` | | an LZFSE stream that decodes to 5,000 bytes, in an ordinary file | 387 | `ddb3262f8a40130c68ed4bd217db9c634edfec85` |

Types 7 and 11 keep their data in the `com.apple.decmpfs` attribute, and
types 8 and 12 in the resource fork, in chunks that each decode to 64 KiB.
The sizes and SHA-1 values are those of the files as the kernel read them.

The tests use these byte offsets of each file's attribute or resource fork:

| File | `decmpfs_apfs.raw` | `decmpfs_hfs.raw` |
|---|---|---|
| `t07_lzvn.txt` | 380928 | 49230 |
| `t07_stored.txt` | 389120 | 49726 |
| `t08_lzvn.txt` | 393216 | 466944 |
| `t08_stored.bin` | 413696 | 139264 |
| `t08_slack.txt` | 483328, with its LZFSE stream at 485734 | 208896, with its LZFSE stream at 211302 |
| `t11_lzfse.txt` | 487424 | 50648 |
| `t11_stored.txt` | 491520 | 51160 |
| `t12_lzfse.txt` | 495616 | 212992 |
| `t12_stored.bin` | 503808 | 221184 |
| `raw_stream.lzfse` | 573440 | 290816 |

SHA-256:

    345aac2fa51576db2f3c591e5669d69d224095d3d272a7d6d6136a02bbcbcffa  decmpfs_apfs.raw
    93760f43a33c7096450c90050293022bec5fe84f1b0b2ffe8a68c78c56595a54  decmpfs_hfs.raw

To make the images again, run `python3 decmpfs_images.py` in `src/tests` on
macOS; it needs no root. The file systems record times and identifiers, so
new images differ from these, and the files may land at other offsets, which
the tests would then need.
