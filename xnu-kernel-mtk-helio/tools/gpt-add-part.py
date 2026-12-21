#!/usr/bin/env python3
"""Add a small GPT partition to dumps of the phone's primary and backup GPT, on the host only.

  tools/gpt-add-part.py PRIMARY SECONDARY TOTAL_SECTORS --name xnulog --mib 10 \
      (--shrink PART | --free) [--type linux|esp|apfs]

PRIMARY is the start of the disk (sector 0 and on, up to the primary entry array), SECONDARY is the
end of the disk (at least the backup entry array and sector -1); TOTAL_SECTORS is the disk size in
512-byte sectors. The new primary and backup GPT images are written next to the inputs with .new
appended; the inputs are not changed and the phone is not touched.
"""
import binascii
import struct
import sys
import uuid
from pathlib import Path

SECTOR = 512
ALIGN = 2048
LINUX_TYPE = uuid.UUID("0fc63daf-8483-4772-8e79-3d69d8477de4")
ESP_TYPE = uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b")
APFS_TYPE = uuid.UUID("7c3457ef-0000-11aa-aa11-00306543ecac")
TYPES = {"linux": LINUX_TYPE, "esp": ESP_TYPE, "apfs": APFS_TYPE}


def crc32(b):
    return binascii.crc32(b) & 0xFFFFFFFF


def parse_header(raw, off):
    if raw[off:off + 8] != b"EFI PART":
        raise SystemExit("gpt-add-part.py: no EFI PART signature at byte %d" % off)
    rev, hsize, hcrc, res, mylba, altlba, first, last = struct.unpack_from("<IIIIQQQQ", raw, off + 8)
    guid = raw[off + 56:off + 72]
    entlba, nent, entsize, entcrc = struct.unpack_from("<QIII", raw, off + 72)
    h = raw[off:off + hsize]
    if crc32(h[:16] + b"\0\0\0\0" + h[20:]) != hcrc:
        raise SystemExit("gpt-add-part.py: bad GPT header CRC at byte %d" % off)
    return dict(rev=rev, hsize=hsize, mylba=mylba, altlba=altlba, first=first, last=last,
                guid=guid, entlba=entlba, nent=nent, entsize=entsize, entcrc=entcrc)


def build_header(h, mylba, altlba, entlba, entcrc):
    out = bytearray(h["hsize"])
    struct.pack_into("<8sIIIIQQQQ", out, 0, b"EFI PART", h["rev"], h["hsize"], 0, 0,
                     mylba, altlba, h["first"], h["last"])
    out[56:72] = h["guid"]
    struct.pack_into("<QIII", out, 72, entlba, h["nent"], h["entsize"], entcrc)
    struct.pack_into("<I", out, 16, crc32(bytes(out)))
    pad = (-len(out)) % SECTOR
    return bytes(out) + b"\0" * pad


def entry_bytes(entry):
    return bytes(entry)


def make_entry(first, last, name, ptype=LINUX_TYPE):
    e = bytearray(128)
    e[0:16] = ptype.bytes_le
    e[16:32] = uuid.uuid4().bytes_le
    struct.pack_into("<QQQ", e, 32, first, last, 0)
    enc = name.encode("utf-16-le")
    if len(enc) > 72:
        raise SystemExit("gpt-add-part.py: name too long: %s" % name)
    e[56:56 + len(enc)] = enc
    return e


def name_of(e):
    return bytes(e[56:128]).decode("utf-16-le").rstrip("\0")


