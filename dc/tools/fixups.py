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


@fix("src/tlb_manage.c")
def tlb_manage(text, path):
    # The game's memory ends where the N64 kept its TLB-mapped code pages (below the boot
    # stack). Here: the end of the port's arena (dc/src/dc_main.c), which _bssSegmentEnd starts.
    old = ("g_tlbmanageTlbAllocatedBlock = (u8(*)[TLB_BLOCK_SIZE]) (((u32)&sp_boot & ~(PAGE_SIZE - 1)) "
           "- (MAPPING_TABLE_COUNT * PAGE_SIZE));")
    new = ("{ extern u8 *const dc_game_arena_end; "
           "g_tlbmanageTlbAllocatedBlock = (u8(*)[TLB_BLOCK_SIZE]) dc_game_arena_end; }")
    return sub_once(text, old, new, path)


@fix("src/libultra/libc/xldtob.c")
def xldtob(text, path):
    # A double's 16-bit halves, most significant first (_D0 holds the sign and exponent):
    # big-endian indices on the N64, reversed on the little-endian SH-4
    for k, le in ((0, 3), (1, 2), (2, 1), (3, 0)):
        text = re.sub(rf"#define _D{k} {k}\b", f"#define _D{k} {le}", text)
    return text


@fix("src/libultrare/libc/xprintf.c")
def xprintf(text, path):
    # LDSIGN: the sign is in the double's most significant half, the last one little-endian
    return sub_once(text, "#define LDSIGN(x) (((unsigned short *)&(x))[0] & 0x8000)",
                    "#define LDSIGN(x) (((unsigned short *)&(x))[3] & 0x8000)", path)


@fix("src/libultra/libc/xstdio.h")
def xstdio(text, path):
    # _Printf is declared with u8 * and defined (libultrare/libc/xprintf.c) with char *: one
    # type, the definition's (callers passing u8 * only differ in signedness)
    return sub_once(text, "int _Printf(outfun prout, u8 *arg, const u8 *fmt, va_list args);",
                    "int _Printf(outfun prout, char *arg, const char *fmt, va_list args);", path)


@fix("src/str.c")
def str_c(text, path):
    # The game's own C library (strcpy, strncpy, strcat, strcmp, strncmp, toupper, isdigit,
    # isalpha, isspace, strtol: standard behaviour) would replace newlib's for KallistiOS too:
    # KOS would run game code (instrumented with DC_TRACE, which broke thread creation), and
    # strtol clashed in the link. newlib's serve the game.
    if "#ifndef TARGET_DC /* newlib's C library */" in text:
        return text
    first = text.find("char *strcpy(")
    if first < 0:
        raise SystemExit("fixups: src/str.c: strcpy not found")
    return text[:first] + "#ifndef TARGET_DC /* newlib's C library */\n" + text[first:] + "\n#endif\n"


@fix("src/music.c")
def music(text, path):
    # The sequence table comes from ROM big-endian: native after each of its two reads
    # (dc/src/dc_endian.c). The sound banks are converted by alBnkfNew (dc/src/ultra/audio.c).
    text = sub_once(text, "romCopy(g_musicDataTable, (void *)tblSegmentRomStartAddress, size);",
                    "romCopy(g_musicDataTable, (void *)tblSegmentRomStartAddress, size); "
                    "{ extern void dc_swap_seq_bank(void *, int); dc_swap_seq_bank(g_musicDataTable, 0); }",
                    path)
    return sub_once(text,
                    "romCopy(g_musicDataTable, (void *)tblSegmentRomStartAddress, ALIGN16_a(tblSegmentSize));",
                    "romCopy(g_musicDataTable, (void *)tblSegmentRomStartAddress, ALIGN16_a(tblSegmentSize)); "
                    "{ extern void dc_swap_seq_bank(void *, int); dc_swap_seq_bank(g_musicDataTable, 1); }",
                    path)


