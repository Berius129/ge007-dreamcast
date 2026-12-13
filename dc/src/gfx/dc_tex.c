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
 * Textures of up to 256 a side are mipmapped (see "Mipmaps" below), the rest not.
 */
#include "../ultra/dc_ultra.h"
#include <dc/pvr.h>
#include "dc_tex.h"
#include <malloc.h>
#include <math.h>
#include <arch/timer.h>
#ifndef DC_PERF_DETAIL
#define DC_PERF_DETAIL 0
#endif
#define DC_TEX_T() (DC_PERF_DETAIL ? timer_us_gettime64() : 0)

#define CACHE_SIZE 512 /* also the size of sStale */

typedef struct {
    DcTexKey key;
    pvr_ptr_t vram;
    u16 w, h; /* power-of-two size in VRAM */
    u16 side; /* mipmapped as a square of that side; 0: not */
    u32 fmt;  /* PVR_TXRFMT_* */
    u32 used; /* frame last used */
    u32 sum;  /* dynamic textures: a checksum of the texels (and palette) converted */
    u8 dynamic;
} Entry;

static Entry sCache[CACHE_SIZE];
static int sCount;
static int sFlush;
static u32 sFrame;
/* Bumped whenever what dc_tex_get answers could change (a new frame, regions noted or
   forgotten, entries removed): its memo of the last answer is good while this stays */
u32 dc_tex_gen = 1; /* dc_tex_generation */
u32 dc_tex_epoch = 1;
/* The entries by their key's hash (open addressing, -1 empty), rebuilt when entries move */
#define HASH_SIZE 1024
static s16 sHash[HASH_SIZE];
static int sHashValid;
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
    dc_tex_gen++;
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
    static const void *last;
    int i;

    if (p == last) {
        return; /* noted just before (the same image loaded again) */
    }
    for (i = 0; i < sBeCount; i++) {
        if (sBe[i].start == p) {
            return;
        }
    }
    last = p;
    dc_tex_gen++;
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
    dc_tex_gen++;
    dc_tex_epoch++;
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
        case (0 << 2) | 0: /* RGBA4 and RGBA8, which the RDP has no texel for: it reads them as I4 */
        case (4 << 2) | 0: { /* I4 */
            const u32 i = ((element(k, off, 1) >> ((x & 1) ? 0 : 4)) & 15) * 17;

            return to_4444(i, i, i, i);
        }
        case (0 << 2) | 1: /* and I8 (the shadow under Bond in the intro: texSelect does not find its texture in the pool it looks in, and takes the image entry's format, RGBA8) */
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

    if (k->src2 != NULL) {
        return PVR_TXRFMT_ARGB4444; /* a product */
    }
    if (fs == ((0 << 2) | 2) || (k->fmt == 2 && !k->pad)) {
        return PVR_TXRFMT_ARGB1555;
    }
    return PVR_TXRFMT_ARGB4444;
}

/* Whether dc_tex_new_frame will free VRAM (a flush, or stale entries) */
int dc_tex_frees_pending(void) {
    int j;

    for (j = 0; j < sCount && !sFlush; j++) {
        if (sStale[j]) {
            return 1;
        }
    }
    return sFlush;
}

