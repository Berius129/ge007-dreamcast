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
