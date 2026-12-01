#!/usr/bin/env python3
"""Source fixes the decomp needs for GCC, applied to the comment-stripped mirror.

The submodule stays as the decomp has it; each fix here is something IDO tolerated and GCC
does not, or a port change. Every fix checks whether it is already applied, so running this
again (or on a file the mirror rewrote) is safe.

Usage: fixups.py <mirror root>
"""
import os
import re
import sys

FIXES = []


def fix(path):
    def wrap(fn):
        FIXES.append((path, fn))
        return fn
    return wrap


def sub_once(text, old, new, path):
    if new in text:
        return text
    if old not in text:
        raise SystemExit(f"fixups: {path}: text to replace not found:\n{old}")
    return text.replace(old, new, 1)


@fix("src/bondtypes.h")
def bondtypes(text, path):
    # 1. game/chrobjdata.h declares arrays of ItemModelFileRecord/ChrModelFileRecord, which this
    #    header defines further down: IDO accepted arrays of a not-yet-complete type, GCC does not.
    #    Included at the end instead.
    m = re.search(r'#ifndef AIPARSE\s*\n\s*#include "game/chrobjdata.h"\s*\n#endif\n', text)
    if m:
        text = text[:m.start()] + text[m.end():]
        end = text.rstrip().rfind("#endif")
        text = text[:end] + '#ifndef AIPARSE\n#include "game/chrobjdata.h"\n#endif\n' + text[end:]
    # 2. CCTVRecord inherits ObjectRecord's "s16 pad" and adds its own "s32 pad" (the pad it
    #    looks at): GCC rejects the duplicate. The CCTV's own is named lookpad.
    m = re.search(r"(typedef struct CCTVRecord\s*\{\s*inherits ObjectRecord;\s*s32\s+)pad;", text)
    if m:
        text = text[:m.start()] + m.group(1) + "lookpad;" + text[m.end():]
    return text


@fix("src/game/prop.c")
def prop(text, path):
    # setupCctv reads the CCTV's own pad (see bondtypes.h above). TO CHECK against the ROM:
    # a word load (CCTVRecord's s32) and not a halfword one (ObjectRecord's s16).
    start = text.find("void setupCctv(s32 arg0, CCTVRecord *arg1, s32 cmdindex)\n")
    if start < 0:
        raise SystemExit("fixups: src/game/prop.c: setupCctv not found")
    end = text.find("\n}\n", start)
    body = text[start:end].replace("arg1->pad", "arg1->lookpad")
    return text[:start] + body + text[end:]


@fix("include/PR/gbi.h")
def gbi(text, path):
    # Gfx's bitfield views exist only big-endian. The port keeps every Gfx as two native u32
    # words (N64 data is converted word by word when it loads), so a little-endian view is the
    # same fields in reverse order within each word: GCC allocates them from the low bit up.
    # Only the views the game reads (bg.c, lightfixture.c, unk_092E50.c).
    le = """typedef struct {
	unsigned int	len:16;
	unsigned int	par:8;
	int		cmd:8;
	uintptr_t	addr;
} GdmaLE;

typedef struct {
	unsigned int	tl:12;
	unsigned int	sl:12;
	int		cmd:8;
	unsigned int	th:12;
	unsigned int	sh:12;
	unsigned int	tile:3;
	int		pad:5;
} GloadtileLE;

"""
    union = "typedef union {\n\tGwords\t\twords;\n#if !defined(F3D_OLD) && IS_BIG_ENDIAN && !IS_64_BIT\n"
    text = sub_once(text, union, le + union, path)
    tail = "\tGloadtlut\tloadtlut;\n#endif\n\tlong long int\tforce_structure_alignment;\n} Gfx;"
    new_tail = ("\tGloadtlut\tloadtlut;\n#elif !defined(F3D_OLD) && !IS_64_BIT\n"
                "\tGdmaLE\t\tdma;\n\tGloadtileLE\tloadtile;\n#endif\n"
                "\tlong long int\tforce_structure_alignment;\n} Gfx;")
    return sub_once(text, tail, new_tail, path)


@fix("src/game/lightfixture.c")
def lightfixture(text, path):
    # The triangle's vertex indices as bytes of w1 (G_TRI1: flag, v0, v1, v2 from the top
    # byte down), not a byte view of the word, which is reversed little-endian
    for k, shift in ((0, 16), (1, 8), (2, 0)):
        text = text.replace(f"gfx->tri.tri.v[{k}]", f"((gfx->words.w1 >> {shift}) & 0xFF)")
    return text


def array_copy_init(text, path, sources):
    # IDO took "T a[N] = other_array;" (a copy of a global array into a local one): GCC wants
    # the declaration and then a copy
    names = "|".join(sources)
    pat = re.compile(r"(\n[ \t]*)([A-Za-z_][\w \t]*?[\s\*]+)(\w+)\[([^\]]+)\]\s*=\s*(" + names + r")\s*;")
    new, n = pat.subn(r"\1\2\3[\4]; __builtin_memcpy(\3, \5, sizeof(\3));", text)
    if n == 0 and "__builtin_memcpy" not in text:
        raise SystemExit(f"fixups: {path}: no array copy initializer found")
    return new


@fix("src/audi.c")
def audi(text, path):
    return array_copy_init(text, path, ["CUSTOM_FX_PARAMS_N"])


@fix("src/crash.c")
def crash(text, path):
    return array_copy_init(text, path, ["g_StackPtrs1", "g_StackPtrs2", "g_StackPtrs3"])


@fix("src/game/chraction.c")
def chraction(text, path):
    return array_copy_init(text, path, ["metal_ricochet_SFX"])


@fix("src/game/bg.c")
def bg(text, path):
    # specialportalarray: structs with a flexible member, initialized (IDO packed them byte
    # after byte). The game only reads it as bytes (sub_GAME_7F0B37EC), up to the address of
    # g_BgCurrentRoom, the variable the N64 link happened to put after it. Here: the same
    # bytes as a flat array, walked up to its own end.
    m = re.search(r"s_specialportal specialportalarray\[\] = \{(.*?)\n\};", text, re.S)
    if m:
        flat = re.sub(r"[{}\s]", "", m.group(1))
        values = [v for v in flat.split(",") if v]
        rows = ", ".join(values)
        text = text[:m.start()] + "u8 specialportalarray[] = {" + rows + "};" + text[m.end():]
    return sub_once(text, "end = (u8 *)&g_BgCurrentRoom;",
                    "end = (u8 *)specialportalarray + sizeof(specialportalarray);", path)


@fix("src/game/ob.c")
def ob(text, path):
    # Defined with u8 *, declared (ob.h) with char *: one type, the header's
    return sub_once(text, "s32 fileGetIndex(u8 *resname)", "s32 fileGetIndex(char *resname)", path)


def main():
    root = sys.argv[1]
    for path, fn in FIXES:
        full = os.path.join(root, path)
        with open(full, encoding="latin-1") as f:
            text = f.read()
        new = fn(text, path)
        if new != text:
            with open(full, "w", encoding="latin-1") as f:
                f.write(new)
            print(f"fixups: {path}")


if __name__ == "__main__":
    main()
