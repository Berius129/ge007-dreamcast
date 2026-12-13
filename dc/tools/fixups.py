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
    text = array_copy_init(text, path, ["CUSTOM_FX_PARAMS_N"])
    # The audio task runs at once on the audio thread (dc/src/ultra/aspmain.c), the reply sent
    # as the scheduler sends it when a task is done. Through the scheduler it waited for the
    # graphics task, which here is run on the scheduler's thread (up to 25 ms a frame in the
    # mission intros): the audio thread made 20 buffers a second, not 30, and the sound broke
    # up. On the N64 the audio task has the RSP first
    return sub_once(text, "osSendMesg(osScGetCmdQ(&os_scheduler), (OSMesg)&info->task, OS_MESG_NOBLOCK);",
                    "{ extern void dc_audio_run_task(OSTask *); dc_audio_run_task(&info->task.list); "
                    "osSendMesg((OSMesgQueue *) info->task.msgQ, info->task.msg, OS_MESG_BLOCK); }", path)


@fix("src/libultra/audio/synthesizer.c")
def synthesizer(text, path):
    # dc/src/ultra/aica.c's alAudioFrame makes commands for the AICA's channels instead of a
    # command list for the RSP; this one is kept for a build with DC_AUDIO_RSP
    return sub_once(text, "Acmd *alAudioFrame(Acmd *cmdList,", "Acmd *alAudioFrameRsp(Acmd *cmdList,", path)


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


@fix("src/libultra/gu/guint.h")
def guint(text, path):
    # du: a double as its two words, most significant first on the N64; the SH-4 keeps a
    # double's least significant word first (sinf.c and cosf.c's initialisers are swapped to
    # match, below)
    return sub_once(text, "\t\tunsigned int hi;\n\t\tunsigned int lo;\n",
                    "\t\tunsigned int lo; /* dc: low word first */\n\t\tunsigned int hi;\n", path)


def du_words(text, path):
    # every du constant {hi, lo} written {lo, hi}: with the words in the N64's order its
    # coefficients and pi were garbage on the SH-4 (the intro's logos broke, and newlib's sinf
    # and cosf were used instead: they differ in the last bits, enough for a recorded demo's AI
    # to act a frame apart)
    marker = "/* dc: du constants low word first */\n"
    if marker in text:
        return text
    text, n = re.subn(r"\{(0x[0-9a-fA-F]{8}),(\s*)(0x[0-9a-fA-F]{8})\}", r"{\3,\2\1}", text)
    if n == 0:
        raise SystemExit(f"fixups: {path}: no du constants")
    return sub_once(text, '#include "guint.h"\n', '#include "guint.h"\n' + marker, path)


fix("src/libultra/gu/sinf.c")(du_words)
fix("src/libultra/gu/cosf.c")(du_words)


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


def gfx_command_reads(text, path):
    """The bullet hit tests' other reads of display list commands: the command byte through
    `*((s8 *) gdl)` and `*((u8 *) tcmd)` (N64 byte 0, here byte 3) and G_TRI4's vertex
    numbers through `((u16 *) gdl)[k]` (N64 halfword k, here k ^ 1). Missed, no triangle was
    ever found: bullets went through objects, and the background's triangles were missed."""
    mark = "/* dc: N64 command and halfword order */"
    if mark in text:
        return text
    n = text.count("*((s8 *) gdl)") + text.count("(*((u8 *) tcmd))")
    text = text.replace("*((s8 *) gdl)", "((s8 *) gdl)[3]")
    text = text.replace("(*((u8 *) tcmd))", "(((u8 *) tcmd)[3])")
    text, k = re.subn(r"\(\(u16 \*\) gdl\)\[(\d)\]", lambda m: "((u16 *) gdl)[%d]" % (int(m.group(1)) ^ 1), text)
    if n + k == 0:
        raise SystemExit(f"fixups: {path}: no display list command reads found")
    return mark + "\n" + text


