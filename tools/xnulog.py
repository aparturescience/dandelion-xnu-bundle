#!/usr/bin/env python3
"""Decode a raw dump of the XNU eMMC log partition (XNULOG) written by bsd/dev/mtk_emmc.c.

  tools/xnulog.py DUMP [OUT]      write the kernel log text to OUT or standard output

Get DUMP from the phone in recovery or Android with a root shell:
  adb exec-out 'dd if=/dev/block/by-name/xnulog bs=4096 2>/dev/null' > xnulog.bin
  adb exec-out 'su -c "dd if=/dev/block/by-name/xnulog bs=4096 2>/dev/null"' > xnulog.bin
"""
import binascii
import struct
import sys
from pathlib import Path

SECTOR = 512
DATA_START = 2
MAGIC = b"XLOG0001"
VERSION = 1
CRC_OFF = 48


def parse_header(h):
    if len(h) < SECTOR or h[:8] != MAGIC:
        return None
    version, seq, data_start, data_sectors, write_sector, _res = struct.unpack_from("<IIIIII", h, 8)
    total_blocks, _r64 = struct.unpack_from("<QQ", h, 32)
    crc, = struct.unpack_from("<I", h, CRC_OFF)
    if version != VERSION or data_start != DATA_START or data_sectors == 0 or write_sector >= data_sectors:
        return None
    if binascii.crc32(h[:CRC_OFF]) & 0xFFFFFFFF != crc:
        return None
    return dict(seq=seq, data_sectors=data_sectors, write_sector=write_sector, total_blocks=total_blocks)


def main():
    if len(sys.argv) not in (2, 3):
        print(__doc__.strip(), file=sys.stderr)
        return 2
    raw = Path(sys.argv[1]).read_bytes()
    best = None
    for slot in range(DATA_START):
        h = parse_header(raw[slot * SECTOR:(slot + 1) * SECTOR])
        if h is not None and (best is None or h["seq"] > best["seq"]):
            best = h
    if best is None:
        print("xnulog: no valid XLOG0001 header in %s" % sys.argv[1], file=sys.stderr)
        return 1
    data_off = DATA_START * SECTOR
    data_bytes = best["data_sectors"] * SECTOR
    end = data_off + data_bytes
    if len(raw) < end:
        print("xnulog: dump is shorter than the partition (%d < %d bytes)" % (len(raw), end), file=sys.stderr)
        return 1
    data = raw[data_off:end]
    write = best["write_sector"] * SECTOR
    if best["total_blocks"] >= best["data_sectors"]:
        text = data[write:] + data[:write]
    else:
        text = data[:write]
    text = text.replace(b"\0", b"")
    if len(sys.argv) == 3:
        Path(sys.argv[2]).write_bytes(text)
        where = sys.argv[2]
    else:
        sys.stdout.buffer.write(text)
        where = "standard output"
    boots = text.count(b"===== XNU boot: eMMC log =====")
    print("xnulog: header seq %d, %d sectors (%.1f MB) ring, %d bytes written, %d log bytes, %d boot marker(s) -> %s"
          % (best["seq"], best["data_sectors"], data_bytes / (1024 * 1024),
             best["total_blocks"] * SECTOR, len(text), boots, where), file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