void dc_tex_new_frame(void) {
    int j;

    sFrame++;
    dc_tex_gen++;
    /* stale entries: freed, the last ones moved into their places */
    for (j = 0; j < sCount && !sFlush;) {
        if (sStale[j]) {
            dc_tex_epoch++;
            pvr_mem_free(sCache[j].vram);
            sCount--;
            sCache[j] = sCache[sCount];
            sStale[j] = sStale[sCount];
            sStale[sCount] = 0;
            sHashValid = 0;
        } else {
            j++;
        }
    }
    if (sFlush) {
        int i;

        dc_tex_epoch++;
        for (i = 0; i < sCount; i++) {
            pvr_mem_free(sCache[i].vram);
        }
        sCount = 0;
        sFlush = 0;
        memset(sStale, 0, sizeof(sStale));
        sHashValid = 0;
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
    u32 n = src_bytes(k), i = 0, sum = 2166136261u;

    /* by words where aligned (4 times fewer steps), the rest by bytes */
    if (((u32) b & 3) == 0) {
        const u32 *w = (const u32 *) b;

        for (; i + 4 <= n; i += 4) {
            sum = (sum ^ w[i / 4]) * 16777619u;
        }
    }
    for (; i < n; i++) {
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
/* The second texture of a product, as a key of its own */
static void second_key(const DcTexKey *k, DcTexKey *k2) {
    memset(k2, 0, sizeof(*k2));
    k2->src = k->src2;
    k2->tlut = k->tlut2;
    k2->w = k->w2, k2->h = k->h2, k2->stride = k->stride2, k2->dxt = k->dxt2;
    k2->fmt = k->fmt2, k2->siz = k->siz2, k2->pad = k->pad2, k2->block = k->block2;
    k2->n64words = k->n64words2, k2->be = k->be2;
}

/* A converted texel (ARGB1555 or 4444) as 8-bit channels */
static void unpack_px(u16 px, int is1555, u32 c[4]) {
    if (is1555) {
        c[0] = (px & 0x8000) ? 255 : 0;
        c[1] = ((px >> 10) & 31) * 255 / 31, c[2] = ((px >> 5) & 31) * 255 / 31, c[3] = (px & 31) * 255 / 31;
    } else {
        c[0] = (px >> 12) * 17, c[1] = ((px >> 8) & 15) * 17, c[2] = ((px >> 4) & 15) * 17, c[3] = (px & 15) * 17;
    }
}

/* Texel (x, y) of the second texture, in its addressing (clamped or repeating) */
static void second_texel(const DcTexKey *k, const DcTexKey *k2, int x2, int y2, u32 c[4]) {
    if (k->clamp2 & 1) {
        x2 = x2 < 0 ? 0 : x2 >= k2->w ? k2->w - 1 : x2;
    } else {
        x2 = ((x2 % k2->w) + k2->w) % k2->w;
    }
    if (k->clamp2 & 2) {
        y2 = y2 < 0 ? 0 : y2 >= k2->h ? k2->h - 1 : y2;
    } else {
        y2 = ((y2 % k2->h) + k2->h) % k2->h;
    }
    unpack_px(texel(k2, x2, y2), pvr_format(k2) == PVR_TXRFMT_ARGB1555, c);
}

/* Texel (x, y) of a product: the first texture's times the second's where its sampler would
   read it, filtered as the RDP filters it (bilinear: the second steps 2^shift2 times slower,
   a texel of it spread over several of the first) */
static u16 product_texel(const DcTexKey *k, const DcTexKey *k2, int x, int y) {
    const float sx = k->shift2_s >= 0 ? 1.0f / (float) (1 << k->shift2_s) : (float) (1 << -k->shift2_s);
    const float sy = k->shift2_t >= 0 ? 1.0f / (float) (1 << k->shift2_t) : (float) (1 << -k->shift2_t);
    const float fx = (x + 0.5f) * sx - 0.5f + k->off2_s, fy = (y + 0.5f) * sy - 0.5f + k->off2_t;
    const int x0 = (int) floorf(fx), y0 = (int) floorf(fy);
    const float ax = fx - x0, ay = fy - y0;
    u32 a[4], c00[4], c10[4], c01[4], c11[4];
    float b[4];
    int i;

    unpack_px(texel(k, x, y), pvr_format(k) == PVR_TXRFMT_ARGB1555, a);
    second_texel(k, k2, x0, y0, c00);
    second_texel(k, k2, x0 + 1, y0, c10);
    second_texel(k, k2, x0, y0 + 1, c01);
    second_texel(k, k2, x0 + 1, y0 + 1, c11);
    for (i = 0; i < 4; i++) {
        b[i] = (c00[i] * (1 - ax) + c10[i] * ax) * (1 - ay) + (c01[i] * (1 - ax) + c11[i] * ax) * ay;
    }
    return to_4444((u32) (a[1] * b[1] / 255.0f), (u32) (a[2] * b[2] / 255.0f), (u32) (a[3] * b[3] / 255.0f),
                   (u32) (a[0] * b[0] / 255.0f));
}

/* The source as w x h texels (powers of two) into buf */
static void base_image(const DcTexKey *k, u16 *buf, u16 w, u16 h) {
    const int rx = (k->w & (k->w - 1)) == 0, ry = (k->h & (k->h - 1)) == 0;
    int x, y;

    if (k->src2 != NULL) {
        DcTexKey k1 = *k, k2;

        k1.src2 = NULL;
        second_key(k, &k2);
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                buf[y * w + x] = product_texel(&k1, &k2, rx ? x % k->w : x, ry ? y % k->h : y);
            }
        }
        return;
    }
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            buf[y * w + x] = texel(k, rx ? x % k->w : x, ry ? y % k->h : y);
        }
    }
}