@fix("src/game/gunfire.c")
def recoil_bytes(text, path):
    # WeaponStats' recoil timings: s8 b44[4] in a union with s32 RecoilSpeed, which the stats
    # table initialises (0x04080300: b44[0] = 4 on the N64). Here the word is little-endian,
    # so N64 byte k is b44[k ^ 3]; read as written, the gun left its recoil after 3 ticks
    # instead of 12, and fired again a frame early (the demos lost their sync)
    mark = "/* dc: b44 in N64 byte order */"
    if mark in text:
        return text
    text, n = re.subn(r"weapon_stats->b44\[(\d)\]", lambda m: "weapon_stats->b44[%d]" % (int(m.group(1)) ^ 3), text)
    if n == 0:
        raise SystemExit(f"fixups: {path}: no b44 reads found")
    return mark + "\n" + text


@fix("src/game/gunfire.c")
def gun_renderdata(text, path):
    # gunRenderFirstPersonGunModels copies its ModelRenderData template from &D_80035CC0, a lone
    # u32 that on the N64 sits right before gun.c's D_80035CC4[] (the rest of the template:
    # zbufferenabled 1, flags 3). Here the two land apart, so flags read 0 and subdraw emitted
    # no display list: the first-person gun was never drawn. Assemble it from both
    return sub_once(text, "renderdata = *(ModelRenderData *)&D_80035CC0;",
        "{ extern u32 D_80035CC4[]; u32 dc_k; ((u32 *) &renderdata)[0] = D_80035CC0;"
        " for (dc_k = 1; dc_k < sizeof(renderdata) / 4; dc_k++) ((u32 *) &renderdata)[dc_k] = D_80035CC4[dc_k - 1]; }"
        " /* dc: the template's two halves */", path)


@fix("src/game/gunfire.c")
def ammo_icons(text, path):
    # The ammo types' HUD icons (gun.c's ammo_related[].IconImage) are written as segment 2
    # addresses (0x02000C84...: offsets in the global image table), which the game adds the
    # table's copy to. Here the table is compiled in its own section, laid out as on the N64
    # (the same offsets), and globalbank_rdram_offset is 0 (image_bank): the icons read from
    # 0x02000C84 itself, and the bullet between the two ammo counts was never drawn
    mark = "/* dc: segment 2 in the compiled table */"
    if mark in text:
        return text
    text, n = re.subn(r"(\w+) \+= globalbank_rdram_offset;",
                      r"\1 += (u32) __start_dc_globalimages - 0x02000000; " + mark, text)
    if n != 3:
        raise SystemExit(f"fixups: {path}: expected 3 icon offsets, found {n}")
    return "extern unsigned char __start_dc_globalimages[]; " + mark + "\n" + text


@fix("src/game/bg.c")
def bg_bytes(text, path):
    text = text.replace("(*((u8 *) gdl))", "(((u8 *) gdl)[0])")
    text = gfx_command_reads(text, path)
    return gfx_byte_reads(text, path, [r"\(\(u8 \*\) gdl\)\[(\d)\]",
                                       r"\(\(u8 \*\)\(\(Gfx\*\)point\)\)\[(\d)\]"])


@fix("src/game/propobj.c")
def propobj_bytes(text, path):
    # bgTestHitOnObj: a bullet against an object's triangles, as bg.c's against a room's
    text = text.replace("(*((u8 *) gdl))", "(((u8 *) gdl)[0])")
    text = gfx_command_reads(text, path)
    return gfx_byte_reads(text, path, [r"\(\(u8 \*\) gdl\)\[(\d)\]"])


@fix("src/game/vtxstore.c")
def vtxstore_counts(text, path):
    # vtxstore_allocate takes a pool's entry count as halfword 1 of its s32: on the N64 the
    # low half (the count); here the high half, 0. With no entries to search, every request
    # for a deformed object's vertices failed, and an object already deformed was removed
    # (propobj.c sets RUNTIMEBITFLAG_REMOVE when the store has no room). Runway's first demo
    # lost an object to that at block 362, one explosion damaged an object fewer, and the
    # demo fell out of sync at block 365
    mark = "/* dc: the counts' low halves */"
    if mark in text:
        return text
    text, n = re.subn(r"\(\(s16 \*\)&(dword_CODE_bss_8007A0D[4C])\)\[1\]", r"((s16) \1)", text)
    if n != 2:
        raise SystemExit(f"fixups: {path}: {n} pool count reads (2 expected)")
    return mark + "\n" + text


