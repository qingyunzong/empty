#!/usr/bin/env python3
"""Generate a small valid ISO-BMFF-like nested box fixture for boxdump smoke tests.

The file is intentionally synthetic: it uses real box headers and the built-in
container tags (including `meta` with 4 extra bytes and `stsd`/`dref` with 8),
but payloads are zero-filled. It is only used by the CLI smoke test.
"""

import struct
import sys
from pathlib import Path


def box(tag: bytes, payload: bytes = b"") -> bytes:
    return struct.pack(">I", 8 + len(payload)) + tag + payload


def container(tag: bytes, children: list[bytes], extra: bytes = b"") -> bytes:
    return box(tag, extra + b"".join(children))


def main() -> int:
    out_path = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).parent / "fixtures" / "sample_nested.bin"
    out_path.parent.mkdir(parents=True, exist_ok=True)

    mvhd = box(b"mvhd", bytes(100))
    tkhd = box(b"tkhd", bytes(80))
    mdhd = box(b"mdhd", bytes(32))
    hdlr = box(b"hdlr", bytes(24))
    vmhd = box(b"vmhd", bytes(12))
    url_entry = box(b"url ", bytes(12))
    dref = container(b"dref", [url_entry], extra=bytes(8))  # FullBox + entry_count
    dinf = container(b"dinf", [dref])

    stts = box(b"stts", bytes(16))
    stsc = box(b"stsc", bytes(20))
    stsz = box(b"stsz", bytes(24))
    stco = box(b"stco", bytes(16))
    avcC = box(b"avcC", bytes(32))
    avc1 = box(b"avc1", bytes(78) + avcC)
    stsd = container(b"stsd", [avc1], extra=bytes(8))  # FullBox + entry_count
    stbl = container(b"stbl", [stsd, stts, stsc, stsz, stco])
    minf = container(b"minf", [vmhd, dinf, stbl])
    mdia = container(b"mdia", [mdhd, hdlr, minf])
    trak = container(b"trak", [tkhd, mdia])
    moov = container(b"moov", [trak])

    meta = container(b"meta", [box(b"hdlr", bytes(16)),
                               container(b"ilst", [box(b"name", bytes(20))])],
                     extra=bytes(4))  # version + flags
    udta = container(b"udta", [box(b"name", bytes(40))])
    free = box(b"free", bytes(16))
    mdat = box(b"mdat", bytes(256))

    data = moov + meta + udta + free + mdat
    out_path.write_bytes(data)
    print(f"wrote {out_path} ({len(data)} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