def gfx_byte_reads(text, path, patterns):
    """The game reads display list commands byte by byte (N64 order: byte 0 = the command).
    A Gfx here is two native u32 words, so N64 byte k is at k ^ 3 on the little-endian SH-4.
    patterns: regexes with one group, the constant index."""
    if "/* dc: N64 byte order */" in text:
        return text
    n = 0
    for pat in patterns:
        text, k = re.subn(pat, lambda m: m.group(0)[:m.start(1) - m.start(0)] + str(int(m.group(1)) ^ 3)
                          + m.group(0)[m.end(1) - m.start(0):], text)
        n += k
    if n == 0:
        raise SystemExit(f"fixups: {path}: no display list byte reads found")
    return "/* dc: N64 byte order */\n" + text


@fix("src/game/image.c")
def image(text, path):
    # texLoadFromDisplayList: the command (byte 0) and the 0xABCD mark (bytes 4, 5)
    return gfx_byte_reads(text, path, [r"\bbytes\[(\d)\]"])


@fix("src/game/bg.c")
def bg_bytes(text, path):
    text = text.replace("(*((u8 *) gdl))", "(((u8 *) gdl)[0])")
    return gfx_byte_reads(text, path, [r"\(\(u8 \*\) gdl\)\[(\d)\]",
                                       r"\(\(u8 \*\)\(\(Gfx\*\)point\)\)\[(\d)\]"])


@fix("src/game/lightfixture.c")
def lightfixture_bytes(text, path):
    return gfx_byte_reads(text, path, [r"\(\(u8\*\)gfx\)\[(\d)\]"])


@fix("src/game/image_bank.c")
def image_bank(text, path):
    # The global image table (assets/oddtextures.c: display lists and image entries) is a
    # segment on the N64: copied from ROM, its symbols are offsets in segment 2, and the game
    # adds the copy's address (globalbank_rdram_offset). Here it is compiled in C, already
    # native, and its symbols are addresses: no copy, both bases 0 (segment 2 at 0 too, which
    # leaves the absolute addresses as they are for the display list interpreter).
    old = """    pGlobalimagetable = mempAllocBytesInBank(size + 0x1000, MEMPOOL_STAGE);
    pGlobalimagetable = ((u32)pGlobalimagetable + 0xFFFU) & 0xFFFFF000;

    romCopy(pGlobalimagetable, &_GlobalimagetableSegmentRomStart, size);

    globalbank_rdram_offset = (u32)pGlobalimagetable + 0xFE000000;"""
    new = """    pGlobalimagetable = 0; /* dc: the compiled table, used in place */
    globalbank_rdram_offset = 0;
    {
        /* dc: as fresh as the N64's copy from ROM: the last reset's loads replaced its
           texture numbers with the addresses of the loaded textures */
        extern void dc_globalimages_restore(void);

        dc_globalimages_restore();
    }"""
    earlier = """    pGlobalimagetable = 0; /* dc: the compiled table, used in place */
    globalbank_rdram_offset = 0;
"""
    if new not in text and earlier in text:
        return text.replace(earlier, new + "\n", 1) # a mirror fixed by an earlier version
    return sub_once(text, old, new, path)


@fix("assets/oddtextures.c")
def oddtextures_section(text, path):
    # The global image table (display lists and image entries) in a section of its own, so
    # that dc/src/dc_segments.c can keep a pristine copy of it and restore it at each texReset
    attr = '__attribute__((section("dc_globalimages"))) '
    if attr in text:
        return text
    new, n = re.subn(r"^([A-Za-z][^\n=;]*?)(\s*=\s*\{)", lambda m: m.group(1) + " " + attr.strip() + m.group(2),
                     text, flags=re.M)
    if n == 0:
        raise SystemExit(f"fixups: {path}: no definitions found")
    return new


@fix("src/game/image.c")
def image_texpool(text, path):
    # The game takes &ptr_texture_alloc_start as a whole struct texpool (start, end,
    # leftpos, rightpos): on the N64 the variables declared after it were those fields.
    # Here the symbol names real storage for the four (the others are not used by name):
    # dc/ld/dc_syms.ld sets ptr_texture_alloc_start to dc_texpool_storage.
    return sub_once(text, "struct texpool *ptr_texture_alloc_start;\n",
                    "struct texpool dc_texpool_storage __attribute__((aligned(8))); /* dc */\n", path)