@fix("src/game/propobj.c")
def glass_door_distance(text, path):
    # A windowed door's opaque distance: the game reads the word at 0xC4 (CullDist, soundType
    # and fadeTime60 together) as one s32. On the N64 that is CullDist << 16 | soundType << 8 |
    # fadeTime60 (600 for Facility's glass doors); read natively here it came out huge, so the
    # glass was never opaque and its portal never closed (rooms seen through it, guards
    # marked as seen: Facility's third demo lost a clone and its sync)
    return sub_once(text, "*((s32 *) (((u8 *) pad36C) + 0xC4))",
                    "((s32) (((u32) (u16) pad36C->CullDist << 16) | ((u32) (u8) pad36C->soundType << 8)"
                    " | (u32) (u8) pad36C->fadeTime60)) /* dc: the N64's word */", path)


@fix("src/game/lightfixture.c")
def lightfixture_bytes(text, path):
    # extract_vertex_indices_from_triangle also reads the packed triangle commands by
    # halfwords: N64 halfword k is at k ^ 1 here (read as written, a shot light took other
    # vertices, other edge lengths and another number of glass shards: Bunker's second demo,
    # block 617)
    mark = "/* dc: N64 halfword order */"
    if mark not in text:
        text, n = re.subn(r"\(\(u16\*\)gfx\)\[(\d)\]", lambda m: "((u16*)gfx)[%d]" % (int(m.group(1)) ^ 1), text)
        if n == 0:
            raise SystemExit(f"fixups: {path}: no display list halfword reads found")
        text = mark + "\n" + text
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


@fix("src/game/ramromreplay.c")
def demo_pick(text, path):
    # The attract mode's demo, chosen by the port (dc_main.c: a fixed one with DC_DEMO)
    return sub_once(text, "replay_recorded_ramrom_at_address(ramrom_table[randomGetNext() % i].fdata);",
                    "{ extern s32 dc_demo_pick(s32); "
                    "replay_recorded_ramrom_at_address(ramrom_table[dc_demo_pick(i)].fdata); } /* dc */", path)


@fix("src/game/ramromreplay.c")
def demo_sync_log(text, path):
    # A demo checks the random seed's low byte at every block and fades out on a mismatch:
    # one log line says where (the port drew a different number of random numbers than the
    # N64 during the block before)
    text = sub_once(text, "    g_ramromPlayBackFlag = 1;\n",
                    "    g_ramromPlayBackFlag = 1;\n"
                    "    { extern s32 dc_demo_blocks; extern void dc_log(const char *, ...); dc_demo_blocks = 0; "
                    "dc_log(\"demo: stage %d\\n\", (int) ptr_active_demofile->stagenum); } /* dc */\n", path)
    old = """    if (ramrom_blkbuf_2->randseed != (u8)g_randomSeed)
    {
        ramromFadeToTitle();"""
    new = """    if (ramrom_blkbuf_2->randseed != (u8)g_randomSeed)
    {
        { extern s32 dc_demo_blocks; extern void dc_log(const char *, ...); /* dc */
          if (bondviewGetCameraMode() != CAMERAMODE_FADE_TO_TITLE)
              dc_log("demo: out of sync at block %d (seed %02x, recorded %02x)\\n", (int) dc_demo_blocks,
                     (unsigned int) (u8) g_randomSeed, (unsigned int) ramrom_blkbuf_2->randseed); }
        ramromFadeToTitle();"""
    text = sub_once(text, old, new, path)
    return sub_once(text, "    temp_t2 = ramrom_blkbuf_2->count;\n",
                    "    temp_t2 = ramrom_blkbuf_2->count;\n"
                    "    { extern s32 dc_demo_blocks; dc_demo_blocks++; } /* dc */\n", path)


