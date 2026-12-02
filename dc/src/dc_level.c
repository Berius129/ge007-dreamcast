/*
 * ge007-dreamcast: a level's files from ROM (big-endian) made native where the game loads
 * them (calls inserted by dc/tools/fixups.py into bg.c).
 *
 * The stand file (clipping tiles, stan.c): a word, the rooms' first tiles (file offsets, up to
 * a NULL), then the tiles up to a zero word. A tile: a u16 at 0 (its id's
 * upper bits, bit 15 a flag), two bytes left as they are (the id's last digit, the room),
 * the halves at 4 and 6 (colour, then the point count in the top nibble), then its points:
 * x, y, z, link, all u16. Its size comes from the point count (list_of_tilesizes). Nothing
 * past the file's size as loaded is touched.
 */
#include "ultra/dc_ultra.h"
#include "dc_endian.h"

static const u8 sTileSizes[16] = { 0x20, 0x20, 0x20, 0x20, 0x28, 0x30, 0x38, 0x40, 0x48, 0x50, 0x58, 0 };

void dc_swap_stan(void *file, s32 size) {
    u8 *f = file;
    const u32 n = size > 0 ? (u32) size : 0;
    u32 off = 4, tiles = 0;

    if (n < 8) {
        dc_log("dc_swap_stan: file %08x size %d: too small\n", (unsigned int) file, (int) size);
        return;
    }
    dc_swap_words(f, 1);
    /* the rooms' first tiles, up to a NULL */
    for (;;) {
        if (off + 4 > n) {
            dc_log("dc_swap_stan: no end to the room list\n");
            return;
        }
        dc_swap_words(f + off, 1);
        if (*(u32 *) (f + off) == 0) {
            break;
        }
        off += 4;
    }
    off += 4; /* past the NULL */
    /* the tiles, up to a zero word */
    while (off + 8 <= n && *(u32 *) (f + off) != 0) {
        u16 *h = (u16 *) (f + off);
        u32 sz, p;

        h[0] = dc_bswap16(h[0]);
        h[2] = dc_bswap16(h[2]);
        h[3] = dc_bswap16(h[3]);
        sz = sTileSizes[(h[3] >> 12) & 0xF];
        if (sz == 0 || off + sz > n) {
            u32 k;

            dc_log("dc_swap_stan: tile at %u: size %u, file %u bytes\n", (unsigned int) off, (unsigned int) sz,
                   (unsigned int) n);
            for (k = (off > 64 ? off - 64 : 0); k < off + 64 && k + 16 <= n; k += 16) {
                dc_log("  %5u: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n", (unsigned int) k,
                       f[k], f[k + 1], f[k + 2], f[k + 3], f[k + 4], f[k + 5], f[k + 6], f[k + 7], f[k + 8], f[k + 9],
                       f[k + 10], f[k + 11], f[k + 12], f[k + 13], f[k + 14], f[k + 15]);
            }
            return;
        }
        for (p = 8; p < sz; p += 2) {
            u16 *v = (u16 *) (f + off + p);

            *v = dc_bswap16(*v);
        }
        off += sz;
        tiles++;
    }
    dc_log("stan: %u tiles, %u of %u bytes\n", (unsigned int) tiles, (unsigned int) off, (unsigned int) n);
}

/* The background file's directory (bg.c, load_bg_file), loaded whole up to the first room's
   data: five header words (segment 0x0F000000 addresses: rooms, portals, environment data, a
   float table no level has); the rooms (point table, primary and secondary display list
   addresses, a float position: 6 words each, the last one after a NULL primary); the
   environment data (a type byte, 3 bytes, a word; up to a zero type); the portals (an
   address, then 4 bytes: rooms and controls; up to a NULL address), each address leading to
   a point count byte, 3 bytes and that many float coordinates. */
#define BG_OFF(a) ((a) & 0x00FFFFFFu)

/* The first 16 words, read on their own first (header and the first rooms) */
void dc_swap_bg_header(void *header) {
    dc_swap_words(header, 16);
}

void dc_swap_bg_dir(void *data, s32 size) {
    u8 *d = data;
    const u32 n = size > 0 ? (u32) size : 0;
    u32 *w = data;
    u32 off, i, rooms = 0, env = 0, portals = 0;

    if (n < 0x14 + 2 * 24) {
        dc_log("dc_swap_bg_dir: %d bytes?\n", (int) size);
        return;
    }
    dc_swap_words(d, 5);
    /* rooms: entry 0 (empty), then up to the one with a NULL primary display list, included */
    for (off = BG_OFF(w[1]), i = 0; off + 24 <= n; off += 24, i++) {
        dc_swap_words(d + off, 6);
        if (i > 0 && *(u32 *) (d + off + 4) == 0) {
            break;
        }
        rooms++;
    }
    /* environment data */
    if (w[3] != 0) {
        for (off = BG_OFF(w[3]); off + 8 <= n && d[off] != 0; off += 8) {
            dc_swap_words(d + off + 4, 1);
            env++;
        }
    }
    /* portals and their points */
    for (off = BG_OFF(w[2]); off + 8 <= n; off += 8) {
        u32 p;

        dc_swap_words(d + off, 1);
        if (*(u32 *) (d + off) == 0) {
            break;
        }
        p = BG_OFF(*(u32 *) (d + off));
        if (p + 4 <= n && p + 4 + 12u * d[p] <= n) {
            dc_swap_words(d + p + 4, 3 * d[p]);
        }
        portals++;
    }
    dc_log("bg: %u rooms, %u environment entries, %u portals (%u bytes)\n", (unsigned int) rooms - 1,
           (unsigned int) env, (unsigned int) portals, (unsigned int) n);
}

/* A room's vertices, as decompressed (bgLoadRoomVtxData): Vtx of 16 bytes, six halves (x, y,
   z, flag, s, t) then four colour or normal bytes */
void dc_swap_bg_vtx(void *vtx, s32 bytes) {
    u16 *h = vtx;
    s32 i, k;

    if (bytes % 16) {
        dc_log("dc_swap_bg_vtx: %d bytes, not whole vertices\n", (int) bytes);
    }
    for (i = 0; i + 16 <= bytes; i += 16, h += 8) {
        for (k = 0; k < 6; k++) {
            h[k] = dc_bswap16(h[k]);
        }
    }
}

/* A room's display list, as decompressed: Gfx words */
void dc_swap_bg_gdl(void *gdl, s32 bytes) {
    dc_swap_words(gdl, bytes / 4);
}