@fix("src/game/bg.c")
def bg_stan_swap(text, path):
    # The stand file is big-endian: made native once loaded (dc/src/dc_level.c)
    line = "    gptr_stan = (s32) _fileNameLoadToBank(levelinfotable[levelentry_index].bg_stan_filename, 2, 0, 4);\n"
    return sub_once(text, line,
                    line + "    { extern void dc_swap_stan(void *, s32); extern s32 dc_ob_loaded_size(char *); "
                    "dc_swap_stan((void *) gptr_stan, "
                    "dc_ob_loaded_size((char *) levelinfotable[levelentry_index].bg_stan_filename)); } /* dc */\n",
                    path)


@fix("src/game/bg.c")
def bg_dir_swap(text, path):
    # The background file's header (16 words read first) and directory are big-endian:
    # made native as loaded (dc/src/dc_level.c)
    first = ("    obLoadBGFileBytesAtOffset(levelinfotable[levelentry_index].bg_seg_filename, (u8 *) ptr_bg_data, 0, 0x40);\n")
    text = sub_once(text, first, first + "    { extern void dc_swap_bg_header(void *); dc_swap_bg_header((void *) ptr_bg_data); } /* dc */\n",
                    path)
    whole = ("    obLoadBGFileBytesAtOffset(levelinfotable[levelentry_index].bg_seg_filename, (u8 *) ptr_bg_data, 0, size);\n")
    return sub_once(text, whole, whole + "    { extern void dc_swap_bg_dir(void *, s32); dc_swap_bg_dir((void *) ptr_bg_data, size); } /* dc */\n",
                    path)


@fix("src/game/bg.c")
def bg_room_swap(text, path):
    # A room's vertices and display lists are big-endian: made native once decompressed
    # (dc/src/dc_level.c), before the game reads them
    vtx = "    result = bgDecompress(dst + (len - alignedsize), dst);\n"
    text = sub_once(text, vtx, vtx + "    { extern void dc_swap_bg_vtx(void *, s32); dc_swap_bg_vtx(dst, result); } /* dc */\n", path)
    gdl = "    expanded_size = bgDecompress(scratch, dst);\n"
    mark = "dc_swap_bg_gdl(dst, expanded_size);"
    if mark not in text:
        if text.count(gdl) != 2:
            raise SystemExit(f"fixups: {path}: expected two room display list loads")
        text = text.replace(gdl, gdl + "    { extern void dc_swap_bg_gdl(void *, s32); " + mark + " } /* dc */\n")
    return text


@fix("src/game/prop.c")
def setup_swap(text, path):
    # The stage setup file is big-endian: made native once loaded (dc/src/dc_setup.c)
    line = ("        g_ptrStageSetupFile = _fileNameLoadToBank(strResource, FILELOADMETHOD_DEFAULT, 256,"
            " MEMPOOL_STAGE);\n")
    return sub_once(text, line,
                    line + "        { extern void dc_swap_setup(void *, s32); extern s32 dc_ob_loaded_size(char *); "
                    "dc_swap_setup(g_ptrStageSetupFile, dc_ob_loaded_size(strResource)); } /* dc */\n", path)


@fix("src/game/cleanup_objects.c")
def setup_type_byte_cleanup(text, path):
    # An object record's type is its byte 3 (the header word is not one scalar: a u16 and two
    # bytes, converted as such); the game also read it as the word's low byte
    return text.replace("(u8)obj[0]", "((u8 *) &obj[0])[3]")


@fix("src/game/loadobjectmodel.c")
def setup_type_byte_reuse(text, path):
    return text.replace("(u8)cmd[0]", "((u8 *) &cmd[0])[3]")


@fix("src/game/propobj.c")
def key_id(text, path):
    # KeyRecord's keyID is the top byte of its key flags word (converted as a word)
    return text.replace("if (ID == key->keyID)", "if (ID == (s8) (key->keyflags >> 24)) /* dc */")