@fix("src/game/ramromreplay.c")
def demo_header_size(text, path):
    # The recorded input follows the header as the N64 laid it out: its u64 fields align the
    # structure to 8 (232 bytes); GCC aligns them to 4 here (228), which read every block 4
    # bytes early (a seed that never matched: the demo faded out at once)
    n64 = "((sizeof(struct ramromfilestructure) + 7) & ~7) /* dc: the N64's size (u64 aligned to 8) */"
    text = text.replace("address_demo_loaded += sizeof(struct ramromfilestructure);",
                        "address_demo_loaded += " + n64 + ";")
    return text.replace("address_demo_loaded += sizeof(ramromfilestructure);", "address_demo_loaded += " + n64 + ";")


@fix("src/game/chrprop.c")
def prop_room_ids(text, path):
    # chrpropsRenderPass's room list had 4 ids where chraiGetPropRoomIds copies up to 7 and
    # the -1 after them (every other caller has 8): on the N64 its unused neighbours took the
    # rest; here the saved registers and return address did (a crash drawing a level's props)
    return sub_once(text, "    s32 sp48[PROPRECORD_STAN_ROOM_LEN];\n", "    s32 sp48[8]; /* dc: was PROPRECORD_STAN_ROOM_LEN */\n",
                    path)


# Undefined behaviour the N64 build got away with (IDO's stack layout, reads past arrays), found
# by the GoldenEye PC port (github.com/jkdansereau/goldeneye-pc-port, MIT; its decision ids in
# brackets) and applied here where it is not about 64-bit pointers. Each: (file, regex, replacement,
# expected matches); a replacement carries "dc:" so it is applied once.
UB_FIXES = [
    # [pointbuf] the intro swirl writes 12 floats into a 10-float local
    ("src/game/bondview2.c", r"    f32 pointbuf\[10\];[ \t]*\n", "    f32 pointbuf[12]; /* dc: 12 written (PC port) */\n", 1),
    # [D97] a lethal hit's negative damage type indexes g_DamageTypes below 0: clamp as EU/JP do
    ("src/game/bondview2.c", r"#if defined\(VERSION_EU\) \|\| defined\(VERSION_JP\)(\n\s+if \(g_CurrentPlayer->damagetype < 0\))",
     r"#if defined(VERSION_EU) || defined(VERSION_JP) || defined(TARGET_DC) /* dc: D97 */\1", 1),
    # [D177] MoveBond's locus record was a 2-word placeholder: stan writes a whole record into it
    ("src/game/bondview2.c", r"        struct move_bond_temp_struct curLocus;[ \t]*\n",
     "        struct StandTileLocusCallbackRecord curLocus; /* dc: D177 */\n", 1),
    # [D957] an out parameter read uninitialised when the tick left it unset
    ("src/game/bondview2.c", r"(\n)(    bondviewFrozenCameraTick\(buttons, oldbuttons, &property_pos, &property_pos2, &property_offset, &room_pointer_tile, &stan_walk_start\);)",
     r"\1    room_pointer_tile = (struct StandTile *) 0; /* dc: D957 */\n\2", 1),
    # [D157] a scratch float 32 bytes below stackpad2 (an IDO register-allocation trick)
    ("src/game/gunfire.c", r"    u8 stackpad2\[4\];[ \t]*\n", "    u8 stackpad2[4];\n    f32 dc_kf7_flashscale; /* dc: D157 */\n", 1),
    ("src/game/gunfire.c", r"\(\(f32 \*\) stackpad2\)\[-8\]", "dc_kf7_flashscale /* dc: D157-use */", 2),
    # [D50] read before it is set; the value is multiplied by 0 but GCC may fold the read
    ("src/game/front.c", r"    struct legal_screen_text \*legal_text_ptr;[ \t]*\n",
     "    struct legal_screen_text *legal_text_ptr = legalpage_text_array; /* dc: D50 */\n", 1),
    # [D295] "Secret Agent\n" into 4 bytes, "Mission 9.iv\n" into 18
    ("src/game/front.c", r"        char difficultytext\[4\];[ \t]*\n", "        char difficultytext[32]; /* dc: D295a */\n", 1),
    ("src/game/front.c", r"        char missiontext\[18\];[ \t]*\n", "        char missiontext[32]; /* dc: D295b */\n", 1),
    # [D89] a NULL start tile (a pad whose stan name did not resolve): the N64 read near address 0
    # as ~0; here that is the boot ROM
    ("src/game/stan.c", r"(    s32 hasLink;\n\n)(    start_x \*= level_scale;\n)",
     r"\1    if (*tileStack == NULL) /* dc: D89 */\n    {\n        return TRUE;\n    }\n\n\2", 1),
    # [D129] a bogus text slot indexes the 45 language banks wildly
    ("src/game/language.c", r"(\n)(\s*u32 \* textbank_ptr = g_LangBanks\[slotID >> 10\];)",
     r"\1    if ((u32) slotID >= (45u << 10)) { return NULL; } /* dc: D129 */\n\2", 1),
    # [D545] bgFindRoomsAlongSegment writes up to 0x14 rooms into one s32
    ("src/game/gun.c", r"    s32 sp54;[ \t]*\n(    s32 sp50;)", r"    s32 sp54[0x14]; /* dc: D545 */\n\1", 1),
    # [D549] bullet_path_from_screen_center writes a coord3d into one s32
    ("src/game/gun.c", r"    s32 sp94;[ \t]*\n", "    struct coord3d sp94; /* dc: D549 */\n", 3),
    # [D6] a non-void function without its return
    ("src/game/mp_music.c", r"(u16 sub_GAME_7F0C0BF0\(void\)\s*\{\s*)get_mTrack2Vol\(\);", r"\1return get_mTrack2Vol(); /* dc: D6 */", 1),
    # [D252] a fifth vertex written into a 4-vertex allocation
    ("src/game/explosion.c", r"    vertices\[4\] = spA0;[ \t]*\n", "    /* dc: D252: vertices[4] = spA0; (4 allocated) */\n", 1),
    # [rank] "Rank: 1st" into 4 bytes
    ("src/game/mpmenu.c", r"    char rankbuffer\[4\];[ \t]*\n", "    char rankbuffer[64]; /* dc: PC port */\n", 1),
    # [D490] the bbox filter writes up to 6 into rem[4]
    ("src/game/chrprop.c", r"    s32 rem\[4\];[ \t]*\n", "    s32 rem[8]; /* dc: D490 */\n", 1),
    # [D219] a 4-byte template read as a whole 16-byte Vtx
    ("src/game/glass2.c", r"    vtx = \*\(\(Vtx \*\) \(&D_80040980\)\);[ \t]*\n",
     "    memset(&vtx, 0, sizeof(vtx)); /* dc: D219 (was a Vtx read of a u32) */\n", 1),
]