/* ---- Mipmaps ----
   The PowerVR mipmaps only square, twiddled textures: a texture of up to MIP_MAX a side is
   made square, then halved down to 1x1. Its shorter side fills the square as it is read past
   its edge (repeated, clamped or mirrored: stretch_axis), the coordinates then for the square
   (u = s / side: the same texels, and the levels are those of the texture as it is drawn);
   clamped and mirrored, it is stretched, interpolated linearly (drawn larger it looks as the
   bilinear filter made it look). VRAM holds the levels from
   the smallest up, the 1x1 at 6 bytes in (16-bit texels). A level's texel is the average of
   four, weighted by their alpha (a transparent texel's colour does not darken the edge of a
   cut-out); ARGB1555's one bit of alpha is set where the average is at least a half, so a
   cut-out keeps its coverage. */
#define MIP_MAX 256

/* In sBuf, past the image (at most MIP_MAX squared texels): the levels as VRAM will hold
   them, and a level being made (A, R, G, B a texel) */
#define sMipOut (sBuf + MIP_MAX * MIP_MAX)
#define sLevel ((u8 *) (sBuf + 4 * MIP_MAX * MIP_MAX))

/* The levels' offsets in texels: the 2^n square at 3 + (4^n - 1) / 3 */
static u32 mip_offset(int n) {
    return 3 + ((1u << (2 * n)) - 1) / 3;
}

static u32 twiddle_bits(u32 v) {
    u32 r = 0;
    int i;

    for (i = 0; i < 10; i++) {
        r |= ((v >> i) & 1) << (2 * i);
    }
    return r;
}

/* Channel conversions by table (the SH-4 divides integers in software): 5 and 4 bits to 8,
   8 to 5 and 4 rounded */
static u8 s5to8[32], s8to5[256], s8to4[256];

static void mip_tables(void) {
    int i;

    for (i = 0; i < 32; i++) {
        s5to8[i] = (u8) (i * 255 / 31);
    }
    for (i = 0; i < 256; i++) {
        s8to5[i] = (u8) ((i * 31 + 127) / 255);
        s8to4[i] = (u8) ((i * 15 + 127) / 255);
    }
}

static inline void unpack8(u16 px, int is1555, u8 *c) {
    if (is1555) {
        c[0] = (px & 0x8000) ? 255 : 0;
        c[1] = s5to8[(px >> 10) & 31], c[2] = s5to8[(px >> 5) & 31], c[3] = s5to8[px & 31];
    } else {
        c[0] = (u8) ((px >> 12) * 17), c[1] = (u8) (((px >> 8) & 15) * 17);
        c[2] = (u8) (((px >> 4) & 15) * 17), c[3] = (u8) ((px & 15) * 17);
    }
}

static inline u16 pack_px(const u8 *c, int is1555) {
    if (is1555) {
        return (u16) ((c[0] ? 0x8000 : 0) | s8to5[c[1]] << 10 | s8to5[c[2]] << 5 | s8to5[c[3]]);
    }
    return (u16) (s8to4[c[0]] << 12 | s8to4[c[1]] << 8 | s8to4[c[2]] << 4 | s8to4[c[3]]);
}

/* Four texels' blend into out (A, R, G, B), the weights in 1/65536 summing to 65536: the
   colours weighted by alpha too where the alphas differ */
static inline __attribute__((always_inline)) void blend4(const u8 *c0, const u8 *c1, const u8 *c2, const u8 *c3, const u32 *wt, int is1555,
                          u8 *out) {
    const u32 w0 = wt[0], w1 = wt[1], w2 = wt[2], w3 = wt[3];
    u32 a;
    int j;

    if (c0[0] == c1[0] && c0[0] == c2[0] && c0[0] == c3[0]) {
        out[0] = c0[0];
        for (j = 1; j < 4; j++) {
            out[j] = (u8) ((w0 * c0[j] + w1 * c1[j] + w2 * c2[j] + w3 * c3[j] + 32768) >> 16);
        }
        return;
    }
    a = w0 * c0[0] + w1 * c1[0] + w2 * c2[0] + w3 * c3[0];
    if (a == 0) {
        for (j = 1; j < 4; j++) {
            out[j] = (u8) ((w0 * c0[j] + w1 * c1[j] + w2 * c2[j] + w3 * c3[j] + 32768) >> 16);
        }
    } else {
        /* by the alphas' products (8-bit), and one reciprocal (no integer division) */
        const u32 p0 = (w0 * c0[0] + 128) >> 8, p1 = (w1 * c1[0] + 128) >> 8, p2 = (w2 * c2[0] + 128) >> 8,
                  p3 = (w3 * c3[0] + 128) >> 8;
        const float inv = 1.0f / (float) (p0 + p1 + p2 + p3);

        for (j = 1; j < 4; j++) {
            out[j] = (u8) ((float) (p0 * c0[j] + p1 * c1[j] + p2 * c2[j] + p3 * c3[j]) * inv + 0.5f);
        }
    }
    out[0] = is1555 ? (a >= 8355840u ? 255 : 0) : (u8) ((a + 32768) >> 16); /* 1555: from a half */
}

