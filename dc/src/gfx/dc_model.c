/*
 * ge007-dreamcast: model files from ROM (obseg C...Z/P...Z/G...Z), made native once.
 *
 * load_object_fill_header (objecthandler_2.c) decompresses a model file, then the game turns
 * its offsets (VMA 0x05000000 + file offset) into pointers, reading everything as native.
 * The file is big-endian N64 data, so it is converted here first, structure by structure:
 *   - the switch table (u32 offsets) and the texture table (a u32 id, then bytes);
 *   - the node tree from the root (Next, Child and every field naming a node): each node
 *     (u16 opcode, five u32 pointers) and its record, by opcode, with the record's own
 *     layout (u16/s16 fields swapped as halves, u32/f32/pointers as words, bytes left);
 *   - vertices (six s16 then four bytes; collision vertices: a pointer at 8);
 *   - display lists, word by word up to G_ENDDL, following G_DL calls inside the file; the
 *     texels they point at in the file stay big-endian (reported to dc_tex.c).
 * Shared structures are converted once (a set of visited file offsets). Nothing past the
 * file's end (its size as loaded) is touched: what follows it in memory belongs to others.
 */
#include "../ultra/dc_ultra.h"
#include "../dc_endian.h"
#include "dc_tex.h"

#define VMA 0x05000000u
#define SEEN_SLOTS 8192
#define MAX_FILE (2 * 1024 * 1024)

enum {
    OP_NULL, OP_HEADER, OP_GROUP, OP_OP03, OP_DL, OP_OP05, OP_OP06, OP_OP07, OP_LOD, OP_BSP, OP_BBOX, OP_OP11,
    OP_GUNFIRE, OP_SHADOW, OP_OP14, OP_INTERLINK, OP_OP16, OP_OP17, OP_SWITCH, OP_OP19, OP_OP20, OP_GROUPSIMPLE,
    OP_DLPRIMARY, OP_HEAD, OP_DLCOLLISION
};

static u8 *sFile;
static u32 sSize; /* the file's size as loaded: nothing past it is touched */
static u32 sSeen[SEEN_SLOTS]; /* file offset + 1 of everything converted (0: empty) */

/* TRUE if this file offset was converted already (kind keeps different structures that
   start at one offset apart); otherwise records it */
static int seen(u32 off, u32 kind) {
    const u32 key = ((off << 4) | kind) + 1;
    u32 h = key * 2654435761u, i;

    for (i = 0; i < SEEN_SLOTS; i++) {
        u32 *slot = &sSeen[(h + i) % SEEN_SLOTS];

        if (*slot == key) {
            return 1;
        }
        if (*slot == 0) {
            *slot = key;
            return 0;
        }
    }
    return 1;
}

static void sw16(u32 off) {
    u16 *p = (u16 *) (sFile + off);

    if (off + 2 > sSize) {
        return;
    }
    *p = dc_bswap16(*p);
}

static void sw32(u32 off) {
    u32 *p = (u32 *) (sFile + off);

    if (off + 4 > sSize) {
        return;
    }
    *p = dc_bswap32(*p);
}

/* A file pointer (already native) as a file offset; FALSE for NULL or out of the file */
static int offset_of(u32 ptr, u32 *off) {
    if (ptr < VMA || ptr - VMA >= sSize) {
        return 0;
    }
    *off = ptr - VMA;
    return 1;
}

static u32 word(u32 off) {
    return off + 4 <= sSize ? *(const u32 *) (sFile + off) : 0;
}

static void words(u32 off, int n) {
    int i;

    for (i = 0; i < n; i++) {
        sw32(off + i * 4);
    }
}

static void vertices(u32 ptr, int n, int collision) {
    u32 off;
    int i;

    if (n <= 0 || !offset_of(ptr, &off) || seen(off, 1)) {
        return;
    }
    for (i = 0; i < n; i++) {
        const u32 v = off + i * 16;

        sw16(v + 0), sw16(v + 2), sw16(v + 4), sw16(v + 6);
        if (collision) {
            sw32(v + 8);          /* LinkedTo */
            sw16(v + 12), sw16(v + 14);
        } else {
            sw16(v + 8), sw16(v + 10); /* s, t; colour or normal bytes stay */
        }
    }
}

static void display_list(u32 ptr, int depth) {
    u32 off;

    if (depth > 8 || !offset_of(ptr, &off) || seen(off, 2)) {
        return;
    }
    for (;;) {
        u32 w0, w1;

        if (off + 8 > sSize) {
            return;
        }
        sw32(off), sw32(off + 4);
        w0 = word(off), w1 = word(off + 4);
        if ((w0 >> 24) == 0xB8) { /* G_ENDDL */
            return;
        }
        if ((w0 >> 24) == 0xFD) { /* G_SETTIMG into the file: its texels stay big-endian */
            u32 t;

            if (offset_of(w1, &t)) {
                dc_tex_note_be(sFile + t, 4096);
            }
        }
        if ((w0 >> 24) == 0x06) { /* G_DL: a call or a branch within the file */
            display_list(w1, depth + 1);
            if ((w0 >> 16) & 0xFF) {
                return; /* a branch does not come back */
            }
        }
        off += 8;
    }
}

static void node(u32 ptr, int depth);

