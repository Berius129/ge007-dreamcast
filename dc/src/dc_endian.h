/*
 * ge007-dreamcast: byte order helpers and the conversions of N64 data (dc_endian.c)
 */
#ifndef DC_ENDIAN_H
#define DC_ENDIAN_H

static inline unsigned short dc_bswap16(unsigned short v) {
    return __builtin_bswap16(v);
}

static inline unsigned int dc_bswap32(unsigned int v) {
    return __builtin_bswap32(v);
}

/* The music sequence table (music.c): entries 0 = the header only, 1 = the whole table */
void dc_swap_seq_bank(void *p, int entries);

/* n big-endian 32-bit words made native */
void dc_swap_words(void *p, int n);

/* n big-endian 16-bit halfwords made native */
void dc_swap_halves(void *p, int n);

#endif