def _ub_fixes(path):
    def apply(text, _path):
        for f, pat, rep, n in UB_FIXES:
            if f != path:
                continue
            mark = re.search(r"dc: \S+", rep)
            if (mark and mark.group(0) in text) or (not mark and "\\" not in rep and rep in text):
                continue  # applied by an earlier run (the mirror keeps its edits)
            new, k = re.subn(pat, rep, text)
            if k != n:
                raise SystemExit(f"fixups: {path}: {pat!r}: {k} matches, {n} expected")
            text = new
        return text
    return apply


for _f in dict.fromkeys(f for f, _, _, _ in UB_FIXES):
    fix(_f)(_ub_fixes(_f))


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
    # sub_GAME_7F0B1DDC's tile stack has 39 slots but the walk checks its limit (41) only after
    # appending a whole tile's neighbours, so it can reach 40 + pointCount (a 4-bit field): up to
    # 55. On the N64 IDO's frame had room past it; here they overwrote the callbacks and the
    # return address saved next to it (a tile called as code, or a return into the arena)
    text = text.replace("    StandTile *tileStack[41]; /* dc: was 39 */\n", "    StandTile *tileStack[39];\n")
    return sub_once(text, "    StandTile *tileStack[39];\n", "    StandTile *tileStack[64]; /* dc: was 39 */\n", path)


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


