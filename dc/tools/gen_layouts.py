#!/usr/bin/env python3
"""Byte layouts of the game's structures, as GCC lays them out for the SH-4, for converting
big-endian data from ROM structure by structure (dc/src/dc_setup.c).

A probe declaring one variable of each structure is compiled as the game is (IDO's
preprocessor, then GCC with the game's flags) plus -g; its DWARF gives every scalar's offset
and size. Each structure becomes a string with one character per byte: '8' starts an 8-byte
scalar, '4' a 4-byte one, '2' a 2-byte one, '1' a byte, '.' continues the scalar before it, '?' is padding
(nothing to convert). Bit fields and unions whose members disagree on a byte's size are
reported: they need a decision by hand.

Usage: gen_layouts.py <out.c> <C name of the table> <struct>...
"""
import os
import re
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
MIRROR = os.path.join(ROOT, "build", "src-nolc")
TOOLS = os.path.join(ROOT, "toolchain", "dc", "sh-elf", "bin")
IDO = os.path.join(ROOT, "ge007", "tools", "ido5.3_recomp", "cc")
DEFS = ["-DVERSION_US", "-DLANG_US", "-DREFRESH_NTSC", "-DLEFTOVERDEBUG", "-DLEFTOVERSPECTRUM", "-DBUGFIX_R0",
        "-DTARGET_DC", "-D__BYTE_ORDER__=1234", "-D__ORDER_LITTLE_ENDIAN__=1234", "-D__ORDER_BIG_ENDIAN__=4321",
        "-Dsprintf=dc_game_sprintf"]
INC = ["-I", os.path.join(ROOT, "dc", "include"), "-I", ".", "-I", "include", "-I", "include/PR", "-I", "src",
       "-I", "src/game", "-I", "src/inflate", "-I", "src/libultra"]
FLAGS = ["-ml", "-m4-single", "-O1", "-g", "-gdwarf-4", "-std=gnu89", "-funsigned-char", "-fpermissive",
         "-fms-extensions", "-fno-strict-aliasing", "-w", "-fno-toplevel-reorder", "-fno-common"]


EXTRA_INCLUDES = ["game/ramromreplay.h"]


def compile_probe(structs, work):
    os.makedirs(work, exist_ok=True)
    src = os.path.join(MIRROR, "src", "dc_layout_probe.c")
    with open(src, "w") as f:
        f.write("#include <ultra64.h>\n#include \"bondtypes.h\"\n")
        for h in EXTRA_INCLUDES:
            f.write(f"#include \"{h}\"\n")
        for i, s in enumerate(structs):
            f.write(f"{s} dc_layout_probe_{i};\n")
    try:
        pre = subprocess.run([IDO, "-E", "-Xcpluscomm", "-woff", "609,649,709,712,807,838,763"] + DEFS + INC
                             + ["src/dc_layout_probe.c"], cwd=MIRROR, capture_output=True, text=True,
                             encoding="latin-1")
    finally:
        os.remove(src)
    if pre.returncode != 0:
        sys.exit("gen_layouts: preprocessing failed:\n" + pre.stderr)
    text = re.sub(r"(?m)^[ \t]*#[ \t]*pragma[ \t]+(end)?region.*$", "", pre.stdout)
    text = re.sub(r"(?m)^[ \t]+(# [0-9]+ \")", r"\1", text)
    text = re.sub(r"(?m)^#pragma pack\(0\)", "#pragma pack()", text)
    i_path = os.path.join(work, "probe.i")
    o_path = os.path.join(work, "probe.o")
    with open(i_path, "w", encoding="latin-1") as f:
        f.write(text)
    cc = subprocess.run([os.path.join(TOOLS, "sh-elf-gcc")] + FLAGS + ["-c", i_path, "-o", o_path],
                        capture_output=True, text=True)
    if cc.returncode != 0:
        sys.exit("gen_layouts: probe failed to compile:\n" + cc.stderr[-3000:])
    return subprocess.run([os.path.join(TOOLS, "sh-elf-readelf"), "--debug-dump=info", o_path],
                          capture_output=True, text=True).stdout


def parse_dies(dump):
    """{offset: {'tag', 'attrs', 'children'}} from readelf's DWARF dump"""
    dies, stack = {}, []
    cur = None
    for line in dump.splitlines():
        m = re.match(r"\s*<(\d+)><([0-9a-f]+)>: Abbrev Number: (\d+)(?: \((\w+)\))?", line)
        if m:
            depth, off, num, tag = int(m.group(1)), int(m.group(2), 16), int(m.group(3)), m.group(4)
            while len(stack) > depth:
                stack.pop()
            if num == 0:
                cur = None
                continue
            cur = {"tag": tag, "attrs": {}, "children": []}
            dies[off] = cur
            if stack:
                stack[-1]["children"].append(off)
            stack.append(cur)
            continue
        m = re.match(r"\s*<[0-9a-f]+>\s+(DW_AT_\w+)\s*:\s*(.*)$", line)
        if m and cur is not None:
            cur["attrs"][m.group(1)] = m.group(2).strip()
    return dies


def ref(v):
    m = re.search(r"<0x([0-9a-f]+)>", v)
    return int(m.group(1), 16) if m else None


def num(v):
    m = re.match(r"(-?\d+)", v)
    return int(m.group(1)) if m else int(v.split()[-1], 0)


def strip(dies, off):
    while True:
        d = dies[off]
        if d["tag"] in ("DW_TAG_typedef", "DW_TAG_const_type", "DW_TAG_volatile_type"):
            off = ref(d["attrs"]["DW_AT_type"])
            continue
        return off