/* A coordinate past the edge: repeated, or clamped (mirrored: its edge texel is next too) */
static int edge_wrap(int v, int n, int clamp) {
    if (clamp) {
        return v < 0 ? 0 : v >= n ? n - 1 : v;
    }
    return v & (n - 1);
}

/* For each of the square's columns (or rows): the two source texels it is interpolated
   between and the second's weight (1/65536). A side shorter than the square's (n of side)
   fills it as the PowerVR reads past it (the coordinates are then for the square): repeated,
   its last texel repeated (clamped), or mirrored copies in turn (an even number of them: the
   PowerVR's flip at the square's edge continues them); clamped and mirrored, stretched */
static void stretch_axis(int n, int side, int clamp, int mirror, u16 *a, u16 *b, u32 *f) {
    int i;

    for (i = 0; i < side; i++) {
        if (n == side || !(clamp && mirror)) {
            const int j = n == side ? i : clamp ? (i < n ? i : n - 1) : mirror && (i / n & 1) ? n - 1 - (i & (n - 1))
                                                                                                 : i & (n - 1);

            a[i] = b[i] = (u16) j, f[i] = 0;
        } else {
            /* (i + 0.5) * n / side - 0.5, in 1/65536 */
            const s32 p = (s32) (((2 * i + 1) * n * 32768) / side) - 32768;
            const s32 i0 = p >> 16;

            a[i] = (u16) edge_wrap(i0, n, 1), b[i] = (u16) edge_wrap(i0 + 1, n, 1);
            f[i] = (u32) (p - i0 * 65536);
        }
    }
}

/* The w x h image in buf as a side x side mipmapped texture in VRAM (side: the larger) */
static void convert_mip(const DcTexKey *k, const u16 *buf, u16 w, u16 h, pvr_ptr_t vram, u16 side, int is1555) {
    static u32 tw[MIP_MAX], fx[MIP_MAX], fy[MIP_MAX];
    static u16 xa[MIP_MAX], xb[MIP_MAX], ya[MIP_MAX], yb[MIP_MAX];
    static const u32 q[4] = { 16384, 16384, 16384, 16384 };
    int n = 0, top, x, y, s;
    u16 *out;

    if (tw[1] == 0) {
        for (x = 0; x < MIP_MAX; x++) {
            tw[x] = twiddle_bits((u32) x);
        }
        mip_tables();
    }
    while ((1 << n) < side) {
        n++;
    }
    top = n;
    out = sMipOut + mip_offset(n);
    /* the top level: the image made square (repeated or stretched) */
    stretch_axis(w, side, k->edge & 1, k->edge & 8, xa, xb, fx);
    stretch_axis(h, side, k->edge & 2, k->edge & 16, ya, yb, fy);
    if ((k->edge & 9) != 9 && (k->edge & 18) != 18) {
        for (y = 0; y < side; y++) {
            const u16 *r = &buf[ya[y] * w];

            for (x = 0; x < side; x++) {
                const u16 px = r[xa[x]];

                unpack8(px, is1555, &sLevel[(y * side + x) * 4]);
                out[tw[y] | tw[x] << 1] = px;
            }
        }
    } else {
        for (y = 0; y < side; y++) {
            const u16 *ra = &buf[ya[y] * w], *rb = &buf[yb[y] * w];
            const u32 ay = fy[y];

            for (x = 0; x < side; x++) {
                u8 *o = &sLevel[(y * side + x) * 4];
                const u32 ax = fx[x];
                u32 wt[4];
                u8 c[4][4];

                unpack8(ra[xa[x]], is1555, c[0]), unpack8(ra[xb[x]], is1555, c[1]);
                unpack8(rb[xa[x]], is1555, c[2]), unpack8(rb[xb[x]], is1555, c[3]);
                /* 16 x 16 bits: the weights' products, rounded to 1/65536 (the remainder on the first) */
                wt[1] = (ax * (65536 - ay) + 32768) >> 16;
                wt[2] = ((65536 - ax) * ay + 32768) >> 16;
                wt[3] = (ax * ay + 32768) >> 16;
                wt[0] = 65536 - wt[1] - wt[2] - wt[3];
                blend4(c[0], c[1], c[2], c[3], wt, is1555, o);
                out[tw[y] | tw[x] << 1] = pack_px(o, is1555);
            }
        }
    }
    /* each level from the one above, in place (a texel is written past where it is read) */
    for (s = side / 2; s >= 1; s /= 2) {
        n--;
        out = sMipOut + mip_offset(n);
        for (y = 0; y < s; y++) {
            const u8 *r0 = &sLevel[(2 * y) * 2 * s * 4], *r1 = r0 + 2 * s * 4;

            for (x = 0; x < s; x++) {
                u8 o[4];

                blend4(r0 + 8 * x, r0 + 8 * x + 4, r1 + 8 * x, r1 + 8 * x + 4, q, is1555, o);
                memcpy(&sLevel[(y * s + x) * 4], o, 4);
                out[tw[y] | tw[x] << 1] = pack_px(o, is1555);
            }
        }
    }
    sMipOut[0] = sMipOut[1] = sMipOut[2] = 0;
    /* whole blocks of 32 bytes (the store queues'): the chain's size rounded up, as allocated */
    pvr_txr_load(sMipOut, vram, (mip_offset(top) * 2 + (u32) side * side * 2 + 31) & ~31u);
}