ENUM_RE = re.compile(r"\benum\s*(\w*)\s*\{([^{}]*)\}\s*(\w*)\s*;")
# Values that only fit an unsigned or a 64-bit enum: a -1 member would make GCC take long long
ENUM_PAST_INT_MAX = re.compile(r"0x[89A-Fa-f][0-9A-Fa-f]{7}\b|<<\s*31\b")


def signed_enums_all(text, path):
    # The same for every named enum of the game: one with no negative member gets
    # <NAME>_DC_SIGNED = -1, so GCC types it int as IDO did. Unsigned, a loop counting levels
    # down, "for (stageid = SP_LEVEL_EGYPT; stageid >= SP_LEVEL_DAM; stageid--)" (file2.c, the
    # folder select screen), never ended. Values and sizes stay the same. Enums with constants
    # past INT_MAX (flags) are left as they are: see signed_enums() for HEADS.
    def add(m):
        name, body = m.group(1) or m.group(3), m.group(2)
        if not name or re.search(r"=\s*-", body) or ENUM_PAST_INT_MAX.search(body):
            return m.group(0)
        stripped = body.rstrip()
        sep = "" if stripped.endswith(",") else ","
        member = f"{sep}\n    {name}_DC_SIGNED = -1 /* dc: signed, as IDO's */\n"
        return m.group(0).replace(body, stripped + member, 1)

    return ENUM_RE.sub(add, text)


for _enum_path in ("src/bondconstants.h", "src/bondaicommands.h", "src/memp.h", "src/snd.h",
                   "src/joy.c", "src/rmon.c", "src/game/bg.c", "src/game/cheat.h",
                   "src/game/chraidata.c", "src/game/indy_commands.h", "src/game/mpmenu.h",
                   "src/game/ob.h", "src/game/options.h", "src/game/spectrum.h",
                   "src/game/textrelated.h"):
    fix(_enum_path)(signed_enums_all)


@fix("src/game/front.c")
def folder_hit_box(text, path):
    # The folder screen's hit test gives projectRectCornersTo2D &xmin and &ymin as coord2d
    # pairs: it reads xmax and ymax from the next word on IDO's stack. GCC lays the locals out
    # its own way, the box came out wrong and no folder could be picked. Real pairs here
    return sub_once(text,
                    "            modelGetXYExtents(walletinst[foldernum], &xmax, &xmin, &ymax, &ymin);\n"
                    "            projectRectCornersTo2D(&folderpositions_camspace[foldernum], &xmin, &ymin, "
                    "&folderbbox.right, &folderbbox.left);\n",
                    "            { struct coord2d xr, yr; /* dc: (xmin, xmax), (ymin, ymax) as IDO's stack had them */\n"
                    "            modelGetXYExtents(walletinst[foldernum], &xr.f[1], &xr.f[0], &yr.f[1], &yr.f[0]);\n"
                    "            projectRectCornersTo2D(&folderpositions_camspace[foldernum], &xr, &yr, "
                    "(struct coord2d *) &folderbbox.right, (struct coord2d *) &folderbbox.left); }\n",
                    path)


@fix("src/game/front.c")
def menu_constructor_returns(text, path):
    # constructor_menu07_missionsel and constructor_menu0D_missioncomplete end without
    # "return DL;": with IDO the caller got frontDrawCursor's result, still in v0. With GCC
    # that is undefined (the display list pointer the menu loop goes on with)
    for name in ("constructor_menu07_missionsel", "constructor_menu0D_missioncomplete"):
        start = text.find("\nGfx *" + name + "(Gfx *DL)\n")
        end = text.find("\n}\n", start)
        if start < 0 or end < 0:
            raise SystemExit(f"fixups: {path}: {name} not found")
        body = text[start:end]
        if body.rstrip().endswith("return DL; /* dc */"):
            continue
        if not body.rstrip().endswith("DL = frontDrawCursor(DL);"):
            raise SystemExit(f"fixups: {path}: {name} does not end as expected")
        text = text[:end] + "\n    return DL; /* dc */" + text[end:]
    return text


