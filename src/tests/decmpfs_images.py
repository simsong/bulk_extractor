#!/usr/bin/env python3
"""Make decmpfs_apfs.raw and decmpfs_hfs.raw, the test images for scan_decmpfs and scan_lzfse.

Each image holds the same small files. Nine are compressed the way macOS
compresses files (decmpfs), with types 7 and 11 (LZVN or LZFSE data in the
com.apple.decmpfs attribute) and 8 and 12 (LZVN or LZFSE chunks in the
resource fork). One more file is not compressed and holds an LZFSE stream.
The files are synthetic: lines of text, email addresses for the tests to
find, and pseudo-random bytes from a fixed seed.

A compressed file is written the way afsctool writes one: the compressed
data goes into the attribute or the resource fork, the data fork is
truncated, and the UF_COMPRESSED flag is set. The image is then mounted
again read-only, and the script stops unless the kernel, which decompresses
the files, reads each one back as the bytes it was made from.

Requires macOS (hdiutil and libcompression); no root. Run it from src/tests:
    python3 decmpfs_images.py
It prints each file's type, size and SHA-1 as the kernel read it, and the
SHA-256 of each image. The images are not byte-for-byte reproducible, because
the file systems record times and identifiers, and the tests depend on where
the files are in them: if the images are made again, the tests must be
updated too.
"""

import ctypes
import hashlib
import os
import plistlib
import random
import struct
import subprocess
import sys
import tempfile

CHUNK = 65536
LZVN, LZFSE = 0x900, 0x801            # libcompression's algorithm numbers
XATTR_SHOWCOMPRESSION, UF_COMPRESSED = 0x20, 0x20

libcompression = ctypes.CDLL("/usr/lib/libcompression.dylib")
libcompression.compression_encode_buffer.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p,
                                                     ctypes.c_size_t, ctypes.c_void_p, ctypes.c_int]
libcompression.compression_encode_buffer.restype = ctypes.c_size_t
libc = ctypes.CDLL("libc.dylib", use_errno=True)
libc.fsetxattr.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_void_p, ctypes.c_size_t,
                           ctypes.c_uint32, ctypes.c_int]
libc.fchflags.argtypes = [ctypes.c_int, ctypes.c_uint]


def encode(data, algorithm):
    out = ctypes.create_string_buffer(len(data) + 4096)
    n = libcompression.compression_encode_buffer(out, len(out), data, len(data), None, algorithm)
    if n == 0:
        sys.exit(f"compression_encode_buffer({algorithm:#x}) failed")
    return out.raw[:n]