/* The side of the square a texture of w x h is mipmapped as; 0: not mipmapped */
static u16 mip_side(const DcTexKey *k, u16 w, u16 h) {
    const u16 side = w > h ? w : h;

    return (k->edge & 4) || side > MIP_MAX ? 0 : side;
}

static u32 tex_bytes(u16 w, u16 h, u16 side) {
    int n = 0;

    if (side == 0) {
        return (u32) w * h * 2;
    }
    while ((1 << n) < side) {
        n++;
    }
    return ((mip_offset(n) + (u32) side * side) * 2 + 31) & ~31u; /* whole blocks of 32 bytes */
}

/* The source into VRAM: w x h, or mipmapped as a square of side */
static void convert(const DcTexKey *k, pvr_ptr_t vram, u16 w, u16 h, u16 side) {
    base_image(k, sBuf, w, h);
    if (side != 0) {
        convert_mip(k, sBuf, w, h, vram, side, pvr_format(k) == PVR_TXRFMT_ARGB1555);
        return;
    }
    pvr_txr_load(sBuf, vram, (size_t) w * h * 2);
}

static u32 key_hash(const DcTexKey *k) {
    const u32 *w = (const u32 *) k;
    u32 h = 2166136261u;
    unsigned int i;

    for (i = 0; i < sizeof(*k) / 4; i++) {
        h = (h ^ w[i]) * 16777619u;
    }
    return h ^ (h >> 15);
}

static void hash_insert(int idx) {
    u32 h = key_hash(&sCache[idx].key) & (HASH_SIZE - 1);

    while (sHash[h] >= 0) {
        h = (h + 1) & (HASH_SIZE - 1);
    }
    sHash[h] = (s16) idx;
}

static Entry *hash_find(const DcTexKey *k) {
    u32 h;

    if (!sHashValid) {
        int i;

        memset(sHash, 0xFF, sizeof(sHash));
        for (i = 0; i < sCount; i++) {
            hash_insert(i);
        }
        sHashValid = 1;
    }
    for (h = key_hash(k) & (HASH_SIZE - 1); sHash[h] >= 0; h = (h + 1) & (HASH_SIZE - 1)) {
        Entry *e = &sCache[sHash[h]];

        if (memcmp(&e->key, k, sizeof(*k)) == 0) {
            return e;
        }
    }
    return NULL;
}