@fix("src/game/front.c")
def briefing_native(text, path):
    # A stage's briefing file (Ubrief*Z) is all u16: four briefing pages' text ids, then the
    # objectives' text ids and the difficulty each starts at. Loaded as in the N64's memory,
    # each read swapped: objective texts came out empty, and an objective from Secret Agent
    # on (1, read as 256) was dropped
    old = ("    ptrbriefingdata = _fileNameLoadToAddr(mission_folder_setup_entries[briefingpage].briefing_name_ptr, "
           "FILELOADMETHOD_DEFAULT, (u8 *) temp_s0, argg);\n")
    new = old + ("    { extern void dc_swap_halves(void *, int); /* dc */\n"
                 "      dc_swap_halves(ptrbriefingdata, sizeof(struct BriefingData) / 2); }\n")
    return sub_once(text, old, new, path)


@fix("src/game/bondview2.c")
def player_tick_matrix(text, path):
    # playerTick multiplies Bond's body matrix into "f32 mtx[15]" (a 4x4 matrix is 16): when his
    # body is on screen (a mission's intro, started from the menus; the demos skip it) m[3][3],
    # 1.0f, went one word past it. Harmless in IDO's frame; in GCC's it was playerTick's return
    # address, and the game jumped to 0x3F800000 (Flycast's dynarec stopped, its interpreter
    # rebooted)
    return sub_once(text, "    f32 mtx[15];\n", "    f32 mtx[16]; /* dc: 4x4 */\n", path)