def text(size, emails):
    """size bytes of numbered lines, with each (offset, address) in emails at that offset, between spaces"""
    lines = b"".join(b"line %06d of a decmpfs test file\n" % i for i in range(size // 33 + 1))
    data = bytearray(lines[:size])
    for offset, address in emails:
        data[offset - 1:offset + len(address) + 1] = b" " + address + b" "
    return bytes(data)


def fork(chunks):
    """A resource fork: the table of offsets, then the chunks"""
    offsets = [4 * (len(chunks) + 1)]
    for chunk in chunks:
        offsets.append(offsets[-1] + len(chunk))
    return struct.pack(f"<{len(offsets)}I", *offsets) + b"".join(chunks)


def files():
    """(name, type, data, attribute payload, resource fork); type 0 is a file that is not compressed"""
    r = random.Random(181)
    noise = r.randbytes(CHUNK)
    t7 = text(3000, [(1000, b"type7.lzvn@example.com")])
    t7s = text(600, [(200, b"type7.stored@example.com")])
    t8 = text(150000, [(CHUNK - 12, b"chunk.boundary@example.com"), (140000, b"type8.lzvn@example.com")])
    t8s = noise + text(2000, [(500, b"type8.stored@example.com")])
    t8x = text(20000, [(9000, b"type8.slack@example.com")])
    t11 = text(3000, [(1000, b"type11.lzfse@example.com")])
    t11s = text(600, [(200, b"type11.stored@example.com")])
    t12 = text(150000, [(10000, b"type12.chunk0@example.com"), (80000, b"type12.chunk1@example.com"),
                        (140000, b"type12.chunk2@example.com")])
    t12s = noise + text(2000, [(500, b"type12.stored@example.com")])
    raw = text(5000, [(2500, b"raw.stream@example.com")])
    slack = encode(text(3000, [(1000, b"in.the.slack@example.com")]), LZFSE)
    chunks = lambda data, algorithm: [encode(data[i:i + CHUNK], algorithm) for i in range(0, len(data), CHUNK)]
    return [
        ("t07_lzvn.txt", 7, t7, encode(t7, LZVN), None),
        ("t07_stored.txt", 7, t7s, b"\x06" + t7s, None),
        ("t08_lzvn.txt", 8, t8, None, fork(chunks(t8, LZVN))),
        ("t08_stored.bin", 8, t8s, None, fork([b"\x06" + noise, encode(t8s[CHUNK:], LZVN)])),
        # an LZFSE stream after the end of the LZVN stream, in bytes that are not part of the file
        ("t08_slack.txt", 8, t8x, None, fork([encode(t8x, LZVN) + slack])),
        ("t11_lzfse.txt", 11, t11, encode(t11, LZFSE), None),
        ("t11_stored.txt", 11, t11s, b"\xff" + t11s, None),
        ("t12_lzfse.txt", 12, t12, None, fork(chunks(t12, LZFSE))),
        ("t12_stored.bin", 12, t12s, None, fork([b"\xff" + noise, encode(t12s[CHUNK:], LZFSE)])),
        ("raw_stream.lzfse", 0, encode(raw, LZFSE), None, None),
    ]


def write(path, ctype, data, payload, rsrc):
    with open(path, "wb") as f:
        if ctype == 0:
            f.write(data)
            return
        fd = f.fileno()
        attribute = struct.pack("<4sIQ", b"fpmc", ctype, len(data)) + (payload or b"")
        if len(attribute) > 3802:
            sys.exit(f"{path}: the attribute is too large for an inline type")
        for name, value in ((b"com.apple.decmpfs", attribute), (b"com.apple.ResourceFork", rsrc)):
            if value is not None and libc.fsetxattr(fd, name, value, len(value), 0, XATTR_SHOWCOMPRESSION) != 0:
                sys.exit(f"{path}: fsetxattr {name.decode()}: {os.strerror(ctypes.get_errno())}")
        os.ftruncate(fd, 0)
        if libc.fchflags(fd, UF_COMPRESSED) != 0:
            sys.exit(f"{path}: fchflags: {os.strerror(ctypes.get_errno())}")


def attach(image, *options):
    plist = plistlib.loads(subprocess.run(["hdiutil", "attach", "-nobrowse", "-noverify", "-noautofsck", "-plist",
                                           *options, image], check=True, capture_output=True).stdout)
    mounts = [e["mount-point"] for e in plist["system-entities"] if "mount-point" in e]
    return plist["system-entities"][0]["dev-entry"], mounts[0]


def make(fs, size, name):
    with tempfile.TemporaryDirectory() as tmp:
        dmg = os.path.join(tmp, name + ".dmg")
        subprocess.run(["hdiutil", "create", "-quiet", "-size", size, "-fs", fs, "-volname", name,
                        "-layout", "NONE", dmg], check=True)
        dev, mnt = attach(dmg)
        try:
            for fname, ctype, data, payload, rsrc in files():
                write(os.path.join(mnt, fname), ctype, data, payload, rsrc)
        finally:
            subprocess.run(["hdiutil", "detach", "-quiet", dev], check=True)
        dev, mnt = attach(dmg, "-readonly")
        try:
            print(f"{name}:")
            for fname, ctype, data, payload, rsrc in files():
                path = os.path.join(mnt, fname)
                compressed = bool(os.lstat(path).st_flags & UF_COMPRESSED)
                kernel = open(path, "rb").read()
                if kernel != data or compressed != (ctype != 0):
                    sys.exit(f"{name}/{fname}: the kernel does not read it back as written")
                print(f"  {fname:18} type {ctype:2}  {len(kernel):6} bytes  sha1 {hashlib.sha1(kernel).hexdigest()}")
        finally:
            subprocess.run(["hdiutil", "detach", "-quiet", dev], check=True)
        subprocess.run(["hdiutil", "convert", "-quiet", dmg, "-format", "UDTO", "-o", os.path.join(tmp, name)],
                       check=True)
        os.replace(os.path.join(tmp, name + ".cdr"), name + ".raw")
    print(f"  {name}.raw sha256 {hashlib.sha256(open(name + '.raw', 'rb').read()).hexdigest()}")


if __name__ == "__main__":
    make("APFS", "2m", "decmpfs_apfs")     # APFS would not create a file in a 1 MiB volume
    make("HFS+", "512k", "decmpfs_hfs")
