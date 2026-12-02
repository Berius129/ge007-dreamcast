/*
 * ge007-dreamcast: N64 textures as PowerVR textures, converted once and cached in VRAM.
 *
 * Texel data is in one of two layouts:
 *  - decompressed by the game (image.c, into its pool): 16- and 32-bit texels written as
 *    native u16/u32, 8- and 4-bit ones as bytes (two texels a byte, the first in the high
 *    nibble), so element i is at [i];
 *  - compiled in C as u32 arrays (assets: the Rare logo, oddtextures...): each word keeps the
 *    N64 order, so a 16-bit element i is at [i ^ 1] and a byte i at [i ^ 3].
 *  - inside a model file (its display lists point there), as the ROM has it: big-endian.
 * They are told apart by address: the C data is the program's .data (_etext.._edata); the
 * game reports what it decompresses (dc_tex_note_swapped), the model converter what is in
 * its files (dc_tex_note_be).
 * Palettes (CI) are RGBA16 or IA16 entries: in C data in the N64 word layout too, and as
 * big-endian bytes where the game decompressed them. Rows are padded as the tile's line says.
 * Formats: RGBA16 -> ARGB1555; RGBA32, IA, I -> ARGB4444; CI4/CI8 through their palette ->
 * ARGB1555. Sizes are rounded up to powers of two (the PVR's rule), the extra filled by
 * repeating the edge (or, for a power-of-two source under the minimum of 8, the texture).
 */
#include "../ultra/dc_ultra.h"
#include <dc/pvr.h>
#include "dc_tex.h"
#include <malloc.h>

#define CACHE_SIZE 512 /* also the size of sStale */

typedef struct {
    DcTexKey key;
    pvr_ptr_t vram;
    u16 w, h; /* power-of-two size in VRAM */
    u32 fmt;  /* PVR_TXRFMT_* */
    u32 used; /* frame last used */
    u32 sum;  /* dynamic textures: a checksum of the texels (and palette) converted */
    u8 dynamic;
} Entry;

static Entry sCache[CACHE_SIZE];
static int sCount;
static int sFlush;
static u32 sFrame;
static u16 *sBuf; /* conversion scratch (malloc'd once: up to 1024x1024 texels) */

/* The end of the program's code and of its initialized data (the linker's _etext, _edata;
   KOS declares them with other types, so under names of our own) */
extern char dc_text_end[] __asm__("_etext");
extern char dc_data_end[] __asm__("_edata");

/* TRUE if p is in the program's initialized data (assets compiled in C: N64 word layout) */
static int in_c_data(const void *p) {
    return (const char *) p >= dc_text_end && (const char *) p < dc_data_end;
}

/* Regions the game decompressed textures into (texSwapAltRowBytes reports them, an upper
   bound of their size): their texels do not change in place, so they skip the per-frame
   content check. How odd rows are laid out comes from the load command (texel_offset) */
#define SWAPPED_MAX 1024
static struct {
    const u8 *start, *end;
} sSwapped[SWAPPED_MAX];
static int sSwappedNext, sSwappedCount;

void dc_tex_note_swapped(const void *p, u32 bytes) {
    sSwapped[sSwappedNext].start = p;
    sSwapped[sSwappedNext].end = (const u8 *) p + bytes;
    sSwappedNext = (sSwappedNext + 1) % SWAPPED_MAX;
    if (sSwappedCount < SWAPPED_MAX) {
        sSwappedCount++;
    }
}

/* Texels inside model files (their display lists point at them): left as the ROM has them,
   big-endian; each SETTIMG that points into a file notes a TMEM's worth (4KB) here */
#define BE_MAX 1024
static struct {
    const u8 *start, *end;
} sBe[BE_MAX];
static int sBeNext, sBeCount;

void dc_tex_note_be(const void *p, u32 bytes) {
    int i;

    for (i = 0; i < sBeCount; i++) {
        if (sBe[i].start == p) {
            return;
        }
    }
    sBe[sBeNext].start = p;
    sBe[sBeNext].end = (const u8 *) p + bytes;
    sBeNext = (sBeNext + 1) % BE_MAX;
    if (sBeCount < BE_MAX) {
        sBeCount++;
    }
}