@fix("src/game/gunfire.c")
def ammo_redirect_return(text, path):
    # The same: the ammo counter's wrapper returned its callee's display list in v0 only
    return sub_once(text,
                    "{\n    microcode_generation_ammo_related(gdl, tconfig, x, y, arg4, arg5, arg6, arg7, "
                    "0xff, 0xff, 0xff, 0xff);\n}",
                    "{\n    return microcode_generation_ammo_related(gdl, tconfig, x, y, arg4, arg5, arg6, arg7, "
                    "0xff, 0xff, 0xff, 0xff); /* dc */\n}",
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


@fix("src/libultra/audio/cseq.c")
def cseq_header(text, path):
    # A compact MIDI sequence's header (its 16 track offsets and its division, s32 each) is
    # read in place from the file as loaded from ROM: big-endian
    mark = "/* dc: the header big-endian */"
    if mark in text:
        return text
    text = sub_once(text, "tmpOff = seq->base->trackOffset[i];",
                    "tmpOff = __builtin_bswap32(seq->base->trackOffset[i]);", path)
    text, n = re.subn(r"seq->base->division", "(s32) __builtin_bswap32(seq->base->division)", text)
    if n != 3:
        raise SystemExit(f"fixups: {path}: {n} division reads (3 expected)")
    return mark + "\n" + text


@fix("src/game/bg.c")
def bg_room_replay(text, path):
    # dc_gfx.c records a room's display lists once and replays them (room_call): a tag (a
    # G_NOOP of its own) before each says which room's list follows, and the room's loading,
    # unloading and darkened vertices (lightfixture.c) drop its recordings
    for which, field in ((0, "ptr_expanded_mapping_info"), (1, "ptr_secondary_expanded_mapping_info")):
        call = f"            gSPDisplayList(gdl++, OS_K0_TO_PHYSICAL(g_BgRoomInfo[room_index].{field}));\n"
        tag = (f"            gdl->words.w0 = 0xC0DC0000; gdl->words.w1 = (u32) room_index * 2 + {which}; gdl++; "
               "/* dc: the room's tag (dc_gfx.c) */\n")
        text = sub_once(text, call, tag + call, path)
    for fn, var in (("void bgLoadRoomModelData(s32 roomID)\n{\n", "roomID"),
                    ("void delete_room_data(s32 roomID)\n{\n", "roomID")):
        i = text.find(fn)
        if i < 0:
            raise SystemExit(f"fixups: {path}: {fn.splitlines()[0]} not found")
        # after the declarations: the first blank line of the body
        j = text.find("\n\n", i + len(fn)) + 1
        hook = f"    {{ extern void dc_gfx_room_forget(s32); dc_gfx_room_forget({var}); }} /* dc */\n"
        if hook not in text[i:j + len(hook) + 1]:
            text = text[:j] + hook + text[j:]
    return text


@fix("src/game/lightfixture.c")
def lightfixture_room_replay(text, path):
    # A darkened vertex: the room's recordings (dc_gfx.c) are dropped
    line = "    vertex->v.cn[0] >>= 2;\n"
    return sub_once(text, line,
                    "    { extern void dc_gfx_room_forget(s32); dc_gfx_room_forget(room_index); } /* dc */\n" + line,
                    path)


# The graphics task is started as soon as the game sends it. The N64's scheduler takes new
# tasks from its command queue only at a retrace: with the RSP and RDP beside the CPU, the
# wait cost nothing. Here the display list is interpreted on the CPU (dc_gfx.c), and a frame
# whose game logic and display list together passed two retraces sent its task after the
# second one and waited idle for the third: 20 fps, a quarter to a third of the CPU unused.
# DC_TASK_MSG asks the scheduler's thread to take the task at once (its retrace handler's
# middle part: no frame count, pad poll or retrace message)
DC_TASK_MSG = "670"


@fix("src/sched.c")
def sched_task_now(text, path):
    text = sub_once(text, "void __scMain(void *arg);\n",
                    "void __scMain(void *arg);\nstatic void dc_sc_task_now(OSSched *sc);\n", path)
    text = sub_once(text, "            case RDP_DONE_MSG:\n                __scHandleRDP(sc);\n                break;\n",
                    "            case RDP_DONE_MSG:\n                __scHandleRDP(sc);\n                break;\n\n"
                    f"            case {DC_TASK_MSG}: /* dc */\n                dc_sc_task_now(sc);\n"
                    "                break;\n", path)
    return sub_once(text, "void __scHandleRetrace(OSSched *sc) {",
                    "static void dc_sc_task_now(OSSched *sc) { /* dc */\n"
                    "    OSScTask *t = 0, *sp = 0, *dp = 0;\n"
                    "    s32 state;\n"
                    "    while (osRecvMesg(&sc->cmdQ, (OSMesg *) &t, OS_MESG_NOBLOCK) != -1) {\n"
                    "        __scAppendList(sc, t);\n"
                    "    }\n"
                    "    if (sc->doAudio && sc->curRSPTask) {\n"
                    "        return;\n"
                    "    }\n"
                    "    state = ((sc->curRSPTask == 0) << 1) | (sc->curRDPTask == 0);\n"
                    "    if (__scSchedule(sc, &sp, &dp, state) != state) {\n"
                    "        __scExec(sc, sp, dp);\n"
                    "    }\n"
                    "}\n\n"
                    "void __scHandleRetrace(OSSched *sc) {", path)


@fix("src/game/rsp.c")
def rsp_task_now(text, path):
    line = "    osSendMesg(sched_cmdQ, (OSMesg)sctask, OS_MESG_BLOCK);\n"
    return sub_once(text, line, line + f"    osSendMesg(&os_scheduler.interruptQ, (OSMesg) {DC_TASK_MSG}, OS_MESG_NOBLOCK); /* dc */\n",
                    path)


# A frame lasts two retraces at least (30 fps): the game's own limit is one (60 fps), and its
# frame rate went from 60 to 30 and back with what was in view, the motion uneven. Its logic
# steps by the retraces counted (updateFrameCounters), always two now. DC_FRAME_TICKS=1 in the
# game's flags puts the N64's limit back. The test is against half a retrace less than the
# frames' length, as the game's own (a frame started a little late still counts as two)
@fix("src/boss.c")
def boss_frame_limit(text, path):
    old = "                    if (mainTickElapsed < MAIN_LOOP_TICK_INTERVAL)\n"
    return sub_once(text, old,
                    "#ifndef DC_FRAME_TICKS\n#define DC_FRAME_TICKS 2\n#endif\n"
                    "                    if (mainTickElapsed < (DC_FRAME_TICKS == 1 ? MAIN_LOOP_TICK_INTERVAL : "
                    "DC_FRAME_TICKS * CYCLES_PER_FRAME - INTERVAL_INTER_MATH)) /* dc */\n", path)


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
