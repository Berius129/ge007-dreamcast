#!/usr/bin/env python3
"""A GD-ROM image (GDI) for emulators: the port's binary and the user's ROM.

A Dreamcast boots from the disc's high-density area, track 3 at LBA 45000: its first 16
sectors are the IP.BIN (boot header), then an ISO 9660 file system whose addresses count
from the start of the disc (so every LBA here is 45000 + its sector in the track), with
1ST_READ.BIN, the program the BIOS loads at 0x8C010000. Track 1 (a small empty ISO 9660)
and track 2 (silence) make up the low-density area every GDI has.

Usage: mkgdi.py <IP.BIN> <1ST_READ.BIN> <out dir> [<name>=<file> ...]
"""
import os
import struct
import sys

SECTOR = 2048
HD_START = 45000


def both16(v):
    return struct.pack("<H", v) + struct.pack(">H", v)


def both32(v):
    return struct.pack("<I", v) + struct.pack(">I", v)


def text(s, n):
    return s.encode("ascii").ljust(n, b" ")[:n]


def dir_record(name, lba, size, is_dir):
    rec = bytearray()
    rec += bytes([0, 0])  # length (set below), extended attribute length
    rec += both32(lba)
    rec += both32(size)
    rec += bytes([126, 1, 1, 0, 0, 0, 0])  # 2026-01-01 00:00:00 UTC
    rec += bytes([2 if is_dir else 0, 0, 0])
    rec += both16(1)  # volume sequence number
    rec += bytes([len(name)]) + name
    if len(rec) % 2:
        rec += b"\0"
    rec[0] = len(rec)
    return bytes(rec)


def iso(files, base_lba, system_area=b"", volume="GE007DC"):
    """files: [(name, bytes)]; the image's sectors, addresses counted from base_lba"""
    files = sorted(files, key=lambda f: f[0])
    # Layout: 0-15 system area, 16 PVD, 17 terminator, 18 L path table, 19 M path table,
    # 20 root directory, then the files, each from a sector boundary
    root_rel = 20
    lba = root_rel + 1
    placed = []
    for name, data in files:
        placed.append((name, data, lba))
        lba += (len(data) + SECTOR - 1) // SECTOR
    total = lba

    root = dir_record(b"\0", base_lba + root_rel, SECTOR, True)
    root_dir = bytearray(root + dir_record(b"\1", base_lba + root_rel, SECTOR, True))
    for name, data, rel in placed:
        root_dir += dir_record((name + ";1").encode("ascii"), base_lba + rel, len(data), False)
    if len(root_dir) > SECTOR:
        raise SystemExit("mkgdi: root directory over one sector")

    path_l = bytes([1, 0]) + struct.pack("<I", base_lba + root_rel) + struct.pack("<H", 1) + b"\0\0"
    path_m = bytes([1, 0]) + struct.pack(">I", base_lba + root_rel) + struct.pack(">H", 1) + b"\0\0"

    pvd = bytearray(SECTOR)
    pvd[0] = 1
    pvd[1:6] = b"CD001"
    pvd[6] = 1
    pvd[8:40] = text("SEGA SEGAKATANA", 32)
    pvd[40:72] = text(volume, 32)
    pvd[80:88] = both32(base_lba + total)
    pvd[120:124] = both16(1)
    pvd[124:128] = both16(1)
    pvd[128:132] = both16(SECTOR)
    pvd[132:140] = both32(len(path_l) - 2)  # without the padding byte pair
    pvd[140:144] = struct.pack("<I", base_lba + 18)
    pvd[148:152] = struct.pack(">I", base_lba + 19)
    pvd[156:190] = root
    pvd[190:318] = text("", 128)
    pvd[318:446] = text("", 128)
    pvd[446:574] = text("", 128)
    pvd[574:702] = text("GE007-DREAMCAST", 128)
    pvd[702:813] = text("", 111)
    for off in (813, 830, 847, 864):
        pvd[off:off + 17] = b"0" * 16 + b"\0"
    pvd[881] = 1

    term = bytearray(SECTOR)
    term[0] = 255
    term[1:6] = b"CD001"
    term[6] = 1

    out = bytearray(system_area.ljust(16 * SECTOR, b"\0")[:16 * SECTOR])
    out += pvd + term
    out += path_l.ljust(SECTOR, b"\0") + path_m.ljust(SECTOR, b"\0")
    out += bytes(root_dir).ljust(SECTOR, b"\0")
    for name, data, rel in placed:
        out += data.ljust(((len(data) + SECTOR - 1) // SECTOR) * SECTOR, b"\0")
    return bytes(out)


def main():
    ip_path, first_read, out_dir = sys.argv[1:4]
    extra = [a.split("=", 1) for a in sys.argv[4:]]
    os.makedirs(out_dir, exist_ok=True)
    with open(ip_path, "rb") as f:
        ip = f.read()
    if len(ip) != 16 * SECTOR:
        raise SystemExit(f"mkgdi: {ip_path} is {len(ip)} bytes, an IP.BIN is 32768")
    files = [("1ST_READ.BIN", open(first_read, "rb").read())]
    for name, path in extra:
        files.append((name, open(path, "rb").read()))

    # Track 1: a small file system at LBA 0, 300 sectors; track 2: 300 sectors of silence
    # (after the 150-sector gap, at LBA 450); track 3: the program and data at 45000
    t1 = iso([], 0, volume="GE007DC").ljust(300 * SECTOR, b"\0")
    with open(os.path.join(out_dir, "track01.iso"), "wb") as f:
        f.write(t1)
    with open(os.path.join(out_dir, "track02.raw"), "wb") as f:
        f.write(bytes(300 * 2352))
    with open(os.path.join(out_dir, "track03.iso"), "wb") as f:
        f.write(iso(files, HD_START, ip))
    with open(os.path.join(out_dir, "disc.gdi"), "w") as f:
        f.write("3\n1 0 4 2048 track01.iso 0\n2 450 0 2352 track02.raw 0\n"
                "3 45000 4 2048 track03.iso 0\n")
    print(f"mkgdi: {out_dir}/disc.gdi ({', '.join(n for n, _ in files)})")


if __name__ == "__main__":
    main()