static int in_be(const void *p) {
    int i;

    for (i = 0; i < sBeCount; i++) {
        if ((const u8 *) p >= sBe[i].start && (const u8 *) p < sBe[i].end) {
            return 1;
        }
    }
    return 0;
}

/* A region the game is about to write textures into (its pool's free space): what was noted
   or converted there is gone. Entries stop matching now, their VRAM is freed at the next
   frame (the PVR may still be drawing the last one) */
#ifndef DC_TEX_FORGET_OFF
#define DC_TEX_FORGET_OFF 0
#endif
static u8 sStale[512];

void dc_tex_forget(const void *p, u32 bytes) {
    const u8 *lo = p, *hi = (const u8 *) p + bytes;
    int i;

    if (DC_TEX_FORGET_OFF) {
        return;
    }
    for (i = 0; i < sSwappedCount; i++) {
        if (sSwapped[i].start >= lo && sSwapped[i].start < hi) {
            sSwapped[i].start = sSwapped[i].end = NULL;
        }
    }
    for (i = 0; i < sCount; i++) {
        const u8 *src = sCache[i].key.src;

        if (src >= lo && src < hi) {
            sCache[i].key.src = NULL; /* never matches: dc_tex_get needs a source */
            sStale[i] = 1;
        }
    }
}

static int in_swapped(const void *p) {
    int i;

    for (i = 0; i < sSwappedCount; i++) {
        if ((const u8 *) p >= sSwapped[i].start && (const u8 *) p < sSwapped[i].end) {
            return 1;
        }
    }
    return 0;
}

static u16 pow2(u16 v) {
    u16 p = 8;

    while (p < v && p < 1024) {
        p <<= 1;
    }
    return p;
}

static u16 rgba16_to_1555(u16 c) {
    return (u16) (((c & 1) << 15) | (c >> 1));
}

static u16 to_4444(u32 r, u32 g, u32 b, u32 a) {
    return (u16) (((a >> 4) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4));
}

/* A palette entry: RGBA16 (ARGB1555) or, with an IA16 palette, intensity and alpha (4444) */
static u16 lut_entry(const DcTexKey *k, u32 e) {
    if (k->pad) {
        return to_4444(e >> 8, e >> 8, e >> 8, e & 0xFF);
    }
    return rgba16_to_1555((u16) e);
}

/* Palette entry i: in C data each word keeps the N64 order (the u16 at address ^ 2); the
   game writes the palettes it decompresses as big-endian bytes (image.c) */
static u32 lut_read(const DcTexKey *k, u32 i) {
    const u16 *p = k->tlut + i;

    if (in_c_data(p)) {
        return *(const u16 *) ((u32) p ^ 2);
    }
    return (u16) ((((const u8 *) p)[0] << 8) | ((const u8 *) p)[1]);
}

/* The element of `size` bytes (1, 2 or 4) at N64 byte offset `off` of the source: C data in
   the N64 word layout (byte o at o ^ 3), model files as big-endian bytes, what the game wrote
   (decompressed, decoded) as native elements at the same offsets */
static u32 element(const DcTexKey *k, u32 off, int size) {
    const u8 *m = k->src;

    if (k->n64words || k->be) {
        u32 v = 0;
        int j;

        for (j = 0; j < size; j++) {
            v = (v << 8) | m[k->n64words ? (off + j) ^ 3 : off + j];
        }
        return v;
    }
    if (size == 2) {
        return *(const u16 *) (m + off);
    }
    if (size == 4) {
        return *(const u32 *) (m + off);
    }
    return m[off];
}

/* Where texel (x, y) is: its N64 byte offset from the load's start. The sampler reads odd
   rows with the halves of each 64-bit word swapped (32-bit texels: words 8 bytes apart);
   LOADBLOCK swaps them while loading word i when (i * dxt >> 11) & 1 (a dxt for the line
   width makes that the odd rows: linear data; dxt 0: data pre-swapped in RAM); LOADTILE
   loads rows as they are */