class Layout:
    def __init__(self, size):
        self.cells = ["?"] * size
        self.notes = []

    def put(self, at, size, what):
        for k in range(size):
            c = str(size) if k == 0 else "."
            old = self.cells[at + k]
            if old != "?" and old != c:
                self.notes.append(f"{what}: byte {at + k} is both '{old}' and '{c}'")
                if old in "421" and c == ".":
                    continue
            self.cells[at + k] = c


def flatten(dies, off, at, lay, path):
    off = strip(dies, off)
    d = dies[off]
    tag = d["tag"]
    if tag in ("DW_TAG_base_type", "DW_TAG_pointer_type", "DW_TAG_enumeration_type", "DW_TAG_subroutine_type"):
        size = num(d["attrs"].get("DW_AT_byte_size", "4"))
        lay.put(at, size, path)
        return
    if tag == "DW_TAG_array_type":
        elem = ref(d["attrs"]["DW_AT_type"])
        dims = []
        for c in d["children"]:
            ca = dies[c]["attrs"]
            if "DW_AT_upper_bound" in ca:
                dims.append(num(ca["DW_AT_upper_bound"]) + 1)
            elif "DW_AT_count" in ca:
                dims.append(num(ca["DW_AT_count"]))
            else:
                dims.append(0)  # flexible: nothing laid out here
        count = 1
        for n in dims:
            count *= n
        esize = type_size(dies, elem)
        for i in range(count):
            flatten(dies, elem, at + i * esize, lay, f"{path}[{i}]")
        return
    if tag == "DW_TAG_union_type":
        # the first member decides (the decomp lists the one in use first, e.g. rgba_u8's
        # bytes before its word); a member laid out differently is reported
        members = [c for c in d["children"] if dies[c]["tag"] == "DW_TAG_member"]
        if not members:
            return
        first = Layout(len(lay.cells))
        flatten(dies, ref(dies[members[0]]["attrs"]["DW_AT_type"]), at, first, path)
        for c in members[1:]:
            other = Layout(len(lay.cells))
            flatten(dies, ref(dies[c]["attrs"]["DW_AT_type"]), at, other, path)
            span = range(at, at + type_size(dies, off))
            if any(other.cells[k] != first.cells[k] and other.cells[k] != "?" and first.cells[k] != "?" for k in span):
                lay.notes.append(f"{path}: union members laid out differently, the first one used")
        for k in range(at, at + type_size(dies, off)):
            if first.cells[k] != "?":
                lay.cells[k] = first.cells[k]
        lay.notes.extend(first.notes)
        return
    if tag == "DW_TAG_structure_type":
        for c in d["children"]:
            m = dies[c]
            if m["tag"] != "DW_TAG_member":
                continue
            a = m["attrs"]
            name = a.get("DW_AT_name", "?").split()[-1]
            loc = num(a.get("DW_AT_data_member_location", "0"))
            if "DW_AT_bit_size" in a or "DW_AT_data_bit_offset" in a:
                lay.notes.append(f"{path}.{name}: bit field")
                size = type_size(dies, ref(a["DW_AT_type"]))
                bit_off = num(a.get("DW_AT_data_bit_offset", "0"))
                unit = (bit_off // (8 * size)) * size
                lay.put(loc + unit if "DW_AT_data_member_location" in a else unit, size, f"{path}.{name}")
                continue
            flatten(dies, ref(a["DW_AT_type"]), at + loc, lay, f"{path}.{name}")
        return
    lay.notes.append(f"{path}: unhandled {tag}")


def type_size(dies, off):
    off = strip(dies, off)
    d = dies[off]
    if "DW_AT_byte_size" in d["attrs"]:
        return num(d["attrs"]["DW_AT_byte_size"])
    if d["tag"] == "DW_TAG_array_type":
        n = 1
        for c in d["children"]:
            ca = dies[c]["attrs"]
            if "DW_AT_upper_bound" in ca:
                n *= num(ca["DW_AT_upper_bound"]) + 1
            elif "DW_AT_count" in ca:
                n *= num(ca["DW_AT_count"])
        return n * type_size(dies, ref(d["attrs"]["DW_AT_type"]))
    if d["tag"] == "DW_TAG_pointer_type":
        return 4
    raise SystemExit(f"gen_layouts: no size for {d}")


def layouts(structs, work):
    dies = parse_dies(compile_probe(structs, work))
    vars_ = {}
    for off, d in dies.items():
        if d["tag"] == "DW_TAG_variable":
            m = re.search(r"dc_layout_probe_(\d+)", d["attrs"].get("DW_AT_name", ""))
            if m:
                vars_[int(m.group(1))] = ref(d["attrs"]["DW_AT_type"])
    out = {}
    for i, s in enumerate(structs):
        t = vars_[i]
        lay = Layout(type_size(dies, t))
        flatten(dies, t, 0, lay, s.replace("struct ", ""))
        out[s] = lay
    return out


def main():
    out_c, table = sys.argv[1], sys.argv[2]
    structs = sys.argv[3:]
    lays = layouts(structs, os.path.join(ROOT, "build", "dc", "layout_probe"))
    with open(out_c, "w") as f:
        f.write("/* Generated by dc/tools/gen_layouts.py: one character per byte ('4', '2', '1' start a\n"
                "   scalar of that size, '.' continues it, '?' is padding) */\n")
        f.write(f"const char *const {table}[] = {{\n")
        for s in structs:
            f.write(f"    \"{''.join(lays[s].cells)}\", /* {s} */\n")
        f.write("};\n")
    for s in structs:
        for n in dict.fromkeys(lays[s].notes):
            print(f"gen_layouts: {n}")


if __name__ == "__main__":
    main()
