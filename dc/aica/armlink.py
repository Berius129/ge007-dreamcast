#!/usr/bin/env python3
"""Links one ARM ELF object (dc/aica/arm.c, compiled by clang) into a flat binary loaded at 0
in sound RAM: .vectors first, then the code, the read-only data, the data and the zeroed data
(sound RAM is cleared before the binary is loaded). Only the relocations clang leaves in such an
object are handled: absolute words and branches.

Usage: armlink.py <in.o> <out.bin>
"""
import struct
import sys

R_ARM_ABS32, R_ARM_REL32, R_ARM_CALL, R_ARM_JUMP24, R_ARM_V4BX, R_ARM_NONE = 2, 3, 28, 29, 40, 0
R_ARM_PC24 = 1

obj = open(sys.argv[1], "rb").read()
if obj[:4] != b"\x7fELF" or obj[4] != 1 or obj[5] != 1:
    sys.exit("armlink: not a 32-bit little-endian ELF")
(e_shoff,) = struct.unpack_from("<I", obj, 0x20)
e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", obj, 0x2E)

secs = []
for i in range(e_shnum):
    name, typ, flags, addr, off, size, link, info, align, entsize = struct.unpack_from(
        "<IIIIIIIIII", obj, e_shoff + i * e_shentsize)
    secs.append(dict(name=name, type=typ, flags=flags, off=off, size=size, link=link, info=info,
                     align=max(align, 1), entsize=entsize))
shstr = secs[e_shstrndx]
for s in secs:
    end = obj.index(b"\0", shstr["off"] + s["name"])
    s["name"] = obj[shstr["off"] + s["name"]:end].decode()

SHF_ALLOC, SHT_NOBITS, SHT_REL, SHT_RELA, SHT_SYMTAB = 2, 8, 9, 4, 2


def rank(s):
    n = s["name"]
    if n == ".vectors":
        return 0
    if n.startswith(".text"):
        return 1
    if n.startswith(".rodata"):
        return 2
    if s["type"] == SHT_NOBITS:
        return 4
    return 3


# the unwinding tables (.ARM.exidx) are not wanted
alloc = [i for i, s in enumerate(secs)
         if s["flags"] & SHF_ALLOC and s["size"] > 0 and not s["name"].startswith(".ARM.")]
alloc.sort(key=lambda i: (rank(secs[i]), i))
if not alloc or secs[alloc[0]]["name"] != ".vectors":
    sys.exit("armlink: no .vectors section")
addr = 0
for i in alloc:
    s = secs[i]
    addr = (addr + s["align"] - 1) // s["align"] * s["align"]
    s["addr"] = addr
    addr += s["size"]
total = addr
image = bytearray(total)
for i in alloc:
    s = secs[i]
    if s["type"] != SHT_NOBITS:
        image[s["addr"]:s["addr"] + s["size"]] = obj[s["off"]:s["off"] + s["size"]]

symtab = next(s for s in secs if s["type"] == SHT_SYMTAB)
strtab = secs[symtab["link"]]
syms = []
for k in range(symtab["size"] // 16):
    name, value, size, info, other, shndx = struct.unpack_from("<IIIBBH", obj, symtab["off"] + k * 16)
    end = obj.index(b"\0", strtab["off"] + name)
    nm = obj[strtab["off"] + name:end].decode()
    if shndx == 0 and nm:
        sys.exit(f"armlink: undefined symbol {nm}")
    if 0 < shndx < len(secs) and "addr" in secs[shndx]:
        syms.append(secs[shndx]["addr"] + value)
    else:
        syms.append(value)

for rs in secs:
    if rs["type"] == SHT_RELA:
        sys.exit("armlink: RELA relocations are not handled")
    if rs["type"] != SHT_REL or "addr" not in secs[rs["info"]]:
        continue
    target = secs[rs["info"]]
    for k in range(rs["size"] // 8):
        r_off, r_info = struct.unpack_from("<II", obj, rs["off"] + k * 8)
        typ, symi = r_info & 0xFF, r_info >> 8
        place = target["addr"] + r_off
        (word,) = struct.unpack_from("<I", image, place)
        S = syms[symi]
        if typ == R_ARM_ABS32:
            word = (word + S) & 0xFFFFFFFF
        elif typ == R_ARM_REL32:
            word = (word + S - place) & 0xFFFFFFFF
        elif typ in (R_ARM_CALL, R_ARM_JUMP24, R_ARM_PC24):
            imm = word & 0xFFFFFF
            if imm & 0x800000:
                imm -= 1 << 24
            dest = S + (imm << 2) - place
            if dest & 3 or not -(1 << 25) <= dest < (1 << 25):
                sys.exit(f"armlink: branch out of range at {place:#x}")
            word = (word & 0xFF000000) | ((dest >> 2) & 0xFFFFFF)
        elif typ in (R_ARM_V4BX, R_ARM_NONE):
            continue
        else:
            sys.exit(f"armlink: relocation type {typ} at {place:#x}")
        struct.pack_into("<I", image, place, word)

# the zeroed data is not stored: sound RAM is cleared before loading
stored = max((secs[i]["addr"] + secs[i]["size"] for i in alloc if secs[i]["type"] != SHT_NOBITS), default=0)
if total > 0xF000 - 0x1000:
    sys.exit(f"armlink: {total} bytes: into the stack")
open(sys.argv[2], "wb").write(bytes(image[:stored]))
print(f"armlink: {stored} bytes stored, {total} in all")