static u32 texel_offset(const DcTexKey *k, int x, int y) {
    const u32 bits = 4u << k->siz;
    u32 off = (u32) y * k->stride * bits / 8 + (u32) x * bits / 8;
    int flip = 0;

    if (k->block) {
        flip = (y & 1) ^ (int) ((((off >> 3) * k->dxt) >> 11) & 1);
    }
    if (flip) {
        off ^= k->siz == 3 ? 8 : 4;
    }
    return off;
}

/* Texel (x, y) of the source as ARGB, in the cache entry's PVR format */
static u16 texel(const DcTexKey *k, int x, int y) {
    u32 off;

    if (x >= k->w) {
        x = k->w - 1;
    }
    if (y >= k->h) {
        y = k->h - 1;
    }
    off = texel_offset(k, x, y);
    switch ((k->fmt << 2) | k->siz) {
        case (0 << 2) | 2: /* RGBA16 */
            return rgba16_to_1555((u16) element(k, off, 2));
        case (0 << 2) | 3: { /* RGBA32 */
            const u32 c = element(k, off, 4);

            return to_4444(c >> 24, (c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF);
        }
        case (2 << 2) | 0: { /* CI4 */
            const u32 i = (element(k, off, 1) >> ((x & 1) ? 0 : 4)) & 15;

            return k->tlut != NULL ? lut_entry(k, lut_read(k, i)) : 0;
        }
        case (2 << 2) | 1: /* CI8 */
            return k->tlut != NULL ? lut_entry(k, lut_read(k, element(k, off, 1))) : 0;
        case (3 << 2) | 0: { /* IA4: 3 bits intensity, 1 alpha */
            const u32 v = (element(k, off, 1) >> ((x & 1) ? 0 : 4)) & 15;
            const u32 i = (v >> 1) * 255 / 7;

            return to_4444(i, i, i, (v & 1) ? 255 : 0);
        }
        case (3 << 2) | 1: { /* IA8 */
            const u32 v = element(k, off, 1);

            return to_4444((v >> 4) * 17, (v >> 4) * 17, (v >> 4) * 17, (v & 15) * 17);
        }
        case (3 << 2) | 2: { /* IA16 */
            const u32 v = element(k, off, 2);

            return to_4444(v >> 8, v >> 8, v >> 8, v & 0xFF);
        }
        case (4 << 2) | 0: { /* I4 */
            const u32 i = ((element(k, off, 1) >> ((x & 1) ? 0 : 4)) & 15) * 17;

            return to_4444(i, i, i, i);
        }
        case (4 << 2) | 1: { /* I8 */
            const u32 i = element(k, off, 1);

            return to_4444(i, i, i, i);
        }
        default:
            return 0xFFFF;
    }
}

static u32 pvr_format(const DcTexKey *k) {
    const int fs = (k->fmt << 2) | k->siz;

    if (fs == ((0 << 2) | 2) || (k->fmt == 2 && !k->pad)) {
        return PVR_TXRFMT_ARGB1555;
    }
    return PVR_TXRFMT_ARGB4444;
}

void dc_tex_new_frame(void) {
    int j;

    sFrame++;
    /* stale entries: freed, the last ones moved into their places */
    for (j = 0; j < sCount && !sFlush;) {
        if (sStale[j]) {
            pvr_mem_free(sCache[j].vram);
            sCount--;
            sCache[j] = sCache[sCount];
            sStale[j] = sStale[sCount];
            sStale[sCount] = 0;
        } else {
            j++;
        }
    }
    if (sFlush) {
        int i;

        for (i = 0; i < sCount; i++) {
            pvr_mem_free(sCache[i].vram);
        }
        sCount = 0;
        sFlush = 0;
        memset(sStale, 0, sizeof(sStale));
    }
}

/* A source's bytes: its rows, as the stride says */
static u32 src_bytes(const DcTexKey *k) {
    const u32 bits = 4u << k->siz;

    return ((u32) (k->h - 1) * k->stride + k->w) * bits / 8 + 1;
}

/* A checksum of the texels and the palette */
static u32 checksum(const DcTexKey *k) {
    const u8 *b = k->src;
    u32 n = src_bytes(k), i, sum = 2166136261u;

    for (i = 0; i < n; i++) {
        sum = (sum ^ b[i]) * 16777619u;
    }
    if (k->tlut != NULL) {
        const u8 *t = (const u8 *) k->tlut;
        const u32 entries = k->siz == 0 ? 16 : 256;

        for (i = 0; i < entries * 2; i++) {
            sum = (sum ^ t[i]) * 16777619u;
        }
    }
    return sum;
}

/* Converts the source into a VRAM texture of w x h (powers of two). Past the source's size:
   a power-of-two source smaller than the PVR's minimum (8) repeats itself, so a tiled
   texture keeps its period; any other repeats its edge */
static void convert(const DcTexKey *k, pvr_ptr_t vram, u16 w, u16 h) {
    const int rx = (k->w & (k->w - 1)) == 0, ry = (k->h & (k->h - 1)) == 0;
    int x, y;

    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            sBuf[y * w + x] = texel(k, rx ? x % k->w : x, ry ? y % k->h : y);
        }
    }
    pvr_txr_load(sBuf, vram, (size_t) w * h * 2);
}