@fix("src/game/ramromreplay.c")
def demo_header_swap(text, path):
    # A demo's header is big-endian: made native once copied from ROM (dc/src/dc_setup.c)
    if "dc_swap_demo_header" in text:
        return text
    new, n = re.subn(r"(\n(\s*)ptr_active_demofile = romCopyAligned\(&ramrom_data_target, [^;]*;\n)",
                     lambda m: m.group(1) + m.group(2) + "{ extern void dc_swap_demo_header(void *); "
                     "dc_swap_demo_header(ptr_active_demofile); } /* dc */\n", text)
    if n != 2:
        raise SystemExit(f"fixups: {path}: expected two demo header copies, found {n}")
    return new


@fix("src/game/stan.c")
def stan_point_count(text, path):
    # A tile's point count is the top nibble of its tail half on the N64 (MIPS bit fields
    # start at the top); GCC here puts the first bit field at the bottom
    text = text.replace("tail.hdrTail.pointCount", "tail.half >> 12")
    # stanTileDistanceRelated clears 16 words of the one record (4 words) it is given: on the N64 the callers' padding after it took the rest (IDO's frame layout);
    # here it was the saved return address, zeroed, and the return went to address 0 (a reset)
    old = "        if (i>15) break;\n"
    if old in text:
        if text.count(old) != 1:
            raise SystemExit(f"fixups: {path}: expected one record-clearing loop")
        text = text.replace(old, "        if (i>3) break; /* dc: one record */\n")
    return text


@fix("src/game/initpathtablelinks.c")
def initpathtablelinks(text, path):
    # The waypoint group loop walks the groups through "validationGroupCursors[-3]", outside
    # a one-element local array: a trick that matches IDO's stack layout (it lands in another
    # local's slot, the cursor). GCC turns the out-of-bounds accesses into a trap (abort, as
    # soon as a level with waypoint groups loads). The cursor is validationGroup itself,
    # which starts at groups: it walks them.
    text = sub_once(text, "validationGroupCursors[-3] = groups;",
                    "/* dc: validationGroupCursors[-3] = groups; (IDO stack layout trick) */", path)
    return sub_once(text,
                    "                    validationGroupCursors[-3]++;\n"
                    "                    validationGroup = validationGroupCursors[-3];\n"
                    "                }\n"
                    "                while (validationGroupCursors[-3]->neighbours != NULL);\n",
                    "                    validationGroup++; /* dc: was validationGroupCursors[-3] */\n"
                    "                }\n"
                    "                while (validationGroup->neighbours != NULL);\n", path)


# g_Textures (struct image_entry, bitfields: hitSound:4 hitTexture:4 dataoffset:24, then
# four 4-bit flags) is compiled in C, so GCC lays the bitfields out from the low bit up. The
# game also reads entries as raw memory in N64 layout: the word & 0xFFFFFF for dataoffset,
# byte 0 & 0xF for hitTexture. Those reads go through the fields instead.
@fix("src/game/image.c")
def image_textures(text, path):
    text = sub_once(text, "thisoffset = *((s32*)&g_Textures[g_TexNumToLoad]) & 0xFFFFFF;",
                    "thisoffset = g_Textures[g_TexNumToLoad].dataoffset; /* dc */", path)
    return sub_once(text,
                    "nextoffset = (*((s32 *) (&g_Textures[g_TexNumToLoad + 1]))) & ((unsigned long) 0xFFFFFF);",
                    "nextoffset = g_Textures[g_TexNumToLoad + 1].dataoffset; /* dc */", path)


@fix("src/game/chrprop.c")
def chrprop_textures(text, path):
    text = sub_once(text, "((u8 *) (&g_Textures[bghit.texturenum]))[0] & 0xf",
                    "g_Textures[bghit.texturenum].hitTexture", path)
    text = text.replace("(0xf & ((u8 *) g_Textures)[besttexture * 8])", "g_Textures[besttexture].hitTexture")
    return text.replace("(((u8 *) g_Textures)[besttexture * 8] & 0xf)", "g_Textures[besttexture].hitTexture")


