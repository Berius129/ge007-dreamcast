/*
 * ge007-dreamcast: N64 data (big-endian) made native, one function per data type, called
 * where the game loads it (calls inserted by dc/tools/fixups.py). See dc/PORTING.md.
 */
#include "ultra/dc_ultra.h"
#include "dc_endian.h"

/* src/music.h's table of sequences: a count, then {address, uncompressed_len, len} each.
   entries: 0 for the 16-byte header the game reads first (only the count is used),
   1 for the whole table. */
typedef struct {
    u8 *address;
    u16 uncompressed_len;
    u16 len;
} DcSeqData;

typedef struct {
    u16 seqCount;
    u16 unk;
    DcSeqData seqArray[1];
} DcSeqBankFile;

void dc_swap_seq_bank(void *p, int entries) {
    DcSeqBankFile *f = p;
    u32 i;

    f->seqCount = dc_bswap16(f->seqCount);
    f->unk = dc_bswap16(f->unk);
    if (!entries) {
        return;
    }
    for (i = 0; i < f->seqCount; i++) {
        f->seqArray[i].address = (u8 *) dc_bswap32((u32) f->seqArray[i].address);
        f->seqArray[i].uncompressed_len = dc_bswap16(f->seqArray[i].uncompressed_len);
        f->seqArray[i].len = dc_bswap16(f->seqArray[i].len);
    }
}

/* The animation table (copied from ROM, big-endian): each header made native before the
   game relocates its offsets (initanitable.c). A header (struct ModelAnimation) starts with
   s32 address, u16 frames, u8, u8, u32 descriptors, u16, u16, u32 bitstream; the bytes stay
   where they are. The descriptors (6-byte u16/u8/u16 records) are read big-endian where the
   game reads them (model.c), the bitstream byte by byte as on the N64. */
extern const unsigned int dc_anim_offsets[];
extern const int dc_anim_count;

static void sw32(u8 *p) {
    *(u32 *) p = dc_bswap32(*(u32 *) p);
}

static void sw16(u8 *p) {
    *(u16 *) p = dc_bswap16(*(u16 *) p);
}

void dc_swap_anim_table(void *table) {
    int i;

    for (i = 0; i < dc_anim_count; i++) {
        u8 *h = (u8 *) table + dc_anim_offsets[i];

        sw32(h + 0x00);
        sw16(h + 0x04);
        sw32(h + 0x08);
        sw16(h + 0x0C);
        sw16(h + 0x0E);
        sw32(h + 0x10);
    }
}

/* A big-endian u16 at p (N64 data left as is) */
u16 dc_be16(const void *p) {
    const u8 *b = p;

    return (u16) ((b[0] << 8) | b[1]);
}

/* n big-endian 32-bit words at p made native (tables of s32 and offsets: the fonts) */
void dc_swap_words(void *p, int n) {
    u32 *w = p;
    int i;

    for (i = 0; i < n; i++) {
        w[i] = dc_bswap32(w[i]);
    }
}

void dc_swap_halves(void *p, int n) {
    u16 *h = p;
    int i;

    for (i = 0; i < n; i++) {
        h[i] = dc_bswap16(h[i]);
    }
}