/* Counters for the renderer's timing report (times only with DC_PERF_DETAIL) */
u32 dc_tex_calls, dc_tex_convs, dc_tex_sums, dc_tex_flushes;
uint64_t dc_tex_us, dc_tex_conv_us, dc_tex_sum_us;
static int dc_tex_get2(const DcTexKey *k, DcTex *out);
int dc_tex_get(const DcTexKey *k, DcTex *out) {
    /* Answers by the key as given (before the regions are looked up), while nothing changed:
       a frame's triangles keep coming back to the same few textures */
    #define MEMO_SIZE 64
    static struct {
        DcTexKey key;
        DcTex out;
        u32 gen;
    } memo[MEMO_SIZE];
    const uint64_t t = DC_TEX_T();
    const u32 h = key_hash(k) & (MEMO_SIZE - 1);
    int r;

    dc_tex_calls++;
    if (memo[h].gen == dc_tex_gen && memcmp(&memo[h].key, k, sizeof(*k)) == 0) {
        *out = memo[h].out;
        dc_tex_us += DC_TEX_T() - t;
        return 1;
    }
    r = dc_tex_get2(k, out);
    if (r) {
        memo[h].key = *k;
        memo[h].out = *out;
        memo[h].gen = dc_tex_gen;
    }
    dc_tex_us += DC_TEX_T() - t;
    return r;
}

static int dc_tex_get2(const DcTexKey *k, DcTex *out) {
    Entry *e = NULL;
    int i;

    DcTexKey kk;

    if (k->src == NULL || k->w == 0 || k->h == 0 || k->w > 1024 || k->h > 1024) {
        return 0;
    }
    kk = *k;
    kk.n64words = in_c_data(k->src);
    kk.be = !kk.n64words && in_be(k->src);
    if (kk.src2 != NULL) {
        kk.n64words2 = in_c_data(kk.src2);
        kk.be2 = !kk.n64words2 && in_be(kk.src2);
    }
    {
        /* the edges matter only to a side stretched for mipmaps */
        const u16 w = pow2(kk.w), h = pow2(kk.h), side = mip_side(&kk, w, h);

        kk.edge &= (u8) (4 | (side != 0 && w < side ? 9 : 0) | (side != 0 && h < side ? 18 : 0));
    }
    k = &kk;
    (void) i;
    e = hash_find(k);
    if (e != NULL && e->dynamic && e->used != sFrame) {
        /* once a frame: the game may have written another image at the same address */
        uint64_t t = DC_TEX_T();
        const u32 sum = checksum(k);

        dc_tex_sums++;
        dc_tex_sum_us += DC_TEX_T() - t;
        if (sum != e->sum) {
            t = DC_TEX_T();
            convert(k, e->vram, e->w, e->h, e->side);
            dc_tex_convs++;
            dc_tex_conv_us += DC_TEX_T() - t;
            e->sum = sum;
        }
    }
    if (e == NULL) {
        const u16 w = pow2(k->w), h = pow2(k->h), side = mip_side(k, w, h);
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
        if (sCount == CACHE_SIZE || (vram = pvr_mem_malloc(tex_bytes(w, h, side))) == NULL) {
            if (!sFlush) dc_tex_flushes++;
            sFlush = 1; /* full: emptied at the next frame */
            return 0;
        }
        {
            const uint64_t t = DC_TEX_T();

            convert(k, vram, w, h, side);
            dc_tex_convs++;
            dc_tex_conv_us += DC_TEX_T() - t;
        }
        e = &sCache[sCount++];
        e->key = *k;
        if (sHashValid) {
            hash_insert(sCount - 1);
        }
        e->vram = vram;
        e->w = w;
        e->h = h;
        e->side = side;
        e->fmt = pvr_format(k);
        /* Texels that can change in place: neither the program's data, nor a model file, nor
           a texture the game decompressed (reported, and its reuse too): e.g. the blood
           animation's frames, decoded each time into the frame's dynamic memory */
        e->dynamic = !k->n64words && !k->be && !in_swapped(k->src);
        e->sum = e->dynamic ? checksum(k) : 0;
    }
    e->used = sFrame;
    out->vram = e->vram;
    /* a repeating side repeated across the mipmapped square: the coordinates for the square */
    out->w = e->side != 0 && (e->key.edge & 9) != 9 ? e->side : e->w;
    out->h = e->side != 0 && (e->key.edge & 18) != 18 ? e->side : e->h;
    out->vw = e->side != 0 ? e->side : e->w;
    out->vh = e->side != 0 ? e->side : e->h;
    out->fmt = e->fmt | (e->side != 0 ? 1u << 31 /* mipmapped (twiddled) */ : PVR_TXRFMT_NONTWIDDLED);
    out->dynamic = e->dynamic;
    return 1;
}

int dc_tex_count(void) {
    return sCount;
}