@fix("src/game/propobj.c")
def propobj_textures(text, path):
    return sub_once(text, "((u8 *)&g_Textures[texturenum])[0] & 0x0f", "g_Textures[texturenum].hitTexture", path)


@fix("src/game/objecthandler.c")
def objecthandler(text, path):
    # g_ModelHitEntries starts a ModelHitEntry[600] pool (0x14 bytes each) that the decomp
    # declares as a 12-byte array followed by 30 placeholder variables up to
    # g_ModelHitEntriesPenultimate (entry 598): on the N64 the linker kept them in a row.
    # GCC places them apart, and initModelHitEntryFreeList wrote 600 entries' links over
    # whatever followed (gfxFrameMsgQ: the main loop never woke). One real table here;
    # g_ModelHitEntriesPenultimate is entry 598 (dc/ld/dc_syms.ld).
    start = text.find("char g_ModelHitEntries[0xC];\n")
    end_marker = "char g_ModelHitEntriesPenultimate[0x28];\n"
    end = text.find(end_marker)
    if start < 0 or end < 0:
        if "/* dc: ModelHitEntry[600] */" in text:
            return text
        raise SystemExit("fixups: src/game/objecthandler.c: hit entry block not found")
    return (text[:start] + "/* dc: ModelHitEntry[600] */\n"
            "char g_ModelHitEntries[600 * 0x14] __attribute__((aligned(8)));\n"
            + text[end + len(end_marker):])


@fix("src/game/image.c")
def image_scratch(text, path):
    # texInflateZlib decompresses a texture level (up to 4096 texels, width * height < 4097)
    # into scratch2[0x800], with the Huffman tables in scratch[0x2100]; texInflateNonZlib
    # decodes up to 4 channels of 4096 texels into scratch[0x2000]. On the N64 IDO's frame
    # layout let the overflows go unnoticed; here they ran past the top of the main thread's
    # stack into KallistiOS's thread structures (kernel panic). Room for the maximum here.
    text = sub_once(text, "    u8 scratch2[0x800];\n    u8 scratch[0x2100];\n",
                    "    u8 scratch2[0x1000 + 0x40]; /* dc: was 0x800 */\n"
                    "    u8 scratch[0x2D00]; /* dc: was 0x2100 */\n", path)
    return sub_once(text, "    u8 scratch[0x2000];\n",
                    "    u8 scratch[0x4000 + 0x40]; /* dc: was 0x2000 */\n", path)


# zlib's Huffman tables (zlib_huft_build) need up to 1440 entries of 8 bytes (0x2D00) for a
# dynamic block. The game's buffers are 0x2100 bytes, or in music.c a single entry: on the
# N64, IDO's frame layout left the excess somewhere harmless; here it ran past the main
# thread's stack (caught by the stack guards). Each buffer gets the maximum, plus margin.
HUFT_ROOM = "0x2D00 + 0x100"


@fix("src/game/ob.c")
def ob_huft(text, path):
    text = sub_once(text, "    u8  buffer[0x2100];\n", f"    u8  buffer[{HUFT_ROOM}]; /* dc: was 0x2100 */\n", path)
    return sub_once(text, "    u8 buffer[8448];\n", f"    u8 buffer[{HUFT_ROOM}]; /* dc: was 8448 */\n", path)


@fix("src/game/bg.c")
def bg_huft(text, path):
    return sub_once(text, "    u8 buffer[0x2100];\n", f"    u8 buffer[{HUFT_ROOM}]; /* dc: was 0x2100 */\n", path)


@fix("src/music.c")
def music_huft(text, path):
    if "/* dc: was one entry */" in text:
        return text
    n = text.count("    struct huft hlist;\n")
    if n == 0:
        raise SystemExit("fixups: src/music.c: hlist not found")
    return text.replace("    struct huft hlist;\n", "    struct huft hlist[1440 + 32]; /* dc: was one entry */\n")