static void record(u32 opcode, u32 d, int depth) {
    switch (opcode) {
        case OP_HEADER:
        case OP_OP20:
            sw16(d + 0), sw16(d + 2), sw32(d + 4), sw16(d + 8), sw16(d + 10), sw16(d + 12), sw16(d + 14);
            node(word(d + 4), depth);
            break;
        case OP_GROUP:
        case OP_OP03:
            words(d, 3);
            sw16(d + 0x0C), sw16(d + 0x0E), sw16(d + 0x10), sw16(d + 0x12);
            sw32(d + 0x14), sw32(d + 0x18);
            node(word(d + 0x14), depth);
            break;
        case OP_DL:
            words(d, 4);
            sw16(d + 0x10);
            vertices(word(d + 0x0C), *(const u16 *) (sFile + d + 0x10), 0);
            display_list(word(d + 0), 0);
            display_list(word(d + 4), 0);
            break;
        case OP_DLPRIMARY:
            words(d, 4);
            vertices(word(d + 4), (s32) word(d), 0);
            display_list(word(d + 8), 0);
            break;
        case OP_DLCOLLISION: {
            const u32 n = 0;

            (void) n;
            words(d, 3);
            sw16(d + 0x0C), sw16(d + 0x0E);
            sw32(d + 0x10), sw32(d + 0x14);
            sw16(d + 0x18), sw16(d + 0x1A);
            sw32(d + 0x1C);
            vertices(word(d + 8), *(const s16 *) (sFile + d + 0x0C), 0);
            vertices(word(d + 0x10), *(const s16 *) (sFile + d + 0x0E), 1);
            {
                u32 pu;
                int i;

                if (offset_of(word(d + 0x14), &pu) && !seen(pu, 3)) {
                    for (i = 0; i < *(const s16 *) (sFile + d + 0x0C); i++) {
                        sw16(pu + i * 2);
                    }
                }
            }
            display_list(word(d + 0), 0);
            display_list(word(d + 4), 0);
            break;
        }
        case OP_OP05:
            words(d, 4);
            sw32(d + 0x1A0), sw32(d + 0x1A4);
            break;
        case OP_OP07:
            words(d, 6);
            sw16(d + 0x1A8), sw16(d + 0x1AA), sw32(d + 0x1AC);
            node(word(d + 0), depth);
            node(word(d + 4), depth);
            break;
        case OP_OP06:
            words(d, 6);
            break;
        case OP_LOD:
            words(d, 3);
            sw16(d + 0x0C), sw16(d + 0x0E);
            node(word(d + 8), depth);
            break;
        case OP_BSP:
            words(d, 8);
            sw16(d + 0x20), sw16(d + 0x22);
            node(word(d + 0x18), depth);
            node(word(d + 0x1C), depth);
            break;
        case OP_BBOX:
            words(d, 7);
            break;
        case OP_OP11:
            words(d, 17);
            sw16(d + 0x44), sw16(d + 0x46), sw32(d + 0x48);
            break;
        case OP_GUNFIRE:
            words(d, 8);
            sw16(d + 0x20), sw16(d + 0x22), sw32(d + 0x24);
            break;
        case OP_SHADOW:
            words(d, 8);
            node(word(d + 0x14), depth);
            break;
        case OP_OP14:
            words(d, 4);
            break;
        case OP_INTERLINK:
            words(d, 7);
            break;
        case OP_OP16:
            words(d, 3);
            sw16(d + 0x0C), sw16(d + 0x0E), sw16(d + 0x10), sw16(d + 0x12);
            sw32(d + 0x14);
            break;
        case OP_OP17:
            words(d, 8);
            node(word(d + 0x14), depth);
            break;
        case OP_SWITCH:
            sw32(d + 0), sw16(d + 4), sw16(d + 6);
            node(word(d + 0), depth);
            break;
        case OP_GROUPSIMPLE:
            words(d, 3);
            sw16(d + 0x0C), sw16(d + 0x0E), sw32(d + 0x10);
            break;
        case OP_HEAD:
            sw16(d + 0);
            break;
        default:
            break;
    }
}

/* A node and everything it leads to (its record, children, next siblings) */
static void node(u32 ptr, int depth) {
    u32 off;

    while (depth < 64 && offset_of(ptr, &off) && !seen(off, 0)) {
        u32 data, opcode;

        sw16(off + 0);
        words(off + 4, 5);
        opcode = *(const u16 *) (sFile + off) & 0xFF;
        if (offset_of(word(off + 4), &data) && !seen(data, 4)) {
            record(opcode, data, depth + 1);
        }
        node(word(off + 0x14), depth + 1); /* Child */
        ptr = word(off + 0x0C);           /* Next */
    }
}

/* Called before the game relocates the file (objecthandler_2.c) */
void dc_swap_model(void *file, s32 numSwitches, s32 numTextures, s32 size) {
    u32 i, root;

    sFile = file;
    sSize = size > 0 && size <= MAX_FILE ? (u32) size : MAX_FILE;
    if (numSwitches < 0 || numTextures < 0 || (u32) numSwitches * 4 + (u32) numTextures * 12 >= sSize) {
        /* tables bigger than the file: the header does not describe it */
        dc_log("dc_swap_model: file %08x size %d: %d switches, %d textures? left as is\n", (unsigned int) file,
               (int) size, (int) numSwitches, (int) numTextures);
        return;
    }
    memset(sSeen, 0, sizeof(sSeen));
    for (i = 0; i < (u32) numSwitches; i++) {
        sw32(i * 4);
    }
    for (i = 0; i < (u32) numTextures; i++) {
        sw32(numSwitches * 4 + i * 12); /* TextureID; the rest are bytes */
    }
    root = numSwitches * 4 + numTextures * 12;
    seen(root, 0); /* the root node sits right after the tables */
    sw16(root + 0);
    words(root + 4, 5);
    {
        u32 data;
        const u32 opcode = *(const u16 *) (sFile + root) & 0xFF;

        if (offset_of(word(root + 4), &data) && !seen(data, 4)) {
            record(opcode, data, 1);
        }
        node(word(root + 0x14), 1);
        node(word(root + 0x0C), 1);
    }
}