def main():
    a = sys.argv[1:]
    if len(a) < 3:
        raise SystemExit(__doc__.strip())
    pri_path, sec_path, total = Path(a[0]), Path(a[1]), int(a[2], 0)
    name, mib, ptype, shrink, free = "xnulog", 10, "linux", None, False
    i = 3
    while i < len(a):
        if a[i] == "--name" and i + 1 < len(a):
            name, i = a[i + 1], i + 2
        elif a[i] == "--mib" and i + 1 < len(a):
            mib, i = int(a[i + 1]), i + 2
        elif a[i] == "--type" and i + 1 < len(a):
            ptype, i = a[i + 1], i + 2
        elif a[i] == "--shrink" and i + 1 < len(a):
            shrink, i = a[i + 1], i + 2
        elif a[i] == "--free":
            free, i = True, i + 1
        else:
            raise SystemExit("gpt-add-part.py: unknown argument: %s" % a[i])
    if ptype not in TYPES:
        raise SystemExit("gpt-add-part.py: unknown type: %s" % ptype)
    if bool(shrink) == bool(free):
        raise SystemExit("gpt-add-part.py: give exactly one of --shrink PART or --free")
    pri, sec = pri_path.read_bytes(), sec_path.read_bytes()
    h = parse_header(pri, SECTOR)
    if h["altlba"] != total - 1:
        raise SystemExit("gpt-add-part.py: primary alternate LBA %d is not total-1 (%d)" % (h["altlba"], total - 1))
    nbytes = h["nent"] * h["entsize"]
    if len(pri) < SECTOR * 2 + nbytes:
        raise SystemExit("gpt-add-part.py: primary dump does not reach the end of the entry array")
    entries = bytearray(pri[SECTOR * 2:SECTOR * 2 + nbytes])
    if crc32(entries) != h["entcrc"]:
        raise SystemExit("gpt-add-part.py: primary entry array CRC mismatch")
    parts = []
    for idx in range(h["nent"]):
        e = entries[idx * h["entsize"]:(idx + 1) * h["entsize"]]
        if e[0:16] == b"\0" * 16:
            continue
        first, last = struct.unpack_from("<QQ", e, 32)
        parts.append((idx, first, last, name_of(e)))
    if any(p[3] == name for p in parts):
        raise SystemExit("gpt-add-part.py: partition %s already exists" % name)
    sectors = mib * 2048
    if shrink:
        victim = [p for p in parts if p[3] == shrink]
        if len(victim) != 1:
            raise SystemExit("gpt-add-part.py: no single partition named %s" % shrink)
        idx, vfirst, vlast, vname = victim[0]
        new_last = vlast
        new_first = vlast + 1 - sectors
        if new_first <= vfirst:
            raise SystemExit("gpt-add-part.py: %s is too small to shrink by %d MiB" % (shrink, mib))
        if any(f <= new_last and l >= new_first for pidx, f, l, pname in parts if pidx != idx):
            raise SystemExit("gpt-add-part.py: new partition would overlap another partition")
        struct.pack_into("<Q", entries, idx * h["entsize"] + 40, new_first - 1)
    else:
        used = sorted((f, l) for _, f, l, _ in parts)
        cursor = h["first"]
        gaps = []
        for f, l in used:
            if cursor < f:
                gaps.append((cursor, f - 1))
            cursor = max(cursor, l + 1)
        if cursor <= h["last"]:
            gaps.append((cursor, h["last"]))
        best = None
        for g0, g1 in gaps:
            start = (g0 + ALIGN - 1) // ALIGN * ALIGN
            end = (g1 + 1) // ALIGN * ALIGN - 1
            if end - start + 1 >= sectors and (best is None or start > best[0]):
                best = (start, start + sectors - 1)
        if best is None:
            raise SystemExit("gpt-add-part.py: no free gap for %d MiB (aligned %d sectors)" % (mib, ALIGN))
        new_first, new_last = best
    slot = next((idx for idx in range(h["nent"])
                 if entries[idx * h["entsize"]:idx * h["entsize"] + 16] == b"\0" * 16), None)
    if slot is None:
        raise SystemExit("gpt-add-part.py: GPT entry table is full")
    entries[slot * h["entsize"]:(slot + 1) * h["entsize"]] = make_entry(new_first, new_last, name, TYPES[ptype])
    entcrc = crc32(entries)
    new_pri = bytearray(pri[:SECTOR * 2])
    new_pri += entries
    new_pri += pri[SECTOR * 2 + nbytes:]
    new_pri[SECTOR:SECTOR * 2] = build_header(h, 1, total - 1, 2, entcrc)
    if len(new_pri) < SECTOR * 2 + nbytes:
        new_pri += b"\0" * (SECTOR * 2 + nbytes - len(new_pri))
    sec_entlba = total - 1 - (nbytes + SECTOR - 1) // SECTOR
    sec_ents = bytearray(sec)
    ent_off = len(sec) - SECTOR - nbytes
    if ent_off < 0 or sec[-SECTOR:-SECTOR + 8] != b"EFI PART":
        raise SystemExit("gpt-add-part.py: secondary dump must end with the entry array and header sector")
    sec_ents[ent_off:ent_off + nbytes] = entries
    sec_ents[-SECTOR:] = build_header(h, total - 1, 1, sec_entlba, entcrc)
    Path(str(pri_path) + ".new").write_bytes(bytes(new_pri))
    Path(str(sec_path) + ".new").write_bytes(bytes(sec_ents))
    print("gpt-add-part.py: existing partitions:")
    for _, f, l, n in sorted(parts, key=lambda p: p[1]):
        print("  %10d..%-10d %8.1f MiB  %s" % (f, l, (l - f + 1) * 512 / 1048576, n))
    print("gpt-add-part.py: added %s %d..%d (%.1f MiB), entry %d" %
          (name, new_first, new_last, (new_last - new_first + 1) * 512 / 1048576, slot))
    print("gpt-add-part.py: wrote %s.new and %s.new; inspect before writing anything to a phone" %
          (pri_path, sec_path))
    return 0


if __name__ == "__main__":
    sys.exit(main())