@fix("src/game/rle.c")
def rle(text, path):
    # The RLE images come from ROM big-endian: their width and height (two u16 at the start)
    # were read as native u16, swapped on the SH-4, so w * h exploded and rle_expand_8bit
    # filled ~2 MB with 0xFF past the game's memory (KOS's semaphores and stacks included).
    # Read in the data's byte order instead.
    if "/* dc: big-endian header */" in text:
        return text
    n = text.count("*(u16 *)&src[0]") + text.count("*(u16 *)&src[2]")
    if n == 0:
        raise SystemExit("fixups: src/game/rle.c: header reads not found")
    text = text.replace("*(u16 *)&src[0]", "(u16) ((src[0] << 8) | src[1])")
    text = text.replace("*(u16 *)&src[2]", "(u16) ((src[2] << 8) | src[3])")
    return "/* dc: big-endian header */\n" + text


@fix("src/game/initanitable.c")
def initanitable(text, path):
    # The animation table comes from ROM big-endian: its headers made native right after the
    # copy, before expand_ani_table_entries relocates their offsets (dc/src/dc_endian.c)
    return sub_once(text,
                    "romCopy(ptr_animation_table, &_animation_dataSegmentRomStart, animsDataSegmentSize);",
                    "romCopy(ptr_animation_table, &_animation_dataSegmentRomStart, animsDataSegmentSize); "
                    "{ extern void dc_swap_anim_table(void *); dc_swap_anim_table(ptr_animation_table); }",
                    path)


@fix("src/game/model.c")
def model_anim_descriptors(text, path):
    # Animation bit descriptors stay big-endian (6-byte records, see dc_endian.c): their two
    # u16 are read in that order; bitCount is a byte and reads as it is
    if "dc_be16" in text:
        return text
    n = text.count("desc->bitOffset") + text.count("desc->valueOffset")
    if n == 0:
        raise SystemExit("fixups: src/game/model.c: descriptor reads not found")
    text = text.replace("desc->bitOffset", "dc_be16(&desc->bitOffset)")
    text = text.replace("desc->valueOffset", "dc_be16(&desc->valueOffset)")
    return "extern unsigned short dc_be16(const void *);\n" + text


@fix("src/game/objecthandler_2.c")
def objecthandler_2(text, path):
    # Model files come from ROM big-endian: made native (dc/src/gfx/dc_model.c) before the
    # game computes its tables and turns the offsets into pointers
    return sub_once(text, "    objheader->Switches = (struct ModelNode **)filedata;",
                    "    { extern void dc_swap_model(void *, s32, s32, s32); extern s32 dc_ob_loaded_size(char *); "
                    "dc_swap_model(filedata, objheader->numSwitches, objheader->numtextures, "
                    "dc_ob_loaded_size((char *) name)); }\n"
                    "    objheader->Switches = (struct ModelNode **)filedata;", path)


@fix("src/game/image.c")
def image_swapped_rows(text, path):
    # texSwapAltRowBytes pre-swaps odd rows for TMEM: the PowerVR conversion undoes it for
    # the regions reported here (dc/src/gfx/dc_tex.c); an upper bound of the region's size
    return sub_once(text, "\tu32 *row = (u32 *)dst;\n\ts32 tmp;\n",
                    "\tu32 *row = (u32 *)dst;\n\ts32 tmp;\n"
                    "\t{ extern void dc_tex_note_swapped(const void *, u32); "
                    "dc_tex_note_swapped(dst, (u32) (((width + 15) & ~15) * height * 4)); }\n", path)


@fix("src/game/tex.c")
def tex_bytes(text, path):
    # texLoadFromGdl (rewrites model and room display lists, expanding their texture
    # references) dispatches on each command's byte 0 in N64 order: byte 3 of the native word
    text = text.replace("switch (*(u8 *)in)", "switch (((u8 *)in)[0])")
    return gfx_byte_reads(text, path, [r"\(\(u8 \*\)in\)\[(\d)\]"])