int dc_tex_get(const DcTexKey *k, DcTex *out) {
    Entry *e = NULL;
    int i;

    DcTexKey kk;

    if (k->src == NULL || k->w == 0 || k->h == 0 || k->w > 1024 || k->h > 1024) {
        return 0;
    }
    kk = *k;
    kk.n64words = in_c_data(k->src);
    kk.be = !kk.n64words && in_be(k->src);
    k = &kk;
    for (i = 0; i < sCount; i++) {
        if (memcmp(&sCache[i].key, k, sizeof(*k)) == 0) {
            e = &sCache[i];
            break;
        }
    }
    if (e != NULL && e->dynamic && e->used != sFrame) {
        /* once a frame: the game may have written another image at the same address */
        const u32 sum = checksum(k);

        if (sum != e->sum) {
            convert(k, e->vram, e->w, e->h);
            e->sum = sum;
        }
    }
    if (e == NULL) {
        const u16 w = pow2(k->w), h = pow2(k->h);
        static int logged;
        pvr_ptr_t vram;

        if (logged++ < 24) { /* debug: the first textures converted */
            dc_log("tex %08x %ux%u stride %u fmt %u siz %u tlut %08x cdata %d be %d block %d dxt %u\n",
                   (unsigned int) k->src, k->w, k->h, k->stride, k->fmt, k->siz, (unsigned int) k->tlut, k->n64words,
                   k->be, k->block, k->dxt);
        }
        if (sBuf == NULL && (sBuf = memalign(32, 1024 * 1024 * 2)) == NULL) {
            return 0;
        }
        if (sCount == CACHE_SIZE || (vram = pvr_mem_malloc((size_t) w * h * 2)) == NULL) {
            sFlush = 1; /* full: emptied at the next frame */
            return 0;
        }
        convert(k, vram, w, h);
        e = &sCache[sCount++];
        e->key = *k;
        e->vram = vram;
        e->w = w;
        e->h = h;
        e->fmt = pvr_format(k);
        /* Texels that can change in place: neither the program's data, nor a model file, nor
           a texture the game decompressed (reported, and its reuse too): e.g. the blood
           animation's frames, decoded each time into the frame's dynamic memory */
        e->dynamic = !k->n64words && !k->be && !in_swapped(k->src);
        e->sum = e->dynamic ? checksum(k) : 0;
    }
    e->used = sFrame;
    out->vram = e->vram;
    out->w = e->w;
    out->h = e->h;
    out->fmt = e->fmt | PVR_TXRFMT_NONTWIDDLED;
    return 1;
}