@fix("src/game/textrelated.c")
def textrelated_fonts(text, path):
    # The two fonts come from ROM big-endian: the kerning table (13 * 13 s32) and the 94
    # glyph records (six s32/pointer words each) made native right after each copy, before
    # their pixel data offsets become pointers; the pixel data (bytes) stays as it is
    for name in ("ptrFontBankGothic", "ptrFontZurichBold"):
        seg = "fontbankgothic" if name == "ptrFontBankGothic" else "fontzurichbold"
        old = f"romCopy({name}, (void *) &_{seg}SegmentRomStart, len);"
        text = sub_once(text, old,
                        old + f" {{ extern void dc_swap_words(void *, int); dc_swap_words({name}, 13 * 13 + 94 * 6); }}",
                        path)
    return text


@fix("src/game/language.c")
def language_offsets(text, path):
    # The text banks come from ROM as they are: a table of big-endian u32 offsets, then the
    # strings (bytes). The offset is made native where it is read
    return sub_once(text, "u32 textslot_offset = textbank_ptr[slotID & 0x03FF];",
                    "u32 textslot_offset = __builtin_bswap32(textbank_ptr[slotID & 0x03FF]);", path)


@fix("src/game/image.c")
def image_forget(text, path):
    # The pool's free space is about to hold a new texture: what dc_tex.c noted or converted
    # there (from textures the pool held before) is stale
    return sub_once(text, "            if (iszlib) {",
                    "            { extern void dc_tex_forget(const void *, u32); "
                    "dc_tex_forget(pool->leftpos, (u32) ((u8 *) pool->rightpos - pool->leftpos)); }\n"
                    "            if (iszlib) {", path)


@fix("src/game/blood_animation.c")
def blood_end(text, path):
    # die_blood_image_end marks where the blood animation's data ends, by its address: IDO
    # put it in .data right after the images; GCC puts a variable set to zero in .bss
    return sub_once(text, "u8 die_blood_image_end = 0;",
                    "u8 die_blood_image_end __attribute__((section(\".data\"))) = 0;", path)


@fix("src/game/ob.c")
def ob_loaded_size(text, path):
    # The size of a file as loaded (decompressed), for the model converter (dc_model.c): it
    # must not touch anything past the file's end
    if "dc_ob_loaded_size" in text:
        return text
    return text + """
s32 dc_ob_loaded_size(char *name)
{
    return resource_lookup_data_array[fileGetIndex(name)].poolRemaining;
}
"""


@fix("src/bondconstants.h")
def signed_enums(text, path):
    # IDO's enums are signed ints; GCC makes an enum unsigned when it has no negative values
    # (or holds constants past INT_MAX), and then checks like "body < 0" (the end of the intro's
    # cast table, -1) or "head >= 0" never hold the way the game expects. Same values, as ints:
    # HEADS' 0xFFFFFFFF / 0xFFFFFF9F are -1 / -97, and BODIES gets a negative member at its end
    text = sub_once(text, "HEAD_FIXED        = 0xFFFFFFFF,", "HEAD_FIXED        = -1,", path)
    text = sub_once(text, "HEAD_RANDOM       = 0xFFFFFF9F", "HEAD_RANDOM       = -97", path)
    return sub_once(text, "        BODIES_MAX\n    } BODIES;",
                    "        BODIES_MAX,\n        BODY_DC_SIGNED = -1 /* makes the enum signed, as IDO's */\n    } BODIES;",
                    path)


def report_hangs(text, path):
    # The game stops itself on bad data with an empty endless loop (a read past a file's end,
    # a zlib or texture format error). Here such a loop would starve every other thread, so
    # it reports where it is and then sleeps (dc/src/dc_main.c)
    decl = "void dc_hang(const char *, int);\n"
    new, n = re.subn(r"while\s*\(\s*(?:1|TRUE)\s*\)\s*\{\s*\}\s*;?",
                     'dc_hang("' + path + '", __LINE__);', text)
    if n == 0:
        return text
    return decl + new


for _hang_path in ("src/game/ob.c", "src/game/zlib.c", "src/game/image.c"):
    fix(_hang_path)(report_hangs)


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
